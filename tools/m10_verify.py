"""Replay M10's diskless UEFI ExitBootServices -> bare-metal EL1 Mach-O64 handoff evidence."""
import json
import re
import sys
from tools import m7_verify as m7v, m9_verify as prev, m10_lab as run, m10_model as model
from tools.m2_lab import ROOT, require, sha, array

REPORT = ROOT / 'reports/m10-qemu.json'
REPORT_SHA = '8781057a7f9cf5f15752fa8c2e01c176d129b1ba309d74f88bfae8be5fcd2ce4'
DARWIN_REV = 'e0a081abc507a8856b09576efbfb901dfc7497de'
ARTIFACTS = {
    'dummy_xnu.bin': '5c122d6a026669ad2833ce552a24c8bcc913ccc9fc6d05eb61e7f6c7a1c1a512',
    'dummy_xnu.macho': 'efb40f2fb2dc6f441c230c6f7e69bb81c191a407a22ca559730ec46ea196b502',
    'ramdisk.bin': '99b395638459229c2c06fb1d4af482d10f03f2d4bb2cc8dfd1d4460d0d43d2f8',
    'payload.bin': 'd5097b3377c259af0e7c7952b5aee222ca3b15ee4e58d9841c49e93ec20c56df',
    'payload.inc': 'fb391348f7a2297af3cccc61a572248e30a1b531bde09e062a9a88fd03812487',
    'm10_loader.efi': '3b58e9d24e767fe814eafd30c6627620ef6184e94ff869156fae82b011c408f7',
}
EXPECTED_WINDOWS = {512: 320, 768: 576}
OFF = prev.OFF
STOPS = model.STOPS


def replay(raw):
    return model.check(raw)


def verify(r):
    old = json.loads(prev.REPORT.read_text())
    prev.verify(old)
    locks = json.loads((ROOT / 'upstream.lock.json').read_text())
    require(
        r['run'] == 'm10-run-01' and r['board'] == 'QEMU virt'
        and r['machine'] == 'virt,gic-version=3,accel=tcg' and r['cpu'] == 'cortex-a76'
        and r['firmware'] == old['firmware']
        and r['darwin'] == DARWIN_REV == locks['darwin27']['revision']
        and all(r[k] is False for k in OFF),
        'guest scope',
    )
    require(
        r['control'] == dict(decision='denied_before_cpu', nodes=['null-co'], markers=[]),
        'storage guard',
    )
    require(
        set(r['darwin_inputs']) == set(run.DARWIN_FILES)
        and all(re.fullmatch('[0-9a-f]{64}', v) for v in r['darwin_inputs'].values()),
        'darwin inputs',
    )
    require(
        r['artifacts'] == ARTIFACTS
        and r['sources'] == {str(p.relative_to(ROOT)): sha(p) for p in run.SOURCES},
        'input drift',
    )
    require([t['ram_mib'] for t in r['trials']] == [512, 768], 'RAM sizes')

    for t in r['trials']:
        ram = t['ram_mib']
        require(
            t['win_size_mib'] == EXPECTED_WINDOWS[ram] and t['cntfrq'] == 62500000
            and t['shutdown_reason'] == 'guest-shutdown' and t['shutdown_guest'] is True
            and t['qemu_exit_code'] == 0 and t['diskless_checks'] == STOPS
            and re.fullmatch('[0-9a-f]{64}', t['serial']),
            'trial record',
        )
        pre = t['pre_ebs']
        ent = t['xnu_entry']
        phys = int(pre['physBase'], 16)
        win = int(pre['winSize'], 16)
        ba = int(pre['ba_pa'], 16)
        dt = int(pre['dt_pa'], 16)
        dt_len = int(pre['dt_len'], 16)
        pram = int(pre['pram_pa'], 16)
        require(
            phys > 0 and phys % model.BASE_ALIGN == 0
            and win == (t['win_size_mib'] << 20)
            and pram == phys + win - model.PANIC_LOG_RESERVE
            and int(pre['entry_pa'], 16) == phys + (model.ENTRY_VA - model.KERNEL_VIRT_BASE)
            and int(ent['physBase'], 16) == phys and int(ent['ba_pa'], 16) == ba
            and int(ent['dt_pa'], 16) == dt and int(ent['dt_len'], 16) == dt_len
            and 64 <= dt_len <= model.DT_MAX
            and ent['current_el'] == '0x1'
            and (int(ent['sctlr_low'], 16) & 0x1005) == 0
            and ent['daif'] == '0x000003c0'
            and (int(ent['icc_ctlr'], 16) & 0x2) == 0
            and ent['cntv_ctl'] == '0x00000002'
            and int(ent['nprops'], 16) >= 2 and int(ent['nchildren'], 16) >= 6
            and ent['bss_ok'] == 1 and ent['rd_ok'] == 1 and ent['pram_ok'] == 1,
            'EL1 entry invariants',
        )

    require(r['trials'][0]['win_size_mib'] < r['trials'][1]['win_size_mib'], 'window scaling')
    require(r['trials'][0]['xnu_entry'] == r['trials'][1]['xnu_entry'], 'EL1 entry drift across RAM')

    auto = r['psci_autoexit']
    require(
        auto['ram_mib'] == 512 and auto['win_size_mib'] == EXPECTED_WINDOWS[512]
        and auto['shutdown_reason'] == 'guest-shutdown' and auto['shutdown_guest'] is True
        and auto['qemu_exit_code'] == 0 and auto['diskless_checks'] == ['prelaunch']
        and auto['serial'] == r['trials'][0]['serial'],
        'psci autoexit determinism',
    )
    require(sha(REPORT) == REPORT_SHA and r == json.loads(REPORT.read_text()), 'unrecorded evidence')


