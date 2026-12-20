"""Build the parent only, from the checked M7-01 partial build. No device I/O."""
from hashlib import sha256
from pathlib import Path
import sys
import subprocess as sp
from tools import m7_lab as lab
from tools.m2_lab import ROOT,E,require,sha,put

OLD=ROOT/'work/m7-run-01'
OBJS=['parent_runtime.obj','validate.obj','fdt.obj','fdt_ro.obj','fdt_check.obj']
CACHE_HASH='72ff5c2d2f0c1db4e299f19bf3b1f52409dd1ed4d4dbcaa0c91673fc934cb7ab'
SRC_HASH='bdfcc65a9104004cc1cade1f1333345f6348fb6d6fd6935d4e9287ae4b7eb472'
PARENT=lab.LAB/'parent.c'
SOURCES=lab.SOURCES+[PARENT,Path(__file__).resolve()]


def digest(root,names):
    lines=''.join(sha(root/name)+'  '+str(name)+'\n' for name in names)
    return sha256(lines.encode()).hexdigest()


def verify_cache():
    src=sorted(p.relative_to(ROOT) for p in lab.SOURCES)
    require(digest(ROOT,src)==SRC_HASH,'cached source drift')
    require(digest(OLD,OBJS+['consumer.efi','child.inc'])==CACHE_HASH,'partial build drift')
    for name,data in lab.sources().items():
        require((OLD/'libfdt'/name).read_bytes()==data,'cached libfdt drift')


def parent(out,env):
    verify_cache()
    (out/'libfdt').mkdir(mode=0o700)
    for name in ['libfdt/'+s for s in lab.INPUTS]+['consumer.efi','child.inc']:
        put(out/name,(OLD/name).read_bytes())
    inc=lab.m2.CORE/'MdePkg/Include'
    def run(*cmd):
        sp.run(cmd,cwd=out,env=env,check=True,timeout=35)
    run(E/'bin/clang-18','--target=aarch64-pc-windows-msvc','-std=c11','-ffreestanding',
        '-fshort-wchar','-fno-builtin','-fno-stack-protector','-ffunction-sections','-Os',
        '-Wall','-Wextra','-Werror','-Wno-unused-function','-Wno-misleading-indentation',
        '-DM7_QEMU=1','-DM2_QEMU_ONLY=1','-DM3_LAB=1','-DM5_DISKLESS=1',
        '-I',lab.LAB,'-I',out/'libfdt','-I',lab.FDT,'-I',out,
        '-I',lab.M6,'-I',lab.M5,'-I',lab.M4,'-I',lab.M5SRC,'-I',lab.M3,
        '-isystem',inc/'AArch64','-isystem',inc,
        '-c',PARENT,'-o',out/'handoff.obj')
    run(E/'bin/lld-link-18','/machine:arm64','/nodefaultlib','/timestamp:0','/entry:efi_main',
        '/subsystem:efi_application','/opt:ref','/out:'+str(out/'handoff.efi'),
        out/'handoff.obj',*[OLD/f for f in OBJS])
    return {f:sha(out/f) for f in ('handoff.efi','consumer.efi','child.inc')}


if __name__=='__main__':
    require(len(sys.argv)==2,'new run')
    lab.SOURCES=SOURCES
    lab.build=parent
    lab.main(sys.argv[1])
