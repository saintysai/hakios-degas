import copy
from hashlib import sha256
import json
import struct
import unittest
from unittest.mock import patch

from tools import m6_repo, m11_model as model, m11_repo, m11_verify as v


def sample():
    kv = 'Darwin Kernel Version 12377.121.6: Tue Dec 15 14:46:58 UTC 2026; boxd:xnu-12377-hakios/BUILD/obj/DEVELOPMENT_ARM64_BCM2837'
    rows = [
        'UEFI firmware (version 2024.02-2ubuntu0.10 built at 15:40:28 on Sep 23 2026)',
        '\x1b[2J\x1b[01;01HM11_LOADER_START CurrentEL=1 CNTFRQ=62500000 payloadBase=f0000000',
        'M11_GOP_OK 800x600 stride=3200 fb=1bc430000 fmt=1',
        'M11_NO_BLOCK_IO',
        "payload entry 'kernel' size 11a2c88",
        "payload entry 'ramdisk' size 400000",
        "payload entry 'cmdline' size 24",
        'M11_PAYLOAD_OK va=fffffff007004000..fffffff00864c000 entry=fffffff0075824a8 kern_bytes=18492552 rd_bytes=4194304',
        'largest free block 48000000 size a8000000',
        'phys window 48000000 size a8000000, claim status 0',
        'low DMA memory f8000000',
        'M11_WINDOW_OK win_base=48000000 win_size=a8000000 kern=4b004000..4c64c000 rd=4c64c000..4ca4c000 pram=eff00000',
        'M11_CMDLINE debug=0x8 serial=3 -v cpus=1 rd=md0 console_screen=1',
        'M11_PRE_EBS physBase=48000000 winSize=a8000000 entry=4b5824a8 ba=4ca5c000 dt=4ca4c000 dtLen=3140 pram=eff00000 fb=1bc430000 fbW=800 fbH=600 vdisp=0',
        kv,
        'GenericARMPE: platform "qemu,virt"',
        'GenericARMCPU: cpu 0 (phys id 0x0) registered',
        'MAC Framework successfully initialized',
        'MiniIOMobileFramebuffer: display 1125x2436 on a panel of 800x600 (3200 bytes per row)',
        'Added memory device md0/rmd0 (01000000/0E000000) at FFFFFFF00864C000 for 0000000000400000',
        'BSD root: md0, major 1, minor 0',
        'apfs: volume 0 "Root" of container 0 (at 0 MB): 2 files, 5 directories, 44 blocks of 4096 used',
        'load_init_program: attempting to load /sbin/launchd',
        '================================================================',
        '  user space: /sbin/launchd, pid 1, a program of this repository',
        '================================================================',
        'a shell on the console: help lists what it can do',
        '# about',
        '  kernel     ' + kv,
        '  release    12377.121.6',
        '  board      qemu-virt (QEMU virt (aarch64))',
        '  processors 1',
        '  memory     2687 MB',
        '  machine    QEMU-virt',
        '# sysctl kern.version kern.osrelease kern.ostype hw.machine hw.board.name',
        'kern.version: ' + kv,
        'kern.osrelease: 12377.121.6',
        'kern.ostype: Darwin',
        'hw.machine: QEMU-virt',
        'hw.board.name: qemu-virt',
        '# ps',
        '  PID  PPID  UID  NAME',
        '    1     0    0  launchd',
        '    0     0    0  kernel_task',
        '# df',
        '/: apfs from root_device, 4096 KB, 0 KB free, read only',
        '/dev: devfs from devfs, 39 KB, 0 KB free',
        '# ',
    ]
    return '\r\n'.join(rows)


def pack_xnup(items):
    body = b''
    for name, data in items:
        body += struct.pack('<16sII', name.encode(), len(data), 0) + data + b'\0' * (-len(data) % 16)
    body += b'\0' * 24
    return struct.pack('<II', 0x50554E58, len(body)) + body


