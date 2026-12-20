"""Diskless ARM64 M9 builder and QEMU runner: M6 timed boot picker + M8 CFG table DTB handoff."""
import json
from pathlib import Path
import re
import socket
import subprocess as sp
import sys
import time
import zlib
from tools import m2_lab as m2, m3_lab as m3, m7_lab as m7, m8_lab as m8, m8_verify as prev, m9_model as model
from tools.m2_lab import ROOT, require, sha, put, Q, E, BIOS, approve, request

LAB = ROOT / 'experiments/m9'
M8_CACHE = ROOT / 'work/m8-run-02'
M7_CACHE = m8.M7_CACHE
M5_CACHE = m7.M5
SHARED_OBJS = m8.SHARED_OBJS
SOURCES = [
    Path(__file__).resolve(),
    Path(model.__file__),
    LAB / 'chooser.c',
]


def check():
    require(socket.gethostname() == 'hackipantat' and ROOT == Path('/home/boxd/HakiOS-degas'), 'Boxd only')
    sp.run(['sha256sum', '--quiet', '-c', 'reports/m8.sha256'], cwd=ROOT, check=True)
    report = json.loads(prev.REPORT.read_text())
    prev.verify(report)
    prev.boxd(report)
    preview = (M5_CACHE / 'preview.efi').read_bytes()
    want_prev = '#define PREVIEW_CRC 0x%08xu\n' % zlib.crc32(preview) + m2.array('preview_image', preview, 'const UINT8')
    require((M5_CACHE / 'preview.inc').read_text() == want_prev, 'pinned M5 preview')
    consumer = (M8_CACHE / 'consumer.efi').read_bytes()
    want_rx = '#define RECEIVER_CRC 0x%08xu\n' % zlib.crc32(consumer) + m2.array('receiver', consumer, 'const UINT8')
    require((M8_CACHE / 'child.inc').read_text() == want_rx, 'pinned M8 receiver')


def build(out, env):
    inc = m2.CORE / 'MdePkg/Include'

    def run(args):
        sp.run(args, cwd=out, env=env, check=True, timeout=35)

    flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-misleading-indentation']
    run([
        E / 'bin/clang-18', '--target=aarch64-pc-windows-msvc', '-std=c11', '-ffreestanding',
        '-fshort-wchar', '-fno-builtin', '-fno-stack-protector', '-ffunction-sections', '-Os',
        '-DM2_QEMU_ONLY=1', '-DM3_LAB=1', '-DM5_DISKLESS=1', '-DM7_QEMU=1', '-DM8_QEMU=1', '-DM9_QEMU=1',
        *flags,
        '-I', LAB, '-I', m8.LAB, '-I', m7.LAB, '-I', M8_CACHE, '-I', m7.FDT,
        '-I', m7.M6, '-I', M5_CACHE, '-I', m7.M4, '-I', m7.M5SRC, '-I', m7.M3,
        '-isystem', inc / 'AArch64', '-isystem', inc,
        '-c', LAB / 'chooser.c', '-o', out / 'chooser.obj',
    ])
    run([
        E / 'bin/lld-link-18', '/machine:arm64', '/nodefaultlib', '/timestamp:0',
        '/entry:efi_main', '/subsystem:efi_application', '/opt:ref',
        '/out:' + str(out / 'chooser.efi'),
        out / 'chooser.obj',
        M7_CACHE / 'parent_runtime.obj',
        *[M7_CACHE / o for o in SHARED_OBJS],
    ])
    return {'chooser.efi': sha(out / 'chooser.efi')}


