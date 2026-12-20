"""Strict oracle for M10 diskless UEFI ExitBootServices -> bare-metal EL1 Mach-O64 handoff."""
import re
import struct
from tools.m2_lab import require

KERNEL_VIRT_BASE = 0xFFFFFFF004000000
TEXT_VMADDR = 0xFFFFFFF007004000
ENTRY_OFF = 0x1000
ENTRY_VA = TEXT_VMADDR + ENTRY_OFF
TEXT_VMSIZE = 0x4000
DATA_VMADDR = 0xFFFFFFF007008000
DATA_FILESIZE = 0x1000
DATA_VMSIZE = 0x4000
VM_LO = TEXT_VMADDR
VM_HI = DATA_VMADDR + DATA_VMSIZE
DATA_SENTINEL = 0x4D31305F44415441
MACHO_SIZE = TEXT_VMSIZE + DATA_FILESIZE

RAMDISK_BYTES = b'M10-RAMDISK-OK\0'
CMDLINE = 'debug=0x8 serial=3 -v cpus=1 rd=md0'
CMDLINE_BYTES = CMDLINE.encode() + b'\0'

PAGE_SIZE_MAX = 0x4000
DT_MAX = 0x10000
PANIC_LOG_RESERVE = 0x100000
BASE_ALIGN = 32 << 20
STOPS = ['prelaunch', 'shutdown']


def pack_section_64(sectname, segname, addr, size, offset, align, flags):
    return struct.pack(
        '<16s16sQQIIIIIIII',
        sectname.ljust(16, b'\0'),
        segname.ljust(16, b'\0'),
        addr, size, offset, align, 0, 0, flags, 0, 0, 0,
    )


def pack_segment_64(segname, vmaddr, vmsize, fileoff, filesize, maxprot, initprot, sections):
    cmdsize = 72 + 80 * len(sections)
    hdr = struct.pack(
        '<II16sQQQQIIII',
        0x19, cmdsize, segname.ljust(16, b'\0'),
        vmaddr, vmsize, fileoff, filesize,
        maxprot, initprot, len(sections), 0,
    )
    return hdr + b''.join(sections)


def pack_macho(code):
    require(0 < len(code) <= (TEXT_VMSIZE - ENTRY_OFF), 'dummy_xnu code size out of range')
    text_sect = pack_section_64(b'__text', b'__TEXT', ENTRY_VA, len(code), ENTRY_OFF, 2, 0x80000400)
    seg_text = pack_segment_64(b'__TEXT', TEXT_VMADDR, TEXT_VMSIZE, 0, TEXT_VMSIZE, 5, 5, [text_sect])
    data_sect = pack_section_64(b'__data', b'__DATA', DATA_VMADDR, DATA_FILESIZE, TEXT_VMSIZE, 3, 0x0)
    bss_sect = pack_section_64(
        b'__bss', b'__DATA', DATA_VMADDR + DATA_FILESIZE, DATA_VMSIZE - DATA_FILESIZE, 0, 3, 0x1,
    )
    seg_data = pack_segment_64(
        b'__DATA', DATA_VMADDR, DATA_VMSIZE, TEXT_VMSIZE, DATA_FILESIZE, 3, 3, [data_sect, bss_sect],
    )
    thread_cmd = struct.pack('<4I32QQII', 5, 288, 6, 68, *([0] * 32), ENTRY_VA, 0, 0)
    cmds = seg_text + seg_data + thread_cmd
    mh = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0, 2, 3, len(cmds), 1, 0)
    hdr_block = mh + cmds
    require(len(hdr_block) <= ENTRY_OFF, 'Mach-O headers exceed ENTRY_OFF')
    text_blob = hdr_block.ljust(ENTRY_OFF, b'\0') + code.ljust(TEXT_VMSIZE - ENTRY_OFF, b'\0')
    data_blob = struct.pack('<Q', DATA_SENTINEL).ljust(DATA_FILESIZE, b'\0')
    blob = text_blob + data_blob
    check_macho(blob)
    return blob


