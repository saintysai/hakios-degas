"""Replay M4 evidence with no recompilation. Never connects to a device."""
import json
import struct
import sys
from tools import m4_lab as lab, m4_mapping as pe, m4_model as model, m4_ufs as ufs
from tools.m2_lab import ROOT, require, sha

REPORT=ROOT/'reports/m4-qemu.json'
PE=ROOT/'reports/m4-pe.json'
IMAGES={k:ROOT/('reports/m4-'+k+'.png') for k in ('menu','layout')}
FW=json.loads((ROOT/'reports/m1-qemu.json').read_text())['firmware_sha256']


def trial(t):
    require(t['nodes_before']==t['nodes_after']==[],'storage detected')
    require(t['window_mib']==128 and t['claim']=='EFI_NOT_FOUND' and
            t['independent_crc_match'] is True,'memory checks')
    original,occupied,selected=[t[k+'_mib'] for k in ('original','occupied','selected')]
    require(original>0 and original%32==0 and occupied==original+64 and
            not selected<=occupied<selected+128,'overlap')
    require(1024<=min(original,selected) and max(original,selected)+128<=1024+t['ram_mib'],
            'outside virt RAM')
    require(t['markers']==model.EXPECTED[:12]+['M4_TRACE']+model.EXPECTED[12:],'markers')
    for k,v in model.model(selected*model.MIB).items():
        require(t[k]==v,'staged data '+k)


def check_pe(p):
    require(p['run']=='m4-pe-01' and p['board']=='QEMU virt' and p['firmware']==FW
            and p['ram_mib']==512 and p['synthetic_only'] is True,'PE scope')
    require(all(p[k] is False for k in ('started_image','device_access','boot_ready'))
            and p['control']=='denied_before_cpu','PE safety')
    require(p['source']==sha(pe.SOURCE) and p['runner']==sha(pe.RUNNER)
            and p['input']==sha(ufs.REPORT),'PE provenance')
    m=p['mapping']
    src,dst,crc=m['source'],m['destination'],int(m['source_crc'],16)
    require(min(src,dst)>=1024*model.MIB and max(src+pe.STAGE,dst+pe.FULL)<=1536*model.MIB,
            'outside virt RAM')
    line='PE_BEGIN\nPE_RANGE %016X %016X %016X %016X\nPE_UNLOADED\n'%(src,dst,crc,crc)
    require(m==pe.trace(line),'mapping')


def verify(r):
    require(r['run']=='m4-run-01' and r['board']=='QEMU virt' and r['firmware']==FW,'scope')
    require(all(r[k] is False for k in ('boot_ready','device_access','android_executed',
            'xnu_executed','full_mu_firmware')),'simulation only')
    require(r['control']==dict(decision='denied_before_cpu',nodes=['null-co'],markers=[]),
            'disk sentinel')
    require(set(r['sources'])=={'tools/m4_lab.py','tools/m4_model.py','experiments/m4/client.c',
            'experiments/m4/menu.c','experiments/m4/layout.c'},'sources')
    for f,h in r['sources'].items():
        require(sha(ROOT/f)==h,f)
    require(set(r['artifacts'])=={'parent.efi','child.efi','fixtures.inc','m3gfx.inc'},'artifact set')
    require([t['ram_mib'] for t in r['trials']]==[512,768] and
            len({t['selected_mib'] for t in r['trials']})==2,'trials')
    for t in r['trials']:
        trial(t)
    require(sha(IMAGES['menu'])!=sha(IMAGES['layout']),'distinct frames')
    for k,image in IMAGES.items():
        hdr=image.read_bytes()[:24]
        require(hdr[:8]==b'\x89PNG\r\n\x1a\n' and struct.unpack_from('>II',hdr,16)==(800,600)
                and r['trials'][0]['frames'][k]==dict(size=[800,600],sha256=sha(image)),k)
    ufs.verify(json.loads(ufs.REPORT.read_text()))
    check_pe(json.loads(PE.read_text()))


def boxd(r):
    lab.check()
    ufs.audit_mu()
    run=ROOT/'work'/r['run']
    p=json.loads(PE.read_text())
    pr=ROOT/'work'/p['run']
    for out,report in [(run,REPORT),(pr,PE)]:
        require(sha(out/'result.json')==sha(report) and (out/'control.txt').stat().st_size==0,
                'original report and empty control')
    for f,h in r['artifacts'].items():
        require(sha(run/f)==h,f)
    for k,img in IMAGES.items():
        require(sha(run/(k+'.png'))==sha(img),k)
    for t in r['trials']:
        ram=t['ram_mib']
        observed=model.verify_trace((run/(str(ram)+'.txt')).read_text(),ram)
        require(observed=={k:v for k,v in t.items() if k!='frames'},'serial mismatch')
    require(sha(pr/'mapping.efi')==p['guest'] and
            pe.trace((pr/'ram.txt').read_text())==p['mapping'],'PE execution evidence')
    for name,marker in [('m4-01','M4_OK '+' '.join(sha(f) for f in (REPORT,*IMAGES.values()))),
                        ('m4-pe-01','M4_PE_OK '+sha(PE))]:
        require(marker in (ROOT/('logs/'+name+'.log')).read_text().splitlines(),'log marker')


if __name__=='__main__':
    report=json.loads(REPORT.read_text())
    verify(report)
    if sys.argv[1:]==['boxd']:
        boxd(report)
    else:
        require(len(sys.argv)==1,'optional boxd only')
    print('M4 verified: diskless UEFI, menu, layout, memory mapping and archived compatibility')
