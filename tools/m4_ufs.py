"""Read-only comparison. No packer imports, output images, paths from users or live hardware."""
import ast
import hashlib
import json
import re
import struct
import sys
import zlib
from tools import inspect_degas as archive, m1_offline, m2_lab as m2
from tools.m2_lab import ROOT, require
from tools.inspect_degas import u32

REPORT = ROOT/'reports/m4-ufs.json'
M1 = json.loads((ROOT/'reports/m1-os306.json').read_text())
REV = json.loads((ROOT/'reports/m1-refs.json').read_text())['mu-degas-01']['revision']
# Transcribed for the split host audit. Check all constants against pinned Git on Boxd.
MU = dict(revision=REV, pack_limit=67108864, start=0x42200000, pack_end=0x44480000,
          gce_start=0x44440000, default_size=0x21caa00, default_crc='d83afbc1',
          legacy_sha='dbb1b31dfc4cc1beee2bd4600591cf5420d39969b5ab142b9eeb3ef2e442668a',
          legacy_arm64=[0,0x2270000,10])


def audit_mu():
    require(m2.git(m2.MU,'rev-parse','HEAD').decode().strip()==REV,'Mu revision')
    def read(path):
        return m2.git(m2.MU,'show',REV+':'+path).decode()
    pack=read('tools/pack_bootimg.py')
    old=read('tools/package_degas_dualboot.py')
    def literal(text,name):
        nodes=[x for x in ast.parse(text).body if isinstance(x,ast.Assign) and
               len(x.targets)==1 and getattr(x.targets[0],'id',None)==name]
        require(len(nodes)==1,name)
        return ast.literal_eval(nodes[0].value)
    def define(text,name):
        values=re.findall(r'^#define\s+'+name+r'\s+(0x[\da-fA-F]+)[UL]*\s*$',text,re.M)
        require(len(values)==1,name)
        return int(values[0],16)
    pkg='mu/Platforms/Xiaomi/degasPkg/'
    efi=read(m2.DXE+'AndroidEfiBoot.h')
    arena=read(pkg+'Include/GceArena.h')
    mm=read(pkg+'Library/MemoryMapLib/MemoryMapLib.c')
    menu=read(m2.DXE+'Checkpoint.c')
    require('if ANDROID_BASE + len(kernel) > ANDROID_END:' in pack,'packer length basis')
    require('if sha(stock)!=STOCK_SHA:' in old and
            "struct.unpack_from('<QQQ',stock,8)!=(0,0x2270000,10)" in old,'old constraints')
    require(all(k in efi for k in ('AndroidImageConfig.h','CalculateCrc32(Image,ANDROID_IMAGE_SIZE',
            'Crc!=ANDROID_IMAGE_CRC','gBS->LoadImage(','gBS->StartImage(')),'EFI gate')
    require('"Android stock Image",0x42200000,DEGAS_GCE_ARENA_BASE-0x42200000,' in mm
            and 'DEGAS_GCE_ARENA_BASE,DEGAS_GCE_ARENA_SIZE,' in mm,'RAM map')
    require('UINTN Selected=0' in menu and 'if(Selected==0){BootAndroid(Gop);continue;}' in menu
            and 'MainlineBoot(Gop);continue;' in menu,'Mu menu')
    got=dict(revision=REV,pack_limit=literal(pack,'PARTITION_SIZE'),start=literal(pack,'ANDROID_BASE'),
             pack_end=literal(pack,'ANDROID_END'),gce_start=define(arena,'DEGAS_GCE_ARENA_BASE'),
             default_size=define(efi,'ANDROID_IMAGE_SIZE'),default_crc='%08x'%define(efi,'ANDROID_IMAGE_CRC'),
             legacy_sha=literal(old,'STOCK_SHA'),legacy_arm64=[0,0x2270000,10])
    require(got==MU and got['start']==define(efi,'ANDROID_IMAGE_BASE'),'Mu values')


