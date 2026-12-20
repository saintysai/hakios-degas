"""Diskless ARM64 M12 builder and QEMU SMP runner: degas-mt6897 Darwin 27 XNU + EOImode clear."""
import json
from pathlib import Path
import re
import socket
import struct
import subprocess as sp
import sys
import threading
import time
import zlib
from tools import m3_lab as m3, m7_verify as m7v, m10_lab as m10, m11_verify as prev, m12_model as model
from tools.m2_lab import ROOT, require, sha, put, Q, E, BIOS

LAB = ROOT / 'experiments/m12'
DARWIN_BOOT = m10.DARWIN_BOOT
DARWIN_FILES = m10.DARWIN_FILES
KERNEL = ROOT / model.KERNEL_REL
RAMDISK = ROOT / model.RAMDISK_REL

PROVENANCE = {
    LAB / 'soc.dtsi': ROOT / 'work/xnu-degas-01/darwin27-degas/arch/arm64/boot/dts/degas-mt6897/soc.dtsi',
    LAB / 'board.dts': ROOT / 'work/xnu-degas-01/darwin27-degas/arch/arm64/boot/dts/degas-mt6897/board.dts',
    LAB / 'mtk-bringup.config': ROOT / 'work/xnu-degas-01/darwin27-degas/arch/arm64/configs/kconfig/mtk-bringup.config',
}

SOURCES = [
    Path(__file__).resolve(),
    Path(model.__file__),
    LAB / 'handoff.S',
    LAB / 'm12_loader.c',
    LAB / 'soc.dtsi',
    LAB / 'board.dts',
    LAB / 'mtk-bringup.config',
]


def check():
    require(socket.gethostname() == 'hackipantat' and ROOT == Path('/home/boxd/HakiOS-degas'), 'Boxd only')
    sp.run(['sha256sum', '--quiet', '-c', 'reports/m11.sha256'], cwd=ROOT, check=True)
    report = json.loads(prev.REPORT.read_text())
    prev.verify(report)
    prev.boxd(report)
    darwin_rev, darwin_inputs = m10.check_darwin()
    for tracked, src in PROVENANCE.items():
        require(
            tracked.is_file() and not tracked.is_symlink()
            and src.is_file() and not src.is_symlink()
            and sha(tracked) == sha(src),
            ('degas provenance mismatch', tracked.name),
        )
    require(
        KERNEL.is_file() and not KERNEL.is_symlink()
        and KERNEL.stat().st_size == model.KERNEL_SIZE and sha(KERNEL) == model.KERNEL_SHA256,
        'pinned degas-mt6897 Darwin 27 XNU kernel',
    )
    model.check_degas_kernel(KERNEL.read_bytes())
    require(
        RAMDISK.is_file() and not RAMDISK.is_symlink()
        and RAMDISK.stat().st_size == model.RAMDISK_SIZE and sha(RAMDISK) == model.RAMDISK_SHA256,
        'pinned APFS ramdisk',
    )
    return darwin_rev, darwin_inputs


def build(out, env):
    def run(args):
        sp.run(args, cwd=out, env=env, check=True, timeout=60)

    run([
        sys.executable, '-B', DARWIN_BOOT / 'mkpayload.py',
        '-o', out / 'payload.bin',
        'kernel=' + str(KERNEL),
        'ramdisk=' + str(RAMDISK),
        '--cmdline', model.CMDLINE,
    ])
    model.check_payload((out / 'payload.bin').read_bytes())

    run([
        E / 'bin/clang-18', '--target=aarch64-pc-windows-msvc', '-std=c11',
        '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fshort-wchar',
        '-mgeneral-regs-only', '-O1',
        '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
        '-I', DARWIN_BOOT, '-I', out,
        '-c', LAB / 'm12_loader.c', '-o', out / 'm12_loader.obj',
    ])
    run([
        E / 'bin/clang-18', '--target=aarch64-pc-windows-msvc',
        '-c', LAB / 'handoff.S', '-o', out / 'handoff.obj',
    ])
    run([
        E / 'bin/lld-link-18', '/machine:arm64', '/nodefaultlib', '/timestamp:0',
        '/entry:efi_main', '/subsystem:efi_application', '/opt:ref',
        '/out:' + str(out / 'm12_loader.efi'),
        out / 'm12_loader.obj', out / 'handoff.obj',
    ])
    m7v.check_efi((out / 'm12_loader.efi').read_bytes())
    return {
        f: sha(out / f)
        for f in ('payload.bin', 'm12_loader.efi')
    }


