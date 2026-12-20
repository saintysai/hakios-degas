"""Synthetic v17 flattened trees, in memory only. Numeric fields are inert Mu test values."""
from hashlib import sha256
from pathlib import Path
import json
import re
import socket
import struct
import subprocess as sp
import sys
from tools import m2_lab as m2, m3_lab as m3, m4_ufs, m5_policy
from tools.m2_lab import ROOT,require,sha,put

SOURCE=ROOT/'experiments/m6/fdt_check.c'
RUNNER=Path(__file__).resolve()
LIB=m2.Q/'lib/x86_64-linux-gnu/libfdt-1.7.0.so'
LIB_SHA='66c111808e61c7f6be6715b4b03d0fe75beb5bc5b3a8809608d58d99a6bc9828'
EFI_SHA='cf295d383a335655f5e23267f30da08a0cae7a97da03014a8c6491af39e981dd'
FIELDS=['atag,videolfb-fb_base_l','atag,videolfb-vramSize','linux,initrd-start','linux,initrd-end']
# Exact constants from the Mu revision, checked before use. No mappings made.
REF={'ANDROID_FB_BASE':0xfcc2f000,'ANDROID_FB_END':0xfffff000,'ANDROID_FDT_LIMIT':0x80000,
     'ANDROID_INITRD_MIN':0x66f00000,'ANDROID_INITRD_MAX':0x6af00000}
CODES=['accepted','structure','ambiguous_or_absent','fields']


def word(n):
    return struct.pack('>I',n)


def tree(groups):
    names=bytearray()
    offsets={}
    def padded(data):
        return data+bytes(-len(data)%4)
    def node(s):
        return word(1)+padded(s.encode('ascii')+b'\0')
    buf=bytearray(node(''))
    for name,properties in groups:
        buf.extend(node(name))
        for key,data in properties:
            if key not in offsets:
                offsets[key]=len(names)
                names.extend(key.encode('ascii')+b'\0')
            buf.extend(word(3)+word(len(data))+word(offsets[key])+padded(data))
        buf.extend(word(2))
    buf.extend(word(2)+word(9))
    off=56+len(buf)
    header=struct.pack('>10I',0xd00dfeed,off+len(names),56,off,40,17,16,0,len(names),len(buf))
    return header+bytes(16)+bytes(buf)+bytes(names)


def fixtures():
    fb,limit=REF['ANDROID_FB_BASE'],REF['ANDROID_FB_END']
    lo,hi=REF['ANDROID_INITRD_MIN'],REF['ANDROID_INITRD_MAX']
    values=[fb,limit-fb,lo,hi]
    fields=list(zip(FIELDS,map(word,values)))
    def chosen(p):
        return tree([('chosen',p)])
    def change(i,b):
        row=fields.copy()
        row[i]=(FIELDS[i],b)
        return chosen(row)
    ok=chosen(fields)
    wide=[(k,struct.pack('>Q',v)) for k,v in zip(FIELDS,values)]
    # Recreate pre- and post-handoff trees separately. Never patch an original.
    samples=[
        ('before_lk',chosen([]),3),('after_lk_32',ok,0),('after_lk_64',chosen(wide),0),
        ('mixed_cells',chosen(fields[:2]+wide[2:]),0),('inner_bound',change(3,word(lo+4096)),0),
        ('unrelated',chosen(fields+[('lab-tag',b'test\0')]),0),
        ('missing_chosen',tree([]),2),('chosen_alias',tree([('chosen@0',fields)]),2),
        ('duplicate_node',tree([('chosen',fields),('chosen',fields)]),2),
        ('ambiguous_sibling',tree([('chosen',fields),('chosen@1',fields)]),2),
        ('duplicate_key',chosen(fields+[(FIELDS[0],word(fb+4096))]),2),
        ('wrong_path',tree([('chosen',fields[:3]),('other',fields[3:])]),3),
        ('fb_shifted',change(0,word(fb+4096)),3),('fb_short',change(1,word(limit-fb-4096)),3),
        ('fb_long',change(1,word(limit-fb+4096)),3),
        ('wrong_endian',change(0,struct.pack('<I',fb)),3),
        ('high_bits',change(0,struct.pack('>Q',fb+(1<<32))),3),
        ('empty_initrd',change(3,word(lo)),3),('reversed',change(3,word(lo-4096)),3),
        ('below_range',change(2,word(lo-1)),3),('above_range',change(3,word(hi+1)),3),
        ('boundary_wrap',change(3,b'\xff'*8),3),
        ('bad_magic',bytes(4)+ok[4:],1),('short_header',ok[:33],1),('short_body',ok[:-1],1),
        ('extra_bytes',ok+bytes(4),1),('invalid_structure',ok[:56]+word(99)+ok[60:],1),
        ('offset_past_end',ok[:12]+word(len(ok)+12)+ok[16:],1)]
    for i in range(4):
        samples.append(('missing_'+str(i),chosen(fields[:i]+fields[i+1:]),3))
        samples.append(('width_'+str(i),change(i,b'\xff'*5),3))
    samples.append(('clean_retry',ok,0))
    require(len(set(n for n,_,_ in samples))==len(samples) and all(len(b)<=4096 for _,b,_ in samples),
            'sample inventory')
    return samples


