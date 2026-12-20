"""Build one QEMU-only UEFI measurement. Generate a blank PE from size metadata, never OS bytes."""
import json
import re
import struct
import subprocess as sp
import sys
import time
import zlib
from pathlib import Path
from tools import m4_lab, m4_ufs, m3_lab, m2_lab as lab
from tools.m2_lab import ROOT, BIOS, Q, E, sha, require, put, approve, request

SOURCE=ROOT/'experiments/m4-pe/mapping.c'
RUNNER=Path(__file__).resolve()
STOCK=json.loads(m4_ufs.REPORT.read_text())['stock']
RAW=STOCK['raw_bytes']
FULL=STOCK['pe_size']
STAGE=m4_ufs.MU['gce_start']-m4_ufs.MU['start']
ALN=STOCK['section_alignment']
DATA=STOCK['sections'][1]['rva']


def shape():
    require(0<RAW<STAGE<FULL<40<<20 and ALN==65536 and STAGE%4096==0,'size range')
    hdr=bytearray(512)
    hdr[:2]=b'MZ'
    struct.pack_into('<I',hdr,60,64)
    struct.pack_into('<4sHHIIIHH',hdr,64,b'PE\0\0',0xaa64,2,0,0,0,160,0x206)
    text,data=STOCK['sections']
    require(text['rva']==ALN and text['rva']+text['virtual_size']==DATA and
            data['rva']+data['file_bytes']==RAW and data['rva']+data['virtual_size']==FULL,
            'section sizes')
    opt=88
    struct.pack_into('<HBBIIIII',hdr,opt,0x20b,0,0,text['file_bytes'],data['file_bytes'],
                     FULL-RAW,ALN,ALN)
    struct.pack_into('<II',hdr,opt+32,ALN,512)
    struct.pack_into('<II',hdr,opt+56,FULL,ALN)
    struct.pack_into('<H',hdr,opt+68,10)
    struct.pack_into('<I',hdr,opt+108,6)
    for i,s in enumerate((text,data)):
        require(s['file_start']==s['rva'] and s['name']==('.text','.data')[i],'synthetic pair')
        struct.pack_into('<8sIIII12xI',hdr,opt+160+i*40,s['name'].encode(),s['virtual_size'],
                         s['rva'],s['file_bytes'],s['file_start'],(0x60000020,0xc0000040)[i])
    return bytes(hdr)


def reference_crc():
    # Incrementally compute the source CRC including the guard without retaining a 35 MiB image.
    hdr=shape()
    crc=zlib.crc32(hdr)
    for n,byte in [(DATA-len(hdr),0),(1,0x47),(RAW-DATA-2,0),(1,0x3b),(STAGE-RAW,0xa5)]:
        chunk=bytes([byte])*65536
        while n:
            size=min(n,len(chunk))
            crc=zlib.crc32(chunk[:size],crc)
            n-=size
    return crc


def trace(text):
    clean=re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]','',text)
    require(re.findall(r'PE_[A-Z_]+',clean)==['PE_BEGIN','PE_RANGE','PE_UNLOADED'],'PE markers')
    records=re.findall(r'PE_RANGE((?: [0-9A-F]{16}){4})(?:\s|$)',clean)
    require(len(records)==1,'one measurement')
    src,dst,before,after=map(lambda s:int(s,16),records[0].split())
    require(src>0 and dst>0 and not src%4096 and not dst%ALN and
            max(src+STAGE,dst+FULL)<1<<64 and (src+STAGE<=dst or dst+FULL<=src),'distinct allocation')
    require(before==after==reference_crc(),'source changed')
    return dict(source=src,destination=dst,file_bytes=RAW,loaded_bytes=FULL,
                zero_fill_bytes=FULL-RAW,source_crc='%08x'%before,disjoint=True,unloaded=True)