def approve_state(status, devs, nodes, states=('prelaunch', 'running', 'paused', 'shutdown')):
    require(status.get('status') in states, ('vCPU state', status))
    require(isinstance(devs, list) and isinstance(nodes, list), 'invalid QMP inventory')
    return not devs and not nodes


def qmp_request(p, command, events, arguments=None):
    req = {'execute': command}
    if arguments is not None:
        req['arguments'] = arguments
    p.stdin.write(json.dumps(req) + '\n')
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


def ppm_to_png(ppm_path, png_path):
    data = ppm_path.read_bytes()
    magic, rest = data.split(b'\n', 1)
    require(magic == b'P6', ('PPM magic', magic))
    while rest.startswith(b'#'):
        _, rest = rest.split(b'\n', 1)
    size_line, rest = rest.split(b'\n', 1)
    maxval_line, pixels = rest.split(b'\n', 1)
    width, height = map(int, size_line.split())
    require(maxval_line.strip() == b'255' and len(pixels) >= width * height * 3, 'PPM payload')
    stride = len(pixels) // height
    non_black = 0
    rows = bytearray()
    for y in range(height):
        row = pixels[y * stride:y * stride + width * 3]
        rows.append(0)
        rows.extend(row)
        for i in range(0, len(row), 3):
            if row[i] or row[i + 1] or row[i + 2]:
                non_black += 1

    def chunk(kind, body):
        return (
            struct.pack('>I', len(body)) + kind + body
            + struct.pack('>I', zlib.crc32(kind + body) & 0xFFFFFFFF)
        )

    png = (
        b'\x89PNG\r\n\x1a\n'
        + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0))
        + chunk(b'IDAT', zlib.compress(bytes(rows), 6))
        + chunk(b'IEND', b'')
    )
    put(png_path, png)
    return width, height, non_black


def count_prompts(log_path):
    if not log_path.is_file():
        return 0
    raw = log_path.read_bytes()
    return raw.count(b'\n# ') + raw.count(b'\x1b[2J# ')


def trial_control(out, env):
    log = out / 'control.txt'
    require(not log.exists() and not log.is_symlink(), 'new control log')
    cmd = [
        Q / 'bin/qemu-system-aarch64', '-L', Q / 'share/qemu',
        '-M', 'virt,gic-version=3', '-cpu', 'cortex-a76',
        '-smp', str(model.SMP_CPUS), '-m', str(model.RAM_MIB) + 'M',
        '-accel', 'tcg,tb-size=384',
        '-display', 'none', '-nodefaults',
        '-no-user-config', '-nic', 'none', '-monitor', 'none', '-no-reboot', '-no-shutdown',
        '-S', '-qmp', 'stdio',
        '-bios', BIOS, '-kernel', out / 'm12_loader.efi',
        '-device', 'ramfb',
        '-device', 'loader,file=%s,addr=0x%x,force-raw=on' % (out / 'payload.bin', model.PAYLOAD_BASE),
        '-serial', 'file:' + str(log),
        '-blockdev', 'driver=null-co,node-name=dummy,read-only=on,size=8388608',
        '-device', 'virtio-blk-device,drive=dummy',
    ]
    events = []
    with sp.Popen(cmd, stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.PIPE, text=True, env=env) as p:
        try:
            require('QMP' in json.loads(p.stdout.readline()), 'QMP greeting')
            qmp_request(p, 'qmp_capabilities', events)
            state = qmp_request(p, 'query-status', events)
            devs = qmp_request(p, 'query-block', events)
            nodes = qmp_request(p, 'query-named-block-nodes', events)
            require(state.get('running') is False and state.get('status') == 'prelaunch', 'control state')
            require(not approve_state(state, devs, nodes, ('prelaunch',)), 'sentinel missing')
            require(
                len(devs) == len(nodes) == 1 and nodes[0]['drv'] == 'null-co' and nodes[0]['ro'] is True,
                'control storage inventory',
            )
            qmp_request(p, 'quit', events)
            rc = p.wait(timeout=15)
            require(rc == 0, ('control exit', rc))
            require(not log.exists() or log.stat().st_size == 0, 'control emitted output')
            print('M12_CONTROL denied_before_cpu null-co', flush=True)
            return dict(decision='denied_before_cpu', nodes=['null-co'], markers=[])
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()