def local():
    files=archive.match(archive.DEFAULT)
    with (archive.DEFAULT/'boot.img').open('rb') as f:
        header=f.read(4096)
        require(header[:8]==b'ANDROID!' and u32(header,40)==4,'v4 header')
        raw,_=m1_offline.legacy(f.read(u32(header,8)))
    digest=hashlib.sha256(raw).hexdigest()
    require(digest==M1['image_sha256'] and len(raw)==M1['unpacked_bytes'],'M1 mismatch')
    pe=u32(raw,60)
    opt=pe+24
    def short(pos):
        return struct.unpack_from('<H',raw,pos)[0]
    require(raw[:2]==b'MZ' and raw[56:60]==b'ARM\x64' and raw[pe:pe+6]==b'PE\0\0d\xaa'
            and short(opt)==0x20b and short(opt+68)==10,'ARM64 PE EFI application')
    count=short(pe+6)
    offset=opt+short(pe+20)
    arm=list(struct.unpack_from('<QQQ',raw,8))
    image=u32(raw,opt+56)
    require(arm[1]==image==M1['arm64_header_bytes_required'] and count==2,'PE size')
    sections=[]
    for i in range(count):
        s=offset+i*40
        vsize,rva,n,pos=struct.unpack_from('<IIII',raw,s+8)
        require(pos+n<=len(raw) and n<=vsize and rva+vsize<=image,'section bounds')
        sections.append(dict(name=raw[s:s+8].rstrip(b'\0').decode('ascii'),rva=rva,
                             virtual_size=vsize,file_start=pos,file_bytes=n))
    require(sections[-1]['rva']+sections[-1]['virtual_size']==image,'last section')
    return dict(archive='OS306 B27',boot_bytes=files['boot']['size'],sha256=digest,
                raw_bytes=len(raw),crc='%08x'%zlib.crc32(raw),
                crc_at_default_size='%08x'%zlib.crc32(raw[:MU['default_size']]),
                arm64=arm,pe_size=image,section_alignment=u32(raw,opt+32),sections=sections)


def compare(stock):
    require(stock['sha256']==M1['image_sha256'] and stock['raw_bytes']==M1['unpacked_bytes']
            and stock['arm64'][1]==stock['pe_size']==M1['arm64_header_bytes_required'],'kernel drift')
    capacity=MU['gce_start']-MU['start']
    return dict(scope='static, B27 archive vs Mu defaults only',stock=stock,mu=MU,
                legacy_hash_matches=stock['sha256']==MU['legacy_sha'],
                legacy_header_matches=stock['arm64']==MU['legacy_arm64'],
                efi_default_length_matches=stock['raw_bytes']==MU['default_size'],
                efi_default_crc_matches=stock['crc_at_default_size']==MU['default_crc'],
                pack_end_beyond_gce_start=MU['pack_end']-MU['gce_start'],
                raw_staging_free_bytes=capacity-stock['raw_bytes'],
                extra_space_required_by_pe=stock['pe_size']-stock['raw_bytes'],
                hypothetical_in_place_overrun_bytes=max(0,stock['pe_size']-capacity),
                loader_destination_on_phone='unknown',live_lk_ram_entry='unverified',
                device_access=False,boot_ready=False)


def verify(r):
    require(compare(r['stock'])==r,'comparison drift')
    require(not any(r[k] for k in ('legacy_hash_matches','legacy_header_matches',
            'efi_default_length_matches','efi_default_crc_matches')),'revisit compatibility')
    require(r['raw_staging_free_bytes']==275968 and r['hypothetical_in_place_overrun_bytes']==393216
            and r['pack_end_beyond_gce_start']==262144,'revisit boundaries')
    require(r['stock']['crc']=='be548986' and r['stock']['crc_at_default_size']=='18d1d942',
            'CRC evidence')


if __name__=='__main__':
    if sys.argv[1:]==['boxd']:
        audit_mu()
        verify(json.loads(REPORT.read_text()))
        print('Mu pinned sources and static comparison verified')
    else:
        require(len(sys.argv)==1,'optional boxd only')
        report=compare(local())
        verify(report)
        print(json.dumps(report,indent=2))
