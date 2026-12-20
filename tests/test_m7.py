import copy
import json
import struct
import unittest
from unittest.mock import patch
import zlib

from tools import m6_dtb as dt, m6_repo, m7_repo, m7_verify as v
from tools.inspect_degas import nodes


def sample():
    rows=['UEFI firmware','\x1b[2JM7_BEGIN']
    fixtures=dt.fixtures()
    data=[(b,c) for _,b,c in fixtures]
    data.extend((fixtures[1][1],c) for c in [4,5,4,4,5,5,5,5,0,0])
    calls=0
    for index,(blob,status) in enumerate(data):
        rows.append('M7_CASE %016X'%index)
        if index==45:
            rows.append('M7_SOURCE_DETACHED')
        if not status:
            calls+=1
            rows.append('M7_RX %016X %016X'%(len(blob),zlib.crc32(blob)))
        rows.append('M7_RESULT %016X %016X'%(status,calls))
        if index==36:
            rows.append('M7_BASELINE')
    return '\r\n'.join(rows+['M7_COMPLETE',''])


class M7(unittest.TestCase):
    def setUp(self):
        self.r=json.loads(v.REPORT.read_text())

    def test_both_trials_match_previous_host_cases(self):
        v.verify(self.r)
        expected=v.replay(sample())
        self.assertEqual(len(expected),47)
        for t in self.r['trials']:
            self.assertEqual(t['cases'],expected)

    def test_equal_length_valid_substitute(self):
        original,other=(dt.fixtures()[i][1] for i in (1,4))
        self.assertEqual(len(original),len(other))
        self.assertNotEqual(zlib.crc32(original),zlib.crc32(other))
        p,q=(nodes(data)['/chosen'] for data in (original,other))
        self.assertEqual([k for k in p if p[k]!=q[k]],['linux,initrd-end'])
        before='M7_RX %016X %016X'%(len(original),zlib.crc32(original))
        after='M7_RX %016X %016X'%(len(other),zlib.crc32(other))
        prefix,suffix=sample().split('M7_SOURCE_DETACHED')
        self.assertIn(before,suffix)
        with self.assertRaises(RuntimeError):
            v.replay(prefix+'M7_SOURCE_DETACHED'+suffix.replace(before,after,1))

    def test_valid_tag_substitute(self):
        original=dt.fixtures()[5][1]
        changed=original.replace(b'test\0',b'best\0',1)
        self.assertNotEqual(original,changed)
        a,b=(nodes(data)['/chosen'] for data in (original,changed))
        self.assertEqual([a[k] for k in dt.FIELDS],[b[k] for k in dt.FIELDS])
        self.assertEqual(b['lab-tag'],b'best\0')
        self.assertEqual(self.r['trials'][0]['cases']['other_property'],5)

    def test_bad_trace(self):
        raw=sample()
        lines=raw.splitlines()
        rx=next(x for x in lines if x.startswith('M7_RX'))
        denied=next(x for x in lines if x.startswith('M7_RESULT 0000000000000005'))
        for a,b in [(rx,''),(rx,rx+'0'),(denied,rx),(denied,rx+'\n'+denied),
                    (denied,denied[:-1]+'7'),('M7_COMPLETE','M7_FAIL'),
                    ('M7_SOURCE_DETACHED',''),('M7_BASELINE','M7_CASE'),
                    ('M7_BEGIN','M7_FAIL\nM7_BEGIN'),('M7_COMPLETE','M7_COMPLETE\nM7_RX')]:
            with self.subTest(a=a,b=b),self.assertRaises(RuntimeError):
                v.replay(raw.replace(a,b,1))

    def test_no_guest_hardware_claims(self):
        for k in v.OFF:
            with self.subTest(k=k),self.assertRaises(RuntimeError):
                v.verify({**self.r,k:True})

    def test_changed_evidence(self):
        for kind in ('control','library','artifacts','sources','serial','frame','trial','scope','checks'):
            r=copy.deepcopy(self.r)
            t=r['trials'][1]
            if kind=='control':
                r['control']['nodes']=[]
            elif kind in ('library','artifacts','sources'):
                r[kind].popitem()
            elif kind=='trial':
                t['cases']['valid_ramdisk']=0
            elif kind=='frame':
                t['frame']=r['trials'][0]['frame']
            elif kind=='scope':
                r['board']='degas'
            elif kind=='serial':
                t['serial']='0'*64
            else:
                t['diskless_checks'].pop()
            with self.subTest(kind=kind),self.assertRaises(RuntimeError):
                v.verify(r)

    def test_efi_type(self):
        image=bytearray(256)
        image[:2]=b'MZ'
        struct.pack_into('<I',image,60,64)
        image[64:70]=b'PE\0\0\x64\xaa'
        struct.pack_into('<H',image,88,0x20b)
        struct.pack_into('<H',image,156,10)
        v.check_efi(image)
        for offset in (0,60,64,68,88,156):
            bad=image.copy()
            bad[offset]^=1
            with self.subTest(offset=offset),self.assertRaises(RuntimeError):
                v.check_efi(bad)

    def test_repo_scope(self):
        with patch.multiple(m6_repo,TEXT=m7_repo.TEXT,PNG=m7_repo.PNG):
            for path in ('reports/m7-handoff.png','experiments/m7/consumer.c','HANDOFF-20261215-M7.md'):
                self.assertTrue(m6_repo.permitted(path))
            for path in ('reports/m7-extra.png','work/firmware.efi','private/foo','experiments/m7/tree.dtb'):
                self.assertFalse(m6_repo.permitted(path))
        self.assertFalse(m6_repo.permitted('reports/m7-handoff.png'))
