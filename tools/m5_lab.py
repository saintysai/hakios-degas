"""Boxd-only diskless QEMU recovery tests. No OS or external boot inputs."""
from pathlib import Path
import json
import re
import socket
import subprocess as sp
import sys
import time
import zlib
from tools import m2_lab as m2,m3_lab as m3,m4_verify as prev,m5_trace as trace
from tools.m2_lab import ROOT,require,request,approve,sha,put,Q,E,BIOS

LAB=ROOT/'experiments/m5'
OLD=ROOT/'work/m4-run-01'
INC=ROOT/'work/m3-run-01'
SOURCES=[Path(__file__).resolve(),Path(trace.__file__),*[LAB/x for x in ('return.c','pressure.h','preview.c')]]


def check():
    require(socket.gethostname()=='hackipantat' and ROOT==Path('/home/boxd/HakiOS-degas'),'Boxd only')
    sp.run(['sha256sum','-c','--quiet','reports/m4.sha256'],cwd=ROOT,check=True)
    r=json.loads(prev.REPORT.read_text())
    prev.verify(r)
    prev.boxd(r)
    first=(OLD/'fixtures.inc').read_text().splitlines()[:2]
    child=(OLD/'child.efi').read_bytes()
    require(first==['#define PROBE_CRC 0x%08xu'%zlib.crc32(child),
            m2.array('probe',child,'const UINT8').strip()],'M4 EFI embedded exactly')
    for f in ('MuPathAndLoad.inc','MuStart.inc'):
        require(sha(INC/f)==sha(m3.M2/f),'M2 paths')


def build(out,env):
    inc=m2.CORE/'MdePkg/Include'
    for unit in ('preview','return'):
        sp.run([E/'bin/clang-18','--target=aarch64-pc-windows-msvc','-std=c11','-ffreestanding',
                '-fshort-wchar','-fno-builtin','-fno-stack-protector','-Os','-DM2_QEMU_ONLY=1',
                '-DM3_LAB=1','-DM5_DISKLESS=1','-Wall','-Wextra','-Werror','-Wno-unused-function',
                '-I',out,'-I',OLD,'-I',LAB,'-I',INC,'-isystem',inc/'AArch64','-isystem',inc,
                '-c',LAB/(unit+'.c'),'-o',out/(unit+'.obj')],env=env,cwd=out,timeout=32,check=True)
        sp.run([E/'bin/lld-link-18','/machine:arm64','/nodefaultlib','/timestamp:0',
                '/entry:efi_main','/subsystem:efi_application','/opt:ref',
                '/out:'+str(out/(unit+'.efi')),out/(unit+'.obj')],env=env,cwd=out,timeout=32,check=True)
        if unit=='preview':
            data=(out/'preview.efi').read_bytes()
            put(out/'preview.inc','#define PREVIEW_CRC 0x%08xu\n'%zlib.crc32(data)+
                m2.array('preview_image',data,'const UINT8'))
    return {f:sha(out/f) for f in ('preview.efi','return.efi','preview.inc')}