def trial(out,env,control):
    extra=['-blockdev','driver=null-co,node-name=dummy,read-only=on,size=8388608',
           '-device','virtio-blk-device,drive=dummy'] if control else []
    log=out/('control.txt' if control else 'ram.txt')
    require(not log.exists() and not log.is_symlink(),'new paths')
    cmd=[Q/'bin/qemu-system-aarch64','-L',Q/'share/qemu','-machine','virt,accel=tcg',
         '-cpu','cortex-a76','-m','512M','-smp','1','-display','none','-nodefaults',
         '-no-user-config','-nic','none','-monitor','none','-no-reboot','-S','-qmp','stdio',
         '-bios',BIOS,'-kernel',out/'mapping.efi','-serial','file:'+str(log),*extra]
    with sp.Popen(cmd,stdin=sp.PIPE,stdout=sp.PIPE,text=True,env=env) as p:
        try:
            def poll():
                return request(p,'query-status'),request(p,'query-block'),request(p,'query-named-block-nodes')
            require('QMP' in json.loads(p.stdout.readline()),'QMP')
            request(p,'qmp_capabilities')
            state,devs,nodes=poll()
            if not approve(state,devs,nodes):
                require(control and len(devs)==len(nodes)==1 and nodes[0]['drv']=='null-co'
                        and nodes[0]['ro'] and state['status']=='prelaunch','storage')
                request(p,'quit')
                p.wait(timeout=5)
                require(log.stat().st_size==0,'unexpected output')
                return 'denied_before_cpu'
            require(not control,'missing sentinel')
            request(p,'cont')
            end=time.monotonic()+35
            while time.monotonic()<end:
                time.sleep(.1)
                require(log.stat().st_size<65536,'log limit')
                raw=log.read_bytes()
                if b'PE_UNLOADED' in raw or b'PE_FAIL' in raw:
                    break
            request(p,'stop')
            require(approve(*poll()),'late storage')
            request(p,'quit')
            p.wait(timeout=5)
            return trace(log.read_text(errors='replace'))
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()


def main(run):
    m4_lab.check()
    m4_ufs.audit_mu()
    m4_ufs.verify(json.loads(m4_ufs.REPORT.read_text()))
    require(re.fullmatch(r'm4-pe-[0-9]+',run),'new run name')
    out=ROOT/'work'/run
    out.mkdir(mode=0o700)
    env=m3_lab.environment(out)
    inc=lab.CORE/'MdePkg/Include'
    constants=dict(RAW=RAW,FULL=FULL,STAGE=STAGE,ALIGNMENT=ALN,DATA=DATA)
    put(out/'shape.inc',''.join('#define %s %dULL\n'%kv for kv in constants.items())+
        'static const UINT8 header[]={' + ','.join(map(str,shape()))+'};\n')
    sp.run([E/'bin/clang-18','--target=aarch64-pc-windows-msvc','-std=c11','-ffreestanding',
             '-fshort-wchar','-fno-builtin','-fno-stack-protector','-Os','-DM4_DISKLESS=1',
             '-Wall','-Wextra','-Werror','-I',out,'-isystem',inc/'AArch64','-isystem',inc,
             '-c',SOURCE,'-o',out/'mapping.obj'],cwd=out,env=env,check=True,timeout=30)
    sp.run([E/'bin/lld-link-18','/machine:arm64','/nodefaultlib','/timestamp:0',
            '/entry:efi_main','/subsystem:efi_application','/opt:ref','/out:'+str(out/'mapping.efi'),
            out/'mapping.obj'],cwd=out,env=env,check=True,timeout=30)
    result=dict(run=run,board='QEMU virt',ram_mib=512,firmware=sha(BIOS),
                guest=sha(out/'mapping.efi'),source=sha(SOURCE),runner=sha(RUNNER),
                input=sha(m4_ufs.REPORT),synthetic_only=True,started_image=False,
                device_access=False,boot_ready=False,control=trial(out,env,True),mapping=trial(out,env,False))
    put(out/'result.json',json.dumps(result,indent=2)+'\n')
    print('M4_PE_OK',sha(out/'result.json'))


if __name__=='__main__':
    main(sys.argv[1])
