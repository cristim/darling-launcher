#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs a sandboxed agent. "host" serves an allow-listing CONNECT proxy on a unix socket around
bubblewrap and prepares a private credential copy; "inside" copies it into the sandbox's in-memory HOME
and exposes the socket on the sandbox loopback.

Nothing is ever written back to the user's files: whatever the agent does to its copy is discarded. The
copy for claude and codex has no refresh token. agy's has its refresh token (its file shows no expiry to
rely on), so the agent can read and send it; the copy is discarded with it."""
import base64
import ctypes
import fcntl
import io
import ipaddress
import json
import os
import re
import signal
import socket
import stat
import subprocess
import sys
import threading
import time
import uuid

# IPv6 ranges that carry an IPv4 address inside them (mapped, translated, NAT64, 6to4, Teredo) can
# reach a private one while counting as global.
TRANSLATED = [ipaddress.ip_network(network) for network in
              ("::/96", "::ffff:0:0/96", "::ffff:0:0:0/96", "64:ff9b::/96", "64:ff9b:1::/48", "2001::/32",
               "2002::/16", "192.88.99.0/24")]


def relay(left, right):
    def pump(source, sink):
        try:
            while data := source.recv(65536):
                sink.sendall(data)
            sink.shutdown(socket.SHUT_WR)
        except OSError:
            pass

    back = threading.Thread(target=pump, args=(right, left), daemon=True)
    back.start()
    pump(left, right)
    back.join()


def serve(server, handler):
    def accept():
        while True:
            client, _ = server.accept()
            threading.Thread(target=handler, args=(client,), daemon=True).start()

    server.listen(64)
    threading.Thread(target=accept, daemon=True).start()


def dial(name):
    """Connects to port 443 of a public address; the address that was checked is the one used."""
    found = socket.getaddrinfo(name, 443, type=socket.SOCK_STREAM)
    for entry in found:
        address = ipaddress.ip_address(entry[4][0].split("%")[0])
        if not address.is_global or address.is_multicast or any(address in network for network in TRANSLATED):
            raise PermissionError("address refused")
    for family, kind, protocol, _, target in found:
        upstream = socket.socket(family, kind, protocol)
        upstream.settimeout(30)
        try:
            upstream.connect(target)
        except OSError:
            upstream.close()
            continue
        upstream.settimeout(None)
        return upstream
    raise OSError("unreachable")


def take(stream, count):
    piece = stream.read(count)
    if len(piece) != count:
        raise ValueError("truncated ClientHello")
    return piece


def block(stream, width):
    """A length-prefixed TLS vector."""
    return io.BytesIO(take(stream, int.from_bytes(take(stream, width), "big")))


def server_names(hello):
    take(hello, 34)  # version and random
    for width in (1, 2, 1):  # session id, cipher suites, compression
        block(hello, width)
    extensions, names = block(hello, 2), []
    while extensions.tell() < len(extensions.getvalue()):
        kind, body = int.from_bytes(take(extensions, 2), "big"), block(extensions, 2)
        if kind == 0:
            entries = block(body, 2)
            while entries.tell() < len(entries.getvalue()):
                if take(entries, 1) != b"\0":
                    raise ValueError("unknown server name type")
                names.append(block(entries, 2).getvalue().lower())
    return names


def require_hello(client, data, name):
    """Reads until data holds one whole ClientHello, in a single TLS record, whose only SNI is name."""
    def fill(size):
        nonlocal data
        while len(data) < size:
            chunk = client.recv(size - len(data))
            if not chunk:
                raise ValueError("closed before the ClientHello")
            data += chunk

    fill(5)
    length = int.from_bytes(data[3:5], "big")
    if data[:2] != b"\x16\x03" or not 4 <= length <= 16384:
        raise ValueError("not a TLS handshake")
    fill(5 + length)
    message = data[5:5 + length]
    if message[0] != 1 or int.from_bytes(message[1:4], "big") != length - 4:
        raise ValueError("not one whole ClientHello")
    if server_names(io.BytesIO(message[4:])) != [name.lower().encode()]:
        raise ValueError("the server name is not " + name)
    return data


def tunnel(client, allowed):
    with client:
        head = b""
        while b"\r\n\r\n" not in head and len(head) < 8192:
            chunk = client.recv(4096)
            if not chunk:
                return
            head += chunk
        line = head.split(b"\r\n", 1)[0].decode("latin-1").split()
        name, _, port = line[1].rpartition(":") if len(line) == 3 and line[0] == "CONNECT" else ("", "", "")
        try:
            if port != "443":
                raise PermissionError("port refused")
            if name.lower() not in allowed:
                raise PermissionError("host refused")
            upstream = dial(name)
        except OSError as error:
            client.sendall(f"HTTP/1.1 403 {error}\r\n\r\n".encode())
            return
        with upstream:
            client.sendall(b"HTTP/1.1 200 Connection established\r\n\r\n")
            try:
                client.settimeout(30)
                hello = require_hello(client, head.split(b"\r\n\r\n", 1)[1], name)
                client.settimeout(None)
            except (OSError, ValueError) as error:
                say(f"tunnel to {name} closed: {error}")
                return
            upstream.sendall(hello)
            relay(client, upstream)


def read(path):
    with open(path, "rb") as file:
        return file.read()


def say(message):
    try:
        print(f"agent-proxy: {message}", file=sys.stderr, flush=True)
    except OSError:  # the launcher may be gone, and cleanup must go on
        pass


def lookup(data, path):
    for part in path.split("."):
        data = data.get(part) if isinstance(data, dict) else None
    return data


def expires_at(data, path, kind):
    """Seconds since the epoch, or None when the file does not show it. Values are never reported."""
    value = lookup(data, path)
    if kind == "jwt":
        parts = value.split(".") if isinstance(value, str) else []
        if len(parts) != 3:
            return None
        value = lookup(json.loads(base64.urlsafe_b64decode(parts[1] + "=" * (-len(parts[1]) % 4))), "exp")
    if not isinstance(value, (int, float)) or isinstance(value, bool):
        return None
    return value / 1000 if kind == "ms" else value


def prepare(content, spec):
    """The copy for the sandbox: this provider's entries without the refresh token, valid for the whole run."""
    if not spec["keys"]:
        return content
    data = json.loads(content)
    kept = {key: data[key] for key in spec["keys"] if key in data} if isinstance(data, dict) else {}
    expiry = expires_at(kept, *spec["expiry"])
    if expiry is None:
        raise ValueError(f"it shows no expiry at {spec['expiry'][0]}, so no login without a refresh token can be trusted to last")
    if expiry < time.time() + spec["timeout"] + 300:
        ends = time.strftime("%Y-%m-%d %H:%M UTC", time.gmtime(expiry))
        raise ValueError(f"its login ends at {ends}, before a run limited to {spec['timeout'] // 60} minutes (and 5 more) "
                         "could end. Sign in to the agent again, or choose a shorter run limit")
    holder, _, name = spec["refresh"].rpartition(".")
    lookup(kept, holder).pop(name, None)
    return json.dumps(kept).encode()


