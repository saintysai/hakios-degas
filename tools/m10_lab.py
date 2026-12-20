"""Diskless ARM64 M10 builder and QEMU runner: UEFI ExitBootServices -> EL1 Mach-O64 handoff."""
import json
from pathlib import Path
import re
import select
import socket
import subprocess as sp
import sys
import time
from tools import m2_lab as m2, m3_lab as m3, m9_verify as prev, m10_model as model
from tools.m2_lab import ROOT, require, sha, put, Q, E, BIOS, DARWIN, BOOT, git

LAB = ROOT / 'experiments/m10'
DARWIN_BOOT = DARWIN / BOOT
DARWIN_FILES = (
    'efi.h',
    'mkpayload.py',
    'src/xnu.h',
    'src/base.c',
    'src/conventions.h',
    'src/console.c',
    'src/payload.c',
    'src/devicetree.c',
    'src/nvram.c',
    'src/unit.c',
    'src/window.c',
)
SOURCES = [
    Path(__file__).resolve(),
    Path(model.__file__),
    LAB / 'dummy_xnu.S',
    LAB / 'handoff.S',
    LAB / 'm10_loader.c',
]


def check_darwin():
    locks = json.loads((ROOT / 'upstream.lock.json').read_text())
    rev = locks['darwin27']['revision']
    require(git(DARWIN, 'rev-parse', 'HEAD').decode().strip() == rev, 'darwin27 revision')
    inputs = {}
    for rel in DARWIN_FILES:
        path = DARWIN_BOOT / rel
        require(path.is_file() and not path.is_symlink(), ('missing darwin27 file', rel))
        on_disk = path.read_bytes()
        expected = git(DARWIN, 'show', 'HEAD:' + BOOT + rel)
        require(on_disk == expected, ('modified darwin27 file', rel))
        inputs[rel] = sha(path)
    return rev, inputs


def check():
    require(socket.gethostname() == 'hackipantat' and ROOT == Path('/home/boxd/HakiOS-degas'), 'Boxd only')
    sp.run(['sha256sum', '--quiet', '-c', 'reports/m9.sha256'], cwd=ROOT, check=True)
    report = json.loads(prev.REPORT.read_text())
    prev.verify(report)
    prev.boxd(report)
    return check_darwin()


def build(out, env):
    def run(args):
        sp.run(args, cwd=out, env=env, check=True, timeout=35)

    run([
        E / 'bin/clang-18', '--target=aarch64-none-elf', '-ffreestanding', '-nostdlib',
        '-c', LAB / 'dummy_xnu.S', '-o', out / 'dummy_xnu.o',
    ])
    run([
        E / 'bin/ld.lld-18', '--oformat=binary', '-Ttext=0x%x' % model.ENTRY_VA, '-e', '_start',
        out / 'dummy_xnu.o', '-o', out / 'dummy_xnu.bin',
    ])

    macho_bytes = model.pack_macho((out / 'dummy_xnu.bin').read_bytes())
    put(out / 'dummy_xnu.macho', macho_bytes)
    put(out / 'ramdisk.bin', model.RAMDISK_BYTES)

    run([
        sys.executable, '-B', DARWIN_BOOT / 'mkpayload.py',
        '-o', out / 'payload.bin',
        'kernel=' + str(out / 'dummy_xnu.macho'),
        'ramdisk=' + str(out / 'ramdisk.bin'),
        '--cmdline', model.CMDLINE,
    ])
    pb = (out / 'payload.bin').read_bytes()
    model.check_payload(pb, macho_bytes)
    put(out / 'payload.inc', m2.array('embedded_payload', pb, 'const uint8_t'))

    run([
        E / 'bin/clang-18', '--target=aarch64-pc-windows-msvc', '-std=c11',
        '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fshort-wchar',
        '-mgeneral-regs-only', '-O1',
        '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
        '-I', DARWIN_BOOT, '-I', out,
        '-c', LAB / 'm10_loader.c', '-o', out / 'm10_loader.obj',
    ])
    run([
        E / 'bin/clang-18', '--target=aarch64-pc-windows-msvc',
        '-c', LAB / 'handoff.S', '-o', out / 'handoff.obj',
    ])
    run([
        E / 'bin/lld-link-18', '/machine:arm64', '/nodefaultlib', '/timestamp:0',
        '/entry:efi_main', '/subsystem:efi_application', '/opt:ref',
        '/out:' + str(out / 'm10_loader.efi'),
        out / 'm10_loader.obj', out / 'handoff.obj',
    ])
    return {
        f: sha(out / f)
        for f in ('dummy_xnu.bin', 'dummy_xnu.macho', 'ramdisk.bin', 'payload.bin', 'payload.inc', 'm10_loader.efi')
    }


