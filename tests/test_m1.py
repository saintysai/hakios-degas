import gzip
import hashlib
from io import BytesIO
import json
import struct
import unittest
from tools.inspect_degas import ROOT
from tools.m1_lk import ANCHORS, registration_evidence
from tools.m1_offline import config, legacy, fragments, MAGIC
from tools.m1_guarded import approve, MARKERS, SRC


def block(value):
    encoded = bytes([len(value)<<4])+value
    return struct.pack('<I',len(encoded))+encoded


def vendor(second=4):
    b = bytearray(4096*4)
    b[:8] = b'VNDRBOOT'
    struct.pack_into('<II',b,8,4,4096)
    struct.pack_into('<I',b,24,8)
    struct.pack_into('<IIQIIII',b,2096,2128,16,0,216,2,108,0)
    b[4096:4104] = MAGIC*2
    struct.pack_into('<III',b,12288,4,0,1)
    struct.pack_into('<III',b,12288+108,4,second,2)
    return BytesIO(b),len(b)


class M1(unittest.TestCase):
    def test_two_legacy_blocks(self):
        raw,sizes = legacy(MAGIC+block(b'AA')+block(b'BCD'))
        self.assertEqual((raw,sizes),(b'AABCD',[2,3]))

    def test_corrupt_blocks(self):
        for data in (MAGIC, MAGIC+b'\0'*5, b'\x04\x22\x4d\x18'+block(b'X'),
                     MAGIC+block(b'AA')[:-1], MAGIC+block(b'a')+b'x',
                     MAGIC+b'\xff'*6, MAGIC+b'\x01\0\0\0\xf0'):
            with self.assertRaises(ValueError):
                legacy(data)

    def test_fragments(self):
        self.assertEqual([v['type'] for v in fragments(*vendor())],[1,2])

    def test_fragment_overlap_or_oob(self):
        for offset in (0,2,5,2**32-1):
            with self.assertRaises(ValueError):
                fragments(*vendor(offset))

    def test_config_requires_explicit_flags(self):
        prefix = bytes(56)+b'ARM\x64'+bytes(4)+b'IKCFG_ST'
        body = b'CONFIG_KEXEC=y\n# CONFIG_KEXEC_FILE is not set\nCONFIG_BLK_DEV_INITRD=y\n'
        good = prefix+gzip.compress(body)+b'IKCFG_ED'
        self.assertTrue(config(good)['CONFIG_KEXEC'])
        for bad in (good+good,good[:-1],prefix+gzip.compress(body.split(b'\n',1)[1])+b'IKCFG_ED'):
            with self.assertRaises(ValueError):
                config(bad)

    def test_unknown_lk(self):
        with self.assertRaises(ValueError):
            registration_evidence(b'boot\0continue\0download:\0')

    def test_host_guard(self):
        idle = dict(status='prelaunch',running=False)
        self.assertTrue(approve(idle,[],[]))
        self.assertFalse(approve(idle,[{'ro':True}],[]))
        self.assertFalse(approve(idle,[],[{'drv':'null-co'}]))
        for status,devices in ((idle,None),({},[]),(dict(status='running',running=True),[])):
            with self.assertRaises(RuntimeError):
                approve(status,devices,[])

    def test_pinned_evidence(self):
        device = json.loads((ROOT/'reports/m1-os306.json').read_text())
        self.assertEqual(set(device['lk']['anchors']),ANCHORS)
        self.assertFalse(device['lk']['observed_boot_label'])
        self.assertEqual(device['lk']['runtime_support'],'unverified')
        self.assertFalse(device['kernel_config']['CONFIG_KEXEC'])
        self.assertFalse(device['kernel_config']['CONFIG_KEXEC_FILE'])
        self.assertEqual(sum(device['unpacked_blocks']),device['unpacked_bytes'])
        guest = json.loads((ROOT/'reports/m1-qemu.json').read_text())
        self.assertEqual(guest['ram']['markers'],MARKERS)
        self.assertEqual(guest['ram']['nodes'],[])
        self.assertEqual(guest['negative_control']['decision'],'deny_before_cpu')
        self.assertEqual(guest['negative_control']['markers'],[])
        for key,path in [('source_sha256',SRC),('runner_sha256',ROOT/'tools/m1_guarded.py')]:
            self.assertEqual(guest[key],hashlib.sha256(path.read_bytes()).hexdigest())
        for result in (guest,device):
            self.assertIs(result['device_access'],False)
            self.assertIs(result['boot_ready'],False)
