"""XvfbDisplay with the real Xvfb, xwininfo, xprop and import. An X server is only ever started in namespaces of
its own with a private /tmp: the test file runs itself again in there, so no display of this computer is touched."""
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run import display  # noqa: E402

PRIVATE = ("unshare", "-Urmn", "sh", "-c", 'mount -t tmpfs tmpfs /tmp && exec "$@"', "sh")
INSIDE = "DARLING_TEST_PRIVATE_X"


def padded(data):
    return data + b"\0" * (-len(data) % 4)


class Client:
    """A minimal X client, enough to map a named window. The window goes when the client closes."""

    def __init__(self, number, authority=None):
        """authority: an Xauthority file with one entry; without it no cookie is offered."""
        name, cookie = (b"MIT-MAGIC-COOKIE-1", Path(authority).read_bytes()[-16:]) if authority else (b"", b"")
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.connect(f"/tmp/.X11-unix/X{number}")
        self.socket.sendall(struct.pack("<BxHHHHxx", ord("l"), 11, 0, len(name), len(cookie)) + padded(name) + padded(cookie))
        head = self.read(8)
        data = self.read(struct.unpack_from("<H", head, 6)[0] * 4)
        if head[0] != 1:
            self.socket.close()
            raise PermissionError(data[:head[1]].decode("latin-1"))
        vendor, formats = struct.unpack_from("<H", data, 16)[0], data[21]
        self.root = struct.unpack_from("<I", data, 32 + len(padded(b"x" * vendor)) + 8 * formats)[0]
        self.next = struct.unpack_from("<I", data, 4)[0] + 1

    def read(self, size):
        data = b""
        while len(data) < size:
            part = self.socket.recv(size - len(data))
            if not part:
                raise OSError("the server closed the connection")
            data += part
        return data

    def atom(self, name):
        self.socket.sendall(struct.pack("<BBHHxx", 16, 0, 2 + len(padded(name)) // 4, len(name)) + padded(name))
        return struct.unpack_from("<I", self.read(32), 8)[0]

    def put(self, ident, prop, kind, value):
        self.socket.sendall(struct.pack("<BBHIIIBxxxI", 18, 0, 6 + len(padded(value)) // 4, ident, prop, kind, 8,
                                        len(value)) + padded(value))

    def round_trip(self):
        self.socket.sendall(struct.pack("<BxH", 43, 1))  # GetInputFocus: the server has done everything before it
        self.read(32)

    def window(self, title, wm_class):
        ident, self.next = self.next, self.next + 1
        self.socket.sendall(struct.pack("<BBHIIhhHHHHII", 1, 0, 8, ident, self.root, 0, 0, 50, 40, 0, 1, 0, 0))
        for prop, value in ((39, title), (67, wm_class)):  # WM_NAME, WM_CLASS, both of type STRING
            self.put(ident, prop, 31, value)
        self.socket.sendall(struct.pack("<BxHI", 8, 2, ident))
        self.round_trip()
        return ident


@unittest.skipUnless(os.environ.get(INSIDE), "runs inside the namespaces")
class InsideTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # Checked before any server starts: an empty /tmp of our own and no network but the loopback.
        devices = [line.split(":")[0].strip() for line in Path("/proc/net/dev").read_text().splitlines()[2:]]
        if os.listdir("/tmp") or devices != ["lo"]:
            raise AssertionError("not in private namespaces")

    def setUp(self):
        self.dir = Path(tempfile.mkdtemp(dir="/tmp"))
        runtime = mock.patch.dict(os.environ, {"XDG_RUNTIME_DIR": str(self.dir)})
        runtime.start()
        self.addCleanup(runtime.stop)

    def test_a_server_with_a_socket_and_a_live_lock_keeps_both(self):
        with display.XvfbDisplay(self.dir, "320x240") as first:
            paths = [Path("/tmp/.X200-lock"), Path("/tmp/.X11-unix/X200")]
            before = [(p.stat().st_ino, p.stat().st_mtime_ns) for p in paths]
            with display.XvfbDisplay(self.dir, "320x240") as second:
                self.assertEqual((first.display, second.display), (":200", ":201"))
            self.assertEqual([(p.stat().st_ino, p.stat().st_mtime_ns) for p in paths], before)
            client = Client(200, first.authority)  # still reachable by its socket
            client.window(b"mine", b"a\0A\0")
            self.assertEqual([w["title"] for w in first.windows().values()], ["mine"])
            client.socket.close()
        self.assertEqual([p.exists() for p in paths], [False, False])

    def test_only_a_client_with_the_cookie_connects(self):
        with display.XvfbDisplay(self.dir, "320x240") as server:
            authority = Path(server.authority)
            self.assertEqual(authority.stat().st_mode & 0o777, 0o600)
            Client(200, authority).socket.close()
            with self.assertRaises(PermissionError):
                Client(200)
            argv = ["xwininfo", "-display", ":200", "-root"]
            env = {k: v for k, v in os.environ.items() if k != "XAUTHORITY"} | {"HOME": str(self.dir)}
            self.assertNotEqual(subprocess.run(argv, env=env, capture_output=True, timeout=15).returncode, 0)
            self.assertEqual(subprocess.run(argv, env=env | {"XAUTHORITY": str(authority)}, capture_output=True,
                                            timeout=15).returncode, 0)
        self.assertFalse(authority.exists())
        print("real tools: a client without the cookie was refused, one with it connected", file=sys.stderr)

    def test_a_client_that_grabs_the_server_costs_one_look(self):
        with mock.patch.object(display, "LOOK_TIMEOUT", 2.0), display.XvfbDisplay(self.dir, "320x240") as server:
            client = Client(200, server.authority)
            client.window(b"w", b"i\0C\0")
            client.socket.sendall(struct.pack("<BxH", 36, 1))  # GrabServer
            client.round_trip()
            began = time.monotonic()
            watch = server.watch_app(self.dir / "a", late_after=0)
            watch.tick()
            took = time.monotonic() - began
            self.assertEqual((watch.first_window, watch.windows_late, watch.screenshots["late"]), (None, None, None))
            self.assertLess(took, 3.5)
            client.socket.sendall(struct.pack("<BxH", 37, 1))  # UngrabServer
            client.round_trip()
            watch.tick()
            self.assertEqual([w["title"] for w in watch.windows_late], ["w"])
            self.assertEqual(Path(watch.screenshots["late"]).read_bytes()[:4], b"\x89PNG")
            client.socket.close()

    def test_titles_come_out_exactly(self):
        text = "Untitled \u2014 Edited \u00e9"
        with display.XvfbDisplay(self.dir, "320x240") as server:
            client = Client(200, server.authority)
            # As Darling writes it: UTF-8 bytes in a WM_NAME of type STRING.
            client.window(text.encode(), b"i\0A\0")
            client.window(b"C:\\101 \\012", b"i\0B\0")
            both = client.window(b"not this one", b"i\0C\0")
            client.put(both, client.atom(b"_NET_WM_NAME"), client.atom(b"UTF8_STRING"), (text + " too").encode())
            client.round_trip()
            self.assertEqual(sorted(w["title"] for w in server.windows().values()),
                             sorted([text, "C:\\101 \\012", text + " too"]))
            client.socket.close()

    def test_two_clients_in_a_row_reuse_the_id_and_are_both_seen(self):
        with display.XvfbDisplay(self.dir, "320x240") as server:
            seen, ids = [], []
            for title, wm_class in ((b'a "q" \\ b\n  0x999 forged\xe9', b'i\0Cla"ss\\x\0'), (b"second", b"i\0B\0")):
                watch = server.watch_app(self.dir / f"app{len(ids)}", late_after=60)
                client = Client(200, server.authority)
                ids.append(client.window(title, wm_class))
                watch.tick()
                seen.append((watch.first_window or {}).get("title"))
                seen.append((watch.first_window or {}).get("app_id"))
                self.assertEqual(Path(watch.screenshots["first"]).read_bytes()[:4], b"\x89PNG")
                self.assertEqual(len(watch.windows), 1)
                client.socket.close()
            print(f"real tools: window ids {[hex(i) for i in ids]}, seen {seen}", file=sys.stderr)
        self.assertEqual(ids[0], ids[1])
        self.assertEqual(seen, ['a "q" \\ b  0x999 forged\xe9', 'Cla"ss\\x', "second", "B"])


class RealToolsTest(unittest.TestCase):
    def test_in_private_namespaces(self):
        missing = [t for t in display.X11_TOOLS + ("unshare",) if not shutil.which(t)]
        if missing:
            self.skipTest(f"missing: {', '.join(missing)}")
        if subprocess.run([*PRIVATE, "true"], capture_output=True).returncode:
            self.skipTest("no private user, mount and network namespaces here")
        done = subprocess.run([*PRIVATE, sys.executable, __file__, "-v", "InsideTest"], capture_output=True, text=True,
                              timeout=120, env=dict(os.environ, **{INSIDE: "1", "PYTHONDONTWRITEBYTECODE": "1"}))
        sys.stderr.write(done.stderr)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("Ran 5 tests", done.stderr)
        self.assertNotIn("skipped", done.stderr)


if __name__ == "__main__":
    unittest.main()
