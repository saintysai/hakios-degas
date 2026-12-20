"""M7 diskless execution only. Require the verified ARM64 artifacts from run 02."""
from pathlib import Path
import json
import re
import subprocess as sp
import sys
import time
from tools import m3_lab as m3, m7_lab as lab, m7_model as model, m7_run as prior
from tools.m2_lab import ROOT,BIOS,Q,approve,request,require,sha,put

SOURCES=prior.SOURCES+[Path(__file__).resolve()]
CACHE=ROOT/'work/m7-run-02'
ARTIFACTS={
    'handoff.efi':'de552bc188f302cb12e8b00ba0ce2a5200533e1d849dff94cecf8c3c8e7af592',
    'consumer.efi':'3882d975cb8b770cafec3116f06c4fa127decb6486d45222ea0ab4f0fff6d7de',
    'child.inc':'4c3e2ec31a47ec1dd7e323b1a79f8f179540ce7127cdd6827d356a692ce48331'}


def check():
    lab.check()
    prior.build.verify_cache()
    require((CACHE/'control.txt').stat().st_size==0,'previous control')
    for f,h in ARTIFACTS.items():
        require(sha(CACHE/f)==h,'unverified EFI artifact')
    for f,data in lab.sources().items():
        require((CACHE/'libfdt'/f).read_bytes()==data,'library drift')


def trial(out,env,ram,control=False):
    require(ram in m3.RAM,'RAM')
    extra=['-blockdev','driver=null-co,node-name=dummy,read-only=on,size=8388608',
           '-device','virtio-blk-device,drive=dummy'] if control else []
    log=out/('control.txt' if control else str(ram)+'.txt')
    require(not log.exists() and not log.is_symlink(),'new serial log')
    cmd=[Q/'bin/qemu-system-aarch64','-L',Q/'share/qemu','-machine','virt,accel=tcg',
         '-cpu','cortex-a76','-m',str(ram)+'M','-smp','1','-display','none','-nodefaults',
         '-no-user-config','-nic','none','-monitor','none','-no-reboot','-S','-qmp','stdio',
         '-device','ramfb','-bios',BIOS,'-kernel',out/'handoff.efi','-serial','file:'+str(log),*extra]
    require(('-blockdev' in cmd)==control,'sentinel command')
    with sp.Popen(cmd,stdin=sp.PIPE,stdout=sp.PIPE,text=True,env=env) as p:
        def poll():
            return request(p,'query-status'),request(p,'query-block'),request(p,'query-named-block-nodes')
        try:
            require('QMP' in json.loads(p.stdout.readline()),'QMP')
            request(p,'qmp_capabilities')
            state,devs,nodes=poll()
            if not approve(state,devs,nodes):
                require(control and len(devs)==len(nodes)==1 and nodes[0]['drv']=='null-co'
                        and nodes[0]['ro'] and state['status']=='prelaunch','storage')
                request(p,'quit')
                p.wait(timeout=5)
                require(log.stat().st_size==0,'unexpected output')
                return dict(decision='denied_before_cpu',nodes=['null-co'],markers=[])
            require(not control,'sentinel missing')
            request(p,'cont')
            deadline=time.monotonic()+40
            for marker in (b'M7_BASELINE',b'M7_COMPLETE'):
                while True:
                    require(time.monotonic()<deadline and log.stat().st_size<65536,'serial timeout')
                    raw=log.read_bytes()
                    require(b'M7_FAIL' not in raw,('EFI error',raw[-280:]))
                    if marker in raw:break
                    time.sleep(.025)
                if marker==b'M7_COMPLETE':
                    time.sleep(.75)
                request(p,'stop')
                require(approve(*poll()),'late storage')
                if marker==b'M7_BASELINE':
                    request(p,'cont')
            frame=m3.capture(p,out/'handoff.png') if ram==512 else None
            request(p,'quit')
            p.wait(timeout=5)
            cases=model.check(log.read_text())
            print('M7_TRIAL',ram,len(cases),list(cases.values()).count(0),flush=True)
            return dict(ram_mib=ram,cases=cases,frame=frame,serial=sha(log),
                        diskless_checks=['prelaunch','baseline_marker','completion'])
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()


def main(run):
    check()
    require(re.fullmatch('m7-run-[0-9]+',run),'new run')
    out=ROOT/'work'/run
    out.mkdir(mode=0o700)
    env=m3.environment(out)
    put(out/'handoff.efi',(CACHE/'handoff.efi').read_bytes())
    require(sha(out/'handoff.efi')==ARTIFACTS['handoff.efi'],'EFI copy')
    result=dict(run=run,board='QEMU virt',firmware=sha(BIOS),device_access=False,
                android_executed=False,xnu_executed=False,full_mu_firmware=False,
                live_dtb=False,boot_ready=False,libfdt=lab.PIN,artifacts=ARTIFACTS,
                library={f:sha(CACHE/'libfdt'/f) for f in lab.INPUTS},cache=prior.build.CACHE_HASH,
                sources={str(f.relative_to(ROOT)):sha(f) for f in SOURCES},
                control=trial(out,env,512,True),trials=[trial(out,env,ram) for ram in m3.RAM])
    put(out/'result.json',json.dumps(result,indent=2)+'\n')
    print('M7_OK',sha(out/'result.json'),sha(out/'handoff.png'))


if __name__=='__main__':
    require(len(sys.argv)==2,'new run')
    main(sys.argv[1])
