import copy
import json
import unittest
from unittest.mock import patch
import zlib

from tools import m6_repo, m8_model as model, m8_repo, m8_verify as v


def sample(init_count=9):
    rows = ['UEFI firmware', '\x1b[2JM8_BEGIN', 'M8_CFG_INIT %016X' % init_count]
    for idx, (_, blob, outcome, kind) in enumerate(model.expected()):
        rows.append('M8_CASE %016X' % idx)
        if kind == 'replace':
            rows.append('M8_REPLACED')
            rows.append('M8_RX %016X %016X' % (len(blob), zlib.crc32(blob)))
        elif kind == 'rx':
            rows.append('M8_RX %016X %016X' % (len(blob), zlib.crc32(blob)))
        elif kind == 'abort':
            rows.append('M8_RX %016X %016X' % (len(blob), zlib.crc32(blob)))
            rows.append('M8_RX_ABORT')
        elif kind == 'miss':
            rows.append('M8_RX_MISS')
        rows.append('M8_RESULT %016X %016X' % (outcome, init_count))
        if idx == 5:
            rows.append('M8_MIDPOINT')
    rows.append('M8_STALE_CLEAN %016X %016X' % (7, init_count))
    rows.append('M8_COMPLETE')
    return '\r\n'.join(rows + [''])


class M8(unittest.TestCase):
    def setUp(self):
        self.r = json.loads(v.REPORT.read_text())

    def test_both_trials_match_oracle(self):
        v.verify(self.r)
        parsed = v.replay(sample(9))
        self.assertEqual(parsed['init_count'], 9)
        self.assertEqual(parsed['stale_retired'], 7)
        self.assertEqual(len(parsed['cases']), 12)
        for t in self.r['trials']:
            self.assertEqual(t['cases'], parsed['cases'])

    def test_bad_trace_rejected(self):
        raw = sample(9)
        lines = raw.splitlines()
        rx = next(x for x in lines if x.startswith('M8_RX '))
        miss = next(x for x in lines if x == 'M8_RX_MISS')
        res = next(x for x in lines if x.startswith('M8_RESULT 0000000000000000'))
        for a, b in [
            (rx, ''),
            (rx, rx + '0'),
            (miss, ''),
            ('M8_RX_ABORT', ''),
            ('M8_REPLACED', ''),
            ('M8_MIDPOINT', ''),
            ('M8_STALE_CLEAN 0000000000000007 0000000000000009', 'M8_STALE_CLEAN 0000000000000006 0000000000000009'),
            (res, 'M8_RESULT 0000000000000000 000000000000000A'),
            ('M8_COMPLETE', 'M8_FAIL'),
            ('M8_BEGIN', 'M8_FAIL\r\nM8_BEGIN'),
        ]:
            with self.subTest(a=a, b=b), self.assertRaises(RuntimeError):
                v.replay(raw.replace(a, b, 1))

    def test_no_guest_hardware_claims(self):
        for k in v.OFF:
            with self.subTest(k=k), self.assertRaises(RuntimeError):
                v.verify({**self.r, k: True})

    def test_changed_evidence_rejected(self):
        for kind in ('control', 'library', 'artifacts', 'sources', 'serial', 'frame', 'trial', 'scope', 'checks', 'tables', 'guid'):
            r = copy.deepcopy(self.r)
            t = r['trials'][1]
            if kind == 'control':
                r['control']['nodes'] = []
            elif kind in ('library', 'artifacts', 'sources'):
                r[kind].popitem()
            elif kind == 'trial':
                t['cases']['receiver_abort_recovers'] = 0
            elif kind == 'frame':
                t['frame'] = r['trials'][0]['frame']
            elif kind == 'scope':
                r['board'] = 'degas'
            elif kind == 'serial':
                t['serial'] = '0' * 64
            elif kind == 'tables':
                t['init_table_entries'] = 10
            elif kind == 'guid':
                r['lab_guid'] = 'b1b621d5-f19c-41a5-830b-d9152c69aae0'
            else:
                t['diskless_checks'].pop()
            with self.subTest(kind=kind), self.assertRaises(RuntimeError):
                v.verify(r)

    def test_repo_scope(self):
        with patch.multiple(m6_repo, TEXT=m8_repo.TEXT, PNG=m8_repo.PNG):
            for path in ('reports/m8-cfgtable.png', 'experiments/m8/parent.c', 'experiments/m8/m8_guid.h', 'HANDOFF-20261215-M8.md'):
                self.assertTrue(m6_repo.permitted(path))
            for path in ('reports/m8-extra.png', 'work/m8-run-02/parent.efi', 'private/foo'):
                self.assertFalse(m6_repo.permitted(path))
        self.assertFalse(m6_repo.permitted('reports/m8-cfgtable.png'))