def boxd(r):
    darwin_rev, darwin_inputs = run.check()
    require(darwin_rev == r['darwin'] and darwin_inputs == r['darwin_inputs'], 'upstream darwin27 drift')
    out = ROOT / 'work' / r['run']
    require(
        sha(out / 'result.json') == REPORT_SHA and (out / 'control.txt').stat().st_size == 0,
        'original evidence',
    )
    loader = (out / 'm10_loader.efi').read_bytes()
    macho = (out / 'dummy_xnu.macho').read_bytes()
    payload = (out / 'payload.bin').read_bytes()
    ramdisk = (out / 'ramdisk.bin').read_bytes()
    m7v.check_efi(loader)
    model.check_macho(macho)
    model.check_payload(payload, macho)
    require(
        ramdisk == model.RAMDISK_BYTES
        and (out / 'payload.inc').read_text() == array('embedded_payload', payload, 'const uint8_t')
        and loader.count(payload) == 1
        and all(sha(out / f) == d for f, d in r['artifacts'].items()),
        'build artifacts mismatch',
    )
    for t in r['trials']:
        path = out / (str(t['ram_mib']) + '.txt')
        parsed = replay(path.read_text(errors='strict'))
        require(
            sha(path) == t['serial'] and parsed['win_size_mib'] == t['win_size_mib']
            and parsed['cntfrq'] == t['cntfrq'] and parsed['pre_ebs'] == t['pre_ebs']
            and parsed['xnu_entry'] == t['xnu_entry'],
            'serial mismatch',
        )
    auto = r['psci_autoexit']
    apath = out / 'psci_autoexit.txt'
    aparsed = replay(apath.read_text(errors='strict'))
    require(
        sha(apath) == auto['serial'] == r['trials'][0]['serial']
        and aparsed['win_size_mib'] == auto['win_size_mib'],
        'autoexit serial mismatch',
    )
    logs = (ROOT / 'logs/m10-01.log').read_text().splitlines()
    want_logs = [
        'M10_TRIAL %d %d %s %s %s %s %s' % (
            t['ram_mib'], t['win_size_mib'],
            t['xnu_entry']['physBase'], t['xnu_entry']['ba_pa'],
            t['xnu_entry']['dt_pa'], t['xnu_entry']['dt_len'], t['serial'],
        )
        for t in r['trials']
    ] + [
        'M10_AUTOEXIT %d %d %s' % (auto['ram_mib'], auto['win_size_mib'], auto['serial']),
        'M10_OK %s %s' % (REPORT_SHA, r['artifacts']['m10_loader.efi']),
    ]
    require([s for s in logs if s.startswith('M10_')] == want_logs, 'incomplete QEMU log')


if __name__ == '__main__':
    report = json.loads(REPORT.read_text())
    verify(report)
    if sys.argv[1:] == ['boxd']:
        boxd(report)
    else:
        require(len(sys.argv) == 1, 'optional boxd only')
    print('M10 verified. Diskless UEFI EBS -> EL1 MMU-off Mach-O64 handoff + PSCI SYSTEM_OFF clean exit.')
