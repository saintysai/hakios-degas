import json
import unittest
from tools import m4_verify as v, m4_model as model, m4_mapping as pe, m4_ufs as ufs


class M4(unittest.TestCase):
    def setUp(self):
        self.r=json.loads(v.REPORT.read_text())
        self.t=self.r['trials'][0]

    def test_reports(self):
        v.verify(self.r)

    def test_menu(self):
        for name in ('M4_KEY_DENIED','M4_ANDROID_BLOCKED','M4_BACK','M4_LAB_ONLY','M4_RELEASED'):
            with self.subTest(name=name), self.assertRaises(RuntimeError):
                v.trial(dict(self.t,markers=[x for x in self.t['markers'] if x!=name]))

    def test_device_flags(self):
        for key in ('device_access','boot_ready','xnu_executed','android_executed','full_mu_firmware'):
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                v.verify({**self.r,key:True})

    def test_control(self):
        with self.assertRaises(RuntimeError):
            v.verify(dict(self.r,control=dict(self.r['control'],markers=['M4_MENU_READY'])))
        for key in ('nodes_before','nodes_after'):
            with self.assertRaises(RuntimeError):
                v.trial({**self.t,key:['dummy']})

    def test_bounds(self):
        for addr in (0,1,model.ALIGN-1,(1<<64)-model.ALIGN):
            with self.assertRaises(RuntimeError):
                model.model(addr)
        for mib in (self.t['occupied_mib'],self.t['original_mib'],2048):
            with self.assertRaises(RuntimeError):
                v.trial(dict(self.t,selected_mib=mib,**model.model(mib*model.MIB)))

    def test_layout(self):
        for key in ('args_page_crc','tree_crc','layout_crc','tree_bytes','layout_bytes'):
            with self.assertRaises(RuntimeError):
                v.trial({**self.t,key:self.t[key]^1})

    def test_serial(self):
        t=self.t
        nums=[t['original_mib']*model.MIB,t['selected_mib']*model.MIB,model.BUSY_STATUS,
              t['tree_bytes'],t['tree_crc'],t['args_page_crc'],t['layout_crc']]
        def stream(values):
            return '\n'.join(t['markers']).replace('M4_TRACE','M4_TRACE'+''.join(' %016X'%n for n in values))
        self.assertEqual(model.verify_trace(stream(nums),512),{k:x for k,x in t.items() if k!='frames'})
        for idx in range(7):
            changed=nums.copy()
            changed[idx]^=1
            with self.assertRaises(RuntimeError):
                model.verify_trace(stream(changed),512)

    def test_pe_disjoint(self):
        p=json.loads(v.PE.read_text())
        m=p['mapping']
        for changes in (dict(destination=m['source']&~65535),dict(source_crc='00000000'),
                        dict(destination=m['destination']+4096),dict(zero_fill_bytes=0)):
            with self.assertRaises(RuntimeError):
                v.check_pe(dict(p,mapping={**m,**changes}))
        with self.assertRaises(RuntimeError):
            v.check_pe(dict(p,started_image=True))
        self.assertNotIn('->StartImage(',pe.SOURCE.read_text())

    def test_archive(self):
        r=json.loads(ufs.REPORT.read_text())
        self.assertEqual(pe.FULL-pe.RAW,669184)
        self.assertLess(pe.RAW,pe.STAGE)
        self.assertGreater(pe.FULL,pe.STAGE)
        with self.assertRaises(RuntimeError):
            ufs.verify(dict(r,efi_default_crc_matches=True))
        with self.assertRaises(RuntimeError):
            ufs.compare(dict(r['stock'],pe_size=pe.RAW))
