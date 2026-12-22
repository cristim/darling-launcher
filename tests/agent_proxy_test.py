# SPDX-License-Identifier: GPL-3.0-or-later
"""The sandbox proxy's host side, with no network: run from the build directory, which holds the scratch files."""
import base64
import importlib.util
import json
import os
import pathlib
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock

source = pathlib.Path(__file__).resolve().parent.parent / "tools" / "agent-proxy.py"
spec = importlib.util.spec_from_file_location("agent_proxy", source)
proxy = importlib.util.module_from_spec(spec)
spec.loader.exec_module(proxy)


def resolves_to(*addresses):
    return mock.patch.object(proxy.socket, "getaddrinfo",
                             return_value=[(socket.AF_INET, socket.SOCK_STREAM, 6, "", (a, 443)) for a in addresses])


def client_hello(name):
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    outgoing = ssl.MemoryBIO()
    try:
        context.wrap_bio(ssl.MemoryBIO(), outgoing, server_hostname=name).do_handshake()
    except ssl.SSLWantReadError:
        pass
    return outgoing.read()


class Tunnel(unittest.TestCase):
    def connect(self, request, allowed=("api.example",)):
        client, served = socket.socketpair()
        worker = threading.Thread(target=proxy.tunnel, args=(served, set(allowed)))
        worker.start()
        client.settimeout(10)
        client.sendall(request)
        self.addCleanup(worker.join, 10)
        self.addCleanup(client.close)
        return client

    def refusal(self, target, **kwargs):
        return self.connect(f"CONNECT {target} HTTP/1.1\r\n\r\n".encode(), **kwargs).recv(200).split(b"\r\n")[0]

    def test_refuses_other_hosts_ports_and_methods(self):
        with mock.patch.object(proxy, "dial", side_effect=AssertionError("dialled")):
            self.assertEqual(self.refusal("other.example:443"), b"HTTP/1.1 403 host refused")
            self.assertEqual(self.refusal("api.example:80"), b"HTTP/1.1 403 port refused")
            self.assertIn(b"403", self.connect(b"GET http://api.example/ HTTP/1.1\r\n\r\n").recv(200))

    def test_refuses_addresses_that_are_not_public(self):
        for address in ("127.0.0.1", "10.0.0.1", "192.168.1.1", "169.254.169.254", "100.64.0.1", "224.0.0.1", "0.0.0.0",
                        "::1", "::ffff:93.184.216.34", "::7f00:1", "64:ff9b::7f00:1", "64:ff9b:1::1", "2002:7f00:1::1", "2001::1", "192.88.99.1"):
            with self.subTest(address), resolves_to("93.184.216.34", address):
                self.assertEqual(self.refusal("api.example:443"), b"HTTP/1.1 403 address refused")

    def open_tunnel(self, sent):
        upstream, far = socket.socketpair()
        self.addCleanup(far.close)
        far.settimeout(10)
        with mock.patch.object(proxy, "dial", return_value=upstream):
            client = self.connect(b"CONNECT api.example:443 HTTP/1.1\r\n\r\n" + sent)
            self.assertIn(b" 200 ", client.recv(39))
        return client, far

    def test_relays_a_hello_naming_the_host_including_early_bytes(self):
        hello = client_hello("api.example")
        client, far = self.open_tunnel(hello)
        self.assertEqual(far.recv(len(hello), socket.MSG_WAITALL), hello)
        far.sendall(b"world")
        self.assertEqual(client.recv(5), b"world")
        client.shutdown(socket.SHUT_WR)
        far.close()

    def test_sends_nothing_upstream_without_a_matching_hello(self):
        good = client_hello("api.example")
        body = good[5:]
        fragmented = b"".join(good[:3] + len(part).to_bytes(2) + part for part in (body[:100], body[100:]))
        for label, sent in (("another name", client_hello("other.example")), ("no name", client_hello(None)),
                            ("fragmented", fragmented), ("oversized", good[:3] + b"\xff\xff" + body),
                            ("not TLS", b"GET / HTTP/1.1\r\n\r\n"), ("truncated", good[:40])):
            with self.subTest(label):
                client, far = self.open_tunnel(sent)
                client.shutdown(socket.SHUT_WR)
                self.assertEqual(far.recv(100), b"")


def token(expires):
    payload = base64.urlsafe_b64encode(json.dumps({"exp": expires}).encode()).decode().rstrip("=")
    return f"header.{payload}.signature"


