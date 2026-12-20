"""Boxd M2. Build a parser-only ARM64 EFI pair and run exclusively on diskless QEMU."""
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import struct
import subprocess as sp
import sys
import time
import zlib

from tools.m1_guarded import ROOT, CACHE, E, Q, BIOS, approve, request, require, sha

LAB = ROOT/'experiments/m2'
REF = ROOT/'upstream'
MU = REF/'mu-degas-01'
CORE = REF/'mu-headers-01'
DARWIN = REF/'darwin27'
BOOT = 'arch/arm64/boot/'
DXE = 'mu/Platforms/Xiaomi/degasPkg/Drivers/CheckpointDxe/'
BASECORE = '7e2a44a7129856365a8d71eff83de38877b47e66'
FILES = ('efi.h','src/base.c','src/xnu.h','src/conventions.h','src/payload.c',
         'src/devicetree.c','mkpayload.py')
MARKS = ['M2_MU_READY','M2_DENY_CRC','M2_DENY_SHORT','M2_DENY_ENTRY','M2_DENY_EXTRA',
         'M2_DENY_LAYOUT','M2_XNUP_OK','M2_MACH_LAYOUT_OK','M2_TREE_MATCH',
         'M2_RETURN_OK','M2_COMPLETE']


def put(path, data):
    with path.open('xb') as stream:
        stream.write(data if isinstance(data,bytes) else data.encode())


def git(repo,*args):
    return sp.check_output(['git','-C',repo,*args],timeout=30,
        env=dict(os.environ,GIT_TERMINAL_PROMPT='0',GIT_ALLOW_PROTOCOL='',GIT_NO_LAZY_FETCH='1'))


def source(out):
    locks = json.loads((ROOT/'upstream.lock.json').read_text())
    locks.update(json.loads((ROOT/'reports/m1-refs.json').read_text()))
    for name in locks:
        require(git(REF/name,'rev-parse','HEAD').decode().strip()==locks[name]['revision'],name)
    require(git(MU,'rev-parse','HEAD:mu/Mu_Basecore').decode().strip()==BASECORE,'Mu pin')
    # Verify header bytes against their Git objects; no checkout or submodule update.
    header_count=0
    inc=CORE/'MdePkg/Include'
    listed=set()
    for row in git(CORE,'ls-tree','-r','-z',BASECORE,'--','MdePkg/Include').split(b'\0'):
        if not row:
            continue
        info,path=row.split(b'\t',1)
        mode,kind,oid=info.split()
        header=CORE/path.decode()
        require(kind==b'blob' and mode in (b'100644',b'100755') and not header.is_symlink(),path)
        content=header.read_bytes()
        computed=hashlib.sha1(b'blob %d\0'%len(content)+content).hexdigest()
        require(computed==oid.decode(),path)
        listed.add(header)
        header_count+=1
    require(header_count>100 and listed=={f for f in inc.rglob('*') if f.is_file()},'MdePkg completeness')
    subset=out/'parser'
    (subset/'src').mkdir(parents=True)
    for rel in FILES:
        put(subset/rel,git(DARWIN,'show','HEAD:'+BOOT+rel))
    # Reuse actual degas EFI call sites, never copy the BDS or hardware paths.
    main=git(MU,'show','HEAD:'+DXE+'MainlineBoot.h').decode().splitlines()
    checkpoint=git(MU,'show','HEAD:'+DXE+'Checkpoint.c').decode()
    require('#include "MainlineBoot.h"' in checkpoint and 'MainlineBoot(Gop)' in checkpoint,'fork routing')
    lines=[*range(411,416),435,436,457,458,463]
    selected=[main[i-1].strip() for i in lines]
    require('MEMMAP_DEVICE_PATH' in selected[0] and 'MAINLINE_IMAGE_CRC' in selected[6],
            'fork path/CRC mismatch')
    require(re.findall(r'gBS->(\w+)', ' '.join(selected))==
            ['CalculateCrc32','LoadImage','HandleProtocol','StartImage'],'EFI operations changed')
    selected[8]=selected[8].removeprefix('Stage=6;')
    put(out/'MuPathAndLoad.inc','\n'.join(selected[:-1])+'\n')
    put(out/'MuStart.inc',selected[-1]+'\n')
    return dict(mu=locks[MU.name]['revision'],mu_lines=lines,mu_basecore=BASECORE,
                headers_verified=header_count,darwin=locks['darwin27']['revision'],
                parser_inputs={f:sha(subset/f) for f in FILES})


