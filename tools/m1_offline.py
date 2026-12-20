"""Read-only M1 inventory. Only the five previously pinned OS306 files. Never pack."""
import ctypes as ct
import hashlib
import json
import struct
import zlib
from tools import inspect_degas as m0
from tools.inspect_degas import require, readat, align, u32
from tools.m1_lk import registration_evidence

BLOCK = 8*1024*1024
MAGIC = bytes.fromhex('02214c18')


def legacy(data):
    require(data[:4]==MAGIC and 8<len(data)<=64<<20, 'expected legacy LZ4')
    decode = ct.CDLL('liblz4.so.1').LZ4_decompress_safe
    decode.argtypes = [ct.c_char_p,ct.c_void_p,ct.c_int,ct.c_int]
    decode.restype = ct.c_int
    buf = ct.create_string_buffer(BLOCK)
    raw = bytearray()
    pos = 4
    sizes = []
    while pos < len(data):
        require(pos+4<=len(data) and len(sizes)<8, 'truncated or excessive blocks')
        n = u32(data,pos)
        pos += 4
        require(0<n<=BLOCK+BLOCK//255+16 and pos+n<=len(data),'bad compressed length')
        size = decode(data[pos:pos+n],buf,n,BLOCK)
        require(size>0,'invalid compressed block')
        raw.extend(buf[:size])
        sizes.append(size)
        pos += n
    return raw, sizes


def config(raw):
    require(len(raw)>=64 and raw[56:60]==b'ARM\x64','ARM64 Image magic')
    start = b'IKCFG_ST\x1f\x8b'
    require(raw.count(start)==1,'embedded config absent or ambiguous')
    begin = raw.index(start)+8
    end = raw.find(b'IKCFG_ED',begin)
    require(begin<end<=begin+(1<<20),'invalid config range')
    dec = zlib.decompressobj(31)
    body = dec.decompress(raw[begin:end],2<<20)
    require(dec.eof and not dec.unused_data and not dec.unconsumed_tail,'incomplete config')
    lines = body.decode().splitlines()
    flags = {}
    for key in ['CONFIG_KEXEC','CONFIG_KEXEC_FILE','CONFIG_BLK_DEV_INITRD']:
        yes, no = lines.count(key+'=y'), lines.count('# '+key+' is not set')
        require(yes+no==1,'config not explicit: '+key)
        flags[key] = bool(yes)
    return flags


def fragments(f,size):
    vendor,_ = m0.vendor(f,size)
    off = vendor['dtb_offset'] + align(vendor['dtb_bytes'],4096)
    n = vendor['ramdisk_fragments']
    require(n==2, 'OS306 expects two fragments')
    entries = []
    for i in range(n):
        length, pos, kind = struct.unpack('<III',readat(f,off+i*108,12))
        require(length>=4 and pos+length<=vendor['ramdisk_bytes'],'fragment bounds')
        require(readat(f,4096+pos,4)==MAGIC,'fragment compression marker')
        entries.append(dict(offset=pos,size=length,type=kind))
    a,b = sorted(entries,key=lambda x:x['offset'])
    require(a['offset']==0 and a['size']==b['offset'] and
            b['offset']+b['size']==vendor['ramdisk_bytes'],'fragment gap/overlap')
    require([a['type'],b['type']]==[1,2],'unexpected fragment types')
    return entries


def inspect(folder):
    pinned = m0.match(folder)
    with (folder/'boot.img').open('rb') as f:
        desc = m0.android(f,pinned['boot']['size'])
        require(desc['ramdisk_bytes']==0 and desc['kernel_format']=='lz4-legacy','kernel')
        raw,blocks = legacy(readat(f,4096,desc['kernel_bytes']))
    with (folder/'init_boot.img').open('rb') as f:
        init = m0.android(f,pinned['init_boot']['size'])
        require(init['kernel_bytes']==0 and init['ramdisk_bytes']>=4 and
                readat(f,4096,4)==MAGIC,'init_boot layout')
    with (folder/'vendor_boot.img').open('rb') as f:
        frags = fragments(f,pinned['vendor_boot']['size'])
    info = registration_evidence((folder/'lk.img').read_bytes())
    return dict(scope='B27 OS306 archived images only',lk=info,boot_v4=desc,
        init_boot_v4=init,init_ramdisk_marker='lz4-legacy',vendor_v4_fragments=frags,
        image_sha256=hashlib.sha256(raw).hexdigest(),unpacked_blocks=blocks,
        unpacked_bytes=len(raw),arm64_header_bytes_required=struct.unpack_from('<Q',raw,16)[0],
        kernel_config=config(raw),device_access=False,boot_ready=False,
        decision='No proven partition-free entry on device')


if __name__=='__main__':
    print(json.dumps(inspect(m0.DEFAULT),indent=2))
