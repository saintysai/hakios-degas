"""Read-only tests against the retained Boxd evidence and local data generators."""
from hashlib import sha256
import json
import struct
import unittest

from tools import m2_lab as m2

class TestM2(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.report=json.loads((m2.ROOT/'reports/m2-qemu.json').read_text())

    def test_source_revisions(self):
        refs=json.loads((m2.ROOT/'reports/m1-refs.json').read_text())
        upstream=json.loads((m2.ROOT/'upstream.lock.json').read_text())
        s=self.report['sources']
        self.assertEqual(s['mu'],refs['mu-degas-01']['revision'])
        self.assertEqual(s['mu_basecore'],m2.BASECORE)
        self.assertEqual(s['darwin'],upstream['darwin27']['revision'])
        self.assertEqual(set(s['parser_inputs']),set(m2.FILES))
        self.assertGreater(s['headers_verified'],100)

    def test_no_link_to_device_services(self):
        allowed={'efi.h','src/base.c','src/xnu.h','src/conventions.h',
                 'src/payload.c','src/devicetree.c','mkpayload.py'}
        self.assertEqual(allowed,set(m2.FILES))
        for path in m2.LAB.iterdir():
            source=path.read_text()
            for term in ('WriteBlocks','ReadBlocks','SetVariable','ResetSystem',
                         'ExitBootServices','src/run.c','src/logstore.c','src/usb.c'):
                self.assertNotIn(term,source)

    def test_fixture_is_nonexecutable(self):
        raw=m2.macho()
        self.assertEqual(len(raw),416)
        self.assertEqual(struct.unpack_from('<II',raw),(0xfeedfacf,0x0100000c))
        maxprot,initprot=struct.unpack_from('<II',raw,32+56)
        self.assertEqual((maxprot,initprot),(1,1))
        entry,=struct.unpack_from('<Q',raw,32+72+16+32*8)
        self.assertEqual(raw[entry:].rstrip(b'\0'),b'M2-DATA-ONLY')

    def test_upstream_pack(self):
        body=bytearray()
        for name,data in [(b'kernel',m2.macho()),(b'ramdisk',b'M2-RAM-DATA\0'),
                          (b'cmdline',b'rd=md0\0')]:
            body.extend(struct.pack('<16sII',name,len(data),0))
            body.extend(data.ljust((len(data)+15)&~15,b'\0'))
        body.extend(bytes(24))
        encoded=struct.pack('<4sI',b'XNUP',len(body))+body
        self.assertEqual(sha256(encoded).hexdigest(),self.report['build']['xnup_sha256'])
        self.assertEqual(len(encoded),self.report['build']['xnup_bytes'])

    def test_tree(self):
        tree=m2.apple_tree()
        self.assertEqual(struct.unpack_from('<II',tree),(2,1))
        self.assertEqual(len(tree),self.report['build']['apple_tree_bytes'])
        self.assertEqual(sha256(tree).hexdigest(),self.report['build']['apple_tree_sha256'])
        self.assertIn('M2_TREE_MATCH',self.report['ram']['markers'])

    def test_retained_inputs(self):
        hashes=self.report['inputs']
        self.assertEqual(set(hashes),{'tools/m2_lab.py','experiments/m2/HakiOsRam.h',
                   'experiments/m2/parent.c','experiments/m2/child.c','experiments/m2/engine.c'})
        for rel,expected in hashes.items():
            self.assertEqual(m2.sha(m2.ROOT/rel),expected)

    def test_ram_gate(self):
        self.assertEqual(self.report['control'],dict(decision='deny_before_cpu',
                         nodes=['null-co'],markers=[]))
        self.assertEqual(self.report['ram'],dict(decision='allow_qemu_only',
                         nodes_before=[],nodes_after=[],markers=m2.MARKS))
        self.assertEqual(len([x for x in m2.MARKS if x.startswith('M2_DENY_')]),5)
        for flag in ('device_access','boot_ready','xnu_executed','full_mu_firmware'):
            self.assertIs(self.report[flag],False)
