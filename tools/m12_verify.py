"""Replay M12's diskless UEFI -> degas-mt6897 minimal Darwin 27 XNU SMP QEMU virt boot evidence."""
import json
import re
import struct
import sys
from tools import m7_verify as m7v, m11_verify as prev, m12_lab as run, m12_model as model
from tools.m2_lab import ROOT, require, sha

REPORT = ROOT / 'reports/m12-qemu.json'
FRAME = ROOT / 'reports/m12-degas-smp.png'
REPORT_SHA = 'd326f892815147d32cfd1ef1387c0e1f5edb4b38d00b8afce609669d1f6c99cb'
FRAME_SHA = 'bda4ff7443bc29a1f65118b46491a3f2ce927cdb91fe40c47c7580330fe005bc'
DARWIN_REV = 'e0a081abc507a8856b09576efbfb901dfc7497de'
ARTIFACTS = {
    'payload.bin': '81e429aa57c8964693134f99ceb6c9b073569fb490d027e01658e7e2240aa1e8',
    'm12_loader.efi': '4400d9bab0c63f7013f18205fa689f9ca2721f01bab58f08856ff0684c5d37ad',
}
OFF = ('device_access', 'android_executed', 'full_mu_firmware', 'live_dtb', 'boot_ready')
STOPS = model.STOPS


def replay(raw):
    return model.check(raw)


def verify(r):
    old = json.loads(prev.REPORT.read_text())
    prev.verify(old)
    locks = json.loads((ROOT / 'upstream.lock.json').read_text())
    require(
        r['run'] == 'm12-run-02' and r['board'] == 'QEMU virt'
        and r['machine'] == 'virt,gic-version=3' and r['accel'] == 'tcg,tb-size=384'
        and r['cpu'] == 'cortex-a76' and r['smp_cpus'] == model.SMP_CPUS
        and r['ram_mib'] == model.RAM_MIB and r['display'] == 'ramfb'
        and r['payload_addr'] == '0x%x' % model.PAYLOAD_BASE
        and r['firmware'] == old['firmware']
        and r['board_selected'] == model.BOARD_NAME
        and r['eoimode_fix_verified'] is True
        and r['darwin'] == DARWIN_REV == locks['darwin27']['revision']
        and all(r[k] is False for k in OFF)
        and r['xnu_executed'] is True,
        'guest scope',
    )
    require(
        r['control'] == dict(decision='denied_before_cpu', nodes=['null-co'], markers=[]),
        'storage guard',
    )
    require(
        set(r['darwin_inputs']) == set(run.DARWIN_FILES)
        and r['darwin_inputs'] == old['darwin_inputs']
        and all(re.fullmatch('[0-9a-f]{64}', v) for v in r['darwin_inputs'].values()),
        'darwin inputs',
    )
    require(
        r['xnu_inputs'] == dict(
            kernel=dict(path=model.KERNEL_REL, size=model.KERNEL_SIZE, sha256=model.KERNEL_SHA256),
            ramdisk=dict(path=model.RAMDISK_REL, size=model.RAMDISK_SIZE, sha256=model.RAMDISK_SHA256),
        ),
        'xnu inputs',
    )
    require(
        r['artifacts'] == ARTIFACTS
        and r['sources'] == {str(p.relative_to(ROOT)): sha(p) for p in run.SOURCES},
        'input drift',
    )

    frame_bytes = FRAME.read_bytes()
    require(
        len(frame_bytes) <= 160000 and sha(FRAME) == FRAME_SHA
        and frame_bytes[:8] == b'\x89PNG\r\n\x1a\n'
        and struct.unpack_from('>II', frame_bytes, 16) == (model.FB_WIDTH, model.FB_HEIGHT),
        'unexpected framebuffer PNG',
    )

    b = r['xnu_boot']
    pre = b['pre_ebs']
    phys = int(pre['physBase'], 16)
    win = int(pre['winSize'], 16)
    entry = int(pre['entry_pa'], 16)
    ba = int(pre['ba_pa'], 16)
    dt = int(pre['dt_pa'], 16)
    dt_len = int(pre['dt_len'], 16)
    pram = int(pre['pram_pa'], 16)
    fb = int(pre['fb_base'], 16)
    fb_end = fb + model.FB_STRIDE * model.FB_HEIGHT

    require(
        b['ram_mib'] == model.RAM_MIB and b['win_size_mib'] == 2688 and b['cntfrq'] == 62500000
        and b['cmdline'] == model.FINAL_CMDLINE
        and phys > 0 and phys % model.BASE_ALIGN == 0
        and win == (b['win_size_mib'] << 20)
        and phys < entry < dt < ba < pram
        and ba == dt + model.DT_MAX and 64 <= dt_len <= model.DT_MAX
        and pram == phys + win - model.PANIC_LOG_RESERVE
        and fb > 0 and not (fb < phys + win and fb_end > phys)
        and not (model.PAYLOAD_BASE < phys + win and model.PAYLOAD_BASE + model.PAYLOAD_MAX_SIZE > phys)
        and pre['fb_width'] == model.FB_WIDTH and pre['fb_height'] == model.FB_HEIGHT
        and pre['v_display'] == 0,
        'pre-EBS geometry',
    )
    require(
        b['kernel_release'] == model.KERNEL_RELEASE
        and b['kernel_version'].startswith('Darwin Kernel Version ' + model.KERNEL_RELEASE + ':')
        and b['kconfig'] == model.KCONFIG_NAME
        and b['platform'] == 'qemu,virt'
        and b['board_name'] == model.BOARD_NAME
        and b['board_description'] == model.BOARD_DESC
        and b['board_soc'] == model.BOARD_SOC
        and b['ncpu'] == model.SMP_CPUS
        and b['cpus_registered'] == [0, 1]
        and b['machine'] == 'QEMU-virt' and b['ostype'] == 'Darwin'
        and b['root_device'] == 'md0' and b['root_fs'] == 'apfs'
        and b['init_program'] == '/sbin/launchd' and b['init_pid'] == 1
        and b['about_memory_mib'] == ((win - model.PANIC_LOG_RESERVE) >> 20)
        and b['shell_commands'] == list(model.SHELL_COMMANDS)
        and any(p == dict(pid=1, ppid=0, uid=0, name='launchd') for p in b['ps'])
        and any(p == dict(pid=0, ppid=0, uid=0, name='kernel_task') for p in b['ps'])
        and b['frame']['size'] == [model.FB_WIDTH, model.FB_HEIGHT]
        and b['frame']['non_black_pixels'] > 1000
        and b['frame']['sha256'] == FRAME_SHA
        and b['diskless_checks'] == STOPS and b['qemu_exit_code'] == 0
        and re.fullmatch('[0-9a-f]{64}', b['serial']),
        'XNU SMP boot record',
    )
    require(sha(REPORT) == REPORT_SHA and r == json.loads(REPORT.read_text()), 'unrecorded evidence')


