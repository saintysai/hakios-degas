"""Replay M7's diskless, synthetic DTB evidence. No build, guest or device is started."""
from collections import Counter
from hashlib import sha256
import json
import re
import struct
import sys
import zlib
from tools import m6_verify as prev, m7_model as model, m7_qemu as run
from tools.m2_lab import ROOT, require, sha, array

REPORT=ROOT/'reports/m7-qemu.json'
FRAME=ROOT/'reports/m7-handoff.png'
REPORT_SHA='f85307de817b22f0dcb1cb39239e9069f3128f63cf6b05f9909db9d1025e8c5e'
FRAME_SHA='d23332b65ffa2b6d44fbbb73c2dc302176155562e4e578de101408ccad0fd575'
OFF=(*prev.OFF,'live_dtb','full_mu_firmware')
STOPS=['prelaunch','baseline_marker','completion']
CHANGES=dict(shift_fb=4,valid_ramdisk=5,shrink=4,over_cap=4,both_changed=5,
             private_changed=5,other_property=5,wider_cells=5,detached_source=0,
             clean_retry_after_changes=0)


def replay(raw):
    # The M7 lab uses one event per line. Reject stray lines, hidden failure
    # markers, extra digits and partial events even if the token prefix matches.
    clean=re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]','',raw)
    prefix,sep,body=clean.partition('M7_BEGIN')
    require(sep and not re.search(r'M\d+_',prefix),'unexpected preamble')
    lines=(sep+body).splitlines()
    require(len(lines)==106 and all(re.fullmatch(
        r'M7_[A-Z_]+(?: [0-9A-F]{16}){0,2}',event) for event in lines),'serial framing')
    return model.check(clean)


def verify(r):
    old=json.loads(prev.REPORT.read_text())
    prev.verify(old)
    require(r['run']=='m7-run-03' and r['board']=='QEMU virt' and
            r['firmware']==old['firmware'] and all(r[k] is False for k in OFF),'guest scope')
    require(r['control']==dict(decision='denied_before_cpu',nodes=['null-co'],markers=[]),
            'storage guard')
    require(r['libfdt']==run.lab.PIN and r['cache']==run.prior.build.CACHE_HASH
            and r['artifacts']==run.ARTIFACTS and set(r['library'])==set(run.lab.INPUTS)
            and r['sources']=={str(p.relative_to(ROOT)):sha(p) for p in run.SOURCES},'input drift')
    require([t['ram_mib'] for t in r['trials']]==[512,768],'RAM sizes')
    host=json.loads(prev.FDT.read_text())['cases']
    want={n:prev.tree.CODES.index(outcome) for n,outcome in host.items()}
    want.update(CHANGES)
    require(want=={n:c for n,_,c in model.expected()} and
            Counter(want.values())=={0:8,1:6,2:5,3:20,4:3,5:5},'DTB model')
    require(sha(FRAME)==FRAME_SHA and struct.unpack_from('>II',FRAME.read_bytes(),16)==(800,600),
            'unexpected frame')
    for t in r['trials']:
        frame=dict(size=[800,600],sha256=FRAME_SHA) if t['ram_mib']==512 else None
        require(list(t['cases'].items())==list(want.items()) and t['frame']==frame
                and t['diskless_checks']==STOPS and re.fullmatch('[0-9a-f]{64}',t['serial']),
                'trial record')
    require(sha(REPORT)==REPORT_SHA and r==json.loads(REPORT.read_text()),'unrecorded evidence')


def check_efi(data):
    require(data[:2]==b'MZ' and len(data)>=64,'DOS stub')
    off=struct.unpack_from('<I',data,60)[0]
    require(off+96<=len(data) and data[off:off+6]==b'PE\0\0\x64\xaa' and
            struct.unpack_from('<H',data,off+24)[0]==0x20b and
            struct.unpack_from('<H',data,off+24+68)[0]==10,'ARM64 EFI application')


def boxd(r):
    run.check()
    out=ROOT/'work'/r['run']
    require(sha(out/'result.json')==REPORT_SHA and sha(out/'handoff.png')==FRAME_SHA and
            (out/'control.txt').stat().st_size==0,'original evidence')
    require({f:sha256(data).hexdigest() for f,data in run.lab.sources().items()}==r['library'],
            'library sources')
    parent=(out/'handoff.efi').read_bytes()
    child=(run.CACHE/'consumer.efi').read_bytes()
    check_efi(parent)
    check_efi(child)
    include='#define RECEIVER_CRC 0x%08xu\n'%zlib.crc32(child)+array('receiver',child,'const UINT8')
    require((run.CACHE/'child.inc').read_text()==include and parent.count(child)==1
            and sha(out/'handoff.efi')==r['artifacts']['handoff.efi'],'embedded receiver')
    for t in r['trials']:
        path=out/(str(t['ram_mib'])+'.txt')
        require(sha(path)==t['serial'] and replay(path.read_text())==t['cases'],'serial mismatch')
    logs=(ROOT/'logs/m7-03.log').read_text().splitlines()
    require([s for s in logs if s.startswith('M7_')]==
            ['M7_TRIAL 512 47 8','M7_TRIAL 768 47 8','M7_OK '+REPORT_SHA+' '+FRAME_SHA],
            'incomplete QEMU log')


if __name__=='__main__':
    report=json.loads(REPORT.read_text())
    verify(report)
    if sys.argv[1:]==['boxd']:
        boxd(report)
    else:
        require(len(sys.argv)==1,'optional boxd only')
    print('M7 verified. 47 synthetic cases per RAM size, 39 blocked, 8 receiver returns.')