def check_macho(data):
    require(len(data) == MACHO_SIZE, 'Mach-O64 file size')
    magic, cputype, cpusub, filetype, ncmds, sizeofcmds, flags, reserved = struct.unpack_from('<8I', data, 0)
    require(
        magic == 0xFEEDFACF and cputype == 0x0100000C and cpusub == 0
        and filetype == 2 and ncmds == 3 and flags == 1 and reserved == 0
        and 32 + sizeofcmds <= ENTRY_OFF,
        'Mach-O64 header',
    )
    off = 32
    seen_text = False
    seen_data = False
    seen_thread = False
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', data, off)
        require(cmdsize >= 8 and off + cmdsize <= 32 + sizeofcmds, 'Mach-O64 load command bounds')
        if cmd == 0x19:
            _, _, segname, vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, _ = (
                struct.unpack_from('<II16sQQQQIIII', data, off)
            )
            name = segname.split(b'\0', 1)[0]
            if name == b'__TEXT':
                require(
                    not seen_text and vmaddr == TEXT_VMADDR and vmsize == TEXT_VMSIZE
                    and fileoff == 0 and filesize == TEXT_VMSIZE
                    and maxprot == 5 and initprot == 5 and nsects == 1,
                    'Mach-O64 __TEXT segment',
                )
                seen_text = True
            elif name == b'__DATA':
                require(
                    not seen_data and vmaddr == DATA_VMADDR and vmsize == DATA_VMSIZE
                    and fileoff == TEXT_VMSIZE and filesize == DATA_FILESIZE
                    and maxprot == 3 and initprot == 3 and nsects == 2,
                    'Mach-O64 __DATA segment',
                )
                seen_data = True
            else:
                require(False, ('unexpected Mach-O64 segment', name))
        elif cmd == 5:
            require(not seen_thread and cmdsize == 288, 'LC_UNIXTHREAD size')
            _, _, flavor, count = struct.unpack_from('<4I', data, off)
            pc = struct.unpack_from('<Q', data, off + 16 + 32 * 8)[0]
            require(flavor == 6 and count == 68 and pc == ENTRY_VA, 'LC_UNIXTHREAD state')
            seen_thread = True
        else:
            require(False, ('unexpected Mach-O64 load command', cmd))
        off += cmdsize
    require(off == 32 + sizeofcmds and seen_text and seen_data and seen_thread, 'Mach-O64 commands incomplete')
    sentinel = struct.unpack_from('<Q', data, TEXT_VMSIZE)[0]
    require(sentinel == DATA_SENTINEL, 'Mach-O64 __DATA sentinel')


def check_payload(data, macho_bytes):
    require(len(data) >= 32, 'XNUP payload short')
    magic, body_size = struct.unpack_from('<II', data, 0)
    require(magic == 0x50554E58 and body_size == len(data) - 8, 'XNUP header')
    off = 8
    entries = []
    while True:
        require(off + 24 <= len(data), 'XNUP truncated entry header')
        raw_name, size, reserved = struct.unpack_from('<16sII', data, off)
        off += 24
        if raw_name == b'\0' * 16:
            require(size == 0 and reserved == 0 and off == len(data), 'XNUP terminator')
            break
        require(reserved == 0, 'XNUP entry reserved field')
        padded = size + (-size % 16)
        require(off + padded <= len(data), 'XNUP entry bounds')
        name = raw_name.split(b'\0', 1)[0].decode('ascii')
        payload = data[off:off + size]
        require(data[off + size:off + padded] == b'\0' * (padded - size), 'XNUP entry padding')
        entries.append((name, payload))
        off += padded
    require(
        entries == [
            ('kernel', macho_bytes),
            ('ramdisk', RAMDISK_BYTES),
            ('cmdline', CMDLINE_BYTES),
        ],
        'XNUP payload entries mismatch',
    )