class Credential(unittest.TestCase):
    claude = {"keys": ["claudeAiOauth"], "refresh": "claudeAiOauth.refreshToken", "expiry": ["claudeAiOauth.expiresAt", "ms"], "timeout": 7200}
    codex = {"keys": ["auth_mode", "tokens"], "refresh": "tokens.refresh_token", "expiry": ["tokens.access_token", "jwt"], "timeout": 7200}

    def copy(self, spec, data):
        return proxy.prepare(json.dumps(data).encode(), spec)

    def test_leaves_out_the_refresh_token_and_other_providers(self):
        later = time.time() + 86400
        for spec, data in ((self.claude, {"claudeAiOauth": {"accessToken": "a", "refreshToken": "long-lived", "expiresAt": later * 1000},
                                          "mcpOAuth": {"server": "long-lived"}}),
                           (self.codex, {"auth_mode": "chatgpt", "OPENAI_API_KEY": "long-lived",
                                         "tokens": {"access_token": token(later), "refresh_token": "long-lived"}})):
            made = self.copy(spec, data)
            self.assertNotIn(b"long-lived", made)
            self.assertIsNotNone(proxy.expires_at(json.loads(made), *spec["expiry"]))

    def test_refuses_a_login_that_ends_during_the_run(self):
        soon = time.time() + 3600
        for spec, data in ((self.claude, {"claudeAiOauth": {"expiresAt": soon * 1000}}),
                           (self.codex, {"tokens": {"access_token": token(soon)}})):
            with self.assertRaisesRegex(ValueError, "login ends at .* UTC, before a run limited to 120 minutes"):
                self.copy(spec, data)

    def test_a_shorter_run_accepts_a_login_that_ends_sooner(self):
        data = {"claudeAiOauth": {"expiresAt": (time.time() + 3600) * 1000}}
        self.assertTrue(self.copy({**self.claude, "timeout": 1800}, data))

    def test_refuses_when_no_expiry_is_shown(self):
        for spec, data in ((self.claude, {"claudeAiOauth": {"accessToken": "a"}}), (self.claude, {"claudeAiOauth": {"expiresAt": "later"}}),
                           (self.claude, {"mcpOAuth": {}}), (self.codex, {"auth_mode": "apikey", "OPENAI_API_KEY": "k"}),
                           (self.codex, {"tokens": {"access_token": "opaque"}}), (self.codex, {"tokens": {"access_token": token(None)}})):
            with self.assertRaisesRegex(ValueError, "no expiry"):
                self.copy(spec, data)

    def test_the_inner_side_gives_the_agent_a_writable_copy(self):
        with tempfile.TemporaryDirectory(dir=os.getcwd()) as directory:
            files, config = pathlib.Path(directory, "files"), pathlib.Path(directory, "home", ".agent")
            files.mkdir()
            (files / "auth.json").write_text("original")
            subprocess.run([sys.executable, "-I", str(source), "inside", "unused", str(files), str(config), "--",
                            "/bin/sh", "-c", f"echo rewritten > {config}/auth.json"], check=True)
            self.assertEqual((config / "auth.json").read_text(), "rewritten\n")
            self.assertEqual((files / "auth.json").read_text(), "original")


def until(condition):
    deadline = time.monotonic() + 20
    while not condition():
        if time.monotonic() > deadline:
            raise AssertionError("condition not reached")
        time.sleep(0.05)


def alive(pid):
    try:
        with open(f"/proc/{pid}/stat") as file:
            return file.read().rsplit(")", 1)[1].split()[0] != "Z"
    except OSError:
        return False


