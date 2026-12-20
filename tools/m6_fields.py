"""M6 runner 02. Keep the first failed extraction for reproducibility, reuse its fixtures."""
import re
import socket
import sys
import json
from pathlib import Path
from hashlib import sha256
import subprocess as sp
from tools import m6_dtb as data, m5_policy, m4_ufs, m2_lab as m2, m3_lab as m3
from tools.m6_dtb import SOURCE, REF, LIB, LIB_SHA, EFI_SHA, CODES, FIELDS, generate, evidence
from tools.m2_lab import ROOT,require,sha,put

RUNNER=Path(__file__).resolve()
DATA_SHA='aa24ec7c3441f45ef42eebe15582174fc1e7e06ec9fcebe373900a2903b80a79'


def read_mu():
    require(sha(data.RUNNER)==DATA_SHA,'fixtures')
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
    require(re.findall(r'AndroidFdtAddress\(Fdt,Chosen,"([^"]+)"',tests)==FIELDS
            and tests.count('goto Done;')==2 and 'Fb!=ANDROID_FB_BASE' in tests
            and 'Bytes!=ANDROID_FB_END-ANDROID_FB_BASE' in tests
            and 'Start<ANDROID_INITRD_MIN || Start>=End || End>ANDROID_INITRD_MAX' in tests and
            not re.search('Mmio|gBS|ResetSystem|Watchdog|StartImage|LoadImage|SetVariable',getter+tests),
            'isolated comparisons')
    return '\n'.join(defs)+'\n'+getter+'\nstatic int check_fields(const void *Fdt,int Chosen){\n UINT64 Start,End;\n'+tests+'\nreturn 1;\nDone: return 0;\n}\n'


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
                libfdt=LIB_SHA,source=sha(SOURCE),data_sha=DATA_SHA,runner=sha(RUNNER),cases=results,
                counts={k:list(results.values()).count(k) for k in CODES},device_access=False,
                live_dtb=False,boot_ready=False,artifacts={f:sha(out/f) for f in
                ['mu_fields.inc','cases.inc','check','trace.txt']})
    put(out/'result.json',json.dumps(report,indent=2)+'\n')
    print('M6_FDT_OK',sha(out/'result.json'),report['counts'])


if __name__=='__main__':
    require(len(sys.argv)==2,'one run')
    main(sys.argv[1])
