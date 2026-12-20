"""M1.2. Validate the emulated storage topology before releasing any CPU."""
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import subprocess as sp
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT/'work/m1-tools-01'
Q = CACHE/'root/usr'
E = CACHE/'efi2/root/usr'
BIOS = E/'share/qemu-efi-aarch64/QEMU_EFI.fd'
SRC = ROOT/'experiments/m1/ram_probe.c'
MARKERS = ['M1_NO_BLOCK_IO','M1_RAM_CHILD_OK','M1_CHILD_RETURNED']


def require(value, reason):
    if not value:
        raise RuntimeError(reason)


def sha(file):
    return hashlib.sha256(file.read_bytes()).hexdigest()


def build(out, env):
    for kind in ('child','parent'):
        obj, image = out/(kind+'.obj'), out/(kind+'.efi')
        flags = ['-DPARENT'] if kind=='parent' else []
        sp.run([E/'bin/clang-18','--target=aarch64-pc-windows-msvc','-ffreestanding',
                '-fno-stack-protector','-fshort-wchar','-fno-builtin','-Os','-Wall',
                '-Wextra','-Werror','-I',out,*flags,'-c',SRC,'-o',obj],env=env,check=True)
        sp.run([E/'bin/lld-link-18','/machine:arm64','/nodefaultlib','/subsystem:efi_application',
                '/entry:efi_main','/timestamp:0','/out:'+str(image),obj],env=env,check=True)
        if kind=='child':
            with (out/'child.inc').open('x') as fh:
                fh.write(','.join(map(str,image.read_bytes()))+'\n')


def request(p, command):
    p.stdin.write(json.dumps({'execute':command})+'\n')
    p.stdin.flush()
    while True:
        line = json.loads(p.stdout.readline())
        if 'event' not in line:
            require('return' in line, line)
            return line['return']


def approve(status,blocks,nodes):
    # Absence of an EFI handle is insufficient during early QEMU firmware boot.
    require(status.get("running") is False and status.get("status") in
            ("prelaunch","paused"),"vCPU state")
    require(isinstance(blocks,list) and isinstance(nodes,list),"invalid QMP inventory")
    return not blocks and not nodes


def trial(out, env, control):
    log = out/('control.txt' if control else 'ram.txt')
    # The control is a read-only zero generator, never a host disk or file.
    extra = ['-blockdev','driver=null-co,node-name=sentinel,read-only=on,size=8388608',
             '-device','virtio-blk-device,drive=sentinel'] if control else []
    cmd = [Q/'bin/qemu-system-aarch64','-L',Q/'share/qemu','-machine','virt,accel=tcg',
           '-m','512M','-cpu','cortex-a76','-smp','1','-nodefaults','-no-user-config',
           '-display','none','-monitor','none','-nic','none','-no-reboot',
           '-serial','file:'+str(log),'-bios',BIOS,'-kernel',out/'parent.efi',
           '-S','-qmp','stdio',*extra]
    require(not log.exists(),'log exists')
    with sp.Popen(cmd,stdin=sp.PIPE,stdout=sp.PIPE,text=True,env=env) as p:
        try:
            require('QMP' in json.loads(p.stdout.readline()),'QMP greeting')
            request(p,'qmp_capabilities')
            blocks = request(p,'query-block')
            nodes = request(p,'query-named-block-nodes')
            status = request(p,'query-status')
            if not approve(status,blocks,nodes):
                require(control and len(blocks)==len(nodes)==1 and nodes[0]['drv']=='null-co'
                        and nodes[0]['ro'],'unexpected storage')
                request(p,'quit')
                p.wait(timeout=5)
                require(not log.exists() or log.stat().st_size==0,'guest output before approval')
                return dict(decision='deny_before_cpu',state=status['status'],block_devices=1,
                            nodes=['null-co'],read_only=True,markers=[])
            require(not control,'missing control disk')
            request(p,'cont')
            until = time.monotonic()+32
            expected = MARKERS
            while time.monotonic()<until:
                text = log.read_bytes() if log.is_file() else b''
                if any(k in text for k in (b'M1_CHILD_RETURNED',b'M1_DENY',b'M1_FAIL')):
                    break
                time.sleep(.10)
            request(p,'stop')
            require(approve(request(p,'query-status'),request(p,'query-block'),
                            request(p,'query-named-block-nodes')),'late block device')
            request(p,'quit')
            p.wait(timeout=5)
            seen = re.findall(r'M1_[A-Z_]+',log.read_text(errors='replace'))
            require(seen==expected,('unexpected serial',seen,log))
            return dict(decision='allow_qemu_only',markers=seen,block_devices=0,nodes=[])
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()


def main(label):
    require(socket.gethostname()=='hackipantat' and ROOT==Path('/home/boxd/HakiOS-degas'),'Boxd only')
    require(re.fullmatch(r'm1-run-[0-9]+',label),'new run name')
    out = ROOT/'work'/label
    out.mkdir(mode=0o700)
    for d in (CACHE,CACHE/'efi2'):
        sp.run(['sha256sum','-c','--quiet','packages.sha256'],cwd=d,check=True)
    env = {'PATH':'/usr/bin:/bin','HOME':str(out),'LC_ALL':'C','TMPDIR':str(out),
           'LD_LIBRARY_PATH':':'.join(str(p) for p in
             [E/'lib/x86_64-linux-gnu',E/'lib/llvm-18/lib',Q/'lib/x86_64-linux-gnu'])}
    build(out,env)
    result = dict(board='QEMU virt',cpu='cortex-a76',firmware='Ubuntu QEMU_EFI.fd',
             device_access=False,boot_ready=False,xnu=False,source_sha256=sha(SRC),
             runner_sha256=sha(Path(__file__)),firmware_sha256=sha(BIOS),
             qemu=sp.check_output([Q/'bin/qemu-system-aarch64','--version'],env=env,
                                  text=True).splitlines()[0],
             negative_control=trial(out,env,True),ram=trial(out,env,False))
    with (out/'result.json').open('x') as fh:
        print(json.dumps(result,indent=2),file=fh)
    print(result['ram'],result['negative_control'])


if __name__=='__main__':
    main(sys.argv[1])