def trial(out, env, ram, control=False):
    require(ram in m3.RAM, 'RAM')
    log = out / ('control.txt' if control else str(ram) + '.txt')
    require(not log.exists() and not log.is_symlink(), 'new serial log')
    extra = [
        '-blockdev', 'driver=null-co,node-name=dummy,read-only=on,size=8388608',
        '-device', 'virtio-blk-device,drive=dummy',
    ] if control else []
    host, guest = socket.socketpair()
    with host, guest, log.open('xb') as stream:
        host.settimeout(0.3)
        fd = guest.fileno()
        cmd = [
            Q / 'bin/qemu-system-aarch64', '-L', Q / 'share/qemu', '-machine', 'virt,accel=tcg',
            '-cpu', 'cortex-a76', '-m', str(ram) + 'M', '-smp', '1', '-display', 'none', '-nodefaults',
            '-no-user-config', '-nic', 'none', '-monitor', 'none', '-no-reboot', '-S', '-qmp', 'stdio',
            '-device', 'ramfb', '-bios', BIOS, '-kernel', out / 'chooser.efi',
            '-chardev', 'socket,id=ui,fd=' + str(fd), '-serial', 'chardev:ui',
            *extra,
        ]
        require(('-blockdev' in cmd) == control, 'sentinel command')
        with sp.Popen(cmd, pass_fds=(fd,), stdin=sp.PIPE, stdout=sp.PIPE, text=True, env=env) as p:
            guest.close()
            buf = bytearray()
            stops = []

            def poll():
                return request(p, 'query-status'), request(p, 'query-block'), request(p, 'query-named-block-nodes')

            def step(key, marker, n=1):
                if key:
                    host.sendall(key.encode())
                end = time.monotonic() + 20
                while buf.count(marker.encode()) < n:
                    require(time.monotonic() < end, ('timeout', marker, buf[-360:]))
                    try:
                        block = host.recv(4096)
                    except TimeoutError:
                        continue
                    require(block and len(buf) + len(block) < 65536, 'serial stopped')
                    stream.write(block)
                    stream.flush()
                    buf.extend(block)
                    require(
                        b'M9_FAIL' not in buf and b'M9_SUPERVISOR_TIMEOUT' not in buf and b'M2_FAIL' not in buf,
                        ('EFI error', buf[-420:]),
                    )

            frame = None

            def paused(tag, photo=False):
                nonlocal frame
                if photo:
                    time.sleep(0.75)
                request(p, 'stop')
                require(approve(*poll()), 'late storage')
                stops.append(tag)
                if photo and ram == 512:
                    frame = m3.capture(p, out / 'chooser.png')
                if tag != 'summary':
                    request(p, 'cont')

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
                    require(host.recv(128) == b'', 'control emitted output')
                    return dict(decision='denied_before_cpu', nodes=['null-co'], markers=[])
                require(not control, 'sentinel missing')
                stops.append('prelaunch')
                request(p, 'cont')

                delay, holds = [], []
                keys = ['', 'h', 'h', 'h', 'a', 'h']
                for i, tag in enumerate(model.TAGS):
                    step('', 'M9_ARM\r\n', i + 1)
                    armed = time.monotonic()
                    if i == 1:
                        time.sleep(0.2)
                        step('x', 'M9_IGNORED\r\n', 1)
                    step(keys[i], 'M9_CLOSED\r\n', i + 1)
                    delay.append(round((time.monotonic() - armed) * 1000))
                    step('', 'M9_HOLD\r\n', i + 1)
                    since = time.monotonic()
                    if i in (2, 5):
                        time.sleep(2.3)
                    step('h', 'M9_BLOCKED\r\n', i + 1)
                    holds.append(round((time.monotonic() - since) * 1000))
                    if i == 2:
                        require(buf.count(b'M9_FALLBACK') == 1 and buf.count(b'M9_LAB_INSTALLED') == 1,
                                'unexpected retry during abort fallback hold')
                    if i == 5:
                        require(buf.count(b'M9_DOUBLE_FAULT') == 1 and buf.count(b'M9_FALLBACK') == 2
                                and buf.count(b'M9_EXPLICIT') == 0,
                                'unexpected retry during double fault hold')
                    paused(tag, False)
                    if i == 5:
                        step('a', 'M9_RECOVERED\r\n', 1)
                    step('n', 'M9_MENU_RETURN\r\n', i + 1)

                step('', 'M9_PASS\r\n', 1)
                paused('summary', True)
                request(p, 'quit')
                p.wait(timeout=5)
                parsed = model.check(buf.decode(errors='strict'))
                model.timing(delay, holds)
                print('M9_TRIAL', ram, len(parsed['scenarios']), parsed['init_count'],
                      parsed['lab_installs'], parsed['stale_retired'], delay, holds, flush=True)
                return dict(
                    ram_mib=ram,
                    init_table_entries=parsed['init_count'],
                    lab_installs=parsed['lab_installs'],
                    stale_retired=parsed['stale_retired'],
                    scenarios=parsed['scenarios'],
                    elapsed_ms=delay,
                    hold_ms=holds,
                    frame=frame,
                    serial=sha(log),
                    diskless_checks=stops,
                )
            finally:
                if p.poll() is None:
                    p.kill()
                    p.wait()


def main(run):
    check()
    require(re.fullmatch('m9-run-[0-9]+', run), 'new run')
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
        lab_guid=prev.LAB_GUID,
        preview=sha(M5_CACHE / 'preview.efi'),
        consumer=sha(M8_CACHE / 'consumer.efi'),
        artifacts=build(out, env),
        sources={str(f.relative_to(ROOT)): sha(f) for f in SOURCES},
        control=trial(out, env, 512, True),
        trials=[trial(out, env, ram) for ram in m3.RAM],
    )
    put(out / 'result.json', json.dumps(result, indent=2) + '\n')
    print('M9_OK', sha(out / 'result.json'), sha(out / 'chooser.png'))


if __name__ == '__main__':
    require(len(sys.argv) == 2, 'new run')
    main(sys.argv[1])
