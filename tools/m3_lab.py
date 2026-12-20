"""M3. Reserved pages in emulated firmware only. No external payload or device inputs."""
import json
import os
from pathlib import Path
import re
import socket
import subprocess as sp
import sys
import time
import zlib
from tools import m2_lab as prev
from tools.m2_lab import ROOT, CACHE, E, Q, BIOS, DARWIN, BOOT, sha, require, git, put, request, approve

LAB=ROOT/'experiments/m3'
M2=ROOT/'work/m2-run-01'
RAM=(512,768)
ACCEPT=['M3_CLAIM_OK','M3_DMA_DENIED','M3_GUARDS_OK','M3_RELEASED']
EXPECTED=prev.MARKS[:6]+ACCEPT+prev.MARKS[6:]+['M3_DRAW']


def check():
    require(socket.gethostname()=='hackipantat' and ROOT==Path('/home/boxd/HakiOS-degas'),'Boxd only')
    for d in [CACHE,CACHE/'efi2']:
        sp.run(['sha256sum','--quiet','-c','packages.sha256'],cwd=d,check=True)
    for f in ['source-01.sha256','m1.sha256','m2.sha256']:
        sp.run(['sha256sum','--quiet','-c',ROOT/'reports'/f],cwd=ROOT,check=True)
    sp.run([sys.executable,'-B','-m','tools.m2_verify','boxd'],cwd=ROOT,check=True)
    require(sha(BIOS)==json.loads((ROOT/'reports/m1-qemu.json').read_text())['firmware_sha256'],'BIOS')


def environment(out):
    return {'PATH':'/usr/bin:/bin','HOME':str(out),'LC_ALL':'C','TMPDIR':str(out),
            'QEMU_MODULE_DIR':str(Q/'lib/x86_64-linux-gnu/qemu'),
            'LD_LIBRARY_PATH':':'.join(str(p) for p in
            [E/'lib/x86_64-linux-gnu',E/'lib/llvm-18/lib',Q/'lib/x86_64-linux-gnu'])}


def build(out,env):
    info=prev.source(out)
    parser=out/'parser'
    window=parser/'src/window.c'
    put(window,git(DARWIN,'show','HEAD:'+BOOT+'src/window.c'))
    cases=out/'upstream_tests.c'
    put(cases,git(DARWIN,'show','HEAD:workbench/loader_window_test.c'))
    def run(cmd):
        return sp.run(cmd,env=env,cwd=out,check=True,timeout=28)
    run(['gcc','-std=c11','-O1','-DM3_LAB','-Wall','-Wextra','-Werror',
         '-fsanitize=undefined','-fno-sanitize-recover=all',LAB/'host_checks.c','-o',out/'policy'])
    res=sp.check_output([out/'policy'],env=env,timeout=8,text=True).strip()
    require(re.fullmatch('POLICY_CHECKS=[0-9]+',res),res)
    print(res,flush=True)
    run(['gcc','-std=gnu11','-O1','-fno-builtin','-I',parser,cases,'-o',out/'upstream'])
    names=sp.check_output([out/'upstream'],env=env,timeout=6,text=True).splitlines()
    require(len(names)==16 and len(set(names))==16,'Unexpected test inventory')
    for name in names:
        run([out/'upstream',name])
    expected=prev.apple_tree()
    put(out/'expected.inc',prev.array('expected_tree',expected,'const uint8_t'))
    # Use the M2 reference fixture and derive only two deliberately invalid copies.
    good=(M2/'good.xnup').read_bytes()
    extra=(M2/'extra.xnup').read_bytes()
    report=json.loads((M2/'result.json').read_text())
    require(sha(M2/'good.xnup')==report['build']['xnup_sha256'] and
            len(extra)==592 and extra[8:-64]==good[8:-24] and
            extra[-64:]==b'usb'.ljust(16,b'\0')+bytes([2])+bytes(7)+b'1'+bytes(39),
            'M2 fixture mismatch')
    broken=bytearray(good)
    broken[24:28]=bytes([255])*4
    layout=bytearray(good)
    layout[32:36]=bytes(4)
    inc=prev.CORE/'MdePkg/Include'
    def compile_one(name):
        flags=(['-I',parser,'-Wno-unused-function','-Wno-unused-variable'] if name=='probe'
               else ['-isystem',inc/'AArch64','-isystem',inc])
        run([E/'bin/clang-18','--target=aarch64-pc-windows-msvc','-std=c11',
             '-ffreestanding','-fshort-wchar','-fno-builtin','-fno-stack-protector',
             '-Os','-DM2_QEMU_ONLY=1','-DM3_LAB=1','-Wall','-Wextra','-Werror','-I',out,*flags,
             '-c',LAB/(name+'.c'),'-o',out/(name+'.obj')])
    def link(name,*objs):
        run([E/'bin/lld-link-18','/machine:arm64','/nodefaultlib','/timestamp:0',
             '/entry:efi_main','/subsystem:efi_application','/opt:ref',
             '/out:'+str(out/(name+'.efi')),*[out/(item+'.obj') for item in objs]])
    compile_one('probe')
    compile_one('client')
    link('child','client','probe')
    child=(out/'child.efi').read_bytes()
    test=dict(good=good,bad_entry=broken,bad_layout=layout,extra=extra)
    put(out/'fixtures.inc','#define PROBE_CRC 0x%08xu\n'%zlib.crc32(child)+
        prev.array('probe',child,'const UINT8')+''.join(prev.array(k,v,'UINT8') for k,v in test.items()))
    compile_one('console')
    link('parent','console')
    return dict(upstream=names,checks=int(res.split('=')[1]),window_sha256=sha(window),
                suite_sha256=sha(cases),darwin=info['darwin'],mu=info['mu'],headers=info['headers_verified'],
                child=sha(out/'child.efi'),parent=sha(out/'parent.efi'))


