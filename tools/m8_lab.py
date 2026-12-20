"""Diskless ARM64 M8 builder and QEMU runner for EFI configuration table DTB handoff."""
import json
from pathlib import Path
import re
import socket
import subprocess as sp
import sys
import time
import zlib
from tools import m2_lab as m2, m3_lab as m3, m7_lab as m7, m7_verify as prev, m8_model as model
from tools.m2_lab import ROOT, require, sha, put, Q, E, BIOS, approve, request

LAB = ROOT / 'experiments/m8'
M7_LAB = m7.LAB
M7_CACHE = ROOT / 'work/m7-run-01'
SHARED_OBJS = ['validate.obj', 'fdt.obj', 'fdt_ro.obj', 'fdt_check.obj']
SOURCES = [
    Path(__file__).resolve(),
    Path(model.__file__),
    LAB / 'm8_guid.h',
    LAB / 'consumer.c',
    LAB / 'parent.c',
]


def check():
    require(socket.gethostname() == 'hackipantat' and ROOT == Path('/home/boxd/HakiOS-degas'), 'Boxd only')
    sp.run(['sha256sum', '--quiet', '-c', 'reports/m7.sha256'], cwd=ROOT, check=True)
    report = json.loads(prev.REPORT.read_text())
    prev.verify(report)
    prev.boxd(report)


def build(out, env):
    src = out / 'libfdt'
    src.mkdir(mode=0o700)
    for name, content in m7.sources().items():
        put(src / name, content)
    inc = m2.CORE / 'MdePkg/Include'

    def run(args):
        sp.run(args, cwd=out, env=env, check=True, timeout=35)

    def cc(path, obj, *extra):
        run([
            E / 'bin/clang-18', '--target=aarch64-pc-windows-msvc', '-std=c11', '-ffreestanding',
            '-fshort-wchar', '-fno-builtin', '-fno-stack-protector', '-ffunction-sections', '-Os',
            '-DM8_QEMU=1', '-DM7_QEMU=1', '-I', LAB, '-I', M7_LAB, '-I', src, '-I', m7.FDT, '-I', out,
            *extra, '-c', path, '-o', out / (obj + '.obj'),
        ])

    flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-misleading-indentation']
    efi = flags + [
        '-DM2_QEMU_ONLY=1', '-DM3_LAB=1', '-DM5_DISKLESS=1',
        '-I', m7.M6, '-I', m7.M5, '-I', m7.M4, '-I', m7.M5SRC, '-I', m7.M3,
        '-isystem', inc / 'AArch64', '-isystem', inc,
    ]

    def link(name, runtime):
        run([
            E / 'bin/lld-link-18', '/machine:arm64', '/nodefaultlib', '/timestamp:0',
            '/entry:efi_main', '/subsystem:efi_application', '/opt:ref',
            '/out:' + str(out / (name + '.efi')),
            out / (name + '.obj'),
            M7_CACHE / (runtime + '.obj'),
            *[M7_CACHE / o for o in SHARED_OBJS],
        ])

    cc(LAB / 'consumer.c', 'consumer', *efi)
    link('consumer', 'child_runtime')
    blob = (out / 'consumer.efi').read_bytes()
    put(
        out / 'child.inc',
        '#define RECEIVER_CRC 0x%08xu\n' % zlib.crc32(blob) + m2.array('receiver', blob, 'const UINT8'),
    )
    cc(LAB / 'parent.c', 'parent', *efi)
    link('parent', 'parent_runtime')
    return {f: sha(out / f) for f in ('parent.efi', 'consumer.efi', 'child.inc')}


