"""Absent supervisor control. Replay the exact M6 parent with no inbound serial channel."""
from pathlib import Path
import json
import re
import subprocess as sp
import sys
import time
from tools import m6_lab as lab
from tools.m2_lab import ROOT,Q,BIOS,require,request,approve,sha,put

PARENT=ROOT/'work/m6-run-01/chooser.efi'
DIGEST='e1e2de13946483b07a0b7326c3f2675afdcae744ace56cc24a12176b8f0f79fe'
RUNNER=Path(__file__).resolve()
SEQUENCE=['M6_ARM','M6_CLOSED','M6_TIMEOUT','M6_ONCE','M5_PREVIEW_0','M6_RC','M6_CLEAN',
          'M6_HOLD','M6_SUPERVISOR_TIMEOUT','M6_FAILED']


def evidence(text):
    clean=re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]','',text)
    require(re.findall(r'M[2456]_[A-Z0-9_]+',clean)==SEQUENCE,'unattended sequence')
    require(re.findall(r'M6_RC ([0-9A-F]{16})(?=\s|$)',clean)==['0'*16],'preview result')
    return SEQUENCE


def main(run):
    lab.check()
    require(re.fullmatch('m6-silent-[0-9]+',run) and sha(PARENT)==DIGEST,'only M6 parent')
    out=ROOT/'work'/run
    out.mkdir(mode=0o700)
    env=lab.m3.environment(out)
    log=out/'silent.txt'
    require(not log.exists() and not log.is_symlink(),'fresh serial path')
    cmd=[Q/'bin/qemu-system-aarch64','-L',Q/'share/qemu','-machine','virt,accel=tcg',
         '-cpu','cortex-a76','-m','512M','-smp','1','-display','none','-nodefaults',
         '-no-user-config','-nic','none','-monitor','none','-no-reboot','-S','-qmp','stdio',
         '-device','ramfb','-bios',BIOS,'-kernel',PARENT,'-serial','file:'+str(log)]
    with sp.Popen(cmd,stdin=sp.PIPE,stdout=sp.PIPE,text=True,env=env) as p:
        try:
            def guard():
                require(approve(request(p,'query-status'),request(p,'query-block'),
                        request(p,'query-named-block-nodes')),'block devices')
            require('QMP' in json.loads(p.stdout.readline()),'QMP')
            request(p,'qmp_capabilities')
            guard()
            request(p,'cont')
            start=time.monotonic()
            until=start+40
            times=[]
            for key in (b'M6_ARM',b'M6_HOLD',b'M6_FAILED'):
                while True:
                    require(time.monotonic()<until and log.stat().st_size<65536,'serial timeout')
                    if key in log.read_bytes():
                        times.append(time.monotonic())
                        break
                    time.sleep(.025)
                if key==b'M6_HOLD':
                    request(p,'stop')
                    guard()
                    request(p,'cont')
            request(p,'stop')
            guard()
            request(p,'quit')
            p.wait(timeout=5)
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()
    ms=[round(1000*(b-a)) for a,b in zip(times,times[1:])]
    require(1600<=ms[0]<5200 and 10500<=ms[1]<25000,'unattended timing')
    result=dict(run=run,board='QEMU virt',ram_mib=512,runner=sha(RUNNER),parent=DIGEST,
                firmware=sha(BIOS),serial_sha256=sha(log),input='none',device_access=False,
                boot_ready=False,android_executed=False,xnu_executed=False,
                outcome='expected_supervisor_timeout',markers=evidence(log.read_text()),
                elapsed_ms=ms,diskless_checks=['prelaunch','hold','stop'])
    put(out/'result.json',json.dumps(result,indent=2)+'\n')
    print('M6_SILENT_OK',sha(out/'result.json'),ms)


if __name__=='__main__':
    require(len(sys.argv)==2,'new run')
    main(sys.argv[1])
