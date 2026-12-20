"""Boxd-only diskless UEFI. Menu driven through an anonymous local serial pair."""
import json
from pathlib import Path
import re
import socket
import subprocess as sp
import sys
import time
import zlib
from tools import m3_lab as m3, m3_verify, m2_lab as m2, m4_model as model
from tools.m2_lab import ROOT,Q,E,BIOS,BOOT,DARWIN,sha,put,require,request,approve

LAB=ROOT/'experiments/m4'
OLD=ROOT/'work/m3-run-01'
DISPLAY='ramfb'


def check():
    m3.check()
    sp.run(['sha256sum','--quiet','-c','reports/m3.sha256'],cwd=ROOT,check=True)
    r=json.loads(m3_verify.RESULT.read_text())
    m3_verify.verify(r)
    m3_verify.boxd(r)
    for path,h in json.loads((m3.M2/'result.json').read_text())['sources']['parser_inputs'].items():
        require(sha(OLD/'parser'/path)==h,path)


def build(out,env):
    # Reuse the verified parser, generated includes and test inputs. Only compile M4.
    for name in ['MuPathAndLoad.inc','MuStart.inc','expected.inc']:
        require(sha(OLD/name)==sha(m3.M2/name),'M2 includes')
    src=(m3.LAB/'console.c').read_text().split('static int panel(')[0]
    require('static void line(' in src and 'static void rect(' in src,'GOP helpers')
    put(out/'m3gfx.inc',src)
    def run(cmd):
        sp.run(cmd,env=env,cwd=out,check=True,timeout=35)
    def compile_one(name):
        inc=m2.CORE/'MdePkg/Include'
        flags=(['-I',OLD/'parser','-Wno-unused-function','-Wno-unused-variable'] if name=='layout'
               else ['-isystem',inc/'AArch64','-isystem',inc])
        run([E/'bin/clang-18','--target=aarch64-pc-windows-msvc','-std=c11','-ffreestanding',
             '-fshort-wchar','-fno-builtin','-fno-stack-protector','-Os','-DM2_QEMU_ONLY=1',
             '-DM3_LAB=1','-DM4_QEMU=1','-Wall','-Wextra','-Werror','-I',out,'-I',LAB,
             '-I',OLD,*flags,'-c',LAB/(name+'.c'),'-o',out/(name+'.obj')])
    def link(name,*objs):
        run([E/'bin/lld-link-18','/machine:arm64','/nodefaultlib','/timestamp:0',
             '/entry:efi_main','/subsystem:efi_application','/opt:ref',
             '/out:'+str(out/(name+'.efi')),*[out/(item+'.obj') for item in objs]])
    compile_one('layout')
    compile_one('client')
    link('child','client','layout')
    child=(out/'child.efi').read_bytes()
    # Retain the four previously validated input arrays, never the M3 child.
    samples=(OLD/'fixtures.inc').read_text().splitlines()[2:]
    require(len(samples)==4 and all(('_Alignas(16) static UINT8 '+k+'[]={') in line
              for line,k in zip(samples,['good','bad_entry','bad_layout','extra'])),'input arrays')
    put(out/'fixtures.inc','#define PROBE_CRC 0x%08xu\n'%zlib.crc32(child)+
        m2.array('probe',child,'const UINT8')+'\n'.join(samples)+'\n')
    compile_one('menu')
    link('parent','menu')
    return {f:sha(out/f) for f in ('parent.efi','child.efi','m3gfx.inc','fixtures.inc')}


