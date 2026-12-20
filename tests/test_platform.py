import unittest
from tools import derive_platform as platform


class TestPlatform(unittest.TestCase):
    def test_io_span(self):
        region = platform.span({"gic_dist": 0x5100000, "gic_redist": 0x5200000,
                                "uart0": 0x5300000}, {"end": 0x7000000})
        self.assertEqual(region, (0x5000000, 0x3000000))

    def test_uart_outside_window(self):
        with self.assertRaises(ValueError):
            platform.span({"gic_dist": 0x5100000, "gic_redist": 0x5200000,
                           "uart0": 0x9300000}, {"end": 0x7000000})

    def test_mismatched_symbol(self):
        name = "/soc/serial@11001000"
        with self.assertRaises(ValueError):
            platform.evidence({"/__symbols__": {"uart0": name.encode() + bytes(1)},
                               name: {"compatible": b"mediatek,mt6577-uart\0", "reg": bytes(16)}})