def macho():
    # Synthetic data at relative offsets only. A single read-only, non-executable segment.
    header=struct.pack('<8I',0xfeedfacf,0x100000c,0,2,2,360,0,0)
    segment=struct.pack('<II16s4Q4I',0x19,72,b'__M2DATA',0,416,0,416,1,1,0,0)
    thread=struct.pack('<4I32QQII',5,288,6,68,*([0]*32),392,0,0)
    image=header+segment+thread+b'M2-DATA-ONLY'.ljust(24,b'\0')
    require(len(image)==416,'fixture')
    return image


def apple_tree():
    def prop(key,value):
        raw=value.encode()+b'\0' if isinstance(value,str) else struct.pack('<I',value)
        return struct.pack('<32sI',key.encode(),len(raw))+raw+b'\0'*(-len(raw)%4)
    return (struct.pack('<II',2,1)+prop('name','device-tree')+prop('model','QEMU-M2')+
            struct.pack('<II',4,0)+prop('name','chosen')+prop('darwin-board','degas-lab')+
            prop('boot-args','rd=md0')+prop('fixture-size',len(b'M2-RAM-DATA\0')))


def fixtures(out,env):
    put(out/'mock.dat',macho())
    put(out/'marker.dat',b'M2-RAM-DATA\0')
    for file,flags in [('good',[]),('extra',['--usb'])]:
        # Only pack inert bytes into a local file. No USB server is linked or started.
        sp.run([sys.executable,'-B','parser/mkpayload.py','-o',file+'.xnup',
                '--cmdline','rd=md0',*flags,'kernel=mock.dat','ramdisk=marker.dat'],
               check=True,cwd=out,env=env,timeout=10)
    good=(out/'good.xnup').read_bytes()
    require(good[32:448]==macho() and good[:4]==b'XNUP','upstream layout')
    damaged=bytearray(good)
    struct.pack_into('<I',damaged,24,0xffffffff)
    layout=bytearray(good)
    layout[32:36]=bytes(4)
    return dict(good=good,extra=(out/'extra.xnup').read_bytes(),bad_entry=damaged,bad_layout=layout)


def array(name,buf,ctype):
    return '_Alignas(16) static '+ctype+' '+name+'[]={'+','.join(map(str,buf))+'};\n'


def build(out,env):
    inc=CORE/'MdePkg/Include'
    test=fixtures(out,env)
    put(out/'expected.inc',array('expected_tree',apple_tree(),'const uint8_t'))
    def compile_one(name):
        flags=(['-I',out/'parser','-Wno-unused-function','-Wno-unused-variable'] if name=='engine'
               else ['-isystem',inc/'AArch64','-isystem',inc])
        sp.run([E/'bin/clang-18','--target=aarch64-pc-windows-msvc','-std=c11',
            '-ffreestanding','-fshort-wchar','-fno-builtin','-fno-stack-protector',
            '-Os','-DM2_QEMU_ONLY=1','-Wall','-Wextra','-Werror','-I',out,*flags,
            '-c',LAB/(name+'.c'),'-o',out/(name+'.obj')],check=True,env=env,timeout=30)
    def link(name,*objects):
        sp.run([E/'bin/lld-link-18','/machine:arm64','/nodefaultlib','/timestamp:0',
                '/entry:efi_main','/subsystem:efi_application','/opt:ref',
                '/out:'+str(out/(name+'.efi')),*[out/(obj+'.obj') for obj in objects]],
               check=True,env=env,timeout=30)
    compile_one('engine')
    compile_one('child')
    link('child','child','engine')
    probe=(out/'child.efi').read_bytes()
    put(out/'fixtures.inc','#define PROBE_CRC 0x%08xu\n'%zlib.crc32(probe)+
        array('probe',probe,'const UINT8')+''.join(array(k,v,'UINT8') for k,v in test.items()))
    compile_one('parent')
    link('parent','parent')
    return dict(xnup_bytes=len(test['good']),xnup_sha256=sha(out/'good.xnup'),
                apple_tree_bytes=len(apple_tree()),apple_tree_sha256=hashlib.sha256(apple_tree()).hexdigest(),
                child_sha256=sha(out/'child.efi'),parent_sha256=sha(out/'parent.efi'))


