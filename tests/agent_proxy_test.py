# SPDX-License-Identifier: GPL-3.0-or-later
"""The sandbox proxy's host side, with no network: run from the build directory, which holds the scratch files."""
import importlib.util
import os
import pathlib
import socket
import tempfile
import threading
import unittest
from unittest import mock

source = pathlib.Path(__file__).resolve().parent.parent / "tools" / "agent-proxy.py"
spec = importlib.util.spec_from_file_location("agent_proxy", source)
proxy = importlib.util.module_from_spec(spec)
spec.loader.exec_module(proxy)


def resolves_to(*addresses):
    return mock.patch.object(proxy.socket, "getaddrinfo",
                             return_value=[(socket.AF_INET, socket.SOCK_STREAM, 6, "", (a, 443)) for a in addresses])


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
        for address in ("127.0.0.1", "10.0.0.1", "192.168.1.1", "169.254.169.254", "100.64.0.1", "224.0.0.1", "0.0.0.0"):
            with self.subTest(address), resolves_to("93.184.216.34", address):
                self.assertEqual(self.refusal("api.example:443"), b"HTTP/1.1 403 address refused")

    def test_relays_an_allowed_host_including_early_bytes(self):
        upstream, far = socket.socketpair()
        far.settimeout(10)
        with mock.patch.object(proxy, "dial", return_value=upstream):
            client = self.connect(b"CONNECT api.example:443 HTTP/1.1\r\n\r\nhello")
            self.assertIn(b" 200 ", client.recv(200))
            self.assertEqual(far.recv(5), b"hello")
            far.sendall(b"world")
            self.assertEqual(client.recv(5), b"world")
            client.shutdown(socket.SHUT_WR)
            far.close()


class CopyBack(unittest.TestCase):
    old = b'{"token": 1}'

    def run_case(self, change):
        with tempfile.TemporaryDirectory(dir=os.getcwd()) as directory:
            real, copy = os.path.join(directory, "real"), os.path.join(directory, "copy")
            for path in (real, copy):
                with open(path, "wb") as file:
                    file.write(self.old)
            os.chmod(real, 0o600)
            change(real, pathlib.Path(copy))
            proxy.copy_back(real, copy, self.old)
            self.assertEqual(os.stat(real).st_mode & 0o777, 0o600)
            self.assertEqual(sorted(os.listdir(directory)), ["copy", "real"])
            return proxy.read(real)

    def test_saves_a_refreshed_credential(self):
        self.assertEqual(self.run_case(lambda _, copy: copy.write_bytes(b'{"token": 2}')), b'{"token": 2}')

    def test_ignores_what_it_cannot_trust(self):
        def symlink(_, copy):
            copy.unlink()
            copy.symlink_to("real")

        for change in (lambda _, copy: copy.write_bytes(b"junk"), lambda _, copy: copy.write_bytes(b"[1]"), symlink):
            self.assertEqual(self.run_case(change), self.old)

    def test_keeps_a_host_file_that_changed_meanwhile(self):
        def both(real, copy):
            copy.write_bytes(b'{"token": 2}')
            pathlib.Path(real).write_bytes(b'{"token": 3}')

        self.assertEqual(self.run_case(both), b'{"token": 3}')


if __name__ == "__main__":
    unittest.main()
