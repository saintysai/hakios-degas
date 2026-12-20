import copy
from hashlib import sha256
import json
import struct
import unittest
from unittest.mock import patch

from tools import m6_repo, m12_model as model, m12_repo, m12_verify as v


def sample():
    kv = 'Darwin Kernel Version 12377.121.6: Tue Dec 15 15:02:09 UTC 2026; boxd:xnu-12377-degas/BUILD/obj/DEVELOPMENT_ARM64_BCM2837'
    rows = [
        'UEFI firmware (version 2024.02-2ubuntu0.10 built at 15:40:28 on Sep 23 2026)',
        '\x1b[2J\x1b[01;01HM12_LOADER_START CurrentEL=1 CNTFRQ=62500000 payloadBase=f0000000',
        'M12_GOP_OK 800x600 stride=3200 fb=1bc430000 fmt=1',
        'M12_NO_BLOCK_IO',
        "payload entry 'kernel' size 11a6c88",
        "payload entry 'ramdisk' size 400000",
        "payload entry 'cmdline' size 24",
        'M12_PAYLOAD_OK va=fffffff007004000..fffffff008650000 entry=fffffff0075864a8 kern_bytes=18508936 rd_bytes=4194304',
        'largest free block 48000000 size a8000000',
        'phys window 48000000 size a8000000, claim status 0',
        'low DMA memory f8000000',
        'M12_WINDOW_OK win_base=48000000 win_size=a8000000 kern=4b004000..4c650000 rd=4c650000..4ca50000 pram=eff00000',
        'M12_CMDLINE debug=0x8 serial=3 -v cpus=2 rd=md0 console_screen=1',
        'M12_PRE_EBS physBase=48000000 winSize=a8000000 entry=4b5864a8 ba=4ca60000 dt=4ca50000 dtLen=33b4 pram=eff00000 fb=1bc430000 fbW=800 fbH=600 vdisp=0',
        kv,
        'GenericARMPE: platform "qemu,virt"',
        'GenericARMCPU: cpu 0 (phys id 0x0) registered',
        'GenericARMCPU: cpu 1 (phys id 0x1) registered',
        'MiniIOMobileFramebuffer: display 1125x2436 on a panel of 800x600 (3200 bytes per row)',
        'MAC Framework successfully initialized',
        'Added memory device md0/rmd0 (01000000/0E000000) at FFFFFFF008650000 for 0000000000400000',
        'BSD root: md0, major 1, minor 0',
        'apfs: 2 threads on a request of many pieces (1 helper)',
        'apfs: volume 0 "Root" of container 0 (at 0 MB): 2 files, 5 directories, 44 blocks of 4096 used',
        'kconfig: made of mtk-bringup.config, without QCOM_UFS SPEAboard: degas-mt6897 (Xiaomi 14T (degas, MT6897), mt6897): no features listed',
        'load_init_program: attempting to load /sbin/launchd',
        '================================================================',
        '  user space: /sbin/launchd, pid 1, a program of this repository',
        '================================================================',
        'a shell on the console: help lists what it can do',
        '# about',
        '  kernel     ' + kv,
        '  release    12377.121.6',
        '  board      degas-mt6897 (Xiaomi 14T (degas, MT6897))',
        '  processors 2',
        '  memory     2687 MB',
        '  machine    QEMU-virt',
        '# sysctl kern.version kern.osrelease kern.ostype hw.machine hw.ncpu hw.board.name',
        'kern.version: ' + kv,
        'kern.osrelease: 12377.121.6',
        'kern.ostype: Darwin',
        'hw.machine: QEMU-virt',
        'hw.ncpu: 2',
        'hw.board.name: degas-mt6897',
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


def synthetic_degas_macho():
    hdr = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0, 2, 1, 8, 1, 0)
    body = (
        b'\0' * 16
        + b'degas-mt6897\x00'
        + b'Xiaomi 14T (degas, MT6897)\x00'
        + b'mtk-bringup.config\x00'
        + model.EOIMODE_CLEAR_INSNS
    )
    return hdr + body


def pack_xnup(items):
    body = b''
    for name, data in items:
        body += struct.pack('<16sII', name.encode(), len(data), 0) + data + b'\0' * (-len(data) % 16)
    body += b'\0' * 24
    return struct.pack('<II', 0x50554E58, len(body)) + body


