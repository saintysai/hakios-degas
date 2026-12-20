"""Diskless ARM64 validation. Reuse pinned EFI helpers and Mu comparisons from M6."""
import json
from pathlib import Path
import re
import socket
import subprocess as sp
import sys
import time
import zlib
from tools import m2_lab as m2,m3_lab as m3,m6_verify as prev,m7_model as model
from tools.m2_lab import ROOT,require,sha,git,put,Q,E,BIOS,approve,request

LAB=ROOT/'experiments/m7'
CACHE=ROOT/'upstream/mu-fdt-01.git'
PIN='cfff805481bdea27f900c32698171286542b8d3c'
MU_PATH='MdePkg/Library/BaseFdtLib/libfdt'
INPUTS=['fdt.c','fdt_ro.c','fdt_check.c','fdt.h','libfdt.h','libfdt_env.h','libfdt_internal.h']
M6=ROOT/'work/m6-run-01'
FDT=ROOT/'work/m6-fdt-02'
M5=prev.lab.M5
M4=prev.lab.last.OLD
M3=prev.lab.last.INC
M5SRC=prev.lab.last.LAB
SOURCES=[Path(__file__).resolve(),Path(model.__file__),*[LAB/f for f in
         ('validate.c','tiny.c','string.h','stdlib.h','handoff.c','consumer.c')]]


def check():
    require(socket.gethostname()=='hackipantat' and ROOT==Path('/home/boxd/HakiOS-degas'),'Boxd only')
    sp.run(['sha256sum','--quiet','-c','reports/m6.sha256'],cwd=ROOT,check=True)
    report=json.loads(prev.REPORT.read_text())
    prev.verify(report)
    prev.boxd(report)
    require(git(m2.CORE,'rev-parse',m2.BASECORE+':'+MU_PATH).decode().strip()==PIN,'Mu pin')
    require(git(CACHE,'rev-parse',PIN+'^{commit}').decode().strip()==PIN,'libfdt pin')


def sources():
    return {f:git(CACHE,'show',PIN+':libfdt/'+f) for f in INPUTS}


def build(out,env):
    src=out/'libfdt'
    src.mkdir(mode=0o700)
    for name,content in sources().items():
        put(src/name,content)
    inc=m2.CORE/'MdePkg/Include'
    def run(args):
        sp.run(args,cwd=out,env=env,check=True,timeout=35)
    def cc(path,obj,*extra):
        run([E/'bin/clang-18','--target=aarch64-pc-windows-msvc','-std=c11','-ffreestanding',
             '-fshort-wchar','-fno-builtin','-fno-stack-protector','-ffunction-sections','-Os',
             '-DM7_QEMU=1','-I',LAB,'-I',src,'-I',FDT,'-I',out,*extra,
             '-c',path,'-o',out/(obj+'.obj')])
    flags=['-Wall','-Wextra','-Werror','-Wno-unused-function','-Wno-misleading-indentation']
    efi=flags+['-DM2_QEMU_ONLY=1','-DM3_LAB=1','-DM5_DISKLESS=1','-I',M6,'-I',M5,'-I',M4,
               '-I',M5SRC,'-I',M3,'-isystem',inc/'AArch64','-isystem',inc]
    shared=['fdt','fdt_ro','fdt_check','validate']
    def link(name,runtime):
        run([E/'bin/lld-link-18','/machine:arm64','/nodefaultlib','/timestamp:0','/entry:efi_main',
             '/subsystem:efi_application','/opt:ref','/out:'+str(out/(name+'.efi')),
             *[out/(o+'.obj') for o in [name,runtime,*shared]]])
    for name in shared[:3]:
        cc(src/(name+'.c'),name)
    cc(LAB/'validate.c','validate',*flags)
    cc(LAB/'tiny.c','child_runtime',*flags)
    cc(LAB/'tiny.c','parent_runtime',*flags,'-DM7_PARENT=1')
    cc(LAB/'consumer.c','consumer',*efi)
    link('consumer','child_runtime')
    blob=(out/'consumer.efi').read_bytes()
    put(out/'child.inc','#define RECEIVER_CRC 0x%08xu\n'%zlib.crc32(blob)+m2.array('receiver',blob,'const UINT8'))
    cc(LAB/'handoff.c','handoff',*efi)
    link('handoff','parent_runtime')
    return {f:sha(out/f) for f in ('handoff.efi','consumer.efi','child.inc')}


def trial(out,env,ram,control=False):
    require(ram in m3.RAM,'RAM')
    extra=['-blockdev','driver=null-co,node-name=dummy,read-only=on,size=8388608',
           '-device','virtio-blk-device,drive=dummy'] if control else []
    log=out/('control.txt' if control else str(ram)+'.txt')
    require(not log.exists() and not log.is_symlink(),'new serial log')
    cmd=[Q/'bin/qemu-system-aarch64','-L',Q/'share/qemu','-machine','virt,accel=tcg',
         '-cpu','cortex-a76','-m',str(ram)+'M','-smp','1','-display','none','-nodefaults',
         '-no-user-config','-nic','none','-monitor','none','-no-reboot','-S','-qmp','stdio',
         '-device','ramfb','-bios',BIOS,'-kernel',out/'handoff.efi','-serial','file:'+str(log)]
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
    result=dict(run=run,board='QEMU virt',firmware=sha(BIOS),device_access=False,
                android_executed=False,xnu_executed=False,full_mu_firmware=False,
                live_dtb=False,boot_ready=False,libfdt=PIN,artifacts=build(out,env),
                library={f:sha(out/'libfdt'/f) for f in INPUTS},
                sources={str(f.relative_to(ROOT)):sha(f) for f in SOURCES},
                control=trial(out,env,512,True),trials=[trial(out,env,ram) for ram in m3.RAM])
    put(out/'result.json',json.dumps(result,indent=2)+'\n')
    print('M7_OK',sha(out/'result.json'),sha(out/'handoff.png'))


if __name__=='__main__':
    require(len(sys.argv)==2,'new run')
    main(sys.argv[1])
