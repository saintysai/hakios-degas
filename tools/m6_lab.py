"""M6 on hackipantat. One new parent, unchanged M4/M5 children. Never access a device."""
from pathlib import Path
import json
import re
import socket
import subprocess as sp
import sys
import time
import zlib
from tools import m2_lab as m2,m3_lab as m3,m5_lab as last,m5_verify as prev,m6_trace as trace
from tools.m2_lab import ROOT,require,request,approve,sha,put,Q,E,BIOS

LAB=ROOT/'experiments/m6'
M5=ROOT/'work/m5-run-01'
SOURCES=[Path(__file__).resolve(),Path(trace.__file__),LAB/'chooser.c']


def check():
    require(socket.gethostname()=='hackipantat' and ROOT==Path('/home/boxd/HakiOS-degas'),'Boxd only')
    sp.run(['sha256sum','-c','--quiet','reports/m5.sha256'],cwd=ROOT,check=True)
    r=json.loads(prev.REPORT.read_text())
    prev.verify(r)
    prev.boxd(r)
    data=(M5/'preview.efi').read_bytes()
    expected='#define PREVIEW_CRC 0x%08xu\n'%zlib.crc32(data)+m2.array('preview_image',data,'const UINT8')
    require((M5/'preview.inc').read_text()==expected,'embedded M5 bytes')


def helpers():
    prefix,sep,_=(last.LAB/'return.c').read_text().partition('EFI_STATUS EFIAPI efi_main(')
    require(sep and 'static int invoke(' in prefix and 'static int preview(' in prefix,'M5 helpers')
    return prefix


def build(out,env):
    inc=m2.CORE/'MdePkg/Include'
    put(out/'m5helpers.inc',helpers())
    sp.run([E/'bin/clang-18','--target=aarch64-pc-windows-msvc','-std=c11','-ffreestanding',
            '-fshort-wchar','-fno-builtin','-fno-stack-protector','-Os','-DM2_QEMU_ONLY=1',
            '-DM3_LAB=1','-DM5_DISKLESS=1','-DM6_DISKLESS=1','-Wall','-Wextra','-Werror',
            '-Wno-unused-function','-I',out,'-I',M5,'-I',last.OLD,'-I',last.LAB,'-I',last.INC,
            '-isystem',inc/'AArch64','-isystem',inc,'-c',LAB/'chooser.c','-o',out/'chooser.obj'],
           env=env,cwd=out,timeout=32,check=True)
    sp.run([E/'bin/lld-link-18','/machine:arm64','/nodefaultlib','/timestamp:0','/entry:efi_main',
            '/subsystem:efi_application','/opt:ref','/out:'+str(out/'chooser.efi'),out/'chooser.obj'],
           env=env,cwd=out,timeout=32,check=True)
    return {f:sha(out/f) for f in ('chooser.efi','m5helpers.inc')}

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
             '-device','ramfb','-bios',BIOS,'-kernel',out/'chooser.efi',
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
                    require(b'M6_FAILED' not in buf and b'M6_SUPERVISOR_TIMEOUT' not in buf and b'M2_FAIL' not in buf,('EFI failed',buf[-420:]))
            frames={}
            def paused(tag,photo=False):
                if photo:time.sleep(.65)
                request(p,'stop')
                require(approve(*poll()),'late block device')
                stops.append(tag)
                if photo and ram==512:
                    frames[tag]=m3.capture(p,out/(tag+'.png'))
                if tag!='summary':request(p,'cont')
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
                delay,holds=[],[]
                for i,tag in enumerate(trace.TAGS):
                    step('','M6_ARM',i+1)
                    armed=time.monotonic()
                    if i==1:
                        time.sleep(.4)
                        step('x','M6_IGNORED')
                    step(['','','h','a'][i],'M6_CLOSED',i+1)
                    delay.append(round((time.monotonic()-armed)*1000))
                    step('','M6_HOLD',i+1)
                    # Do nothing beyond the original deadline. A second h must be refused.
                    since=time.monotonic()
                    if i<3:
                        time.sleep(2.3)
                    step('h','M6_BLOCKED',i+1)
                    holds.append(round((time.monotonic()-since)*1000))
                    require(buf.count(b'M6_ONCE')==i+1 and buf.count(b'M6_EXPLICIT')==max(0,i-1),
                            'unrequested dispatch')
                    paused(tag,i==2)
                    if i in (1,2):
                        step('a','M6_RETRIED',i)
                    step('n','M6_NEXT',i+1)
                step('','M6_PASS')
                paused('summary',True)
                request(p,'quit')
                p.wait(timeout=5)
                result=trace.verify(buf.decode(errors='strict'))
                trace.timing(delay,holds)
                result.update(ram_mib=ram,elapsed_ms=delay,hold_ms=holds,diskless_checks=stops,
                              serial_sha256=sha(log))
                if frames:
                    require(frames['double']['sha256']!=frames['summary']['sha256'],'stale frame')
                    result['frames']=frames
                print('M6_TRIAL',ram,delay,holds,flush=True)
                return result
            finally:
                if p.poll() is None:
                    p.kill()
                    p.wait()


def main(run):
    check()
    require(re.fullmatch('m6-run-[0-9]+',run),'new directory')
    out=ROOT/'work'/run
    out.mkdir(mode=0o700)
    env=m3.environment(out)
    report=dict(run=run,board='QEMU virt',firmware=sha(BIOS),boot_ready=False,device_access=False,
                xnu_executed=False,android_executed=False,full_mu_firmware=False,
                child=sha(last.OLD/'child.efi'),preview=sha(M5/'preview.efi'),artifacts=build(out,env),
                control=trial(out,env,512,True),trials=[trial(out,env,m) for m in m3.RAM],
                sources={str(p.relative_to(ROOT)):sha(p) for p in SOURCES})
    put(out/'result.json',json.dumps(report,indent=2)+'\n')
    print('M6_OK',*[sha(out/f) for f in ('result.json','double.png','summary.png')])


if __name__=='__main__':
    main(sys.argv[1])