def trace(text,ram):
    tokens=re.findall(r'\bM[23]_[A-Z_]+\b(?![=])',text)
    require(tokens==EXPECTED,('unexpected serial',tokens))
    metadata=re.findall(r'M3_BASE=([0-9A-F]{16}) M3_DESCRIPTORS=([0-9A-F]{16})',text)
    require(len(metadata)==1,'one successful claim required')
    base,count=(int(v,16) for v in metadata[0])
    require(base>0 and base%(32<<20)==0 and 1<=count<=512,'memory result')
    return dict(ram_mib=ram,window_mib=32,descriptors=count,guest_base_mib=base>>20,
                nodes_before=[],nodes_after=[],markers=tokens)


def capture(p,path):
    require(not path.exists(),'capture already exists')
    p.stdin.write(json.dumps(dict(execute='screendump',
                  arguments=dict(filename=str(path),format='png')))+'\n')
    p.stdin.flush()
    while True:
        msg=json.loads(p.stdout.readline())
        if 'event' not in msg:
            require('return' in msg,msg)
            break
    from PIL import Image
    with Image.open(path) as frame:
        colors=frame.convert('RGB').getcolors(200000)
        require(colors and all(any(rgb==c and n>20 for n,rgb in colors)
              for c in [(89,231,197),(234,243,255),(10,18,30)]),'missing console pixels')
        return dict(size=list(frame.size),sha256=sha(path))


def trial(out,env,ram,control=False,display='ramfb'):
    require(ram in RAM and display in ['ramfb','virtio-gpu-pci'],'virtual hardware')
    label='control' if control else str(ram)
    log=out/(label+'.txt')
    extra=['-blockdev','driver=null-co,node-name=dummy,read-only=on,size=8388608',
           '-device','virtio-blk-device,drive=dummy'] if control else []
    cmd=[Q/'bin/qemu-system-aarch64','-L',Q/'share/qemu','-machine','virt,accel=tcg',
         '-cpu','cortex-a76','-m',str(ram)+'M','-smp','1','-display','none','-nodefaults',
         '-no-user-config','-nic','none','-monitor','none','-no-reboot','-S','-qmp','stdio',
         '-device',display,'-bios',BIOS,'-kernel',out/'parent.efi','-serial','file:'+str(log),*extra]
    require(not log.exists(),'existing log')
    with sp.Popen(cmd,stdin=sp.PIPE,stdout=sp.PIPE,text=True,env=env) as p:
        def poll():
            return (request(p,'query-status'),request(p,'query-block'),request(p,'query-named-block-nodes'))
        try:
            require('QMP' in json.loads(p.stdout.readline()),'QMP')
            request(p,'qmp_capabilities')
            state,devices,nodes=poll()
            if not approve(state,devices,nodes):
                require(control and len(devices)==len(nodes)==1 and nodes[0]['drv']=='null-co'
                        and nodes[0]['ro'] and state['status']=='prelaunch','storage')
                request(p,'quit')
                p.wait(timeout=5)
                require(not log.exists() or log.stat().st_size==0,'control output')
                return dict(decision='denied_before_cpu',nodes=['null-co'],markers=[])
            require(not control,'missing sentinel')
            request(p,'cont')
            until=time.monotonic()+32
            while time.monotonic()<until:
                data=log.read_bytes() if log.is_file() else b''
                if b'M3_DRAW' in data or b'M2_FAIL' in data or b'M3_ERROR' in data:
                    break
                time.sleep(.075)
            time.sleep(1)
            request(p,'stop')
            require(approve(*poll()),'late media')
            report=trace(log.read_text(errors='replace'),ram)
            if ram==RAM[0]:
                report['screen']=capture(p,out/'uefi.png')
            request(p,'quit')
            p.wait(timeout=6)
            print(report,flush=True)
            return report
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()


def main(name,display='ramfb'):
    check()
    require(re.fullmatch('m3-run-[0-9]+',name),'new directory')
    out=ROOT/'work'/name
    out.mkdir(mode=0o700)
    env=environment(out)
    info=dict(run=name,device_access=False,boot_ready=False,xnu_executed=False,
              full_mu_firmware=False,board='QEMU virt',display=display,firmware=sha(BIOS),
              build=build(out,env),control=trial(out,env,RAM[0],True,display),
              trials=[trial(out,env,n,False,display) for n in RAM])
    require(len({t['guest_base_mib'] for t in info['trials']})==len(RAM),'placement did not move')
    info['sources']={str(p.relative_to(ROOT)):sha(p) for p in [Path(__file__).resolve(),*sorted(LAB.iterdir())] if p.is_file()}
    put(out/'result.json',json.dumps(info,indent=2)+'\n')
    print('M3_OK',sha(out/'result.json'),sha(out/'uefi.png'))


if __name__=='__main__':
    main(*sys.argv[1:])
