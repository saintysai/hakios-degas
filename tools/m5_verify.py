"""Verify retained M5 evidence on laptop or against original Boxd runs. No rebuild."""
import json
import re
import struct
import sys
from tools import m5_lab as lab,m5_trace as trace,m5_policy as policy
from tools.m2_lab import ROOT,require,sha
from tools.m4_model import model,MIB

REPORT=ROOT/'reports/m5-qemu.json'
VIEW=ROOT/'reports/m5-view.json'
PNGS={name:ROOT/('reports/m5-'+name+'.png') for name in ('recovery','retry')}
STOPS=['prelaunch','manual','case1','case2','case3','case4','recovery','retry']


def check_view(v):
    require(v['scope']=='x86 host mocks only' and v['run']=='m5-view-01' and
            v['device_access'] is False and v['boot_ready'] is False,'mock scope')
    require(v['header']==policy.HEADER_HASH and v['mu']==policy.m4_ufs.REV and
            v['archive']==sha(policy.STATIC) and v['source']==sha(policy.SOURCE)
            and v['runner']==sha(policy.RUNNER),'Mu sources')
    policy.verify_archive(json.loads(policy.STATIC.read_text()))
    require(v['cases']==policy.CASES and v['retry']=='passed','complete view checks')
    for k in ('binary','log'):
        require(re.fullmatch('[0-9a-f]{64}',v[k]),'missing evidence')


def check_trial(t,previous):
    require(t['ram_mib']==previous['ram_mib'] and t['diskless_checks']==STOPS,'QMP checks')
    require(t['cases']==list(trace.CASES) and t['preview_returns']==6 and t['recovered']==5
            and t['denied_keys']==7 and t['clean_returns']==6 and t['expected_m4_error']==9,
            'recovery events')
    require(t['pages_claimed']==t['pages_released']=={512:4,768:8}[t['ram_mib']],'pressure drift')
    require(t['initial_mib']==previous['original_mib'] and t['retry_mib']==previous['selected_mib'],
            'M4 address comparison')
    for k,value in model(t['retry_mib']*MIB).items():
        require(t[k]==value==previous[k],'M4 layout '+k)


def verify(r):
    base=json.loads(lab.prev.REPORT.read_text())
    lab.prev.verify(base)
    require(r['run']=='m5-run-01' and r['board']=='QEMU virt' and
            r['firmware']==base['firmware'] and r['previous_efi']==base['artifacts']['child.efi'],
            'emulated platform or child')
    require(all(r[k] is False for k in ('device_access','boot_ready','android_executed',
            'xnu_executed','full_mu_firmware')),'simulation only')
    require(r['control']==dict(decision='denied_before_cpu',nodes=['null-co'],markers=[]),'control')
    require(r['sources']=={str(p.relative_to(ROOT)):sha(p) for p in lab.SOURCES},'source drift')
    require(set(r['artifacts'])=={'return.efi','preview.efi','preview.inc'} and
            all(re.fullmatch('[0-9a-f]{64}',d) for d in r['artifacts'].values()),'artifacts')
    require(len(r['trials'])==len(base['trials'])==2,'trials')
    for t,prior in zip(r['trials'],base['trials']):
        check_trial(t,prior)
    for k,p in PNGS.items():
        hdr=p.read_bytes()[:24]
        require(hdr[:8]==b'\x89PNG\r\n\x1a\n' and struct.unpack_from('>II',hdr,16)==(800,600)
                and r['trials'][0]['frames'][k]==dict(size=[800,600],sha256=sha(p)),k)
    require(len(set(map(sha,PNGS.values())))==2,'stale pictures')
    check_view(json.loads(VIEW.read_text()))


def boxd(r):
    lab.check()
    v=json.loads(VIEW.read_text())
    run=ROOT/'work'/r['run']
    host=ROOT/'work'/v['run']
    require(sha(run/'result.json')==sha(REPORT) and sha(host/'result.json')==sha(VIEW),'report copies')
    require((run/'control.txt').stat().st_size==0,'sentinel ran')
    for f,h in r['artifacts'].items():
        require(sha(run/f)==h,f)
    for k,p in PNGS.items():
        require(sha(run/(k+'.png'))==sha(p),k)
    for t in r['trials']:
        ram=t['ram_mib']
        observed=trace.verify((run/(str(ram)+'.txt')).read_text(),ram)
        require(observed=={k:x for k,x in t.items() if k not in ('frames','diskless_checks')},
                'replay mismatch')
    require((host/'AndroidMemoryView.h').read_bytes()==policy.upstream(),'pinned Mu source')
    require(sha(host/'view_test')==v['binary'] and sha(host/'view.txt')==v['log'],'view artifacts')
    policy.verify_log((host/'view.txt').read_text())
    for name,marker in [('m5-01','M5_OK '+' '.join(sha(f) for f in (REPORT,*PNGS.values()))),
                        ('m5-view-01','M5_VIEW_OK '+sha(VIEW))]:
        require(marker in (ROOT/('logs/'+name+'.log')).read_text().splitlines(),'completion evidence')


if __name__=='__main__':
    report=json.loads(REPORT.read_text())
    verify(report)
    if sys.argv[1:]==['boxd']:
        boxd(report)
    else:
        require(len(sys.argv)==1,'optional boxd only')
    print('M5 verified: pre-EBS preview, retry, guest pressure and mocked Android memory view')
