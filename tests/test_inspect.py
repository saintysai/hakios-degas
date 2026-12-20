import copy
import io
import json
import struct
import unittest
from tools import inspect_degas as inspect


class TestOffline(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.snapshot = json.loads((inspect.ROOT / "reports/os306-static.json").read_text())

    def test_static_board_only(self):
        inspect.verify_config(self.snapshot)
        self.assertIs(self.snapshot["boot_ready"], False)

    def test_wrong_gic(self):
        changed = copy.deepcopy(self.snapshot)
        changed["platform"]["gic_dist"] = 0
        with self.assertRaises(ValueError):
            inspect.verify_config(changed)

    def test_boot_formats(self):
        data = bytearray(8192)
        data[:8] = b"ANDROID!"
        struct.pack_into("<I", data, 8, 4)
        struct.pack_into("<I", data, 20, 1584)
        struct.pack_into("<I", data, 40, 4)
        for tag, fmt in [("02214c18", "lz4-legacy"), ("1f8b0800", "gzip"), ("00000000", "unknown")]:
            data[4096:4100] = bytes.fromhex(tag)
            self.assertEqual(inspect.android(io.BytesIO(data), len(data))["kernel_format"], fmt)
        with self.assertRaises(ValueError):
            inspect.android(io.BytesIO(data), 4096)
        struct.pack_into("<I", data, 40, 2)
        with self.assertRaises(ValueError):
            inspect.android(io.BytesIO(data), len(data))

    def test_truncated_vendor_header(self):
        with self.assertRaises(ValueError):
            inspect.vendor(io.BytesIO(b"VNDRBOOT"), 4096)

    def test_bad_dt_table(self):
        for count, off in [(1, 32), (1, 65), (2, 64)]:
            data = struct.pack(">10I", 0xd7b7ab1e, 104, 32, 32, count, 32, 2048, 0, 40, off)
            with self.assertRaises(ValueError):
                inspect.table(data.ljust(104, b"\0"))

    def test_fdt(self):
        tree = struct.pack(">4I", 1, 0, 2, 9)
        header = struct.pack(">10I", 0xd00dfeed, 72, 56, 72, 40, 17, 16, 0, 0, 16)
        data = header + bytes(16) + tree
        self.assertEqual(inspect.nodes(data), {"/": {}})
        for bad in (data[:-1], data[:-4]+bytes(4), data[:56]+struct.pack(">I", 2)+data[60:]):
            with self.assertRaises(ValueError):
                inspect.nodes(bad)

    def test_project_lock(self):
        files = json.loads(inspect.LOCK.read_text())
        self.assertEqual(set(files), set(inspect.NAMES))
        self.assertEqual(files["lk"]["sha256"], "5107729a15adb4fedfa736cea0392f01d65366f356817fc0eaec7e08a65db155")


if __name__ == "__main__":
    unittest.main()
