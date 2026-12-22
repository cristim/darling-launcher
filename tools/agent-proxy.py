#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs a sandboxed agent. "host" serves an allow-listing CONNECT proxy on a unix socket around
bubblewrap and owns the private credential copy; "inside" exposes that socket on the sandbox loopback."""
import ipaddress
import json
import os
import shutil
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import threading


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
        if not address.is_global or address.is_multicast:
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
            upstream.sendall(head.split(b"\r\n\r\n", 1)[1])
            relay(client, upstream)


def read(path):
    with open(path, "rb") as file:
        return file.read()


def copy_back(real, copy, original):
    """Saves a credential the agent refreshed, unless the host's file moved on meanwhile."""
    try:
        status = os.lstat(copy)
        if not stat.S_ISREG(status.st_mode) or status.st_size > 1 << 20:
            raise ValueError("not a regular file of a sane size")
        updated = read(copy)
        if updated == original:
            return
        if not isinstance(json.loads(updated), dict):
            raise ValueError("not a JSON object")
        if read(real) != original:
            raise ValueError("the host file changed during the run")
        handle, temporary = tempfile.mkstemp(dir=os.path.dirname(real))
        try:
            with os.fdopen(handle, "wb") as file:
                os.fchmod(file.fileno(), stat.S_IMODE(os.stat(real).st_mode))
                file.write(updated)
                file.flush()
                os.fsync(file.fileno())
            os.replace(temporary, real)
        finally:
            if os.path.exists(temporary):
                os.unlink(temporary)
    except (OSError, ValueError) as error:
        print(f"agent-proxy: refreshed credential not saved: {error}", file=sys.stderr)


def remove(run):
    for parent, directories, _ in os.walk(run):
        for name in directories:  # the agent may have dropped its own permissions
            path = os.path.join(parent, name)
            if not os.path.islink(path):
                os.chmod(path, 0o700)
    shutil.rmtree(run)


def host(spec, command):
    child = None

    def stop(number, _):
        if child is None:
            sys.exit(128 + number)
        child.terminate()

    for number in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(number, stop)
    run = spec["run"]
    os.makedirs(os.path.dirname(run), 0o700, exist_ok=True)
    os.mkdir(run, 0o700)
    try:
        net, private = os.path.join(run, "net"), os.path.join(run, "private")
        os.mkdir(net, 0o700)
        os.mkdir(private, 0o700)
        real = os.path.realpath(spec["credential"])
        copy = os.path.join(private, os.path.basename(spec["credential"]))
        original = read(real)
        for source, target in [(real, copy)] + [(path, os.path.join(private, os.path.basename(path))) for path in spec["extra"]]:
            if os.path.isfile(source):
                with open(target, "xb") as file:
                    os.fchmod(file.fileno(), 0o600)
                    file.write(read(source))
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
        code = child.wait()
        copy_back(real, copy, original)
    finally:
        remove(run)
    return code


def inside(path, command):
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
    mode, argument, separator = sys.argv[1], sys.argv[2], 3
    if sys.argv[separator] == "--":
        separator += 1
    result = host(json.loads(argument), sys.argv[separator:]) if mode == "host" else inside(argument, sys.argv[separator:])
    sys.exit(result if result >= 0 else 128 - result)
