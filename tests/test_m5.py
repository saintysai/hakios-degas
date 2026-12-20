import unittest
import json
from tools import m5_verify as v, m5_trace as trace, m5_policy as policy
from tools.m4_model import BUSY_STATUS,MIB


def fixture(t):
    # Independent serial transcript assembled from the retained outcomes.
    logs=['M5_READY','M5_DENIED','M5_PREVIEW_0','M5_PREVIEW_RETURN','M5_MANUAL','M5_DENIED','M5_BACK']
    for i,rc in enumerate([27,4,33,1,21,0],1):
        logs.append('M5_TRY %016X'%i)
        if i==5:
            logs.extend(['M4_ERROR=0000000000000009','M5_PAGES %016X %016X'%(t['pages_claimed'],t['pages_released'])])
        if i==6:
            words=[t['initial_mib']*MIB,t['retry_mib']*MIB,BUSY_STATUS,t['tree_bytes'],
                   t['tree_crc'],t['args_page_crc'],t['layout_crc']]
            logs.extend(['M4_TRACE'+''.join(' %016X'%x for x in words),
                         'M4_FRAGMENTED M4_BUSY_DENIED M4_LAYOUT_OK M4_RELEASED',
                         'M2_XNUP_OK M2_MACH_LAYOUT_OK M2_TREE_MATCH'])
        logs.extend(['M5_STATUS %016X'%((1<<63)|rc if rc else 0),'M5_CLEAN'])
        if i!=6:
            logs.extend(['M5_PREVIEW_'+str(i),'M5_PREVIEW_RETURN','M5_RECOVERED','M5_DENIED','M5_BACK'])
    return '\x1b[0m'+'\r\n'.join(logs+['M5_PASS',''])


class Recovery(unittest.TestCase):
    def setUp(self):
        self.r=json.loads(v.REPORT.read_text())
        self.t=self.r['trials'][0]
        self.s=fixture(self.t)

    def test_retained(self):
        v.verify(self.r)
        for t in self.r['trials']:
            self.assertEqual(trace.verify(fixture(t),t['ram_mib']),
                             {k:x for k,x in t.items() if k not in ('frames','diskless_checks')})

    def test_each_preview_required(self):
        for i in range(6):
            with self.subTest(i=i), self.assertRaises(RuntimeError):
                trace.verify(self.s.replace('M5_PREVIEW_'+str(i),'M5_PREVIEW_9'),512)

    def test_preview_order_and_handles(self):
        for k in ['M5_READY','M5_DENIED','M5_CLEAN','M5_BACK','M5_PREVIEW_RETURN','M5_PASS','M4_RELEASED']:
            with self.subTest(k=k),self.assertRaises(RuntimeError):
                trace.verify(self.s.replace(k,'',1),512)

    def test_no_unexpected_errors(self):
        for a,b in [('M4_ERROR=0000000000000009','M4_ERROR=0000000000000008'),
                    ('8000000000000015','8000000000000009'),('M5_PASS','M5_FAILED M5_PASS'),
                    ('M5_TRY 0000000000000003','M5_TRY 0000000000000004')]:
            with self.assertRaises(RuntimeError):
                trace.verify(self.s.replace(a,b),512)

    def test_pages_and_relocation(self):
        for k,x in [('pages_released',3),('retry_mib',self.t['initial_mib']),
                    ('initial_mib',1023),('retry_mib',4096),('layout_crc',0),('args_page_crc',0)]:
            with self.subTest(k=k),self.assertRaises(RuntimeError):
                trace.verify(fixture({**self.t,k:x}),512)

    def test_no_release_with_storage(self):
        self.t['diskless_checks'].remove('retry')
        with self.assertRaises(RuntimeError):
            v.verify(self.r)
        self.t['diskless_checks']=v.STOPS.copy()
        self.r['control']['markers']=['M5_READY']
        with self.assertRaises(RuntimeError):
            v.verify(self.r)

    def test_offline_only(self):
        for k in ['boot_ready','device_access','xnu_executed','android_executed','full_mu_firmware']:
            with self.assertRaises(RuntimeError):
                v.verify({**self.r,k:True})
        for p in v.lab.SOURCES:
            if p.suffix in ('.h','.c'):
                for call in ['ExitBootServices(','SetVariable(','ResetSystem(','WriteBlocks(','ReadBlocks(']:
                    self.assertNotIn(call,p.read_text())

    def test_view_recovery(self):
        r=json.loads(v.VIEW.read_text())
        for k,x in [('retry','failed'),('cases',r['cases'][:-1]),('header',''),('device_access',True)]:
            with self.assertRaises(RuntimeError):
                v.check_view({**r,k:x})
        text=''.join('VIEW %d %d\n'%(i,c) for i,c in enumerate(policy.CODES))+'VIEW 0 0\nVIEW_RETRY_OK\n'
        policy.verify_log(text)
        for k in ('VIEW 5 6','VIEW 16 1','VIEW_RETRY_OK'):
            with self.assertRaises(RuntimeError):
                policy.verify_log(text.replace(k,'fail'))

    def test_lk_provenance(self):
        a=json.loads(policy.STATIC.read_text())
        for k,x in [('same_lk_component',True),('temporary_entry','verified'),('live_lk','OS306')]:
            with self.assertRaises(RuntimeError):
                policy.verify_archive({**a,k:x})
