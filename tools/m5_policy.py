"""Compare the pinned Mu Android view to the archived inputs. Host doubles only."""
import hashlib
import json
from pathlib import Path
import re
import socket
import subprocess as sp
import sys
from tools import inspect_degas as archive, m2_lab as m2, m3_lab as m3, m4_ufs
from tools.m2_lab import ROOT,require,put,sha

SOURCE=ROOT/'experiments/m5/view_test.c'
RUNNER=Path(__file__).resolve()
STATIC=ROOT/'reports/m5-archive.json'
HEADER_HASH='64930a9fd26a8675bdded28b6e28b38efe7749c38130cfcc12490ff6bfdd8d7d'
REFERENCE_LK='6afd84aefda089681f0ec4a224c6710228f525ec312bfa2532977be9e4496580'
CASES=['normal','shared mode','eight views','ninth view rejected','second protocol failure after two views',
       'temporary CRC error','wrong base','allocation refused','missing handles','map read failed',
       'wrong memory type','runtime memory','overlap','short reservation','size overflow',
       'missing reservation','duplicate reservation']
CODES=[0,0,0,4,1,6,5,4,6,6,1,1,1,1,1,1,1]


def local():
    # Uses only archived files after all five checksums have matched.
    out,base,overlay=archive.load_images(archive.DEFAULT)
    details=archive.describe(out,base,overlay)
    archive.verify_config(details)
    m1=json.loads((ROOT/'reports/m1-os306.json').read_text())
    image=(archive.DEFAULT/'lk.img').read_bytes()
    require(hashlib.sha256(image).hexdigest()==json.loads(archive.LOCK.read_text())['lk']['sha256']
            and image[8:11]==b'lk\0' and archive.u32(image,52)==512,'component')
    size=archive.u32(image,4)
    require(0<size<=len(image)-512,'LK length')
    lk=hashlib.sha256(image[512:512+size]).hexdigest()
    require(m1['lk']['runtime_support']=='unverified' and not m1['lk']['observed_boot_label']
            and all(m1['kernel_config'][k] is False for k in ('CONFIG_KEXEC','CONFIG_KEXEC_FILE')),
            'revisit M1')
    def summarize(nodes):
        def hit(s):
            return b'videolfb' in s.lower() or b'simple-framebuffer' in s.lower()
        return dict(nodes=len(nodes),marker_nodes=sum(hit(path.encode()) or
                    any(hit(k.encode()) or hit(v) for k,v in props.items()) for path,props in nodes.items()))
    return dict(source='OS306 B27 pinned archive only',component_bytes=size,component_sha256=lk,
                mu_reference_component=REFERENCE_LK,same_lk_component=lk==REFERENCE_LK,
                base=summarize(base),unmerged_overlay=summarize(overlay),
                live_lk='unknown',temporary_entry='unverified',device_access=False,boot_ready=False)


def verify_archive(a):
    require(a['component_sha256']=='8670b4837866620d69409bbb12599c83352569b145646e40ed02aee7f303c769'
            and a['component_bytes']==1077440 and a['mu_reference_component']==REFERENCE_LK
            and not a['same_lk_component'],'LK comparison')
    require(a['base']==dict(nodes=1693,marker_nodes=0) and
            a['unmerged_overlay']==dict(nodes=642,marker_nodes=0),'archive markers')
    require(a['live_lk']=='unknown' and a['temporary_entry']=='unverified' and
            not a['device_access'] and not a['boot_ready'],'offline only')


def upstream():
    require(m2.git(m2.MU,'rev-parse','HEAD').decode().strip()==m4_ufs.REV,'Mu revision')
    def read(name):
        return m2.git(m2.MU,'show',m4_ufs.REV+':'+name)
    hdr=read(m2.DXE+'AndroidMemoryView.h')
    require(hashlib.sha256(hdr).hexdigest()==HEADER_HASH,'header drift')
    require(REFERENCE_LK.encode() in read('docs/LK-HANDOFF-STATIC.md'),'Mu LK provenance')
    dev=read('docs/DEVICE.md')
    require(b'fastboot boot' in dev,'check for new evidence')
    launch=read(m2.DXE+'AndroidEfiBoot.h')
    flow=[b'gBS->LoadImage(',b'AndroidMemoryViewStart(Gop)',b'gBS->StartImage(',
          b'if(mAndroidEbsObserved)',b'CpuDeadLoop()',b'AndroidMemoryViewStop()']
    cursor=0
    for token in flow:
        cursor=launch.index(token,cursor)+len(token)
    return hdr


def verify_log(text):
    expected=['VIEW %d %d'%(i,c) for i,c in enumerate(CODES)]+['VIEW 0 0','VIEW_RETRY_OK']
    require(text.splitlines()==expected,'host sequence')


def run(name):
    require(socket.gethostname()=='hackipantat' and ROOT==Path('/home/boxd/HakiOS-degas')
            and re.fullmatch('m5-view-[0-9]+',name),'fresh Boxd path')
    verify_archive(json.loads(STATIC.read_text()))
    hdr=upstream()
    out=ROOT/'work'/name
    out.mkdir(mode=0o700)
    env=m3.environment(out)
    put(out/'AndroidMemoryView.h',hdr)
    sp.run(['gcc','-std=c11','-Wall','-Wextra','-Werror','-O1','-fsanitize=undefined',
            '-fno-sanitize-recover=all','-I',out,SOURCE,'-o',out/'view_test'],
           check=True,cwd=out,env=env,timeout=20)
    text=sp.check_output([out/'view_test'],cwd=out,env=env,text=True,timeout=5)
    put(out/'view.txt',text)
    verify_log(text)
    result=dict(run=name,scope='x86 host mocks only',mu=m4_ufs.REV,header=HEADER_HASH,
                cases=CASES,retry='passed',archive=sha(STATIC),source=sha(SOURCE),runner=sha(RUNNER),
                binary=sha(out/'view_test'),log=sha(out/'view.txt'),device_access=False,boot_ready=False)
    put(out/'result.json',json.dumps(result,indent=2)+'\n')
    print('M5_VIEW_OK',sha(out/'result.json'))


if __name__=='__main__':
    if len(sys.argv)==1:
        a=local()
        verify_archive(a)
        print(json.dumps(a,indent=2))
    else:
        require(len(sys.argv)==2,'only run name')
        run(sys.argv[1])