def generate():
    defs=['struct sample {const char *name;const unsigned char *data;size_t size;};']
    rows=[]
    for name,b,_ in fixtures():
        defs.append('static const unsigned char data_'+name+'[]={'+','.join(map(str,b))+'};')
        rows.append('{"%s",data_%s,sizeof(data_%s)}'%(name,name,name))
    return '\n'.join(defs)+'\nstatic const struct sample cases[]={'+',\n'.join(rows)+'};\n'


def read_mu():
    view=m5_policy.upstream().decode()
    raw=m2.git(m2.MU,'show',m4_ufs.REV+':'+m2.DXE+'AndroidEfiBoot.h')
    require(sha256(raw).hexdigest()==EFI_SHA,'Mu source changed')
    launch=raw.decode()
    defs=[]
    for key,expected in REF.items():
        values=re.findall(r'^#define\s+'+key+r'\s+(0x[A-Fa-f0-9]+)[UL]*\s*$',view+'\n'+launch,re.M)
        require(len(values)==1 and int(values[0],16)==expected,key)
        defs.append('#define '+key+' '+values[0]+'ULL')
    # Only the numerical field reader and stage 2 comparisons, without device calls.
    getter=launch[launch.index('STATIC BOOLEAN AndroidFdtAddress('):launch.index('STATIC VOID AndroidWatchdogStop(')]
    tests=launch[launch.index(' {UINT64 Fb,Bytes;'):launch.index(' mAndroidInitrd=(VOID *)(UINTN)Start;')]
    require(all(s in tests for s in FIELDS) and tests.count('goto Done;')==3 and
            not re.search('Mmio|gBS|ResetSystem|Watchdog|StartImage|LoadImage|SetVariable',getter+tests),
            'isolated comparisons')
    return '\n'.join(defs)+'\n'+getter+'\nstatic int check_fields(const void *Fdt,int Chosen){\n UINT64 Start,End;\n'+tests+'\nreturn 1;\nDone: return 0;\n}\n'


def evidence(text):
    expected=[name+' '+str(code) for name,_,code in fixtures()]
    require(text.splitlines()==expected,('FDT result mismatch',[(a,b) for a,b in
            zip(text.splitlines(),expected) if a!=b][:5]))
    return {name:CODES[code] for name,_,code in fixtures()}


def main(run):
    require(socket.gethostname()=='hackipantat' and ROOT==Path('/home/boxd/HakiOS-degas')
            and re.fullmatch('m6-fdt-[0-9]+',run),'new host directory')
    require(sha(LIB)==LIB_SHA,'cached libfdt')
    header=read_mu()
    out=ROOT/'work'/run
    out.mkdir(mode=0o700)
    env=m3.environment(out)
    put(out/'mu_fields.inc',header)
    put(out/'cases.inc',generate())
    sp.run(['gcc','-std=c11','-Wall','-Wextra','-Werror','-Wno-misleading-indentation','-DM6_HOST=1',
            '-fsanitize=undefined','-fno-sanitize-recover=all','-O1','-I',out,SOURCE,LIB,
            '-o',out/'check'],cwd=out,env=env,timeout=20,check=True)
    output=sp.check_output([out/'check'],cwd=out,env=env,text=True,timeout=6)
    put(out/'trace.txt',output)
    results=evidence(output)
    report=dict(run=run,scope='synthetic v17 FDT / x86 host',mu=m4_ufs.REV,efi=EFI_SHA,
                libfdt=LIB_SHA,source=sha(SOURCE),runner=sha(RUNNER),cases=results,
                counts={k:list(results.values()).count(k) for k in CODES},device_access=False,
                live_dtb=False,boot_ready=False,artifacts={f:sha(out/f) for f in
                ['mu_fields.inc','cases.inc','check','trace.txt']})
    put(out/'result.json',json.dumps(report,indent=2)+'\n')
    print('M6_FDT_OK',sha(out/'result.json'),report['counts'])


if __name__=='__main__':
    require(len(sys.argv)==2,'one run')
    main(sys.argv[1])
