"""Resume an already compiled M3 image in a new test directory. No target access."""
import json
from pathlib import Path
import re
import subprocess as sp
import sys
from tools import m3_lab as lab
from tools.m2_lab import ROOT, DARWIN, BOOT, sha, require, git, put

BUILD=ROOT/'work/m3-run-01'
ARTIFACTS={'parent.efi':'8c5d728eba95734e53969f7970c2720589214053a734764f720c3d5ce51a32d7',
           'child.efi':'d21901f8706bebd48cc469bcf75041ec75c53a9dad508c5804eb9598a9532c05'}
original_trace=lab.trace


def checked_trace(text,ram):
    # QEMU EFI prefaces the first marker with console CSI mode sequences.
    normalized=re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]','',text)
    require('M3_ERROR' not in normalized and 'M3_NO_GOP' not in normalized,'EFI failure')
    return original_trace(normalized,ram)


def evidence():
    for name,digest in ARTIFACTS.items():
        require(sha(BUILD/name)==digest,name)
    for src,local in [(BOOT+'src/window.c','parser/src/window.c'),
                       ('workbench/loader_window_test.c','upstream_tests.c')]:
        require(git(DARWIN,'show','HEAD:'+src)==(BUILD/local).read_bytes(),'changed upstream')
    log=(ROOT/'logs/m3-01.log').read_text()
    names=re.findall(r'^([a-z0-9_]+) +ok$',log,re.M)
    require(len(names)==len(set(names))==16 and 'POLICY_CHECKS=38\n' in log,'host tests')
    require(checked_trace((BUILD/'512.txt').read_text(),512)['markers']==lab.EXPECTED,'first serial')
    return dict(source_run=BUILD.name,upstream=names,checks=38,
                window_sha256=sha(BUILD/'parser/src/window.c'),
                suite_sha256=sha(BUILD/'upstream_tests.c'),artifacts=ARTIFACTS)


def main(name,display='ramfb'):
    lab.check()
    require(re.fullmatch('m3-run-[0-9]+',name),'new label')
    info=dict(run=name,board='QEMU virt',display=display,firmware=sha(lab.BIOS),
              boot_ready=False,device_access=False,full_mu_firmware=False,xnu_executed=False,
              build=evidence())
    out=ROOT/'work'/name
    out.mkdir(mode=0o700)
    env=lab.environment(out)
    put(out/'parent.efi',(BUILD/'parent.efi').read_bytes())
    require(sha(out/'parent.efi')==ARTIFACTS['parent.efi'],'EFI changed')
    # Preserve the original test function and all QMP checks, with CSI normalization.
    lab.trace=checked_trace
    try:
        info['control']=lab.trial(out,env,512,True,display)
        info['trials']=[lab.trial(out,env,n,False,display) for n in lab.RAM]
    finally:
        lab.trace=original_trace
    require(len({r['guest_base_mib'] for r in info['trials']})==len(lab.RAM),'static placement')
    info['sources']={str(f.relative_to(ROOT)):sha(f) for f in
            [Path(__file__).resolve(),Path(lab.__file__).resolve(),*sorted(lab.LAB.iterdir())] if f.is_file()}
    put(out/'result.json',json.dumps(info,indent=2)+'\n')
    print('M3_OK',sha(out/'result.json'),sha(out/'uefi.png'))


if __name__=='__main__':
    main(*sys.argv[1:])
