"""Verify retained source blobs on Boxd. No target scripts, checkouts or builds."""
from pathlib import Path
import json
import os
import subprocess as sp

ROOT = Path(__file__).resolve().parents[1]


def run():
    refs = json.loads((ROOT/'upstream.lock.json').read_text())
    refs.update(json.loads((ROOT/'reports/m1-refs.json').read_text()))
    env = dict(os.environ,GIT_NO_LAZY_FETCH='1',GIT_ALLOW_PROTOCOL='',GIT_TERMINAL_PROMPT='0')
    def git(repo,*args):
        return sp.check_output(['git','-C',ROOT/'upstream'/repo,*args],
                               env=env,timeout=12,text=True).strip()
    for name,info in refs.items():
        if git(name,'rev-parse','HEAD')!=info['revision']:
            raise ValueError('revision mismatch '+name)
        print(name,info['revision'])
    mu = 'mu-degas-01'
    items = [
        (mu,'README.md',['internal UFS','Fedora']),
        (mu,'guide/English/installation.md',['flash $partition ./boot.img']),
        (mu,'tools/pack_bootimg.py',['gzip.compress','"--header_version", "4"']),
        (mu,'tools/extract_kernel.py',['LZ4','0x184c2102']),
        (mu,'mu/Platforms/Xiaomi/degasPkg/Drivers/CheckpointDxe/MainlineBoot.h',
         ['MAINLINE_IMAGE_CRC','0x644d5241','gBS->LoadImage(','gBS->StartImage(']),
        ('linux-degas-01','DEGAS.md',['MT6897','NFC on Fedora']),
        ('mtk-helio','loader/mtkloader.c',['msdc_read(','XNU_ROOT_EMMC']),
        ('darwin27','arch/arm64/boot/src/logstore.c',['logdump','bio->write_blocks(']),
        ('darwin27','arch/arm64/boot/src/dsu_write.c',['data->write_blocks(']),
        ('darwin27','arch/arm64/boot/src/ufs_service.c',['bio->write_blocks('])]
    for repo,file,tokens in items:
        source = git(repo,'show','HEAD:'+file)
        if not all(s in source for s in tokens):
            raise ValueError(file)
    print('M1 references verified',len(items),'files. No device boot approval.')


if __name__=='__main__':
    run()