class M11(unittest.TestCase):
    def setUp(self):
        self.r = json.loads(v.REPORT.read_text())

    def test_boot_trace_matches_oracle(self):
        v.verify(self.r)
        parsed = v.replay(sample())
        b = self.r['xnu_boot']
        for k, val in parsed.items():
            self.assertEqual(val, b[k], msg=k)

    def test_bad_trace_rejected(self):
        raw = sample()
        for a, b in [
            ('CurrentEL=1', 'CurrentEL=2'),
            ('CNTFRQ=62500000', 'CNTFRQ=0'),
            ('payloadBase=f0000000', 'payloadBase=e0000000'),
            ('800x600', '640x480'),
            ('stride=3200', 'stride=2560'),
            ('M11_NO_BLOCK_IO', 'M11_BLOCK_IO'),
            ("payload entry 'kernel' size 11a2c88", "payload entry 'kernel' size 11a2c80"),
            ("payload entry 'ramdisk' size 400000", "payload entry 'ramdisk' size 200000"),
            ('kern_bytes=18492552', 'kern_bytes=18492550'),
            ('rd_bytes=4194304', 'rd_bytes=4096'),
            ('claim status 0', 'claim status 1'),
            ('pram=eff00000', 'pram=efe00000'),
            ('console_screen=1', 'console_screen=0'),
            ('dtLen=3140', 'dtLen=20'),
            ('vdisp=0', 'vdisp=1'),
            ('Darwin Kernel Version 12377.121.6:', 'Linux version 6.12.0:'),
            ('GenericARMPE: platform "qemu,virt"', 'GenericARMPE: platform "unknown"'),
            ('on a panel of 800x600', 'on a panel of 640x480'),
            ('BSD root: md0, major 1, minor 0', 'BSD root: disk0, major 1, minor 0'),
            ('apfs: volume 0 "Root"', 'hfs: volume 0 "Root"'),
            ('attempting to load /sbin/launchd', 'attempting to load /bin/sh'),
            ('user space: /sbin/launchd, pid 1', 'user space: /sbin/init, pid 1'),
            ('  release    12377.121.6', '  release    0.0.0'),
            ('  memory     2687 MB', '  memory     1024 MB'),
            ('kern.ostype: Darwin', 'kern.ostype: Linux'),
            ('hw.machine: QEMU-virt', 'hw.machine: degas'),
            ('hw.board.name: qemu-virt', 'hw.board.name: degas'),
            ('    1     0    0  launchd', '    1     0    0  init'),
            ('    0     0    0  kernel_task', '    2     0    0  idle'),
            ('/: apfs from root_device, 4096 KB, 0 KB free, read only', '/: tmpfs from ram, 4096 KB, 0 KB free'),
            ('/dev: devfs from devfs, 39 KB, 0 KB free', '/dev: none'),
            ('# df', '# df\r\npanic(cpu 0 caller 0x0): simulated'),
            ('M11_LOADER_START', 'M11_FAIL_EBS\r\nM11_LOADER_START'),
            ('M11_GOP_OK 800x600 stride=3200 fb=1bc430000 fmt=1', 'M11_DISPLAY_NONE'),
        ]:
            with self.subTest(a=a, b=b), self.assertRaises(RuntimeError):
                v.replay(raw.replace(a, b, 1))

    def test_payload_validator(self):
        fake_macho = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0, 2, 1, 8, 1, 0) + b'\0' * 16
        fake_rd = b'APFS-SYNTHETIC-RD'
        k_sha = sha256(fake_macho).hexdigest()
        r_sha = sha256(fake_rd).hexdigest()

        good = pack_xnup([
            ('kernel', fake_macho),
            ('ramdisk', fake_rd),
            ('cmdline', model.CMDLINE_BYTES),
        ])
        model.check_payload(good, len(fake_macho), k_sha, len(fake_rd), r_sha)

        bad_magic = bytearray(good)
        bad_magic[0:4] = b'NOPE'
        with self.assertRaises(RuntimeError):
            model.check_payload(bytes(bad_magic), len(fake_macho), k_sha, len(fake_rd), r_sha)

        bad_macho = struct.pack('<8I', 0x00000000, 0x0100000C, 0, 2, 1, 8, 1, 0) + b'\0' * 16
        with self.assertRaises(RuntimeError):
            model.check_payload(
                pack_xnup([('kernel', bad_macho), ('ramdisk', fake_rd), ('cmdline', model.CMDLINE_BYTES)]),
                len(bad_macho), sha256(bad_macho).hexdigest(), len(fake_rd), r_sha,
            )

        for bad_items in [
            [('kernel', fake_macho), ('ramdisk', fake_rd)],
            [('kernel', fake_macho), ('ramdisk', b'WRONG'), ('cmdline', model.CMDLINE_BYTES)],
            [('kernel', fake_macho), ('ramdisk', fake_rd), ('cmdline', b'rd=disk0\0')],
            [('kernel', fake_macho), ('ramdisk', fake_rd), ('cmdline', model.CMDLINE_BYTES), ('usb', b'1\0')],
        ]:
            with self.subTest(items=[k for k, _ in bad_items]), self.assertRaises(RuntimeError):
                model.check_payload(pack_xnup(bad_items), len(fake_macho), k_sha, len(fake_rd), r_sha)

    def test_honesty_flags(self):
        for k in v.OFF:
            with self.subTest(k=k), self.assertRaises(RuntimeError):
                v.verify({**self.r, k: True})
        with self.assertRaises(RuntimeError):
            v.verify({**self.r, 'xnu_executed': False})

    def test_changed_evidence_rejected(self):
        for kind in (
            'control', 'artifacts', 'sources', 'darwin', 'darwin_inputs', 'xnu_inputs',
            'scope', 'machine', 'ram', 'display', 'serial', 'win_size', 'pre_ebs_pram',
            'pre_ebs_vdisp', 'release', 'platform', 'init', 'about_mem', 'ps',
            'frame_sha', 'frame_pixels', 'checks', 'exit_code',
        ):
            r = copy.deepcopy(self.r)
            b = r['xnu_boot']
            if kind == 'control':
                r['control']['nodes'] = []
            elif kind in ('artifacts', 'sources', 'darwin_inputs'):
                r[kind].popitem()
            elif kind == 'darwin':
                r['darwin'] = '0' * 40
            elif kind == 'xnu_inputs':
                r['xnu_inputs']['kernel']['sha256'] = '0' * 64
            elif kind == 'scope':
                r['board'] = 'degas'
            elif kind == 'machine':
                r['machine'] = 'virt,accel=tcg'
            elif kind == 'ram':
                r['ram_mib'] = 512
            elif kind == 'display':
                r['display'] = 'none'
            elif kind == 'serial':
                b['serial'] = '0' * 64
            elif kind == 'win_size':
                b['win_size_mib'] = 512
            elif kind == 'pre_ebs_pram':
                b['pre_ebs']['pram_pa'] = '0xefe00000'
            elif kind == 'pre_ebs_vdisp':
                b['pre_ebs']['v_display'] = 1
            elif kind == 'release':
                b['kernel_release'] = '0.0.0'
            elif kind == 'platform':
                b['platform'] = 'xiaomi,degas'
            elif kind == 'init':
                b['init_program'] = '/bin/sh'
            elif kind == 'about_mem':
                b['about_memory_mib'] = 512
            elif kind == 'ps':
                b['ps'] = [dict(pid=0, ppid=0, uid=0, name='kernel_task')]
            elif kind == 'frame_sha':
                b['frame']['sha256'] = '0' * 64
            elif kind == 'frame_pixels':
                b['frame']['non_black_pixels'] = 0
            elif kind == 'checks':
                b['diskless_checks'].pop()
            else:
                b['qemu_exit_code'] = 1
            with self.subTest(kind=kind), self.assertRaises(RuntimeError):
                v.verify(r)

    def test_repo_scope(self):
        with patch.multiple(m6_repo, TEXT=m11_repo.TEXT, PNG=m11_repo.PNG):
            for path in (
                'experiments/m11/handoff.S',
                'experiments/m11/m11_loader.c',
                'tools/m11_lab.py',
                'tools/m11_model.py',
                'tools/m11_repo.py',
                'tools/m11_verify.py',
                'tests/test_m11.py',
                'HANDOFF-20261215-M11.md',
                'reports/m11-qemu.json',
                'reports/m11-xnu-boot.png',
                'reports/m11.sha256',
            ):
                self.assertTrue(m6_repo.permitted(path), msg=path)
            for path in (
                'HANDOFF-20261215-M12.md',
                'experiments/m11/helper.py',
                'reports/m11-extra.png',
                'work/m11-run-01/m11_loader.efi',
                'private/foo',
            ):
                self.assertFalse(m6_repo.permitted(path), msg=path)
        self.assertFalse(m6_repo.permitted('HANDOFF-20261215-M11.md'))
        self.assertFalse(m6_repo.permitted('experiments/m11/m11_loader.c'))
        self.assertFalse(m6_repo.permitted('reports/m11-xnu-boot.png'))
