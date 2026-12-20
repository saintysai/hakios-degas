"""Recheck retained evidence without compilation, a VM, network or device connections."""
import hashlib
import json
import re
import struct
import sys
from tools import m2_lab as lab

LOCAL_LK='8670b4837866620d69409bbb12599c83352569b145646e40ed02aee7f303c769'
REFERENCE_LK='6afd84aefda089681f0ec4a224c6710228f525ec312bfa2532977be9e4496580'


def check_local():
    from tools.inspect_degas import DEFAULT, LOCK, u32
    raw=(DEFAULT/'lk.img').read_bytes()
    lab.require(hashlib.sha256(raw).hexdigest()==json.loads(LOCK.read_text())['lk']['sha256'],'LK changed')
    start,size=u32(raw,52),u32(raw,4)
    lab.require((start,size)==(512,0x1070c0),'LK span')
    lab.require(hashlib.sha256(raw[start:start+size]).hexdigest()==LOCAL_LK,'LK evidence')
    print('OS306 archived LK component confirmed. Different from reference.')


def check_boxd():
    report=(lab.ROOT/'reports/m2-qemu.json').read_bytes()
    r=json.loads(report)
    lab.require(r['run']=='m2-run-01','M2 reference run')
    out=lab.ROOT/'work'/r['run']
    lab.require(report==(out/'result.json').read_bytes(),'result mismatch')
    for name in ('parent','child'):
        path=out/(name+'.efi')
        lab.require(lab.sha(path)==r['build'][name+'_sha256'],'EFI digest')
        pe=path.read_bytes()
        off=struct.unpack_from('<I',pe,60)[0]
        lab.require(pe[:2]==b'MZ' and pe[off:off+6]==b'PE\0\0\x64\xaa','ARM64 PE')
        lab.require(struct.unpack_from('<H',pe,off+24)[0]==0x20b
                    and struct.unpack_from('<H',pe,off+92)[0]==10,'EFI Application')
    lab.require(lab.sha(out/'good.xnup')==r['build']['xnup_sha256'],'XNUP')
    lab.require((out/'control.txt').stat().st_size==0,'control output')
    marks=re.findall(r'M2_[A-Z_]+',(out/'ram.txt').read_text(errors='replace'))
    lab.require(marks==r['ram']['markers']==lab.MARKS,'serial')
    for rel in lab.FILES:
        source=lab.git(lab.DARWIN,'show',r['sources']['darwin']+':'+lab.BOOT+rel)
        lab.require(source==(out/'parser'/rel).read_bytes(),'Darwin source '+rel)
        lab.require(hashlib.sha256(source).hexdigest()==r['sources']['parser_inputs'][rel],rel)
    ref=r['sources']['mu']+':'
    main=lab.git(lab.MU,'show',ref+lab.DXE+'MainlineBoot.h').decode().splitlines()
    selected=[main[n-1].strip().removeprefix('Stage=6;') for n in r['sources']['mu_lines']]
    inc=(out/'MuPathAndLoad.inc').read_text()+(out/'MuStart.inc').read_text()
    lab.require(inc.splitlines()==selected,'Mu transfer calls')
    known=lab.git(lab.MU,'show',ref+'docs/LK-FRAMEBUFFER-ANALYSIS.md').decode()
    lab.require(any('0x1070c0' in line and REFERENCE_LK in line for line in known.splitlines()),
                'LK reference')
    device=lab.git(lab.MU,'show',ref+'docs/DEVICE.md').decode().splitlines()
    lab.require('fastboot boot' in device[51],'Mu documentation')
    lab.require(LOCAL_LK!=REFERENCE_LK,'compare LK')
    print('Verified Mu/Darwin sources, synthetic XNUP, ARM64 EFI applications, serial and control.')


if __name__=='__main__':
    {'boxd':check_boxd,'local':check_local}[sys.argv[1]]()
