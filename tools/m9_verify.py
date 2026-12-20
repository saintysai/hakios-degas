"""Replay M9's diskless interactive boot picker and CFG table DTB handoff evidence."""
import json
import re
import struct
import sys
import zlib
from tools import m7_verify as m7v, m8_verify as prev, m9_lab as run, m9_model as model
from tools.m2_lab import ROOT, require, sha, array

REPORT = ROOT / 'reports/m9-qemu.json'
FRAME = ROOT / 'reports/m9-chooser.png'
REPORT_SHA = '2787d2043a7582131c6f0d91355ee00605431126a2369ebedba678d939946f75'
FRAME_SHA = '651cec0e964a757fa11c4b43e8d4fb23dbf4783c3d8d220d5280bd1b23219828'
ARTIFACTS = {
    'chooser.efi': '8c45770ca0e48998f3df6192d23221c68ba427fd5865eb42f4050a581d0b30a6',
}
PREVIEW_SHA = 'fe84df5fda01c3a1e8099cb6b801cf415ad33aff1b3bd23f7e8f67b4e85e39d0'
LAB_GUID = prev.LAB_GUID
OFF = prev.OFF
STOPS = model.STOPS
SCENARIO_OUTCOMES = {
    'timeout_android': 'android_preview_returned',
    'hakios_invalid_dtb': 'blocked_preinstall',
    'hakios_abort_fallback': 'aborted_and_fallback_ok',
    'hakios_retry_success': 'hakios_dtb_rx_ok',
    'manual_android': 'manual_android_ok',
    'double_fault_guard': 'double_fault_recovered',
}


def replay(raw):
    return model.check(raw)


def verify(r):
    old = json.loads(prev.REPORT.read_text())
    prev.verify(old)
    require(
        r['run'] == 'm9-run-01' and r['board'] == 'QEMU virt'
        and r['firmware'] == old['firmware'] and r['lab_guid'] == LAB_GUID
        and r['libfdt'] == old['libfdt']
        and r['preview'] == PREVIEW_SHA
        and r['consumer'] == old['artifacts']['consumer.efi']
        and all(r[k] is False for k in OFF),
        'guest scope',
    )
    require(
        r['control'] == dict(decision='denied_before_cpu', nodes=['null-co'], markers=[]),
        'storage guard',
    )
    require(
        r['artifacts'] == ARTIFACTS
        and r['sources'] == {str(p.relative_to(ROOT)): sha(p) for p in run.SOURCES},
        'input drift',
    )
    require([t['ram_mib'] for t in r['trials']] == [512, 768], 'RAM sizes')
    require(
        sha(FRAME) == FRAME_SHA
        and struct.unpack_from('>II', FRAME.read_bytes(), 16) == (800, 600),
        'unexpected frame',
    )
    serials = set()
    for t in r['trials']:
        frame = dict(size=[800, 600], sha256=FRAME_SHA) if t['ram_mib'] == 512 else None
        require(
            t['init_table_entries'] == 9 and t['lab_installs'] == 3 and t['stale_retired'] == 3
            and list(t['scenarios'].items()) == list(SCENARIO_OUTCOMES.items())
            and t['frame'] == frame and t['diskless_checks'] == STOPS
            and re.fullmatch('[0-9a-f]{64}', t['serial']),
            'trial record',
        )
        model.timing(t['elapsed_ms'], t['hold_ms'])
        serials.add(t['serial'])
    require(len(serials) == 1, 'non-deterministic serial across RAM sizes')
    require(sha(REPORT) == REPORT_SHA and r == json.loads(REPORT.read_text()), 'unrecorded evidence')


def boxd(r):
    run.check()
    out = ROOT / 'work' / r['run']
    require(
        sha(out / 'result.json') == REPORT_SHA and sha(out / 'chooser.png') == FRAME_SHA
        and (out / 'control.txt').stat().st_size == 0,
        'original evidence',
    )
    chooser = (out / 'chooser.efi').read_bytes()
    preview = (run.M5_CACHE / 'preview.efi').read_bytes()
    consumer = (run.M8_CACHE / 'consumer.efi').read_bytes()
    m7v.check_efi(chooser)
    m7v.check_efi(preview)
    m7v.check_efi(consumer)
    want_prev = '#define PREVIEW_CRC 0x%08xu\n' % zlib.crc32(preview) + array('preview_image', preview, 'const UINT8')
    want_rx = '#define RECEIVER_CRC 0x%08xu\n' % zlib.crc32(consumer) + array('receiver', consumer, 'const UINT8')
    require(
        (run.M5_CACHE / 'preview.inc').read_text() == want_prev
        and (run.M8_CACHE / 'child.inc').read_text() == want_rx
        and chooser.count(preview) == 1 and chooser.count(consumer) == 1
        and sha(out / 'chooser.efi') == r['artifacts']['chooser.efi']
        and sha(run.M5_CACHE / 'preview.efi') == r['preview']
        and sha(run.M8_CACHE / 'consumer.efi') == r['consumer'],
        'embedded children',
    )
    for t in r['trials']:
        path = out / (str(t['ram_mib']) + '.txt')
        parsed = replay(path.read_text())
        require(
            sha(path) == t['serial'] and parsed['scenarios'] == t['scenarios']
            and parsed['init_count'] == t['init_table_entries']
            and parsed['lab_installs'] == t['lab_installs']
            and parsed['stale_retired'] == t['stale_retired'],
            'serial mismatch',
        )
    logs = (ROOT / 'logs/m9-01.log').read_text().splitlines()
    want_logs = [
        'M9_TRIAL %d %d %d %d %d %s %s' % (
            t['ram_mib'], len(t['scenarios']), t['init_table_entries'],
            t['lab_installs'], t['stale_retired'], t['elapsed_ms'], t['hold_ms'],
        )
        for t in r['trials']
    ] + ['M9_OK ' + REPORT_SHA + ' ' + FRAME_SHA]
    require([s for s in logs if s.startswith('M9_')] == want_logs, 'incomplete QEMU log')


if __name__ == '__main__':
    report = json.loads(REPORT.read_text())
    verify(report)
    if sys.argv[1:] == ['boxd']:
        boxd(report)
    else:
        require(len(sys.argv) == 1, 'optional boxd only')
    print('M9 verified. 6 boot-picker & CFG-table paths per RAM size, 9 firmware tables preserved, 0 stale leaks.')