def listing(directory):
    os.lseek(directory, 0, os.SEEK_SET)  # listdir leaves the offset at the end
    return os.listdir(directory)


def unlock(name, folder):
    """Restores access to a directory the agent locked, never following a link put in its place."""
    handle = os.open(name, os.O_PATH | os.O_NOFOLLOW, dir_fd=folder)
    try:
        if stat.S_ISDIR(os.fstat(handle).st_mode):
            os.chmod(f"/proc/self/fd/{handle}", 0o700)
    finally:
        os.close(handle)


def flatten(top):
    """Empties the directory fd without recursion or long paths: a folder's children move up, then it goes."""
    while names := listing(top):
        for name in names:
            if not stat.S_ISDIR(os.stat(name, dir_fd=top, follow_symlinks=False).st_mode):
                os.unlink(name, dir_fd=top)
                continue
            unlock(name, top)
            child = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=top)
            try:
                for inner in listing(child):
                    unlock(inner, child)
                    os.rename(inner, uuid.uuid4().hex, src_dir_fd=child, dst_dir_fd=top)
            finally:
                os.close(child)
            os.rmdir(name, dir_fd=top)


def remove(run, secrets=()):
    top = os.open(run, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        try:  # the credentials first, so that nothing later can leave them behind
            unlock("private", top)
            private = os.open("private", os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=top)
            try:
                for name in secrets:
                    os.unlink(name, dir_fd=private)
            finally:
                os.close(private)
        except OSError:
            pass  # flatten removes whatever is left
        flatten(top)
    finally:
        os.close(top)
    os.rmdir(run)


def sweep(runs):
    """Removes what killed runs left: our own folder names, owned by the user, with a free lock."""
    for name in os.listdir(runs):
        path = os.path.join(runs, name)
        try:
            status = os.lstat(path)
            if not re.fullmatch("run-[0-9a-f]{12}", name) or not stat.S_ISDIR(status.st_mode) or status.st_uid != os.getuid():
                continue
            held = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
            try:
                fcntl.flock(held, fcntl.LOCK_EX | fcntl.LOCK_NB)
                remove(path)
            finally:
                os.close(held)
        except BlockingIOError:
            pass
        except OSError as error:
            say(f"stale run not removed: {error}")


def claim(run):
    """Creates the run folder and locks it for as long as this process lives."""
    runs = os.path.dirname(run)
    os.makedirs(runs, 0o700, exist_ok=True)
    guard = os.open(runs, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(guard, fcntl.LOCK_EX)  # no sweep sees a folder that is not locked yet
        sweep(runs)
        os.mkdir(run, 0o700)
        held = os.open(run, os.O_RDONLY | os.O_DIRECTORY)
        fcntl.flock(held, fcntl.LOCK_EX)
        return held
    finally:
        os.close(guard)


def die_with(parent):
    if ctypes.CDLL(None).prctl(1, signal.SIGTERM) != 0 or os.getppid() != parent:  # 1 is PR_SET_PDEATHSIG
        raise SystemExit("agent-proxy: the launcher is gone")


def out_of_memory(limit):
    """Whether this process's scope, which the launcher limited to so many bytes, ran out of memory."""
    if not limit:
        return False
    with open("/proc/self/cgroup") as file:
        group = next(line[3:].strip() for line in file if line.startswith("0::"))
    with open(f"/sys/fs/cgroup{group}/memory.events") as file:
        events = dict(line.split() for line in file)
    # oom counts this limit being reached; oom_kill alone would also count the machine running out.
    return int(events["oom"]) > 0 and int(events["oom_kill"]) > 0


def supervise(child, limit):
    try:
        return child.wait(timeout=limit)
    except subprocess.TimeoutExpired:
        say("the run timed out")
    child.terminate()
    try:
        child.wait(timeout=10)
    except subprocess.TimeoutExpired:
        child.kill()
        child.wait()
    return 124


def host(spec, command):
    child = None

    def exit_code(code):
        if not out_of_memory(spec["memory"]):
            return code
        say(f"stopped: it used more than {spec['memory'] >> 20} MB of memory")
        return 123

    def stop(number, _):  # systemd sends SIGTERM too, when the scope runs out of memory
        if child is None:
            sys.exit(exit_code(128 + number))
        child.terminate()

    for number in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(number, stop)
    die_with(spec["parent"])
    run = spec["run"]
    held = claim(run)
    secrets = [os.path.basename(path) for path in [spec["credential"], *spec["extra"]]]
    try:
        net, private = os.path.join(run, "net"), os.path.join(run, "private")
        os.mkdir(net, 0o700)
        os.mkdir(private, 0o700)
        try:
            needed = prepare(read(spec["credential"]), spec)
        except ValueError as error:
            raise SystemExit(f"agent-proxy: cannot use {spec['credential']}: {error}")
        sources = [(secrets[0], needed)] + [(os.path.basename(path), read(path)) for path in spec["extra"] if os.path.isfile(path)]
        for name, content in sources:
            with open(os.path.join(private, name), "xb") as file:
                os.fchmod(file.fileno(), 0o600)
                file.write(content)
        stdin = None
        if spec["promptFile"]:
            with open(os.path.join(private, spec["promptFile"]), "xb") as file:
                file.write(sys.stdin.buffer.read())
            stdin = subprocess.DEVNULL
        server = socket.socket(socket.AF_UNIX)
        os.chdir(net)  # binding by a relative name avoids the 108 byte limit on socket paths
        server.bind("s")
        os.chdir("/")
        allowed = set(spec["hosts"])
        serve(server, lambda client: tunnel(client, allowed))
        child = subprocess.Popen(command, env=spec["environment"], stdin=stdin)

        code = exit_code(supervise(child, spec["timeout"]))
    finally:
        remove(run, secrets)
        os.close(held)
    return code


def inside(path, source, config, command):
    try:  # if memory runs out, the kernel should take the agent and leave the proxy to report and clean up
        with open("/proc/self/oom_score_adj", "w") as file:
            file.write("500")
    except OSError:
        pass
    os.makedirs(config, 0o700, exist_ok=True)
    for name in os.listdir(source):
        with open(os.path.join(config, name), "xb") as file:
            os.fchmod(file.fileno(), 0o600)
            file.write(read(os.path.join(source, name)))

    def forward(client):
        with client, socket.socket(socket.AF_UNIX) as upstream:
            upstream.connect(path)
            relay(client, upstream)

    server = socket.socket()
    server.bind(("127.0.0.1", 0))
    serve(server, forward)
    proxy = f"http://127.0.0.1:{server.getsockname()[1]}"
    names = ("HTTPS_PROXY", "HTTP_PROXY", "ALL_PROXY")
    variables = {key: proxy for name in names for key in (name, name.lower())}
    return subprocess.call(command, env=dict(os.environ, **variables))


if __name__ == "__main__":
    mode, argument = sys.argv[1], sys.argv[2]
    if mode == "check":  # the launcher asks before it downloads anything whether the login will do
        spec = json.loads(argument)
        try:
            prepare(read(spec["credential"]), spec)
        except (OSError, ValueError) as error:
            sys.exit(str(error))
        sys.exit(0)
    command = sys.argv[sys.argv.index("--", 3) + 1:]
    result = host(json.loads(argument), command) if mode == "host" else inside(argument, sys.argv[3], sys.argv[4], command)
    sys.exit(result if result >= 0 else 128 - result)
