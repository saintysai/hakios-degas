import json
import unittest
from tools import m6_repo as repo,m6_verify as v,m6_trace as trace,m6_silent as silent,m6_dtb as dt
from tools.inspect_degas import nodes


def sample():
    # Four transitions, independently reconstructed for negative tests.
    rows=[]
    for i,rc in enumerate((0,0x800000000000001b,0x8000000000000002,0)):
        rows.append('M6_ARM')
        if i==1:
            rows.append('M6_IGNORED')
        rows+=['M6_CLOSED',('M6_TIMEOUT','M6_TIMEOUT','M6_H_KEY','M6_A_KEY')[i]]
        if i==2:
            rows.append('M6_LAYOUT_REJECTED')
        rows.append('M6_ONCE')
        if not rc:
            rows.append('M5_PREVIEW_%d'%i)
        rows+=['M6_RC %016X'%rc,'M6_CLEAN','M6_HOLD','M6_BLOCKED']
        if rc:
            rows+=['M6_EXPLICIT','M5_PREVIEW_%d'%i,'M5_PREVIEW_RETURN','M6_RETRIED']
        rows.append('M6_NEXT')
    return '\x1b[=3h'+'\r\n'.join(rows+['M6_PASS',''])


class M6(unittest.TestCase):
    def setUp(self):
        self.r=json.loads(v.REPORT.read_text())

    def test_evidence(self):
        v.verify(self.r)
        self.assertEqual(trace.verify(sample())['closed'],4)

    def test_no_automatic_loop(self):
        for repl in ('M6_HOLD M6_ONCE','M6_RETRIED','M6_HOLD M6_EXPLICIT','M6_ARM'):
            with self.assertRaises(RuntimeError):
                trace.verify(sample().replace('M6_HOLD',repl,1))

    def test_rejection_and_retry(self):
        for token in ['M6_IGNORED','M6_TIMEOUT','M6_CLOSED','M6_LAYOUT_REJECTED','M6_EXPLICIT',
                      'M6_CLEAN','M6_BLOCKED','M5_PREVIEW_1','M5_PREVIEW_2','M6_A_KEY','M6_PASS']:
            with self.subTest(token=token),self.assertRaises(RuntimeError):
                trace.verify(sample().replace(token,'',1))

    def test_cannot_disguise_failure(self):
        for rc in ('800000000000001B','8000000000000002'):
            with self.assertRaises(RuntimeError):
                trace.verify(sample().replace(rc,'0'*16))

    def test_deadline(self):
        for i,n in enumerate((0,5100,2450,2222)):
            t=[2000,2000,12,12]
            t[i]=n
            with self.assertRaises(RuntimeError):
                trace.timing(t,[2310]*4)
        with self.assertRaises(RuntimeError):
            trace.timing([2000,2000,12,12],[2310,520,2310,20])

    def test_expected_absence_of_supervisor(self):
        text='\n'.join(silent.SEQUENCE).replace('M6_RC','M6_RC 0000000000000000')
        silent.evidence(text)
        for t in (text.replace('M6_SUPERVISOR_TIMEOUT',''),text+' M6_ONCE',text.replace('M6_FAILED','M6_PASS')):
            with self.assertRaises(RuntimeError):
                silent.evidence(t)

    def test_no_hardware_claims(self):
        for k in (*v.OFF,'full_mu_firmware'):
            with self.assertRaises(RuntimeError):
                v.verify({**self.r,k:True})
        self.r['trials'][0]['diskless_checks'].remove('double')
        with self.assertRaises(RuntimeError):
            v.verify(self.r)

    def test_guest_storage_denied(self):
        self.r['control']['markers'].append('M6_ARM')
        with self.assertRaises(RuntimeError):
            v.verify(self.r)

    def test_fixture_encoding(self):
        data={n:b for n,b,_ in dt.fixtures()}
        self.assertEqual(nodes(data['before_lk'])['/chosen'],{})
        self.assertEqual(data['clean_retry'],data['after_lk_32'])
        for k,width in [('after_lk_32',4),('after_lk_64',8)]:
            p=nodes(data[k])['/chosen']
            self.assertEqual([len(p[s]) for s in dt.FIELDS],[width]*4)
            base,size,lo,hi=[int.from_bytes(p[s],'big') for s in dt.FIELDS]
            self.assertEqual(base+size,dt.REF['ANDROID_FB_END'])
            self.assertEqual(hi-lo,64<<20)

    def test_changed_handoff_rejected(self):
        d=json.loads(v.FDT.read_text())
        for name in ('duplicate_key','missing_chosen','fb_shifted','empty_initrd','wrong_endian',
                     'high_bits','above_range','width_1','short_header','invalid_structure'):
            with self.subTest(name=name),self.assertRaises(RuntimeError):
                v.check_fdt(dict(d,cases={**d['cases'],name:'accepted'}))
        with self.assertRaises(RuntimeError):
            v.check_fdt(dict(d,live_dtb=True))

    def test_repository_scope(self):
        for path in ('private/file.py','work/foo.efi','logs/device.log','upstream/src.c','../README.md',
                     'devices/degas/boot.img','reports/dump.png','reports/device.dtb','tests/private.key'):
            self.assertFalse(repo.permitted(path))
        self.assertTrue(repo.permitted('reports/m6-double.png'))
        self.assertTrue(repo.permitted('tools/m6_repo.py'))
        self.assertTrue(repo.CREDENTIAL.search(b'ghp_'+b'x'*30))