class M12(unittest.TestCase):
    def setUp(self):
        self.r = json.loads(v.REPORT.read_text())

    def test_boot_trace_matches_oracle(self):
        v.verify(self.r)
        parsed = v.replay(sample())
        b = self.r['xnu_boot']
        for k, val in parsed.items():
            self.assertEqual(val, b[k], msg=k)

        # Also accept SMP scheduling where MAC Framework prints before MiniIOMobileFramebuffer
        alt = sample().replace(
            'MiniIOMobileFramebuffer: display 1125x2436 on a panel of 800x600 (3200 bytes per row)\r\n'
            'MAC Framework successfully initialized',
            'MAC Framework successfully initialized\r\n'
            'MiniIOMobileFramebuffer: display 1125x2436 on a panel of 800x600 (3200 bytes per row)',
            1,
        )
        self.assertEqual(v.replay(alt), parsed)

    def test_bad_trace_rejected(self):
        raw = sample()
        for a, b in [
            ('CurrentEL=1', 'CurrentEL=2'),
            ('CNTFRQ=62500000', 'CNTFRQ=0'),
            ('payloadBase=f0000000', 'payloadBase=e0000000'),
            ('800x600', '640x480'),
            ('stride=3200', 'stride=2560'),
            ('M12_NO_BLOCK_IO', 'M12_BLOCK_IO'),
            ("payload entry 'kernel' size 11a6c88", "payload entry 'kernel' size 11a6c80"),
            ("payload entry 'ramdisk' size 400000", "payload entry 'ramdisk' size 200000"),
            ('kern_bytes=18508936', 'kern_bytes=18492552'),
            ('rd_bytes=4194304', 'rd_bytes=4096'),
            ('claim status 0', 'claim status 1'),
            ('pram=eff00000', 'pram=efe00000'),
            ('cpus=2', 'cpus=1'),
            ('console_screen=1', 'console_screen=0'),
            ('dtLen=33b4', 'dtLen=20'),
            ('vdisp=0', 'vdisp=1'),
            ('Darwin Kernel Version 12377.121.6:', 'Linux version 6.12.0:'),
            ('GenericARMPE: platform "qemu,virt"', 'GenericARMPE: platform "unknown"'),
            ('GenericARMCPU: cpu 1 (phys id 0x1) registered', 'GenericARMCPU: cpu 0 (phys id 0x0) duplicate'),
            ('on a panel of 800x600', 'on a panel of 640x480'),
            ('BSD root: md0, major 1, minor 0', 'BSD root: disk0, major 1, minor 0'),
            ('apfs: volume 0 "Root"', 'hfs: volume 0 "Root"'),
            ('kconfig: made of mtk-bringup.config', 'kconfig: made of qemu.config'),
            ('board: degas-mt6897 (Xiaomi 14T (degas, MT6897), mt6897): no features listed', 'board: qemu-virt (QEMU virt (aarch64)): virtio'),
            ('attempting to load /sbin/launchd', 'attempting to load /bin/sh'),
            ('user space: /sbin/launchd, pid 1', 'user space: /sbin/init, pid 1'),
            ('  release    12377.121.6', '  release    0.0.0'),
            ('  board      degas-mt6897 (Xiaomi 14T (degas, MT6897))', '  board      qemu-virt (QEMU virt (aarch64))'),
            ('  processors 2', '  processors 1'),
            ('  memory     2687 MB', '  memory     1024 MB'),
            ('kern.ostype: Darwin', 'kern.ostype: Linux'),
            ('hw.machine: QEMU-virt', 'hw.machine: degas'),
            ('hw.ncpu: 2', 'hw.ncpu: 1'),
            ('hw.board.name: degas-mt6897', 'hw.board.name: qemu-virt'),
            ('    1     0    0  launchd', '    1     0    0  init'),
            ('    0     0    0  kernel_task', '    2     0    0  idle'),
            ('/: apfs from root_device, 4096 KB, 0 KB free, read only', '/: tmpfs from ram, 4096 KB, 0 KB free'),
            ('/dev: devfs from devfs, 39 KB, 0 KB free', '/dev: none'),
            ('# df', '# df\r\npanic(cpu 1 caller 0x0): simulated'),
            ('M12_LOADER_START', 'M12_FAIL_EBS\r\nM12_LOADER_START'),
            ('M12_GOP_OK 800x600 stride=3200 fb=1bc430000 fmt=1', 'M12_DISPLAY_NONE'),
        ]:
            with self.subTest(a=a, b=b), self.assertRaises(RuntimeError):
                v.replay(raw.replace(a, b, 1))

    def test_degas_kernel_validator(self):
        good = synthetic_degas_macho()
        offsets = model.check_degas_kernel(good)
        self.assertEqual(set(offsets), {'board_name', 'board_desc', 'kconfig', 'eoimode_clear'})

        for label, pat in model.DEGAS_KERNEL_MARKERS:
            mutated = good.replace(pat, b'\x00' * len(pat), 1)
            with self.subTest(missing=label), self.assertRaises(RuntimeError):
                model.check_degas_kernel(mutated)

    def test_payload_validator(self):
        fake_macho = synthetic_degas_macho()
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

        plain_macho = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0, 2, 1, 8, 1, 0) + b'\0' * 16
        with self.assertRaises(RuntimeError):
            model.check_payload(
                pack_xnup([('kernel', plain_macho), ('ramdisk', fake_rd), ('cmdline', model.CMDLINE_BYTES)]),
                len(plain_macho), sha256(plain_macho).hexdigest(), len(fake_rd), r_sha,
            )

        for bad_items in [
            [('kernel', fake_macho), ('ramdisk', fake_rd)],
            [('kernel', fake_macho), ('ramdisk', b'WRONG'), ('cmdline', model.CMDLINE_BYTES)],
            [('kernel', fake_macho), ('ramdisk', fake_rd), ('cmdline', b'cpus=1 rd=md0\0')],
            [('kernel', fake_macho), ('ramdisk', fake_rd), ('cmdline', model.CMDLINE_BYTES), ('usb', b'1\0')],
        ]:
            with self.subTest(items=[k for k, _ in bad_items]), self.assertRaises(RuntimeError):
                model.check_payload(pack_xnup(bad_items), len(fake_macho), k_sha, len(fake_rd), r_sha)

    def test_honesty_flags(self):
        for k in v.OFF:
            with self.subTest(k=k), self.assertRaises(RuntimeError):
                v.verify({**self.r, k: True})
        for k in ('xnu_executed', 'eoimode_fix_verified'):
            with self.subTest(k=k), self.assertRaises(RuntimeError):
                v.verify({**self.r, k: False})

    def test_changed_evidence_rejected(self):
        for kind in (
            'control', 'artifacts', 'sources', 'darwin', 'darwin_inputs', 'xnu_inputs',
            'scope', 'machine', 'accel', 'smp_cpus', 'board_selected', 'ram', 'display',
            'serial', 'win_size', 'pre_ebs_pram', 'pre_ebs_vdisp', 'release', 'kconfig',
            'platform', 'board_name', 'ncpu', 'cpus_registered', 'init', 'about_mem', 'ps',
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
            elif kind == 'accel':
                r['accel'] = 'kvm'
            elif kind == 'smp_cpus':
                r['smp_cpus'] = 1
            elif kind == 'board_selected':
                r['board_selected'] = 'qemu-virt'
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
            elif kind == 'kconfig':
                b['kconfig'] = 'qemu.config'
            elif kind == 'platform':
                b['platform'] = 'xiaomi,degas'
            elif kind == 'board_name':
                b['board_name'] = 'qemu-virt'
            elif kind == 'ncpu':
                b['ncpu'] = 1
            elif kind == 'cpus_registered':
                b['cpus_registered'] = [0]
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
        with patch.multiple(m6_repo, TEXT=m12_repo.TEXT, PNG=m12_repo.PNG):
            for path in (
                'experiments/m12/handoff.S',
                'experiments/m12/m12_loader.c',
                'experiments/m12/soc.dtsi',
                'experiments/m12/board.dts',
                'experiments/m12/mtk-bringup.config',
                'tools/m12_lab.py',
                'tools/m12_model.py',
                'tools/m12_repo.py',
                'tools/m12_verify.py',
                'tests/test_m12.py',
                'HANDOFF-20261215-M12.md',
                'reports/m12-qemu.json',
                'reports/m12-degas-smp.png',
                'reports/m12.sha256',
            ):
                self.assertTrue(m6_repo.permitted(path), msg=path)
            for path in (
                'HANDOFF-20261215-M13.md',
                'experiments/m12/helper.py',
                'reports/m12-extra.png',
                'work/m12-run-02/m12_loader.efi',
                'private/foo',
            ):
                self.assertFalse(m6_repo.permitted(path), msg=path)
        self.assertFalse(m6_repo.permitted('HANDOFF-20261215-M12.md'))
        self.assertFalse(m6_repo.permitted('experiments/m12/m12_loader.c'))
        self.assertFalse(m6_repo.permitted('experiments/m12/board.dts'))
        self.assertFalse(m6_repo.permitted('reports/m12-degas-smp.png'))
