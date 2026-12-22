import struct
import tempfile
import unittest
from unittest import mock

import fakes
from darling_fix import FixError, macho


class MachO(unittest.TestCase):
    def read(self, data):
        with tempfile.NamedTemporaryFile() as stream:
            stream.write(data)
            stream.flush()
            return macho.read(stream.name)

    def test_fields(self):
        image, = self.read(fakes.macho("/a", loads=["/l"], reexports=["/r"], exports=["_x", "_xy"]))
        self.assertEqual((image.install_name, image.loads, image.reexports, image.exports),
                         ("/a", {"/l"}, ("/r",), {"_x", "_xy"}))

    def test_universal(self):
        thin = fakes.macho("/a")
        data = struct.pack(">IIIIIII", 0xCAFEBABE, 1, fakes.ARM64, 0, 64, len(thin), 0).ljust(64, b"\0") + thin
        self.assertEqual(self.read(data)[0].install_name, "/a")

    def test_a_powerpc_slice_is_skipped(self):
        thin, ppc = fakes.macho("/a"), b"\xfe\xed\xfa\xce" + bytes(28)
        header = struct.pack(">IIIIIIIIIIII", 0xCAFEBABE, 2, 18, 0, 64, 32, 0, fakes.ARM64, 0, 96, len(thin), 0)
        image, = self.read(header.ljust(64, b"\0") + ppc + thin)
        self.assertEqual(image.install_name, "/a")

    def test_symbol_table_reading_and_its_limits(self):
        def image(symbols, trie=None):
            strings = b"\0" + b"".join(n + b"\0" for n, _ in symbols)
            table, offset = b"", 1
            for name, kind in symbols:
                table += struct.pack("<IBBHQ", offset, kind, 0, 0, 0)
                offset += len(name) + 1
            start = 32 + 24
            command = struct.pack("<IIIIII", 2, 24, start, len(symbols), start + len(table), len(strings))
            header = struct.pack("<IIIIIIII", 0xFEEDFACF, fakes.ARM64, 0, 6, 1, 24, 0, 0)
            return header + command + table + strings

        defined = [(b"_public", 0x0F), (b"_private", 0x1F), (b"_undefined", 0x01), (b"_local", 0x0E), (b"_dbg", 0x2F)]
        self.assertEqual(self.read(image(defined))[0].exports, {"_public"})
        with mock.patch.object(macho, "MAX_NAME_BYTES", 100):
            with self.assertRaisesRegex(FixError, "too large"):
                self.read(image([(b"_" + bytes([65 + i]) * 40, 0x0F) for i in range(3)]))
            with self.assertRaisesRegex(FixError, "too large"):
                self.read(fakes.macho("/a", exports=["_" + c * 40 for c in "abc"]))

    def test_weak_loads_and_a_looping_trie(self):
        weak = fakes.macho("/a", loads=["/w"]).replace(struct.pack("<I", 0xC), struct.pack("<I", 0x80000018), 1)
        self.assertEqual(self.read(weak)[0].loads, {"/w"})
        looping = fakes.macho("/a", exports=["_x"]).replace(b"_x\0\x87\x00", b"_x\0\x80\x00")
        with self.assertRaisesRegex(FixError, "loops"):
            self.read(looping)

    def test_lazy_and_upward_loads_and_dyld_info_exports(self):
        for command in (0x20, 0x80000023):
            data = fakes.macho("/a", loads=["/l"]).replace(struct.pack("<I", 0xC), struct.pack("<I", command), 1)
            with self.subTest(command=hex(command)):
                self.assertEqual(self.read(data)[0].loads, {"/l"})
        self.assertEqual(self.read(fakes.macho("/a", exports=["_x"], dyld_info=True))[0].exports, {"_x"})

    def test_the_size_and_count_limits(self):
        data = fakes.macho("/a", loads=["/l"])
        symbols = struct.pack("<IIIIIIII", 0xFEEDFACF, fakes.ARM64, 0, 6, 1, 24, 0, 0)
        symbols += struct.pack("<IIIIII", 2, 24, 56, 2, 56, 1) + bytes(33)
        for name, value, image in (("MAX_COMMANDS", 1, data), ("MAX_FILE", 8, data), ("MAX_SYMBOLS", 1, symbols)):
            with self.subTest(name), mock.patch.object(macho, name, value):
                with self.assertRaisesRegex(FixError, "too"):
                    self.read(image)

    def test_damaged_input_is_an_error_not_a_crash(self):
        good = fakes.macho("/a", exports=["_x"])
        for length in range(0, len(good) - 1, 3):
            with self.subTest(length=length), self.assertRaises(FixError):
                self.read(good[:length])
        for offset in range(0, len(good), 4):
            try:
                self.read(good[:offset] + b"\xff\xff\xff\x7f" + good[offset + 4:])
            except FixError:
                pass


if __name__ == "__main__":
    unittest.main()
