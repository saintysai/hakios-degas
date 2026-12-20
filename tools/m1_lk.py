"""OS306 LK only. Count known Fastboot labels in the static registration group.
This heuristic cannot prove what a device will accept. Nothing is executed.
"""
import hashlib
import json
import re
import struct
from tools.inspect_degas import LOCK, require, u32

ANCHORS = {'getvar:', 'download:', 'continue', 'reboot', 'reboot-bootloader',
           'reboot-fastboot', 'reboot-recovery', 'flash:', 'erase:', 'set_active:'}


def signed(value, bits):
    return value-(1<<bits) if value & (1<<(bits-1)) else value


def relative(index, insn):
    delta = signed(((insn>>5 & 0x7ffff)<<2) | (insn>>29 & 3),21)
    if insn>>31:
        return (index*4 & ~4095) + delta*4096
    return index*4 + delta


def labels(words, strings):
    """Find string literals put in x0 by nearby ADR or ADRP/ADD sequences."""
    out = {}
    for i, v in enumerate(words):
        if v & 0x1f000000 != 0x10000000:
            continue
        at = relative(i,v)
        if v>>31:
            for j in range(i+1,min(i+8,len(words))):
                a = words[j]
                if a & 0xffc003ff == 0x91000000 | ((v & 31)<<5):
                    name = strings.get(at + (a>>10 & 4095))
                    if name:
                        out[j] = name
        elif v & 31 == 0 and at in strings:
            out[i] = strings[at]
    return out


def table_names(lk, words, strings, call):
    # The remaining call walks a bounded 24-byte table. Check its size and
    # both independently loaded start values, without assuming a RAM address.
    def literal(page, load):
        a,b = words[call+page],words[call+load]
        require(a & 0x9f000000 == 0x90000000 and b & 0xffc00000 == 0xf9400000
                and a & 31 == b>>5 & 31, 'unexpected table reference')
        at = relative(call+page,a) + (b>>10 & 4095)*8
        require(0<=at<=len(lk)-8,'bad literal')
        return struct.unpack_from('<Q',lk,at)[0]

    start,stop = literal(-10,-9),literal(-25,-23)
    require(start==literal(-24,-22) and stop-start==22*24,'unknown descriptor range')
    # Test page-aligned file mappings. Demand a unique, contiguous array
    # containing at least two known OEM labels and consistent handler pointers.
    candidates = []
    for off in range(start%4096,len(lk)-22*24+1,4096):
        bias = start-off
        rows = []
        for row in range(off,off+22*24,24):
            _,_,name,fn = struct.unpack_from('<IIQQ',lk,row)
            if name-bias not in strings or not 0<fn-bias<len(lk) or fn%4:
                break
            rows.append(strings[name-bias])
        if len(rows)==22 and sum(s.startswith('oem ') for s in rows)>=2:
            candidates.append(rows)
    require(len(candidates)==1,'ambiguous descriptors')
    return candidates[0]


def registration_evidence(image):
    require(hashlib.sha256(image).hexdigest()==json.loads(LOCK.read_text())['lk']['sha256'],
            'unsupported LK revision')
    require(image[8:11]==b'lk\0' and u32(image,52)==512,'unexpected container')
    lk = image[512:512+u32(image,4)]
    words = struct.unpack('<%dI'%(len(lk)//4),lk)
    strings = {s.start()+1:s.group()[1:].decode()
               for s in re.finditer(rb'\x00[ -~]{2,80}(?=\x00)',lk)}
    args = labels(words,strings)
    calls = {}
    hits = {}
    for i,v in enumerate(words):
        if v & 0x7c000000 != 0x14000000:
            continue
        group = i + signed(v & 0x3ffffff,26)
        nearby = [args[j] for j in range(i-10,i) if j in args]
        calls.setdefault(group,[]).append((i,nearby))
        hits.setdefault(group,set()).update(nearby)
    groups = [k for k,names in hits.items() if ANCHORS<=names]
    require(len(groups)==1,'no unique common registration group')
    direct, tables = [], []
    for i,nearby in calls[groups[0]]:
        require(len(nearby)<=1,'ambiguous static label')
        if nearby:
            direct.extend(nearby)
        else:
            tables.append(table_names(lk,words,strings,i))
    require(len(direct)==14 and len(tables)==1,'unexpected call coverage')
    names = direct + tables[0]
    return dict(component='lk only',method='anchored static registration heuristic',
                direct_labels=len(direct),table_labels=len(tables[0]),
                anchors=sorted(ANCHORS),literal_boot='boot' in strings.values(),
                observed_boot_label='boot' in names,runtime_support='unverified')