def trial(out,env,control):
    log=out/('control.txt' if control else 'ram.txt')
    extra=['-blockdev','driver=null-co,node-name=dummy,read-only=on,size=8388608',
           '-device','virtio-blk-device,drive=dummy'] if control else []
    cmd=[Q/'bin/qemu-system-aarch64','-L',Q/'share/qemu','-machine','virt,accel=tcg',
         '-cpu','cortex-a76','-m','512M','-smp','1','-display','none','-nodefaults',
         '-no-user-config','-nic','none','-monitor','none','-no-reboot','-S','-qmp','stdio',
         '-bios',BIOS,'-kernel',out/'parent.efi','-serial','file:'+str(log),*extra]
    require(not log.exists(),'new log')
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
                return dict(decision='deny_before_cpu',nodes=['null-co'],markers=[])
            require(not control,'missing sentinel')
            request(p,'cont')
            until=time.monotonic()+36
            while time.monotonic()<until:
                data=log.read_bytes() if log.is_file() else b''
                if b'M2_COMPLETE' in data or b'M2_FAIL' in data:
                    break
                time.sleep(.08)
            request(p,'stop')
            require(approve(*poll()),'late media')
            request(p,'quit')
            p.wait(timeout=5)
            seen=re.findall(r'M2_[A-Z_]+',log.read_text(errors='replace'))
            require(seen==MARKS,('unexpected serial',seen))
            return dict(decision='allow_qemu_only',nodes_before=[],nodes_after=[],markers=seen)
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()


def run(label):
    require(socket.gethostname()=='hackipantat' and ROOT==Path('/home/boxd/HakiOS-degas'),'Boxd only')
    require(re.fullmatch('m2-run-[0-9]+',label),'new run path')
    out=ROOT/'work'/label
    out.mkdir(mode=0o700)
    for d in [CACHE,CACHE/'efi2']:
        sp.run(['sha256sum','-c','--quiet','packages.sha256'],cwd=d,check=True)
    for f in ('source-01.sha256','m1.sha256'):
        sp.run(['sha256sum','-c','--quiet',ROOT/'reports'/f],cwd=ROOT,check=True)
    require(sha(BIOS)==json.loads((ROOT/'reports/m1-qemu.json').read_text())['firmware_sha256'],'UEFI')
    env={'PATH':'/usr/bin:/bin','HOME':str(out),'LC_ALL':'C','TMPDIR':str(out),
         'LD_LIBRARY_PATH':':'.join(str(p) for p in
           [E/'lib/x86_64-linux-gnu',E/'lib/llvm-18/lib',Q/'lib/x86_64-linux-gnu'])}
    info=dict(run=label,board='QEMU virt',firmware='Ubuntu QEMU_EFI.fd',device_access=False,
              boot_ready=False,xnu_executed=False,full_mu_firmware=False,
              sources=source(out),build=build(out,env),
              control=trial(out,env,True),ram=trial(out,env,False))
    info['inputs']={str(p.relative_to(ROOT)):sha(p) for p in [Path(__file__).resolve(),*sorted(LAB.iterdir())] if p.is_file()}
    put(out/'result.json',json.dumps(info,indent=2)+'\n')
    print(info['ram'])


if __name__=='__main__':
    run(sys.argv[1])
