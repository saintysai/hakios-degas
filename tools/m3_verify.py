"""Offline verification against the retained M3 reports, source and serial traces."""
import json
import struct
import sys
from tools import m3_checked as checked
from tools import m3_lab as lab
from tools.m2_lab import ROOT, require, sha

RESULT=ROOT/'reports/m3-qemu.json'
SCREEN=ROOT/'reports/m3-uefi.png'


def verify(r):
    require(r['board']=='QEMU virt' and r['display']=='ramfb' and r['run']=='m3-run-02','scope')
    require(all(r[k] is False for k in ('boot_ready','device_access','xnu_executed',
            'full_mu_firmware')),'no deployment')
    require(r['control']==dict(decision='denied_before_cpu',nodes=['null-co'],markers=[]),
            'control disk')
    require(r['firmware']==json.loads((ROOT/'reports/m1-qemu.json').read_text())['firmware_sha256'],
            'firmware drift')
    require(r['build']['artifacts']==checked.ARTIFACTS and r['build']['checks']==38 and
            len(set(r['build']['upstream']))==16,'build evidence')
    require({str(f.relative_to(ROOT)) for f in lab.LAB.iterdir() if f.is_file()} |
            {'tools/m3_lab.py','tools/m3_checked.py'}==set(r['sources']),'source set')
    for src,digest in r['sources'].items():
        require(sha(ROOT/src)==digest,'source '+src)
    require(tuple(t['ram_mib'] for t in r['trials'])==lab.RAM,'RAM sizes')
    for t in r['trials']:
        require(t['nodes_before']==t['nodes_after']==[],'block devices')
        require(t['window_mib']==32 and 0<t['descriptors']<=512 and
                t['guest_base_mib']>0 and t['guest_base_mib']%32==0,'placement')
        require(t['markers']==lab.EXPECTED,'markers')
    first,second=r['trials']
    require(second['guest_base_mib']-first['guest_base_mib']==256,'placement delta')
    require(first['screen']['sha256']==sha(SCREEN),'screen digest')
    hdr=SCREEN.read_bytes()[:24]
    require(hdr[:8]==b'\x89PNG\r\n\x1a\n' and list(struct.unpack_from('>II',hdr,16))
            ==first['screen']['size']==[800,600],'QMP PNG')


def boxd(r):
    lab.check()
    require(r['build']==checked.evidence(),'build record')
    run=ROOT/'work/m3-run-02'
    require((run/'result.json').read_bytes()==RESULT.read_bytes(),'report copy')
    require(sha(run/'parent.efi')==checked.ARTIFACTS['parent.efi'],'executed EFI')
    require(sha(run/'uefi.png')==sha(SCREEN),'screen copy')
    require((run/'control.txt').stat().st_size==0,'control serial')
    for t in r['trials']:
        ram=t['ram_mib']
        serial=(run/(str(ram)+'.txt')).read_text(errors='strict')
        observed=checked.checked_trace(serial,ram)
        require(observed=={k:v for k,v in t.items() if k!='screen'},'serial mismatch')
    completion='M3_OK '+sha(RESULT)+' '+sha(SCREEN)
    require(completion in (ROOT/'logs/m3-02.log').read_text().splitlines(),'run status')


if __name__=='__main__':
    report=json.loads(RESULT.read_text())
    verify(report)
    if sys.argv[1:]==['boxd']:
        boxd(report)
    else:
        require(len(sys.argv)==1,'only optional argument is boxd')
    print('M3 retained evidence verified')
