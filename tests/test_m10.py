import copy
import json
import struct
import unittest
from unittest.mock import patch

from tools import m6_repo, m10_model as model, m10_repo, m10_verify as v


def sample(ram_mib=512):
    win_size = 0x14000000 if ram_mib == 512 else 0x24000000
    pram = 0x48000000 + win_size - model.PANIC_LOG_RESERVE
    rows = [
        'UEFI firmware (version 2024.02-2ubuntu0.10 built at 15:40:28 on Sep 23 2026)',
        'M10_LOADER_START CurrentEL=1 CNTFRQ=62500000',
        'M10_NO_BLOCK_IO',
        "payload entry 'kernel' size 5000",
        "payload entry 'ramdisk' size f",
        "payload entry 'cmdline' size 24",
        'M10_PAYLOAD_OK va=fffffff007004000..fffffff00700c000 entry=fffffff007005000 rd_bytes=15',
        'largest free block 48000000 size %x' % win_size,
        'phys window 48000000 size %x, claim status 0' % win_size,
        'low DMA memory 0',
        'M10_WINDOW_OK win_base=48000000 win_size=%x kern=4b004000..4b00c000 pram=%x' % (win_size, pram),
        'M10_PRE_EBS physBase=48000000 winSize=%x entry=4b005000 ba=4b020000 dt=4b010000 dtLen=3140 pram=%x' % (
            win_size, pram,
        ),
        'M10_XNU_ENTRY_OK physBase=0x0000000048000000 ba_pa=0x000000004b020000 '
        'dt_pa=0x000000004b010000 dt_len=0x00003140 current_el=0x1 sctlr_low=0x30d00988 '
        'daif=0x000003c0 icc_ctlr=0x00008c00 cntv_ctl=0x00000002 '
        'nprops=0x0000000b nchildren=0x00000008 bss_ok=1 rd_ok=1 pram_ok=1',
        'M10_XNU_PSCI_OFF',
    ]
    return '\r\n'.join(rows + [''])


def pack_xnup(items):
    body = b''
    for name, data in items:
        body += struct.pack('<16sII', name.encode(), len(data), 0) + data + b'\0' * (-len(data) % 16)
    body += b'\0' * 24
    return struct.pack('<II', 0x50554E58, len(body)) + body