def check(raw):
    clean = re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]', '', raw)
    require('M10_FAIL' not in clean and 'M10_XNU_FAIL' not in clean, 'M10 failure marker')
    prefix, sep, body = clean.partition('M10_LOADER_START')
    require(sep and not re.search(r'M\d+_', prefix), 'unexpected preamble')
    lines = (sep + body).splitlines()
    require(len(lines) == 13, ('unexpected line count', len(lines)))

    def match(idx, pattern, label):
        m = re.fullmatch(pattern, lines[idx])
        require(m is not None, (label, lines[idx]))
        return m

    m0 = match(0, r'M10_LOADER_START CurrentEL=([0-9]+) CNTFRQ=([0-9]+)', 'M10_LOADER_START')
    loader_el = int(m0.group(1), 10)
    cntfrq = int(m0.group(2), 10)
    require(loader_el == 1 and cntfrq > 0, ('loader EL/CNTFRQ', loader_el, cntfrq))

    match(1, r'M10_NO_BLOCK_IO', 'M10_NO_BLOCK_IO')
    match(2, r"payload entry 'kernel' size 5000", 'payload kernel')
    match(3, r"payload entry 'ramdisk' size f", 'payload ramdisk')
    match(4, r"payload entry 'cmdline' size 24", 'payload cmdline')

    m5 = match(
        5,
        r'M10_PAYLOAD_OK va=([0-9a-f]+)\.\.([0-9a-f]+) entry=([0-9a-f]+) rd_bytes=([0-9]+)',
        'M10_PAYLOAD_OK',
    )
    va_lo = int(m5.group(1), 16)
    va_hi = int(m5.group(2), 16)
    entry_va = int(m5.group(3), 16)
    rd_bytes = int(m5.group(4), 10)
    require(
        va_lo == VM_LO and va_hi == VM_HI and entry_va == ENTRY_VA and rd_bytes == len(RAMDISK_BYTES),
        ('payload geometry', va_lo, va_hi, entry_va, rd_bytes),
    )

    m6 = match(6, r'largest free block ([0-9a-f]+) size ([0-9a-f]+)', 'largest free block')
    require(int(m6.group(1), 16) > 0 and int(m6.group(2), 16) > 0, 'free block')

    m7 = match(7, r'phys window ([0-9a-f]+) size ([0-9a-f]+), claim status 0', 'phys window')
    phys_w_base = int(m7.group(1), 16)
    phys_w_size = int(m7.group(2), 16)

    m8 = match(8, r'low DMA memory ([0-9a-f]+)', 'low DMA memory')
    require(int(m8.group(1), 16) == 0, 'unexpected low DMA memory')

    m9 = match(
        9,
        r'M10_WINDOW_OK win_base=([0-9a-f]+) win_size=([0-9a-f]+) '
        r'kern=([0-9a-f]+)\.\.([0-9a-f]+) pram=([0-9a-f]+)',
        'M10_WINDOW_OK',
    )
    win_base = int(m9.group(1), 16)
    win_size = int(m9.group(2), 16)
    kern_lo = int(m9.group(3), 16)
    kern_hi = int(m9.group(4), 16)
    win_pram = int(m9.group(5), 16)
    require(
        win_base == phys_w_base and win_size == phys_w_size
        and win_base > 0 and win_base % BASE_ALIGN == 0
        and win_size > PANIC_LOG_RESERVE and win_size % (1 << 20) == 0
        and kern_lo == win_base + (VM_LO - KERNEL_VIRT_BASE)
        and kern_hi == win_base + (VM_HI - KERNEL_VIRT_BASE)
        and win_pram == win_base + win_size - PANIC_LOG_RESERVE,
        'window layout mismatch',
    )

    m10 = match(
        10,
        r'M10_PRE_EBS physBase=([0-9a-f]+) winSize=([0-9a-f]+) entry=([0-9a-f]+) '
        r'ba=([0-9a-f]+) dt=([0-9a-f]+) dtLen=([0-9a-f]+) pram=([0-9a-f]+)',
        'M10_PRE_EBS',
    )
    pre_phys = int(m10.group(1), 16)
    pre_win = int(m10.group(2), 16)
    pre_entry = int(m10.group(3), 16)
    pre_ba = int(m10.group(4), 16)
    pre_dt = int(m10.group(5), 16)
    pre_dt_len = int(m10.group(6), 16)
    pre_pram = int(m10.group(7), 16)
    require(
        pre_phys == win_base and pre_win == win_size
        and pre_entry == win_base + (ENTRY_VA - KERNEL_VIRT_BASE)
        and pre_dt == kern_hi + PAGE_SIZE_MAX
        and pre_ba == pre_dt + DT_MAX
        and 64 <= pre_dt_len <= DT_MAX
        and pre_pram == win_pram,
        'pre-EBS geometry mismatch',
    )

    m11 = match(
        11,
        r'M10_XNU_ENTRY_OK physBase=0x([0-9a-f]{16}) ba_pa=0x([0-9a-f]{16}) '
        r'dt_pa=0x([0-9a-f]{16}) dt_len=0x([0-9a-f]{8}) current_el=0x([0-9a-f]) '
        r'sctlr_low=0x([0-9a-f]{8}) daif=0x([0-9a-f]{8}) icc_ctlr=0x([0-9a-f]{8}) '
        r'cntv_ctl=0x([0-9a-f]{8}) nprops=0x([0-9a-f]{8}) nchildren=0x([0-9a-f]{8}) '
        r'bss_ok=([01]) rd_ok=([01]) pram_ok=([01])',
        'M10_XNU_ENTRY_OK',
    )
    ent_phys = int(m11.group(1), 16)
    ent_ba = int(m11.group(2), 16)
    ent_dt = int(m11.group(3), 16)
    ent_dt_len = int(m11.group(4), 16)
    ent_el = int(m11.group(5), 16)
    ent_sctlr = int(m11.group(6), 16)
    ent_daif = int(m11.group(7), 16)
    ent_icc = int(m11.group(8), 16)
    ent_cntv = int(m11.group(9), 16)
    ent_nprops = int(m11.group(10), 16)
    ent_nchildren = int(m11.group(11), 16)
    bss_ok = int(m11.group(12), 10)
    rd_ok = int(m11.group(13), 10)
    pram_ok = int(m11.group(14), 10)

    require(ent_phys == pre_phys and ent_phys % BASE_ALIGN == 0, 'entry physBase')
    require(ent_ba == pre_ba, 'entry ba_pa')
    require(ent_dt == pre_dt, 'entry dt_pa')
    require(ent_dt_len == pre_dt_len and 64 <= ent_dt_len <= DT_MAX, 'entry dt_len')
    require(ent_el == 0x1, 'entry current_el')
    require((ent_sctlr & 0x1005) == 0, 'entry SCTLR_EL1.{M,C,I}')
    require(ent_daif == 0x000003C0, 'entry DAIF')
    require((ent_icc & 0x2) == 0, 'entry ICC_CTLR_EL1.EOImode')
    require(ent_cntv == 0x00000002, 'entry CNTV_CTL_EL0')
    require(ent_nprops >= 2 and ent_nchildren >= 6, 'entry ADT root counts')
    require(bss_ok == 1 and rd_ok == 1 and pram_ok == 1, 'entry memory invariants')

    match(12, r'M10_XNU_PSCI_OFF', 'M10_XNU_PSCI_OFF')

    return dict(
        cntfrq=cntfrq,
        win_size_mib=win_size >> 20,
        pre_ebs=dict(
            physBase='0x%x' % pre_phys,
            winSize='0x%x' % pre_win,
            entry_pa='0x%x' % pre_entry,
            ba_pa='0x%x' % pre_ba,
            dt_pa='0x%x' % pre_dt,
            dt_len='0x%x' % pre_dt_len,
            pram_pa='0x%x' % pre_pram,
        ),
        xnu_entry=dict(
            physBase='0x%016x' % ent_phys,
            ba_pa='0x%016x' % ent_ba,
            dt_pa='0x%016x' % ent_dt,
            dt_len='0x%08x' % ent_dt_len,
            current_el='0x%x' % ent_el,
            sctlr_low='0x%08x' % ent_sctlr,
            daif='0x%08x' % ent_daif,
            icc_ctlr='0x%08x' % ent_icc,
            cntv_ctl='0x%08x' % ent_cntv,
            nprops='0x%08x' % ent_nprops,
            nchildren='0x%08x' % ent_nchildren,
            bss_ok=bss_ok,
            rd_ok=rd_ok,
            pram_ok=pram_ok,
        ),
    )
