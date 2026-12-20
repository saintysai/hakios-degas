"""Replay M8's diskless EFI configuration table DTB handoff evidence. No guest or device is started."""
from hashlib import sha256
import json
import re
import struct
import sys
import zlib
from tools import m7_verify as prev, m8_lab as run, m8_model as model
from tools.m2_lab import ROOT, require, sha, array

REPORT = ROOT / 'reports/m8-qemu.json'
FRAME = ROOT / 'reports/m8-cfgtable.png'
REPORT_SHA = '6182e0c46c9f7f2de9e52d9359c427dec0f93cad2eff37b1c9261809bf4b962f'
FRAME_SHA = '76027e44f303031b146722b43ef9578f1066704ee1699f0b98895f69d47b8ece'
ARTIFACTS = {
    'parent.efi': '65a610a3ea2f36306e4dbeb78218b8c620e2ca08ccc491fa5e1a443a4dea2f03',
    'consumer.efi': '5f08f6b7321b65c2f9e1e7ef54443faab7e329039ce877fd2fffe0f9ea323cc9',
    'child.inc': '14b38a84e9dff22d304ce2a16e69806965d206fcb76716a846c23213abab6e29',
}
LAB_GUID = '8b4c9d21-7e42-4a19-913e-5c8420d81a08'
OFF = prev.OFF
STOPS = ['prelaunch', 'midpoint_marker', 'completion']


def replay(raw):
    return model.check(raw)


def verify(r):
    old = json.loads(prev.REPORT.read_text())
    prev.verify(old)
    require(
        r['run'] == 'm8-run-02' and r['board'] == 'QEMU virt'
        and r['firmware'] == old['firmware'] and r['lab_guid'] == LAB_GUID
        and all(r[k] is False for k in OFF),
        'guest scope',
    )
    require(
        r['control'] == dict(decision='denied_before_cpu', nodes=['null-co'], markers=[]),
        'storage guard',
    )
    require(
        r['libfdt'] == run.m7.PIN and r['artifacts'] == ARTIFACTS
        and set(r['library']) == set(run.m7.INPUTS)
        and r['sources'] == {str(p.relative_to(ROOT)): sha(p) for p in run.SOURCES},
        'input drift',
    )
    require([t['ram_mib'] for t in r['trials']] == [512, 768], 'RAM sizes')
    want_cases = {name: outcome for name, _, outcome, _ in model.expected()}
    require(
        sha(FRAME) == FRAME_SHA
        and struct.unpack_from('>II', FRAME.read_bytes(), 16) == (800, 600),
        'unexpected frame',
    )
    for t in r['trials']:
        frame = dict(size=[800, 600], sha256=FRAME_SHA) if t['ram_mib'] == 512 else None
        require(
            t['init_table_entries'] == 9 and t['stale_retired'] == 7
            and list(t['cases'].items()) == list(want_cases.items())
            and t['frame'] == frame and t['diskless_checks'] == STOPS
            and re.fullmatch('[0-9a-f]{64}', t['serial']),
            'trial record',
        )
    require(sha(REPORT) == REPORT_SHA and r == json.loads(REPORT.read_text()), 'unrecorded evidence')


def boxd(r):
    run.check()
    out = ROOT / 'work' / r['run']
    require(
        sha(out / 'result.json') == REPORT_SHA and sha(out / 'cfgtable.png') == FRAME_SHA
        and (out / 'control.txt').stat().st_size == 0,
        'original evidence',
    )
    require(
        {f: sha256(data).hexdigest() for f, data in run.m7.sources().items()} == r['library'],
        'library sources',
    )
    parent = (out / 'parent.efi').read_bytes()
    child = (out / 'consumer.efi').read_bytes()
    prev.check_efi(parent)
    prev.check_efi(child)
    include = '#define RECEIVER_CRC 0x%08xu\n' % zlib.crc32(child) + array('receiver', child, 'const UINT8')
    require(
        (out / 'child.inc').read_text() == include and parent.count(child) == 1
        and sha(out / 'parent.efi') == r['artifacts']['parent.efi']
        and sha(out / 'consumer.efi') == r['artifacts']['consumer.efi'],
        'embedded receiver',
    )
    for t in r['trials']:
        path = out / (str(t['ram_mib']) + '.txt')
        parsed = replay(path.read_text())
        require(
            sha(path) == t['serial'] and parsed['cases'] == t['cases']
            and parsed['init_count'] == t['init_table_entries']
            and parsed['stale_retired'] == t['stale_retired'],
            'serial mismatch',
        )
    logs = (ROOT / 'logs/m8-02.log').read_text().splitlines()
    require(
        [s for s in logs if s.startswith('M8_')] == [
            'M8_TRIAL 512 12 9 7',
            'M8_TRIAL 768 12 9 7',
            'M8_OK ' + REPORT_SHA + ' ' + FRAME_SHA,
        ],
        'incomplete QEMU log',
    )


if __name__ == '__main__':
    report = json.loads(REPORT.read_text())
    verify(report)
    if sys.argv[1:] == ['boxd']:
        boxd(report)
    else:
        require(len(sys.argv) == 1, 'optional boxd only')
    print('M8 verified. 12 configuration-table lifecycle cases per RAM size, 9 firmware tables preserved, 0 stale leaks.')