class M10(unittest.TestCase):
    def setUp(self):
        self.r = json.loads(v.REPORT.read_text())

    def test_both_trials_match_oracle(self):
        v.verify(self.r)
        for t in self.r['trials']:
            parsed = v.replay(sample(t['ram_mib']))
            self.assertEqual(parsed['win_size_mib'], t['win_size_mib'])
            self.assertEqual(parsed['cntfrq'], t['cntfrq'])
            self.assertEqual(parsed['pre_ebs'], t['pre_ebs'])
            self.assertEqual(parsed['xnu_entry'], t['xnu_entry'])

    def test_bad_trace_rejected(self):
        raw = sample(512)
        for a, b in [
            ('CurrentEL=1', 'CurrentEL=2'),
            ('CNTFRQ=62500000', 'CNTFRQ=0'),
            ('M10_NO_BLOCK_IO', 'M10_BLOCK_IO'),
            ("payload entry 'kernel' size 5000", "payload entry 'kernel' size 4000"),
            ('rd_bytes=15', 'rd_bytes=16'),
            ('claim status 0', 'claim status 1'),
            ('low DMA memory 0', 'low DMA memory 1'),
            ('pram=5bf00000', 'pram=5be00000'),
            ('dtLen=3140', 'dtLen=20'),
            ('physBase=0x0000000048000000', 'physBase=0x0000000049000000'),
            ('ba_pa=0x000000004b020000', 'ba_pa=0x000000004b030000'),
            ('dt_pa=0x000000004b010000', 'dt_pa=0x000000004b014000'),
            ('dt_len=0x00003140', 'dt_len=0x00003144'),
            ('current_el=0x1', 'current_el=0x2'),
            ('sctlr_low=0x30d00988', 'sctlr_low=0x30d00989'),
            ('sctlr_low=0x30d00988', 'sctlr_low=0x30d0098c'),
            ('sctlr_low=0x30d00988', 'sctlr_low=0x30d01988'),
            ('daif=0x000003c0', 'daif=0x00000340'),
            ('icc_ctlr=0x00008c00', 'icc_ctlr=0x00008c02'),
            ('cntv_ctl=0x00000002', 'cntv_ctl=0x00000001'),
            ('nprops=0x0000000b', 'nprops=0x00000001'),
            ('nchildren=0x00000008', 'nchildren=0x00000005'),
            ('bss_ok=1', 'bss_ok=0'),
            ('rd_ok=1', 'rd_ok=0'),
            ('pram_ok=1', 'pram_ok=0'),
            ('M10_XNU_PSCI_OFF', 'M10_XNU_FAIL code=0x00000001 val=0x0000000000000000'),
            ('M10_XNU_PSCI_OFF', 'M10_XNU_PSCI_OFF\r\nextra'),
            ('M10_LOADER_START', 'M10_FAIL_EBS\r\nM10_LOADER_START'),
        ]:
            with self.subTest(a=a, b=b), self.assertRaises(RuntimeError):
                v.replay(raw.replace(a, b, 1))

    def test_macho_and_payload_validators(self):
        macho = model.pack_macho(b'\x1f\x20\x03\xd5' * 4)
        model.check_macho(macho)

        good_payload = pack_xnup([
            ('kernel', macho),
            ('ramdisk', model.RAMDISK_BYTES),
            ('cmdline', model.CMDLINE_BYTES),
        ])
        model.check_payload(good_payload, macho)

        for name, mutate in [
            ('bad_magic', lambda b: b.__setitem__(slice(0, 4), b'\0\0\0\0')),
            ('bad_sentinel', lambda b: b.__setitem__(slice(model.TEXT_VMSIZE, model.TEXT_VMSIZE + 8), b'\0' * 8)),
            ('truncated', lambda b: b.pop()),
        ]:
            buf = bytearray(macho)
            mutate(buf)
            with self.subTest(macho=name), self.assertRaises(RuntimeError):
                model.check_macho(bytes(buf))

        for bad_items in [
            [('kernel', macho), ('ramdisk', model.RAMDISK_BYTES)],
            [('kernel', macho), ('ramdisk', b'WRONG\0'), ('cmdline', model.CMDLINE_BYTES)],
            [('kernel', macho), ('ramdisk', model.RAMDISK_BYTES), ('cmdline', model.CMDLINE_BYTES), ('usb', b'1\0')],
        ]:
            with self.subTest(items=[k for k, _ in bad_items]), self.assertRaises(RuntimeError):
                model.check_payload(pack_xnup(bad_items), macho)

        bad_hdr = bytearray(good_payload)
        bad_hdr[0:4] = b'NOPE'
        with self.assertRaises(RuntimeError):
            model.check_payload(bytes(bad_hdr), macho)

    def test_no_guest_hardware_claims(self):
        for k in v.OFF:
            with self.subTest(k=k), self.assertRaises(RuntimeError):
                v.verify({**self.r, k: True})

    def test_changed_evidence_rejected(self):
        for kind in (
            'control', 'artifacts', 'sources', 'darwin', 'darwin_inputs', 'scope',
            'machine', 'serial', 'win_size', 'pre_ebs', 'xnu_el', 'sctlr', 'daif',
            'icc', 'cntv', 'shutdown', 'exit_code', 'checks', 'autoexit_serial', 'autoexit_rc',
        ):
            r = copy.deepcopy(self.r)
            t = r['trials'][1]
            if kind == 'control':
                r['control']['nodes'] = []
            elif kind in ('artifacts', 'sources', 'darwin_inputs'):
                r[kind].popitem()
            elif kind == 'darwin':
                r['darwin'] = '0' * 40
            elif kind == 'scope':
                r['board'] = 'degas'
            elif kind == 'machine':
                r['machine'] = 'virt,accel=tcg'
            elif kind == 'serial':
                t['serial'] = '0' * 64
            elif kind == 'win_size':
                t['win_size_mib'] = 320
            elif kind == 'pre_ebs':
                t['pre_ebs']['pram_pa'] = '0x5bf00000'
            elif kind == 'xnu_el':
                t['xnu_entry']['current_el'] = '0x2'
            elif kind == 'sctlr':
                t['xnu_entry']['sctlr_low'] = '0x30d00989'
            elif kind == 'daif':
                t['xnu_entry']['daif'] = '0x00000340'
            elif kind == 'icc':
                t['xnu_entry']['icc_ctlr'] = '0x00008c02'
            elif kind == 'cntv':
                t['xnu_entry']['cntv_ctl'] = '0x00000001'
            elif kind == 'shutdown':
                t['shutdown_reason'] = 'host-qmp-quit'
            elif kind == 'exit_code':
                t['qemu_exit_code'] = 1
            elif kind == 'checks':
                t['diskless_checks'].pop()
            elif kind == 'autoexit_serial':
                r['psci_autoexit']['serial'] = '0' * 64
            else:
                r['psci_autoexit']['qemu_exit_code'] = 1
            with self.subTest(kind=kind), self.assertRaises(RuntimeError):
                v.verify(r)

    def test_repo_scope(self):
        with patch.multiple(m6_repo, TEXT=m10_repo.TEXT, PNG=m10_repo.PNG):
            for path in (
                'experiments/m10/dummy_xnu.S',
                'experiments/m10/handoff.S',
                'experiments/m10/m10_loader.c',
                'HANDOFF-20261215-M10.md',
                'reports/m10-qemu.json',
                'reports/m10.sha256',
            ):
                self.assertTrue(m6_repo.permitted(path))
            for path in (
                'HANDOFF-20261215-M11.md',
                'experiments/m10/mk_dummy.py',
                'reports/m10-extra.png',
                'work/m10-run-01/m10_loader.efi',
                'private/foo',
            ):
                self.assertFalse(m6_repo.permitted(path))
        self.assertFalse(m6_repo.permitted('HANDOFF-20261215-M10.md'))
        self.assertFalse(m6_repo.permitted('experiments/m10/dummy_xnu.S'))
