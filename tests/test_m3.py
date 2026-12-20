import json
import unittest
from tools import m3_verify as m
from tools.m3_checked import checked_trace


class TestM3(unittest.TestCase):
    def setUp(self):
        self.data=json.loads(m.RESULT.read_text())

    def test_complete(self):
        m.verify(self.data)

    def test_no_access(self):
        self.data['device_access']=True
        with self.assertRaises(RuntimeError):m.verify(self.data)

    def test_block_after(self):
        self.data['trials'][0]['nodes_after']=['unexpected']
        with self.assertRaises(RuntimeError):m.verify(self.data)

    def test_control_must_not_start(self):
        self.data['control']['markers']=['M2_MU_READY']
        with self.assertRaises(RuntimeError):m.verify(self.data)

    def test_changed_address(self):
        self.data['trials'][1]['guest_base_mib']=self.data['trials'][0]['guest_base_mib']
        with self.assertRaises(RuntimeError):m.verify(self.data)

    def test_graphics_digest(self):
        self.data['trials'][0]['screen']['sha256']=''
        with self.assertRaises(RuntimeError):m.verify(self.data)

    def test_retains_all_checks(self):
        markers=self.data['trials'][0]['markers']
        markers.remove('M3_GUARDS_OK')
        with self.assertRaises(RuntimeError):m.verify(self.data)

    def test_console_escapes(self):
        t=self.data['trials'][0]
        meta='M3_BASE=%016X M3_DESCRIPTORS=%016X'%(t['guest_base_mib']<<20,t['descriptors'])
        line='\x1b[=3h\x1b[=3h'+'\r\n'.join(t['markers'])+'\r\n'+meta
        self.assertEqual(checked_trace(line,512)['markers'],t['markers'])
        for bad in (line+meta,line+'\nM3_ERROR',line.replace('M2_MU_READY',''),
                    line.replace(meta,'M3_BASE=0000000000000001 M3_DESCRIPTORS=0000000000000020')):
            with self.assertRaises(RuntimeError):checked_trace(bad,512)