def trial_boot(out, env):
    log = out / 'serial.txt'
    sock_path = out / 'console.sock'
    ppm_path = out / 'degas-smp.ppm'
    png_path = out / 'degas-smp.png'
    for fp in (log, sock_path, ppm_path, png_path):
        require(not fp.exists() and not fp.is_symlink(), ('existing output', fp))

    cmd = [
        Q / 'bin/qemu-system-aarch64', '-L', Q / 'share/qemu',
        '-M', 'virt,gic-version=3', '-cpu', 'cortex-a76',
        '-smp', str(model.SMP_CPUS), '-m', str(model.RAM_MIB) + 'M',
        '-accel', 'tcg,tb-size=384',
        '-display', 'none', '-nodefaults',
        '-no-user-config', '-nic', 'none', '-monitor', 'none', '-no-reboot', '-no-shutdown',
        '-S', '-qmp', 'stdio',
        '-bios', BIOS, '-kernel', out / 'm12_loader.efi',
        '-device', 'ramfb',
        '-device', 'loader,file=%s,addr=0x%x,force-raw=on' % (out / 'payload.bin', model.PAYLOAD_BASE),
        '-chardev', 'socket,id=console,path=%s,server=on,wait=off,logfile=%s' % (sock_path, log),
        '-serial', 'chardev:console',
    ]
    events = []
    stops = []
    console_sock = None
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
            require(state.get('running') is False and approve_state(state, devs, nodes, ('prelaunch',)), 'prelaunch storage')
            stops.append('prelaunch')

            for _ in range(50):
                if sock_path.exists():
                    break
                time.sleep(0.05)
            console_sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            console_sock.connect(str(sock_path))

            def drain():
                try:
                    while console_sock.recv(65536):
                        pass
                except OSError:
                    pass

            threading.Thread(target=drain, daemon=True).start()
            qmp_request(p, 'cont', events)

            deadline = time.monotonic() + 360.0
            reached_shell = False
            while time.monotonic() < deadline:
                if p.poll() is not None:
                    break
                if log.is_file():
                    raw = log.read_bytes()
                    if b'M12_FAIL' in raw or b'panic(' in raw:
                        break
                    if b'a shell on the console' in raw and count_prompts(log) >= 1:
                        reached_shell = True
                        break
                time.sleep(0.25)

            require(reached_shell, 'timeout waiting for /sbin/launchd shell prompt')
            time.sleep(1.5)

            done_prompts = count_prompts(log)
            for cmd_str in model.SHELL_COMMANDS:
                for _ in range(3):
                    start_len = log.stat().st_size
                    for ch in (cmd_str + '\n').encode('ascii'):
                        console_sock.sendall(bytes([ch]))
                        time.sleep(0.05)
                    cmd_deadline = time.monotonic() + 60.0
                    while time.monotonic() < cmd_deadline:
                        if count_prompts(log) > done_prompts:
                            break
                        time.sleep(0.1)
                    if count_prompts(log) > done_prompts:
                        break
                    tail = log.read_bytes()[start_len:]
                    if cmd_str[:3].encode('ascii') in tail:
                        break
                    console_sock.sendall(b'\x15')
                    time.sleep(0.5)
                done_prompts = count_prompts(log)

            time.sleep(2.0)

            live_state, live_devs, live_nodes = poll()
            require(
                live_state.get('running') is True and approve_state(live_state, live_devs, live_nodes, ('running',)),
                'live shell storage check',
            )
            stops.append('running_shell')

            qmp_request(p, 'stop', events)
            paused_state, paused_devs, paused_nodes = poll()
            require(
                paused_state.get('running') is False and approve_state(paused_state, paused_devs, paused_nodes, ('paused',)),
                'paused capture storage check',
            )
            stops.append('paused_capture')

            qmp_request(p, 'screendump', events, arguments={'filename': str(ppm_path)})
            require(ppm_path.is_file() and ppm_path.stat().st_size > 0, 'empty screendump PPM')
            fb_w, fb_h, non_black = ppm_to_png(ppm_path, png_path)
            require(
                fb_w == model.FB_WIDTH and fb_h == model.FB_HEIGHT
                and non_black > 1000 and png_path.stat().st_size <= 160000,
                ('screendump frame', fb_w, fb_h, non_black, png_path.stat().st_size),
            )

            qmp_request(p, 'quit', events)
            rc = p.wait(timeout=15)
            require(rc == 0, ('qemu exit code', rc))

            parsed = model.check(log.read_text(encoding='utf-8', errors='strict'))
            serial_sha = sha(log)
            png_sha = sha(png_path)
            pre = parsed['pre_ebs']
            print(
                'M12_BOOT', model.RAM_MIB, parsed['win_size_mib'],
                pre['physBase'], pre['entry_pa'], pre['ba_pa'], pre['dt_pa'], pre['dt_len'],
                serial_sha, png_sha,
                flush=True,
            )
            return dict(
                ram_mib=model.RAM_MIB,
                win_size_mib=parsed['win_size_mib'],
                cntfrq=parsed['cntfrq'],
                cmdline=parsed['cmdline'],
                pre_ebs=pre,
                kernel_release=parsed['kernel_release'],
                kernel_version=parsed['kernel_version'],
                kconfig=parsed['kconfig'],
                platform=parsed['platform'],
                board_name=parsed['board_name'],
                board_description=parsed['board_description'],
                board_soc=parsed['board_soc'],
                ncpu=parsed['ncpu'],
                cpus_registered=parsed['cpus_registered'],
                machine=parsed['machine'],
                ostype=parsed['ostype'],
                root_device=parsed['root_device'],
                root_fs=parsed['root_fs'],
                init_program=parsed['init_program'],
                init_pid=parsed['init_pid'],
                about_memory_mib=parsed['about_memory_mib'],
                shell_commands=parsed['shell_commands'],
                ps=parsed['ps'],
                frame=dict(
                    size=[fb_w, fb_h],
                    non_black_pixels=non_black,
                    sha256=png_sha,
                ),
                diskless_checks=stops,
                qemu_exit_code=rc,
                serial=serial_sha,
            )
        finally:
            if console_sock is not None:
                try:
                    console_sock.close()
                except OSError:
                    pass
            if p.poll() is None:
                p.kill()
                p.wait()
            if sock_path.exists():
                sock_path.unlink()


