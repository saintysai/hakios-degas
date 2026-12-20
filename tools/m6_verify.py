"""Read-only M6 replay, including expected no-supervisor stop and rejected inputs."""
import json
from pathlib import Path
import re
import struct
import sys
from tools import m6_lab as lab,m6_trace as trace,m6_fields as fields,m6_dtb as tree,m6_silent as silent
from tools.m2_lab import ROOT,require,sha

REPORT=ROOT/'reports/m6-qemu.json'
SILENT=ROOT/'reports/m6-silent.json'
FDT=ROOT/'reports/m6-fdt.json'
FRAMES={n:ROOT/('reports/m6-'+n+'.png') for n in ('double','summary')}
OFF=('boot_ready','device_access','android_executed','xnu_executed')


def check_silent(s,fw):
    require(s['run']=='m6-silent-01' and s['input']=='none' and s['ram_mib']==512
            and s['firmware']==fw and s['board']=='QEMU virt' and s['parent']==silent.DIGEST
            and s['runner']==sha(Path(silent.__file__)),'silent replay')
    require(all(s[k] is False for k in OFF) and s['markers']==silent.SEQUENCE and
            s['outcome']=='expected_supervisor_timeout' and
            s['diskless_checks']==['prelaunch','hold','stop'],'silent control')
    expiry,exit_ms=s['elapsed_ms']
    require(1600<=expiry<5200 and 10500<=exit_ms<25000,'no-input timing')


def check_fdt(d):
    require(d['run']=='m6-fdt-02' and d['scope']=='synthetic v17 FDT / x86 host' and
            all(d[k] is False for k in ('device_access','boot_ready','live_dtb')),'FDT scope')
    require(d['mu']==fields.m4_ufs.REV and d['efi']==fields.EFI_SHA and d['libfdt']==fields.LIB_SHA
            and d['source']==sha(fields.SOURCE) and d['runner']==sha(fields.RUNNER) and
            d['data_sha']==sha(tree.RUNNER)==fields.DATA_SHA,'synthetic inputs')
    require(set(d['artifacts'])=={'check','trace.txt','cases.inc','mu_fields.inc'} and
            d['artifacts']['cases.inc']==fields.sha256(tree.generate().encode()).hexdigest(),'host artifacts')
    require(d['counts']==dict(accepted=6,structure=6,ambiguous_or_absent=5,fields=20) and
            d['cases']=={n:tree.CODES[c] for n,_,c in tree.fixtures()} and len(d['cases'])==37,
            'unexpected accepted DTB')
    require({k for k,v in d['cases'].items() if v=='accepted'}==
            {'after_lk_32','after_lk_64','mixed_cells','inner_bound','unrelated','clean_retry'},
            'positive controls')


def verify(r):
    prev=json.loads(lab.prev.REPORT.read_text())
    lab.prev.verify(prev)
    require(r['run']=='m6-run-01' and r['board']=='QEMU virt' and r['firmware']==prev['firmware']
            and r['child']==prev['previous_efi'] and r['preview']==prev['artifacts']['preview.efi'],
            'M5 images')
    require(all(r[k] is False for k in (*OFF,'full_mu_firmware')),'emulator only')
    require(r['control']==dict(decision='denied_before_cpu',nodes=['null-co'],markers=[]),
            'sentinel reached guest')
    require(r['sources']=={str(p.relative_to(ROOT)):sha(p) for p in lab.SOURCES}
            and r['artifacts']=={'chooser.efi':silent.DIGEST,
            'm5helpers.inc':fields.sha256(lab.helpers().encode()).hexdigest()},'M6 sources')
    require([t['ram_mib'] for t in r['trials']]==[512,768],'memory sizes')
    expected=dict(cases=trace.TAGS,rc=trace.RC,expired=2,closed=4,launches=4,retries=2,clean=4,blocked=4)
    for t in r['trials']:
        require(t['diskless_checks']==trace.STOPS and re.fullmatch('[0-9a-f]{64}',t['serial_sha256'])
                and all(t[k]==v for k,v in expected.items()),'incomplete trial')
        trace.timing(t['elapsed_ms'],t['hold_ms'])
    for k,p in FRAMES.items():
        hdr=p.read_bytes()[:24]
        require(hdr[:8]==b'\x89PNG\r\n\x1a\n' and struct.unpack_from('>II',hdr,16)==(800,600)
                and r['trials'][0]['frames'][k]==dict(size=[800,600],sha256=sha(p)),k)
    require(len(set(map(sha,FRAMES.values())))==2,'stale frame')
    check_silent(json.loads(SILENT.read_text()),r['firmware'])
    check_fdt(json.loads(FDT.read_text()))


def boxd(r):
    lab.check()
    d=json.loads(FDT.read_text())
    s=json.loads(SILENT.read_text())
    run,ctrl,host=[ROOT/'work'/q['run'] for q in [r,s,d]]
    for folder,report,record in ((run,REPORT,r),(ctrl,SILENT,s),(host,FDT,d)):
        require(sha(folder/'result.json')==sha(report),'report mirror')
        for f,digest in record.get('artifacts',{}).items():
            require(sha(folder/f)==digest,'artifact '+f)
    require((run/'control.txt').stat().st_size==0,'negative control')
    for t in r['trials']:
        log=run/(str(t['ram_mib'])+'.txt')
        require(sha(log)==t['serial_sha256'],'serial digest')
        actual=trace.verify(log.read_text())
        require(all(t[k]==v for k,v in actual.items()),'serial replay')
    for k,p in FRAMES.items():
        require(sha(run/(k+'.png'))==sha(p),'QMP evidence')
    require(sha(ctrl/'silent.txt')==s['serial_sha256'] and
            silent.evidence((ctrl/'silent.txt').read_text())==s['markers'],'silent log')
    require(sha(fields.LIB)==fields.LIB_SHA and fields.read_mu()==(host/'mu_fields.inc').read_text()
            and tree.evidence((host/'trace.txt').read_text())==d['cases'],'FDT source and log')
    for log,marker in [('m6-01','M6_OK '+' '.join(sha(f) for f in (REPORT,*FRAMES.values()))),
                       ('m6-silent-01','M6_SILENT_OK '+sha(SILENT)+' '+str(s['elapsed_ms'])),
                       ('m6-fdt-02','M6_FDT_OK '+sha(FDT)+' '+str(d['counts']))]:
        require(marker in (ROOT/('logs/'+log+'.log')).read_text().splitlines(),'missing completion')


if __name__=='__main__':
    report=json.loads(REPORT.read_text())
    verify(report)
    if sys.argv[1:]==['boxd']:
        boxd(report)
    else:
        require(len(sys.argv)==1,'optional boxd only')
    print('M6 verified: four cases at two RAM sizes, silent stop, 37 synthetic FDT cases')
