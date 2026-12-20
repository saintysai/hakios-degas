import copy
import json
import unittest
from unittest.mock import patch
import zlib

from tools import m6_repo, m9_model as model, m9_repo, m9_verify as v


def sample(init_count=9):
    rows = ['UEFI firmware', '\x1b[2JM9_BEGIN', 'M9_CFG_INIT %016X' % init_count]
    lab_installs = 0
    stale_retired = 0
    for idx, (name, blob) in enumerate(model.expected()):
        rows.append('M9_SCENARIO %016X' % idx)
        rows.append('M9_ARM')
        if name == 'hakios_invalid_dtb':
            rows.append('M9_IGNORED')
        rows.append('M9_CLOSED')
        if name == 'timeout_android':
            rows += [
                'M9_TIMEOUT',
                'M9_ANDROID_CALL %016X' % idx,
                'M5_PREVIEW_%d' % idx,
                'M9_ANDROID_RC %016X' % model.EFI_SUCCESS,
            ]
        elif name == 'hakios_invalid_dtb':
            rows += [
                'M9_H_KEY',
                'M9_DTB_BLOCKED %016X %016X' % (1, 0),
            ]
        elif name == 'hakios_abort_fallback':
            lab_installs += 1
            stale_retired += 1
            rows += [
                'M9_H_KEY',
                'M9_LAB_INSTALLED %016X %016X' % (lab_installs, init_count + 1),
                'M8_RX %016X %016X' % (len(blob), zlib.crc32(blob)),
                'M8_RX_ABORT',
                'M9_HAKIOS_RC %016X' % model.EFI_ABORTED,
                'M9_LAB_CLEANED %016X %016X' % (stale_retired, init_count),
                'M9_FALLBACK %016X' % idx,
                'M5_PREVIEW_%d' % idx,
                'M9_ANDROID_RC %016X' % model.EFI_SUCCESS,
            ]
        elif name == 'hakios_retry_success':
            lab_installs += 1
            stale_retired += 1
            rows += [
                'M9_H_KEY',
                'M9_LAB_INSTALLED %016X %016X' % (lab_installs, init_count + 1),
                'M8_RX %016X %016X' % (len(blob), zlib.crc32(blob)),
                'M9_HAKIOS_RC %016X' % model.EFI_SUCCESS,
                'M9_LAB_CLEANED %016X %016X' % (stale_retired, init_count),
            ]
        elif name == 'manual_android':
            rows += [
                'M9_A_KEY',
                'M9_ANDROID_CALL %016X' % idx,
                'M5_PREVIEW_%d' % idx,
                'M9_ANDROID_RC %016X' % model.EFI_SUCCESS,
            ]
        elif name == 'double_fault_guard':
            lab_installs += 1
            stale_retired += 1
            rows += [
                'M9_H_KEY',
                'M9_LAB_INSTALLED %016X %016X' % (lab_installs, init_count + 1),
                'M8_RX %016X %016X' % (len(blob), zlib.crc32(blob)),
                'M8_RX_ABORT',
                'M9_HAKIOS_RC %016X' % model.EFI_ABORTED,
                'M9_LAB_CLEANED %016X %016X' % (stale_retired, init_count),
                'M9_FALLBACK %016X' % idx,
                'M9_ANDROID_RC %016X' % model.EFI_INVALID_PARAMETER,
                'M9_DOUBLE_FAULT %016X %016X' % (idx, init_count),
            ]
        rows += [
            'M9_CLEAN %016X %016X' % (idx, init_count),
            'M9_HOLD',
            'M9_BLOCKED',
        ]
        if name == 'double_fault_guard':
            rows += [
                'M9_EXPLICIT',
                'M5_PREVIEW_%d' % idx,
                'M9_ANDROID_RC %016X' % model.EFI_SUCCESS,
                'M9_RECOVERY_CLEAN %016X %016X' % (idx, init_count),
                'M9_RECOVERED',
            ]
        rows.append('M9_MENU_RETURN')
    rows.append('M9_SUMMARY %016X %016X' % (stale_retired, init_count))
    rows.append('M9_PASS')
    return '\r\n'.join(rows + [''])