def main(run):
    darwin_rev, darwin_inputs = check()
    require(re.fullmatch('m12-run-[0-9]+', run), 'new run')
    out = ROOT / 'work' / run
    out.mkdir(mode=0o700)
    env = dict(m3.environment(out), PYTHONDONTWRITEBYTECODE='1')
    artifacts = build(out, env)
    control = trial_control(out, env)
    xnu_boot = trial_boot(out, env)
    result = dict(
        run=run,
        board='QEMU virt',
        machine='virt,gic-version=3',
        accel='tcg,tb-size=384',
        cpu='cortex-a76',
        smp_cpus=model.SMP_CPUS,
        ram_mib=model.RAM_MIB,
        display='ramfb',
        payload_addr='0x%x' % model.PAYLOAD_BASE,
        firmware=sha(BIOS),
        board_selected=model.BOARD_NAME,
        eoimode_fix_verified=True,
        device_access=False,
        android_executed=False,
        xnu_executed=True,
        full_mu_firmware=False,
        live_dtb=False,
        boot_ready=False,
        darwin=darwin_rev,
        darwin_inputs=darwin_inputs,
        xnu_inputs=dict(
            kernel=dict(path=model.KERNEL_REL, size=model.KERNEL_SIZE, sha256=model.KERNEL_SHA256),
            ramdisk=dict(path=model.RAMDISK_REL, size=model.RAMDISK_SIZE, sha256=model.RAMDISK_SHA256),
        ),
        artifacts=artifacts,
        sources={str(f.relative_to(ROOT)): sha(f) for f in SOURCES},
        control=control,
        xnu_boot=xnu_boot,
    )
    put(out / 'result.json', json.dumps(result, indent=2) + '\n')
    print(
        'M12_OK', sha(out / 'result.json'), artifacts['m12_loader.efi'], xnu_boot['frame']['sha256'],
        flush=True,
    )


if __name__ == '__main__':
    require(len(sys.argv) == 2, 'new run')
    main(sys.argv[1])