def trial(out,env,ram,control=False):
    require(ram in m3.RAM,'guest size')
    log=out/(('control' if control else str(ram))+'.txt')
    extra=['-blockdev','driver=null-co,node-name=dummy,read-only=on,size=8388608',
           '-device','virtio-blk-device,drive=dummy'] if control else []
    host,guest=socket.socketpair()
    with host,guest,log.open('xb') as stream:
        host.settimeout(.3)
        fd=guest.fileno()
        cmd=[Q/'bin/qemu-system-aarch64','-L',Q/'share/qemu','-machine','virt,accel=tcg',
             '-cpu','cortex-a76','-m',str(ram)+'M','-smp','1','-display','none','-nodefaults',
             '-no-user-config','-nic','none','-monitor','none','-no-reboot','-S','-qmp','stdio',
             '-device','ramfb','-bios',BIOS,'-kernel',out/'return.efi',
             '-chardev','socket,id=ui,fd='+str(fd),'-serial','chardev:ui',*extra]
        with sp.Popen(cmd,pass_fds=(fd,),stdin=sp.PIPE,stdout=sp.PIPE,text=True,env=env) as p:
            guest.close()
            buf=bytearray()
            stops=[]
            def poll():
                return request(p,'query-status'),request(p,'query-block'),request(p,'query-named-block-nodes')
            def step(key,marker,n=1):
                if key:
                    host.sendall(key.encode())
                end=time.monotonic()+18
                while buf.count(marker.encode())<n:
                    require(time.monotonic()<end,('timeout',marker,buf[-300:]))
                    try:
                        block=host.recv(4096)
                    except TimeoutError:
                        continue
                    require(block and len(buf)+len(block)<65536,'serial stopped')
                    stream.write(block)
                    stream.flush()
                    buf.extend(block)
                    require(b'M5_FAILED' not in buf and b'M2_FAIL' not in buf,('EFI failed',buf[-420:]))
            frames={}
            def paused(tag,photo=False):
                if photo:time.sleep(.65)
                request(p,'stop')
                require(approve(*poll()),'late block device')
                stops.append(tag)
                if photo and ram==512:
                    frames[tag]=m3.capture(p,out/(tag+'.png'))
                if tag!='retry':request(p,'cont')
            try:
                require('QMP' in json.loads(p.stdout.readline()),'QMP')
                request(p,'qmp_capabilities')
                state,devs,nodes=poll()
                if not approve(state,devs,nodes):
                    require(control and len(devs)==len(nodes)==1 and nodes[0]['drv']=='null-co'
                            and nodes[0]['ro'] and state['status']=='prelaunch','unexpected storage')
                    request(p,'quit')
                    p.wait(timeout=5)
                    require(host.recv(128)==b'','control emitted output')
                    return dict(decision='denied_before_cpu',nodes=['null-co'],markers=[])
                require(not control,'missing sentinel')
                stops.append('prelaunch')
                request(p,'cont')
                step('','M5_READY')
                step('x','M5_DENIED')
                step('a','M5_MANUAL')
                paused('manual')
                step('h','M5_DENIED',2)
                step('b','M5_BACK')
                for i in range(1,6):
                    step('h','M5_RECOVERED',i)
                    paused('recovery' if i==5 else 'case'+str(i),i==5)
                    step('h','M5_DENIED',2+i)
                    step('b','M5_BACK',1+i)
                step('h','M5_PASS')
                paused('retry',True)
                request(p,'quit')
                p.wait(timeout=5)
                result=trace.verify(buf.decode(errors='replace'),ram)
                if frames:
                    require(frames['recovery']['sha256']!=frames['retry']['sha256'],'stale frame')
                    result['frames']=frames
                result['diskless_checks']=stops
                print('M5_TRIAL',ram,result['pages_released'],result['recovered'],flush=True)
                return result
            finally:
                if p.poll() is None:
                    p.kill()
                    p.wait()


def main(run):
    check()
    require(re.fullmatch('m5-run-[0-9]+',run),'new directory')
    out=ROOT/'work'/run
    out.mkdir(mode=0o700)
    env=m3.environment(out)
    report=dict(run=run,board='QEMU virt',firmware=sha(BIOS),boot_ready=False,device_access=False,
                xnu_executed=False,android_executed=False,full_mu_firmware=False,
                previous_efi=sha(OLD/'child.efi'),artifacts=build(out,env),
                control=trial(out,env,512,True),trials=[trial(out,env,m) for m in m3.RAM],
                sources={str(p.relative_to(ROOT)):sha(p) for p in SOURCES})
    put(out/'result.json',json.dumps(report,indent=2)+'\n')
    print('M5_OK',*[sha(out/f) for f in ('result.json','recovery.png','retry.png')])


if __name__=='__main__':
    main(sys.argv[1])