def approve_state(status, devs, nodes, states=('prelaunch', 'paused', 'shutdown')):
    require(status.get('running') is False and status.get('status') in states, ('vCPU state', status))
    require(isinstance(devs, list) and isinstance(nodes, list), 'invalid QMP inventory')
    return not devs and not nodes


def qmp_request(p, command, events):
    p.stdin.write(json.dumps({'execute': command}) + '\n')
    p.stdin.flush()
    while True:
        line = p.stdout.readline()
        require(line != '', ('QMP EOF', command))
        msg = json.loads(line)
        if 'event' in msg:
            events.append(msg)
            continue
        require('return' in msg, ('QMP error', command, msg))
        return msg['return']


def trial(out, env, ram, control=False, autoexit=False):
    require(ram in m3.RAM, 'RAM')
    require(not (control and autoexit), 'invalid trial mode')
    label = 'control' if control else ('psci_autoexit' if autoexit else str(ram))
    log = out / (label + '.txt')
    require(not log.exists() and not log.is_symlink(), 'new serial log')
    extra = [
        '-blockdev', 'driver=null-co,node-name=dummy,read-only=on,size=8388608',
        '-device', 'virtio-blk-device,drive=dummy',
    ] if control else []
    no_shutdown = [] if autoexit else ['-no-shutdown']
    cmd = [
        Q / 'bin/qemu-system-aarch64', '-L', Q / 'share/qemu',
        '-machine', 'virt,gic-version=3,accel=tcg', '-cpu', 'cortex-a76',
        '-m', str(ram) + 'M', '-smp', '1', '-display', 'none', '-nodefaults',
        '-no-user-config', '-nic', 'none', '-monitor', 'none', '-no-reboot',
        *no_shutdown, '-S', '-qmp', 'stdio',
        '-bios', BIOS, '-kernel', out / 'm10_loader.efi',
        '-serial', 'file:' + str(log),
        *extra,
    ]
    require(('-blockdev' in cmd) == control, 'sentinel command')
    events = []
    stops = []
    with sp.Popen(cmd, stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.PIPE, text=True, env=env) as p:
        def poll():
            return (
                qmp_request(p, 'query-status', events),
                qmp_request(p, 'query-block', events),
                qmp_request(p, 'query-named-block-nodes', events),
            )

        try:
            require('QMP' in json.loads(p.stdout.readline()), 'QMP greeting')
            qmp_request(p, 'qmp_capabilities', events)
            state, devs, nodes = poll()
            if not approve_state(state, devs, nodes, ('prelaunch',)):
                require(
                    control and len(devs) == len(nodes) == 1 and nodes[0]['drv'] == 'null-co'
                    and nodes[0]['ro'] and state['status'] == 'prelaunch',
                    'storage',
                )
                qmp_request(p, 'quit', events)
                rc = p.wait(timeout=10)
                require(rc == 0, ('control exit', rc))
                require(not log.exists() or log.stat().st_size == 0, 'control emitted output')
                return dict(decision='denied_before_cpu', nodes=['null-co'], markers=[])
            require(not control, 'sentinel missing')
            stops.append('prelaunch')
            qmp_request(p, 'cont', events)

            shutdown_event = None
            deadline = time.monotonic() + 45.0
            while time.monotonic() < deadline:
                for ev in events:
                    if ev.get('event') == 'SHUTDOWN':
                        shutdown_event = ev
                        break
                if shutdown_event is not None:
                    break
                ready, _, _ = select.select([p.stdout], [], [], 0.1)
                if ready:
                    line = p.stdout.readline()
                    if line == '':
                        break
                    msg = json.loads(line)
                    if 'event' in msg:
                        events.append(msg)
                        if msg['event'] == 'SHUTDOWN':
                            shutdown_event = msg
                            break
                elif p.poll() is not None:
                    break

            require(shutdown_event is not None, ('timeout waiting for SHUTDOWN', ram))
            require(
                shutdown_event.get('data') == {'guest': True, 'reason': 'guest-shutdown'},
                ('unexpected SHUTDOWN event', shutdown_event),
            )

            if autoexit:
                rc = p.wait(timeout=10)
                require(rc == 0, ('autoexit rc', rc))
                parsed = model.check(log.read_text(errors='strict'))
                serial_sha = sha(log)
                print('M10_AUTOEXIT', ram, parsed['win_size_mib'], serial_sha, flush=True)
                return dict(
                    ram_mib=ram,
                    win_size_mib=parsed['win_size_mib'],
                    shutdown_reason='guest-shutdown',
                    shutdown_guest=True,
                    qemu_exit_code=rc,
                    serial=serial_sha,
                    diskless_checks=stops,
                )

            post_state, post_devs, post_nodes = poll()
            require(approve_state(post_state, post_devs, post_nodes, ('shutdown',)), 'late storage')
            stops.append('shutdown')
            qmp_request(p, 'quit', events)
            rc = p.wait(timeout=10)
            require(rc == 0, ('qemu rc', rc))

            parsed = model.check(log.read_text(errors='strict'))
            serial_sha = sha(log)
            ent = parsed['xnu_entry']
            print(
                'M10_TRIAL', ram, parsed['win_size_mib'],
                ent['physBase'], ent['ba_pa'], ent['dt_pa'], ent['dt_len'], serial_sha,
                flush=True,
            )
            return dict(
                ram_mib=ram,
                win_size_mib=parsed['win_size_mib'],
                cntfrq=parsed['cntfrq'],
                pre_ebs=parsed['pre_ebs'],
                xnu_entry=ent,
                shutdown_reason='guest-shutdown',
                shutdown_guest=True,
                qemu_exit_code=rc,
                serial=serial_sha,
                diskless_checks=stops,
            )
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()