def trial(out,env,ram,control=False):
    require(ram in m3.RAM,'emulator RAM')
    extra=['-blockdev','driver=null-co,node-name=dummy,read-only=on,size=8388608',
           '-device','virtio-blk-device,drive=dummy'] if control else []
    log=out/(('control' if control else str(ram))+'.txt')
    host,guest=socket.socketpair(socket.AF_UNIX,socket.SOCK_STREAM)
    with host,guest,log.open('xb') as serial:
        host.settimeout(.3)
        fd=guest.fileno()
        cmd=[Q/'bin/qemu-system-aarch64','-L',Q/'share/qemu','-machine','virt,accel=tcg',
             '-cpu','cortex-a76','-m',str(ram)+'M','-smp','1','-display','none','-nodefaults',
             '-no-user-config','-nic','none','-monitor','none','-no-reboot','-S','-qmp','stdio',
             '-device',DISPLAY,'-bios',BIOS,'-kernel',out/'parent.efi',
             '-chardev','socket,id=ui,fd='+str(fd),'-serial','chardev:ui',*extra]
        with sp.Popen(cmd,pass_fds=(fd,),stdin=sp.PIPE,stdout=sp.PIPE,text=True,env=env) as p:
            guest.close()
            buf=bytearray()
            def poll():
                return (request(p,'query-status'),request(p,'query-block'),request(p,'query-named-block-nodes'))
            def expect(marker,n=1):
                until=time.monotonic()+20
                while buf.count(marker)<n:
                    require(time.monotonic()<until,('timeout',marker,buf[-200:]))
                    try:
                        part=host.recv(4096)
                    except TimeoutError:
                        continue
                    require(part and len(buf)+len(part)<65536,'serial size')
                    serial.write(part)
                    serial.flush()
                    buf.extend(part)
                    require(not any(b in buf for b in (b'M4_ERROR',b'M4_TIMEOUT',b'M4_FAIL',b'M2_FAIL')),
                            ('EFI error',buf[-230:]))
            def snapshot(name):
                time.sleep(.65)
                request(p,'stop')
                require(approve(*poll()),'unexpected block IO')
                return m3.capture(p,out/(name+'.png')) if ram==m3.RAM[0] else None
            try:
                require('QMP' in json.loads(p.stdout.readline()),'QMP greeting')
                request(p,'qmp_capabilities')
                state,devs,nodes=poll()
                if not approve(state,devs,nodes):
                    require(control and len(devs)==len(nodes)==1 and nodes[0]['drv']=='null-co'
                            and nodes[0]['ro'] and state['status']=='prelaunch','unexpected storage')
                    request(p,'quit')
                    p.wait(timeout=5)
                    require(host.recv(128)==b'','control emitted data')
                    return dict(decision='denied_before_cpu',nodes=['null-co'],markers=[])
                require(not control,'missing sentinel')
                request(p,'cont')
                expect(b'M4_MENU_READY')
                menu=snapshot('menu')
                request(p,'cont')
                for key,marker,count in [(b'x',b'M4_KEY_DENIED',1),(b'a',b'M4_ANDROID_BLOCKED',1),
                                         (b'h',b'M4_KEY_DENIED',2),(b'b',b'M4_BACK',1),
                                         (b'h',b'M4_LAB_ONLY',1)]:
                    host.sendall(key)
                    expect(marker,count)
                expect(b'M4_COMPLETE')
                done=snapshot('layout')
                request(p,'quit')
                p.wait(timeout=5)
                result=model.verify_trace(buf.decode(errors='replace'),ram)
                if menu:
                    require(menu['sha256']!=done['sha256'],'identical frames')
                    result['frames']=dict(menu=menu,layout=done)
                print('M4_TRIAL',ram,result['original_mib'],result['selected_mib'],flush=True)
                return result
            finally:
                if p.poll() is None:
                    p.kill()
                    p.wait()


def main(name):
    check()
    require(re.fullmatch('m4-run-[0-9]+',name),'new run directory')
    out=ROOT/'work'/name
    out.mkdir(mode=0o700)
    env=m3.environment(out)
    result=dict(run=name,board='QEMU virt',firmware=sha(BIOS),boot_ready=False,
                xnu_executed=False,android_executed=False,device_access=False,full_mu_firmware=False,
                artifacts=build(out,env),control=trial(out,env,512,True),
                trials=[trial(out,env,ram) for ram in m3.RAM])
    require(len({t['selected_mib'] for t in result['trials']})==2,'placement did not move')
    result['sources']={str(p.relative_to(ROOT)):sha(p) for p in
                       [Path(__file__).resolve(),Path(model.__file__),*sorted(LAB.iterdir())] if p.is_file()}
    put(out/'result.json',json.dumps(result,indent=2)+'\n')
    print('M4_OK',*[sha(out/f) for f in ['result.json','menu.png','layout.png']])


if __name__=='__main__':
    main(sys.argv[1])
