"""Read-only, private-repo candidate audit for the M6 snapshot. No staging or network."""
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import subprocess as sp
from tools.m2_lab import ROOT,require

MANIFESTS=['reports/source-01.sha256']+['reports/m%d.sha256'%i for i in range(1,7)]
FIRST='HANDOFF-20261215.md'
PNG={'m3-uefi','m4-menu','m4-layout','m5-recovery','m5-retry','m6-double','m6-summary'}
TEXT=r'(?:\.gitignore|AGENTS\.md|README\.md|upstream\.lock\.json|HANDOFF-20261215(?:-M[1-6])?\.md|devices/degas/(?:board\.toml|inputs\.json)|docs/[\w-]+\.md|soc/[\w-]+\.toml|(?:tests|tools)/[\w-]+\.py|experiments/m[1-6](?:-pe)?/[\w-]+\.[ch]|reports/(?:[\w-]+\.(?:json|sha256)|schema-01/[\w-]+\.(?:json|toml)))'
CREDENTIAL=re.compile(rb'-----BEGIN [A-Z ]*PRIVATE KEY-----|(?:gh[pousr]_|github_pat_)[A-Za-z0-9_]{25,}|https?://[^/\s:]+:[^/\s@]+@|AKIA[A-Z0-9]{16}')


def git(*args):
    return sp.check_output(['git','--no-optional-locks','-C',ROOT,*args],timeout=10,
            env=dict(os.environ,GIT_ALLOW_PROTOCOL='',GIT_NO_LAZY_FETCH='1',GIT_TERMINAL_PROMPT='0'))


def permitted(name):
    return bool(re.fullmatch(TEXT,name)) or name in {'reports/'+n+'.png' for n in PNG}


def contents(name):
    require(permitted(name),'unexpected path type')
    path=ROOT/name
    require(path.resolve()==path and path.is_file() and path.stat().st_size<=160000,
            'link, missing or large file')
    data=path.read_bytes()
    require(not CREDENTIAL.search(data),'review credential-like data')
    if name.endswith('.png'):
        require(data.startswith(b'\x89PNG\r\n\x1a\n'),'PNG only')
    else:
        require(b'\0' not in data and data.decode('utf8').encode()==data,'non-text input')
    return data


def inventory():
    expect={FIRST:None,**dict.fromkeys(MANIFESTS)}
    for manifest in MANIFESTS:
        for row in contents(manifest).decode().splitlines():
            digest,sep,path=row.partition('  ')
            require(sep and re.fullmatch('[0-9a-f]{64}',digest) and path not in expect
                    and permitted(path),'manifest inventory')
            expect[path]=digest
    actual=set(os.fsdecode(x) for x in git('ls-files','-z','--cached','--others',
                                          '--exclude-standard').split(b'\0') if x)
    require(actual==set(expect),'unexpected or missing candidate, keep private and inspect locally')
    hashes={}
    local_names=0
    for path,digest in expect.items():
        data=contents(path)
        got=sha256(data).hexdigest()
        require(not digest or got==digest,'drift '+path)
        hashes[path]=got
        local_names+=int(b'/home/' in data or b'hackipantat' in data)
    indexed=0
    for item in git('ls-files','-z','--stage').split(b'\0'):
        if not item:continue
        head,name=item.split(b'\t',1)
        mode,oid,stage=head.split()
        require(stage==b'0' and mode in (b'100644',b'100755'),'special index entry')
        path=os.fsdecode(name)
        require(path in hashes and int(git('cat-file','-s',oid))<=160000,'index entry')
        require(sha256(git('cat-file','blob',oid)).hexdigest()==hashes[path],'index drift')
        indexed+=1
    return dict(candidates=len(hashes),indexed=indexed,local_references=local_names,
                remotes=len(git('remote').splitlines()),ignored_outputs='excluded',
                snapshot=sha256(json.dumps(hashes,sort_keys=True).encode()).hexdigest())


if __name__=='__main__':
    print(json.dumps(inventory(),sort_keys=True))