def main(run):
    darwin_rev, darwin_inputs = check()
    require(re.fullmatch('m10-run-[0-9]+', run), 'new run')
    out = ROOT / 'work' / run
    out.mkdir(mode=0o700)
    env = m3.environment(out)
    artifacts = build(out, env)
    control = trial(out, env, 512, control=True)
    trials = [trial(out, env, ram) for ram in m3.RAM]
    psci_autoexit = trial(out, env, 512, autoexit=True)
    require(trials[0]['win_size_mib'] < trials[1]['win_size_mib'], 'winSize did not scale with RAM')
    require(psci_autoexit['serial'] == trials[0]['serial'], 'non-deterministic 512 MiB serial')
    require(trials[0]['xnu_entry'] == trials[1]['xnu_entry'], 'non-deterministic EL1 entry diagnostics')
    result = dict(
        run=run,
        board='QEMU virt',
        machine='virt,gic-version=3,accel=tcg',
        cpu='cortex-a76',
        firmware=sha(BIOS),
        device_access=False,
        android_executed=False,
        xnu_executed=False,
        full_mu_firmware=False,
        live_dtb=False,
        boot_ready=False,
        darwin=darwin_rev,
        darwin_inputs=darwin_inputs,
        artifacts=artifacts,
        sources={str(f.relative_to(ROOT)): sha(f) for f in SOURCES},
        control=control,
        trials=trials,
        psci_autoexit=psci_autoexit,
    )
    put(out / 'result.json', json.dumps(result, indent=2) + '\n')
    print('M10_OK', sha(out / 'result.json'), artifacts['m10_loader.efi'], flush=True)


if __name__ == '__main__':
    require(len(sys.argv) == 2, 'new run')
    main(sys.argv[1])