class Lifetime(unittest.TestCase):
    """The host side around an ordinary program standing in for the sandbox."""

    original = b'{"token": 1}'

    def setUp(self):
        directory = tempfile.TemporaryDirectory(dir=os.getcwd())
        self.addCleanup(directory.cleanup)
        self.base = pathlib.Path(directory.name)
        self.real = self.base / "credential.json"
        self.real.write_bytes(self.original)
        self.run_dir = self.base / "runs" / "run-000000000001"
        self.copy = self.run_dir / "private" / "credential.json"
        self.pid_file = self.base / "pid"

    def command(self, script, **changes):
        spec = {"run": str(self.run_dir), "parent": os.getpid(), "timeout": 60, "credential": str(self.real), "extra": [],
                "promptFile": "", "hosts": [], "keys": [], "memory": 0, "environment": {"PATH": "/usr/bin"}, **changes}
        agent = f"import os, time\nopen({str(self.pid_file)!r}, 'w').write(str(os.getpid()))\n{script}"
        return [sys.executable, "-I", str(source), "host", json.dumps(spec), "--", sys.executable, "-c", agent]

    def agent_pid(self):
        until(lambda: self.pid_file.exists() and self.pid_file.read_text())
        pid = int(self.pid_file.read_text())
        self.addCleanup(lambda: alive(pid) and os.kill(pid, signal.SIGKILL))
        return pid

    def rewrite(self):
        return f"open({str(self.copy)!r}, 'w').write('{{\"token\": 2}}')\nopen({str(self.base / 'done')!r}, 'w')\ntime.sleep(60)"

    def test_cancel_stops_the_agent_and_cleans(self):
        process = subprocess.Popen(self.command(self.rewrite()))
        pid = self.agent_pid()
        until((self.base / "done").exists)
        process.terminate()
        process.wait(20)
        self.assertFalse(alive(pid))
        self.assertEqual(self.real.read_bytes(), self.original)
        self.assertFalse(self.run_dir.exists())

    def test_dies_with_the_launcher(self):
        launcher = subprocess.Popen([sys.executable, "-c",
                                     "import json, os, subprocess, sys\ncommand = json.loads(sys.argv[1])\n"
                                     "spec = json.loads(command[4])\nspec['parent'] = os.getpid()\ncommand[4] = json.dumps(spec)\n"
                                     "subprocess.run(command)", json.dumps(self.command("time.sleep(60)"))])
        pid = self.agent_pid()
        launcher.kill()
        launcher.wait()
        until(lambda: not alive(pid) and not self.run_dir.exists())

    def test_refuses_to_start_when_the_launcher_is_already_gone(self):
        self.assertNotEqual(subprocess.run(self.command("", parent=1), capture_output=True).returncode, 0)
        self.assertFalse(self.pid_file.exists() or self.run_dir.exists())

    def test_the_next_run_sweeps_a_killed_one(self):
        process = subprocess.Popen(self.command(self.rewrite()))
        pid = self.agent_pid()
        until((self.base / "done").exists)
        process.kill()
        process.wait()
        os.kill(pid, signal.SIGKILL)  # bubblewrap's --die-with-parent does this for a real agent
        self.assertTrue(self.copy.exists())
        stale = self.run_dir
        others = [stale.parent / name for name in ("unrelated", "run-short")]
        for path in others:
            path.mkdir()
        self.run_dir = stale.parent / "run-000000000002"
        subprocess.run(self.command(""), check=True)
        self.assertEqual(sorted(stale.parent.iterdir()), sorted(others))
        self.assertEqual(self.real.read_bytes(), self.original)

    def test_unlocking_does_not_follow_a_link(self):
        target, link = self.base / "target", self.base / "link"
        target.mkdir(0o500)
        link.symlink_to(target)
        proxy.unlock(str(link), None)
        self.assertEqual(target.stat().st_mode & 0o777, 0o500)

    def test_refuses_to_start_with_an_expiring_login(self):
        self.real.write_text('{"claudeAiOauth": {"expiresAt": 1}}')
        process = subprocess.run(self.command("", keys=["claudeAiOauth"], refresh="claudeAiOauth.refreshToken",
                                              expiry=["claudeAiOauth.expiresAt", "ms"]), capture_output=True)
        self.assertNotEqual(process.returncode, 0)
        self.assertIn(b"login ends at 1970-01-01 00:00 UTC", process.stderr)
        self.assertFalse(self.pid_file.exists() or self.run_dir.exists())

    def test_a_sweep_leaves_a_live_run_alone(self):
        first = subprocess.Popen(self.command("time.sleep(60)"))
        self.addCleanup(first.wait)
        self.addCleanup(first.terminate)
        self.agent_pid()
        live = self.run_dir
        self.run_dir, self.pid_file = live.parent / "run-000000000002", self.base / "pid2"
        subprocess.run(self.command(""), check=True)
        self.assertTrue((live / "private" / "credential.json").exists())

    def test_cleans_up_after_a_crash_and_a_very_deep_folder(self):
        deep = (f"os.chdir({str(self.run_dir / 'private')!r})\n"
                "for i in range(3000):\n    os.mkdir('d'); os.chdir('d')\n"
                "open('file', 'w').close()\nos.chmod('.', 0)\nos.kill(os.getpid(), 9)")
        self.assertEqual(subprocess.run(self.command(deep)).returncode, 137)
        self.assertFalse(self.run_dir.exists())

    def test_stops_an_agent_that_runs_too_long(self):
        process = subprocess.run(self.command("time.sleep(60)", timeout=1), capture_output=True, timeout=40)
        self.assertEqual(process.returncode, 124)
        self.assertFalse(alive(self.agent_pid()) or self.run_dir.exists())


if __name__ == "__main__":
    unittest.main()