def trial(out, env, ram, control=False):
    require(ram in m3.RAM, 'RAM')
    extra = [
        '-blockdev', 'driver=null-co,node-name=dummy,read-only=on,size=8388608',
        '-device', 'virtio-blk-device,drive=dummy',
    ] if control else []
    log = out / ('control.txt' if control else str(ram) + '.txt')
    require(not log.exists() and not log.is_symlink(), 'new serial log')
    cmd = [
        Q / 'bin/qemu-system-aarch64', '-L', Q / 'share/qemu', '-machine', 'virt,accel=tcg',
        '-cpu', 'cortex-a76', '-m', str(ram) + 'M', '-smp', '1', '-display', 'none', '-nodefaults',
        '-no-user-config', '-nic', 'none', '-monitor', 'none', '-no-reboot', '-S', '-qmp', 'stdio',
        '-device', 'ramfb', '-bios', BIOS, '-kernel', out / 'parent.efi', '-serial', 'file:' + str(log),
        *extra,
    ]
    require(('-blockdev' in cmd) == control, 'sentinel command')
    with sp.Popen(cmd, stdin=sp.PIPE, stdout=sp.PIPE, text=True, env=env) as p:
        def poll():
            return request(p, 'query-status'), request(p, 'query-block'), request(p, 'query-named-block-nodes')
        try:
            require('QMP' in json.loads(p.stdout.readline()), 'QMP')
            request(p, 'qmp_capabilities')
            state, devs, nodes = poll()
            if not approve(state, devs, nodes):
                require(
                    control and len(devs) == len(nodes) == 1 and nodes[0]['drv'] == 'null-co'
                    and nodes[0]['ro'] and state['status'] == 'prelaunch',
                    'storage',
                )
                request(p, 'quit')
                p.wait(timeout=5)
                require(log.stat().st_size == 0, 'unexpected output')
                return dict(decision='denied_before_cpu', nodes=['null-co'], markers=[])
            require(not control, 'sentinel missing')
            request(p, 'cont')
            deadline = time.monotonic() + 40
            for marker in (b'M8_MIDPOINT', b'M8_COMPLETE'):
                while True:
                    require(time.monotonic() < deadline and log.stat().st_size < 65536, 'serial timeout')
                    raw = log.read_bytes()
                    require(b'M8_FAIL' not in raw, ('EFI error', raw[-280:]))
                    if marker in raw:
                        break
                    time.sleep(0.025)
                if marker == b'M8_COMPLETE':
                    time.sleep(0.75)
                request(p, 'stop')
                require(approve(*poll()), 'late storage')
                if marker == b'M8_MIDPOINT':
                    request(p, 'cont')
            frame = m3.capture(p, out / 'cfgtable.png') if ram == 512 else None
            request(p, 'quit')
            p.wait(timeout=5)
            parsed = model.check(log.read_text())
            print('M8_TRIAL', ram, len(parsed['cases']), parsed['init_count'], parsed['stale_retired'], flush=True)
            return dict(
                ram_mib=ram,
                init_table_entries=parsed['init_count'],
                stale_retired=parsed['stale_retired'],
                cases=parsed['cases'],
                frame=frame,
                serial=sha(log),
                diskless_checks=['prelaunch', 'midpoint_marker', 'completion'],
            )
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()


def main(run):
    check()
    require(re.fullmatch('m8-run-[0-9]+', run), 'new run')
    out = ROOT / 'work' / run
    out.mkdir(mode=0o700)
    env = m3.environment(out)
    result = dict(
        run=run,
        board='QEMU virt',
        firmware=sha(BIOS),
        device_access=False,
        android_executed=False,
        xnu_executed=False,
        full_mu_firmware=False,
        live_dtb=False,
        boot_ready=False,
        libfdt=m7.PIN,
        lab_guid='8b4c9d21-7e42-4a19-913e-5c8420d81a08',
        artifacts=build(out, env),
        library={f: sha(out / 'libfdt' / f) for f in m7.INPUTS},
        sources={str(f.relative_to(ROOT)): sha(f) for f in SOURCES},
        control=trial(out, env, 512, True),
        trials=[trial(out, env, ram) for ram in m3.RAM],
    )
    put(out / 'result.json', json.dumps(result, indent=2) + '\n')
    print('M8_OK', sha(out / 'result.json'), sha(out / 'cfgtable.png'))


if __name__ == '__main__':
    require(len(sys.argv) == 2, 'new run')
    main(sys.argv[1])