def boxd(r):
    darwin_rev, darwin_inputs = run.check()
    require(darwin_rev == r['darwin'] and darwin_inputs == r['darwin_inputs'], 'upstream darwin27 drift')
    model.check_degas_kernel(run.KERNEL.read_bytes())

    out = ROOT / 'work' / r['run']
    require(
        sha(out / 'result.json') == REPORT_SHA
        and sha(out / 'degas-smp.png') == FRAME_SHA
        and (out / 'control.txt').stat().st_size == 0,
        'original evidence',
    )
    loader = (out / 'm12_loader.efi').read_bytes()
    payload = (out / 'payload.bin').read_bytes()
    m7v.check_efi(loader)
    model.check_payload(payload)
    require(
        all(sha(out / f) == d for f, d in r['artifacts'].items()),
        'build artifacts mismatch',
    )

    b = r['xnu_boot']
    serial_path = out / 'serial.txt'
    parsed = replay(serial_path.read_text(encoding='utf-8', errors='strict'))
    require(
        sha(serial_path) == b['serial']
        and all(parsed[k] == b[k] for k in parsed),
        'serial mismatch',
    )

    pre = b['pre_ebs']
    logs = (ROOT / 'logs/m12-02.log').read_text().splitlines()
    want_logs = [
        'M12_CONTROL denied_before_cpu null-co',
        'M12_BOOT %d %d %s %s %s %s %s %s %s' % (
            b['ram_mib'], b['win_size_mib'],
            pre['physBase'], pre['entry_pa'], pre['ba_pa'], pre['dt_pa'], pre['dt_len'],
            b['serial'], FRAME_SHA,
        ),
        'M12_OK %s %s %s' % (REPORT_SHA, r['artifacts']['m12_loader.efi'], FRAME_SHA),
    ]
    require([s for s in logs if s.startswith('M12_')] == want_logs, 'incomplete QEMU log')


if __name__ == '__main__':
    report = json.loads(REPORT.read_text())
    verify(report)
    if sys.argv[1:] == ['boxd']:
        boxd(report)
    else:
        require(len(sys.argv) == 1, 'optional boxd only')
    print(
        'M12 verified. degas-mt6897 minimal Darwin 27 XNU (12377.121.6) booted SMP (2 CPUs) diskless '
        'on QEMU virt with native EOImode clear + mtk-bringup.config + hw.board.name=degas-mt6897.'
    )