class M9(unittest.TestCase):
    def setUp(self):
        self.r = json.loads(v.REPORT.read_text())

    def test_both_trials_match_oracle(self):
        v.verify(self.r)
        parsed = v.replay(sample(9))
        self.assertEqual(parsed['init_count'], 9)
        self.assertEqual(parsed['lab_installs'], 3)
        self.assertEqual(parsed['stale_retired'], 3)
        self.assertEqual(len(parsed['scenarios']), 6)
        for t in self.r['trials']:
            self.assertEqual(t['scenarios'], parsed['scenarios'])

    def test_bad_trace_rejected(self):
        raw = sample(9)
        lines = raw.splitlines()
        rx = next(x for x in lines if x.startswith('M8_RX '))
        cleaned = next(x for x in lines if x.startswith('M9_LAB_CLEANED '))
        for a, b in [
            ('M9_TIMEOUT', 'M9_A_KEY'),
            ('M9_IGNORED', ''),
            ('M9_DTB_BLOCKED 0000000000000001 0000000000000000', 'M9_DTB_BLOCKED 0000000000000001 0000000000000001'),
            ('M9_LAB_INSTALLED 0000000000000001 000000000000000A', 'M9_LAB_INSTALLED 0000000000000001 000000000000000B'),
            (rx, ''),
            (rx, rx + '0'),
            ('M8_RX_ABORT', ''),
            (cleaned, 'M9_LAB_CLEANED 0000000000000001 000000000000000A'),
            ('M9_FALLBACK 0000000000000002', ''),
            ('M9_DOUBLE_FAULT 0000000000000005 0000000000000009', ''),
            ('M9_EXPLICIT', ''),
            ('M9_RECOVERED', ''),
            ('M5_PREVIEW_0', 'M5_PREVIEW_1'),
            ('M9_SUMMARY 0000000000000003 0000000000000009', 'M9_SUMMARY 0000000000000002 0000000000000009'),
            ('M9_PASS', 'M9_FAIL'),
            ('M9_BEGIN', 'M9_FAIL\r\nM9_BEGIN'),
        ]:
            with self.subTest(a=a, b=b), self.assertRaises(RuntimeError):
                v.replay(raw.replace(a, b, 1))

    def test_timing_guards(self):
        good_delay = [1995, 244, 27, 27, 27, 21]
        good_holds = [11, 10, 2312, 21, 10, 2321]
        model.timing(good_delay, good_holds)
        for bad_delay, bad_holds in [
            ([1200, 244, 27, 27, 27, 21], good_holds),
            ([4600, 244, 27, 27, 27, 21], good_holds),
            ([1995, 1950, 27, 27, 27, 21], good_holds),
            (good_delay, [11, 10, 1500, 21, 10, 2321]),
            (good_delay, [11, 10, 2312, 21, 10, 1500]),
            (good_delay, [11, 10, 2312, 21, 10]),
        ]:
            with self.subTest(d=bad_delay, h=bad_holds), self.assertRaises(RuntimeError):
                model.timing(bad_delay, bad_holds)

    def test_no_guest_hardware_claims(self):
        for k in v.OFF:
            with self.subTest(k=k), self.assertRaises(RuntimeError):
                v.verify({**self.r, k: True})

    def test_changed_evidence_rejected(self):
        for kind in (
            'control', 'artifacts', 'sources', 'serial', 'frame', 'trial',
            'scope', 'checks', 'tables', 'installs', 'stale', 'guid',
            'preview', 'consumer', 'delay', 'hold',
        ):
            r = copy.deepcopy(self.r)
            t = r['trials'][1]
            if kind == 'control':
                r['control']['nodes'] = []
            elif kind in ('artifacts', 'sources'):
                r[kind].popitem()
            elif kind == 'trial':
                t['scenarios']['hakios_invalid_dtb'] = 'hakios_dtb_rx_ok'
            elif kind == 'frame':
                t['frame'] = r['trials'][0]['frame']
            elif kind == 'scope':
                r['board'] = 'degas'
            elif kind == 'serial':
                t['serial'] = '0' * 64
            elif kind == 'tables':
                t['init_table_entries'] = 10
            elif kind == 'installs':
                t['lab_installs'] = 2
            elif kind == 'stale':
                t['stale_retired'] = 2
            elif kind == 'guid':
                r['lab_guid'] = 'b1b621d5-f19c-41a5-830b-d9152c69aae0'
            elif kind == 'preview':
                r['preview'] = '0' * 64
            elif kind == 'consumer':
                r['consumer'] = '0' * 64
            elif kind == 'delay':
                t['elapsed_ms'][0] = 500
            elif kind == 'hold':
                t['hold_ms'][2] = 500
            else:
                t['diskless_checks'].pop()
            with self.subTest(kind=kind), self.assertRaises(RuntimeError):
                v.verify(r)

    def test_repo_scope(self):
        with patch.multiple(m6_repo, TEXT=m9_repo.TEXT, PNG=m9_repo.PNG):
            for path in ('reports/m9-chooser.png', 'experiments/m9/chooser.c', 'HANDOFF-20261215-M9.md'):
                self.assertTrue(m6_repo.permitted(path))
            for path in ('reports/m9-extra.png', 'work/m9-run-01/chooser.efi', 'private/foo'):
                self.assertFalse(m6_repo.permitted(path))
        self.assertFalse(m6_repo.permitted('reports/m9-chooser.png'))
