"""M7 launcher. Keep the original cache inputs distinct from the full source inventory."""
from pathlib import Path
import json
import re
import sys
from tools import m7_lab as lab, m7_resume as build
from tools.m2_lab import ROOT,BIOS,require,sha,put

SOURCES=build.SOURCES+[Path(__file__).resolve()]


def main(run):
    lab.check()
    require(re.fullmatch('m7-run-[0-9]+',run),'new run')
    out=ROOT/'work'/run
    out.mkdir(mode=0o700)
    env=lab.m3.environment(out)
    result=dict(run=run,board='QEMU virt',firmware=sha(BIOS),device_access=False,
                android_executed=False,xnu_executed=False,full_mu_firmware=False,
                live_dtb=False,boot_ready=False,libfdt=lab.PIN,artifacts=build.parent(out,env),
                library={f:sha(out/'libfdt'/f) for f in lab.INPUTS},cache=build.CACHE_HASH,
                sources={str(f.relative_to(ROOT)):sha(f) for f in SOURCES},
                control=lab.trial(out,env,512,True),
                trials=[lab.trial(out,env,ram) for ram in lab.m3.RAM])
    put(out/'result.json',json.dumps(result,indent=2)+'\n')
    print('M7_OK',sha(out/'result.json'),sha(out/'handoff.png'))


if __name__=='__main__':
    require(len(sys.argv)==2,'new run')
    main(sys.argv[1])
