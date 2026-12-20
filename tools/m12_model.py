"""Strict oracle for M12 degas-mt6897 minimal Darwin 27 XNU SMP diskless UEFI boot."""
from hashlib import sha256
import re
import struct
from tools.m2_lab import require

PAYLOAD_BASE = 0xF0000000
PAYLOAD_MAX_SIZE = 0x04000000
KERNEL_VIRT_BASE = 0xFFFFFFF004000000
KERNEL_LINK_OFFSET = 0x03000000

KERNEL_REL = 'work/xnu-degas-01/xnu-12377-degas/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837'
KERNEL_SIZE = 18508936
KERNEL_SHA256 = 'f8201a5d2920a998387af2a979c76d13308dd1cf82da11cf8b0afb85273fe377'

EOIMODE_CLEAR_INSNS = bytes.fromhex('88cc38d508f57e9288cc18d5df3f03d5')
DEGAS_KERNEL_MARKERS = (
    ('board_name', b'degas-mt6897\x00'),
    ('board_desc', b'Xiaomi 14T (degas, MT6897)\x00'),
    ('kconfig', b'mtk-bringup.config'),
    ('eoimode_clear', EOIMODE_CLEAR_INSNS),
)

RAMDISK_REL = 'work/xnu-d27-01/root.img'
RAMDISK_SIZE = 4194304
RAMDISK_SHA256 = 'effe8fd739422a1be96c296c8edcd6602d6f262cc0475dce1bf0671688374746'

SMP_CPUS = 2
BOARD_NAME = 'degas-mt6897'
BOARD_DESC = 'Xiaomi 14T (degas, MT6897)'
BOARD_SOC = 'mt6897'
KCONFIG_NAME = 'mtk-bringup.config'

CMDLINE = 'debug=0x8 serial=3 -v cpus=2 rd=md0'
CMDLINE_BYTES = CMDLINE.encode() + b'\0'
FINAL_CMDLINE = CMDLINE + ' console_screen=1'

PAGE_SIZE_MAX = 0x4000
DT_MAX = 0x10000
PANIC_LOG_RESERVE = 0x100000
BASE_ALIGN = 32 << 20

FB_WIDTH = 800
FB_HEIGHT = 600
FB_STRIDE = FB_WIDTH * 4
RAM_MIB = 6144
KERNEL_RELEASE = '12377.121.6'
STOPS = ['prelaunch', 'running_shell', 'paused_capture']

SHELL_COMMANDS = (
    'about',
    'sysctl kern.version kern.osrelease kern.ostype hw.machine hw.ncpu hw.board.name',
    'ps',
    'df',
)

BOOT_MILESTONES = (
    'Darwin Kernel Version 12377.121.6:',
    'GenericARMPE: platform "qemu,virt"',
    'GenericARMCPU: cpu 0 (phys id 0x0) registered',
    'GenericARMCPU: cpu 1 (phys id 0x1) registered',
    'MAC Framework successfully initialized',
    'BSD root: md0, major 1, minor 0',
    'apfs: volume 0 "Root" of container 0',
    'kconfig: made of mtk-bringup.config',
    'board: degas-mt6897 (Xiaomi 14T (degas, MT6897), mt6897): no features listed',
    'load_init_program: attempting to load /sbin/launchd',
    'user space: /sbin/launchd, pid 1',
    'a shell on the console',
)

ASYNC_BOOT_MILESTONES = (
    'MiniIOMobileFramebuffer: display 1125x2436 on a panel of 800x600 (3200 bytes per row)',
)


def check_macho_header(buf):
    require(len(buf) >= 32, 'Mach-O64 short')
    magic, cputype, _, filetype, ncmds, sizeofcmds, _, reserved = struct.unpack_from('<8I', buf, 0)
    require(
        magic == 0xFEEDFACF and cputype == 0x0100000C and filetype == 2
        and ncmds > 0 and reserved == 0 and 32 + sizeofcmds <= len(buf),
        'Mach-O64 ARM64 executable header',
    )


def check_degas_kernel(buf):
    raw = bytes(buf)
    check_macho_header(raw)
    offsets = {}
    for label, pattern in DEGAS_KERNEL_MARKERS:
        off = raw.find(pattern)
        require(off >= 0, ('missing degas kernel marker', label))
        offsets[label] = off
    return offsets


def check_payload(
    data,
    kernel_size=KERNEL_SIZE,
    kernel_sha=KERNEL_SHA256,
    ramdisk_size=RAMDISK_SIZE,
    ramdisk_sha=RAMDISK_SHA256,
    cmdline_bytes=CMDLINE_BYTES,
    check_degas=True,
):
    mv = memoryview(data)
    require(len(mv) >= 32, 'XNUP payload short')
    magic, body_size = struct.unpack_from('<II', mv, 0)
    require(magic == 0x50554E58 and body_size == len(mv) - 8, 'XNUP header')
    off = 8
    entries = []
    while True:
        require(off + 24 <= len(mv), 'XNUP truncated entry header')
        raw_name, size, reserved = struct.unpack_from('<16sII', mv, off)
        off += 24
        if raw_name == b'\0' * 16:
            require(size == 0 and reserved == 0 and off == len(mv), 'XNUP terminator')
            break
        require(reserved == 0, 'XNUP entry reserved field')
        padded = size + (-size % 16)
        require(off + padded <= len(mv), 'XNUP entry bounds')
        name = raw_name.split(b'\0', 1)[0].decode('ascii')
        pad = mv[off + size:off + padded]
        require(bytes(pad) == b'\0' * (padded - size), 'XNUP entry padding')
        entries.append((name, off, size))
        off += padded

    require([name for name, _, _ in entries] == ['kernel', 'ramdisk', 'cmdline'], 'XNUP entry names')

    _, k_off, k_size = entries[0]
    k_view = mv[k_off:k_off + k_size]
    require(k_size == kernel_size, ('XNUP kernel size', k_size, kernel_size))
    if check_degas:
        check_degas_kernel(k_view)
    else:
        check_macho_header(k_view)
    require(sha256(k_view).hexdigest() == kernel_sha, 'XNUP kernel digest')

    _, r_off, r_size = entries[1]
    r_view = mv[r_off:r_off + r_size]
    require(r_size == ramdisk_size and sha256(r_view).hexdigest() == ramdisk_sha, 'XNUP ramdisk digest')

    _, c_off, c_size = entries[2]
    require(bytes(mv[c_off:c_off + c_size]) == cmdline_bytes, 'XNUP cmdline bytes')


def check(raw):
    clean = re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]', '', raw).replace('\r', '')
    for bad in ('M12_FAIL', 'M12_DISPLAY_NONE', 'panic(', 'Debugger called'):
        require(bad not in clean, ('failure marker', bad))

    prefix, sep, body = clean.partition('M12_LOADER_START')
    require(sep and not re.search(r'M\d+_', prefix), 'unexpected preamble')
    lines = (sep + body).split('\n')
    require(len(lines) >= 20, ('truncated serial trace', len(lines)))

    def match(idx, pattern, label):
        m = re.fullmatch(pattern, lines[idx])
        require(m is not None, (label, lines[idx]))
        return m

    m0 = match(0, r'M12_LOADER_START CurrentEL=([0-9]+) CNTFRQ=([0-9]+) payloadBase=([0-9a-f]+)', 'M12_LOADER_START')
    loader_el = int(m0.group(1), 10)
    cntfrq = int(m0.group(2), 10)
    payload_base = int(m0.group(3), 16)
    require(loader_el == 1 and cntfrq > 0 and payload_base == PAYLOAD_BASE, ('loader header', loader_el, cntfrq, payload_base))

    m1 = match(1, r'M12_GOP_OK ([0-9]+)x([0-9]+) stride=([0-9]+) fb=([0-9a-f]+) fmt=([0-9]+)', 'M12_GOP_OK')
    fb_w = int(m1.group(1), 10)
    fb_h = int(m1.group(2), 10)
    fb_stride = int(m1.group(3), 10)
    fb_base = int(m1.group(4), 16)
    fb_fmt = int(m1.group(5), 10)
    require(
        fb_w == FB_WIDTH and fb_h == FB_HEIGHT and fb_stride == FB_STRIDE and fb_base > 0 and fb_fmt in (0, 1),
        ('GOP geometry', fb_w, fb_h, fb_stride, fb_base, fb_fmt),
    )

    match(2, r'M12_NO_BLOCK_IO', 'M12_NO_BLOCK_IO')

    m3 = match(3, r"payload entry 'kernel' size ([0-9a-f]+)", 'payload kernel')
    m4 = match(4, r"payload entry 'ramdisk' size ([0-9a-f]+)", 'payload ramdisk')
    m5 = match(5, r"payload entry 'cmdline' size ([0-9a-f]+)", 'payload cmdline')
    require(
        int(m3.group(1), 16) == KERNEL_SIZE
        and int(m4.group(1), 16) == RAMDISK_SIZE
        and int(m5.group(1), 16) == len(CMDLINE_BYTES),
        'payload entry sizes',
    )

    m6 = match(
        6,
        r'M12_PAYLOAD_OK va=([0-9a-f]+)\.\.([0-9a-f]+) entry=([0-9a-f]+) kern_bytes=([0-9]+) rd_bytes=([0-9]+)',
        'M12_PAYLOAD_OK',
    )
    va_lo = int(m6.group(1), 16)
    va_hi = int(m6.group(2), 16)
    entry_va = int(m6.group(3), 16)
    kern_bytes = int(m6.group(4), 10)
    rd_bytes = int(m6.group(5), 10)
    require(
        va_lo >= KERNEL_VIRT_BASE + KERNEL_LINK_OFFSET and va_hi > va_lo
        and va_lo <= entry_va < va_hi
        and kern_bytes == KERNEL_SIZE and rd_bytes == RAMDISK_SIZE,
        ('payload layout', va_lo, va_hi, entry_va, kern_bytes, rd_bytes),
    )

    m7 = match(7, r'largest free block ([0-9a-f]+) size ([0-9a-f]+)', 'largest free block')
    require(int(m7.group(1), 16) > 0 and int(m7.group(2), 16) > 0, 'free block')

    m8 = match(8, r'phys window ([0-9a-f]+) size ([0-9a-f]+), claim status 0', 'phys window')
    phys_w_base = int(m8.group(1), 16)
    phys_w_size = int(m8.group(2), 16)

    match(9, r'low DMA memory ([0-9a-f]+)', 'low DMA memory')

    m10 = match(
        10,
        r'M12_WINDOW_OK win_base=([0-9a-f]+) win_size=([0-9a-f]+) '
        r'kern=([0-9a-f]+)\.\.([0-9a-f]+) rd=([0-9a-f]+)\.\.([0-9a-f]+) pram=([0-9a-f]+)',
        'M12_WINDOW_OK',
    )
    win_base = int(m10.group(1), 16)
    win_size = int(m10.group(2), 16)
    kern_lo = int(m10.group(3), 16)
    kern_hi = int(m10.group(4), 16)
    rd_lo = int(m10.group(5), 16)
    rd_hi = int(m10.group(6), 16)
    win_pram = int(m10.group(7), 16)

    slide = win_base - KERNEL_VIRT_BASE
    want_kern_lo = va_lo + slide
    want_kern_hi = (va_hi + slide + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1)
    want_rd_size = (RAMDISK_SIZE + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1)
    fb_end = fb_base + fb_stride * fb_h
    require(
        win_base == phys_w_base and win_size == phys_w_size
        and win_base > 0 and win_base % BASE_ALIGN == 0
        and win_size > PANIC_LOG_RESERVE and win_size % (1 << 20) == 0
        and kern_lo == want_kern_lo and kern_hi == want_kern_hi
        and rd_lo == kern_hi and rd_hi == rd_lo + want_rd_size
        and win_pram == win_base + win_size - PANIC_LOG_RESERVE
        and not (fb_base < win_base + win_size and fb_end > win_base)
        and not (PAYLOAD_BASE < win_base + win_size and PAYLOAD_BASE + PAYLOAD_MAX_SIZE > win_base),
        'window layout invariants',
    )

    m11 = match(11, r'M12_CMDLINE (.+)', 'M12_CMDLINE')
    cmdline = m11.group(1)
    require(cmdline == FINAL_CMDLINE, ('cmdline mismatch', cmdline))

    m12 = match(
        12,
        r'M12_PRE_EBS physBase=([0-9a-f]+) winSize=([0-9a-f]+) entry=([0-9a-f]+) '
        r'ba=([0-9a-f]+) dt=([0-9a-f]+) dtLen=([0-9a-f]+) pram=([0-9a-f]+) '
        r'fb=([0-9a-f]+) fbW=([0-9]+) fbH=([0-9]+) vdisp=([0-9]+)',
        'M12_PRE_EBS',
    )
    pre_phys = int(m12.group(1), 16)
    pre_win = int(m12.group(2), 16)
    pre_entry = int(m12.group(3), 16)
    pre_ba = int(m12.group(4), 16)
    pre_dt = int(m12.group(5), 16)
    pre_dt_len = int(m12.group(6), 16)
    pre_pram = int(m12.group(7), 16)
    pre_fb = int(m12.group(8), 16)
    pre_fb_w = int(m12.group(9), 10)
    pre_fb_h = int(m12.group(10), 10)
    pre_vdisp = int(m12.group(11), 10)
    require(
        pre_phys == win_base and pre_win == win_size
        and pre_entry == entry_va + slide
        and pre_dt == rd_hi and pre_ba == pre_dt + DT_MAX
        and 64 <= pre_dt_len <= DT_MAX
        and pre_pram == win_pram
        and pre_fb == fb_base and pre_fb_w == FB_WIDTH and pre_fb_h == FB_HEIGHT
        and pre_vdisp == 0,
        'pre-EBS geometry mismatch',
    )

    match(13, r'Darwin Kernel Version 12377\.121\.6: .+', 'immediate XNU banner after M12_PRE_EBS')
    kernel_version = lines[13]

    xnu_body = '\n'.join(lines[13:])
    pos = -1
    for marker in BOOT_MILESTONES:
        idx = xnu_body.find(marker)
        require(idx != -1, ('missing boot milestone', marker))
        require(idx > pos, ('out-of-order boot milestone', marker))
        pos = idx

    pe_start = xnu_body.index('GenericARMPE: platform "qemu,virt"')
    shell_start = xnu_body.index('a shell on the console')
    for marker in ASYNC_BOOT_MILESTONES:
        idx = xnu_body.find(marker)
        require(pe_start < idx < shell_start, ('missing async boot milestone', marker))
    shell_lines = [ln for ln in xnu_body[shell_start:].split('\n')[1:] if ln != '']
    prompt_indices = [i for i, ln in enumerate(shell_lines) if ln.startswith('# ')]
    expected_prompts = ['# ' + c for c in SHELL_COMMANDS] + ['# ']
    require(
        [shell_lines[i] for i in prompt_indices] == expected_prompts
        and prompt_indices[0] == 0 and prompt_indices[-1] == len(shell_lines) - 1,
        ('shell prompt sequence', [shell_lines[i] for i in prompt_indices]),
    )

    about_block = shell_lines[prompt_indices[0] + 1:prompt_indices[1]]
    sysctl_block = shell_lines[prompt_indices[1] + 1:prompt_indices[2]]
    ps_block = shell_lines[prompt_indices[2] + 1:prompt_indices[3]]
    df_block = shell_lines[prompt_indices[3] + 1:prompt_indices[4]]

    require(len(about_block) == 6, ('about output lines', about_block))
    require(about_block[0] == '  kernel     ' + kernel_version, ('about kernel', about_block[0]))
    require(about_block[1] == '  release    ' + KERNEL_RELEASE, ('about release', about_block[1]))
    require(about_block[2] == '  board      %s (%s)' % (BOARD_NAME, BOARD_DESC), ('about board', about_block[2]))
    require(about_block[3] == '  processors %d' % SMP_CPUS, ('about processors', about_block[3]))
    m_mem = re.fullmatch(r'  memory     ([0-9]+) MB', about_block[4])
    require(m_mem is not None, ('about memory', about_block[4]))
    about_mem = int(m_mem.group(1), 10)
    require(about_mem == ((win_size - PANIC_LOG_RESERVE) >> 20), ('about memory mismatch', about_mem))
    require(about_block[5] == '  machine    QEMU-virt', ('about machine', about_block[5]))

    require(
        sysctl_block == [
            'kern.version: ' + kernel_version,
            'kern.osrelease: ' + KERNEL_RELEASE,
            'kern.ostype: Darwin',
            'hw.machine: QEMU-virt',
            'hw.ncpu: %d' % SMP_CPUS,
            'hw.board.name: ' + BOARD_NAME,
        ],
        ('sysctl output', sysctl_block),
    )

    require(len(ps_block) >= 3 and re.fullmatch(r'\s*PID\s+PPID\s+UID\s+NAME\s*', ps_block[0]), ('ps header', ps_block))
    procs = []
    for row in ps_block[1:]:
        mp = re.fullmatch(r'\s*([0-9]+)\s+([0-9]+)\s+([0-9]+)\s+(\S+)\s*', row)
        require(mp is not None, ('ps row', row))
        procs.append(dict(
            pid=int(mp.group(1), 10),
            ppid=int(mp.group(2), 10),
            uid=int(mp.group(3), 10),
            name=mp.group(4),
        ))
    require(
        any(p == dict(pid=1, ppid=0, uid=0, name='launchd') for p in procs)
        and any(p == dict(pid=0, ppid=0, uid=0, name='kernel_task') for p in procs),
        ('ps missing launchd or kernel_task', procs),
    )

    require(
        len(df_block) == 2
        and df_block[0] == '/: apfs from root_device, 4096 KB, 0 KB free, read only'
        and re.fullmatch(r'/dev: devfs from devfs, [0-9]+ KB, [0-9]+ KB free', df_block[1]) is not None,
        ('df output', df_block),
    )

    return dict(
        cntfrq=cntfrq,
        win_size_mib=win_size >> 20,
        cmdline=cmdline,
        pre_ebs=dict(
            physBase='0x%x' % pre_phys,
            winSize='0x%x' % pre_win,
            entry_pa='0x%x' % pre_entry,
            ba_pa='0x%x' % pre_ba,
            dt_pa='0x%x' % pre_dt,
            dt_len='0x%x' % pre_dt_len,
            pram_pa='0x%x' % pre_pram,
            fb_base='0x%x' % pre_fb,
            fb_width=pre_fb_w,
            fb_height=pre_fb_h,
            v_display=pre_vdisp,
        ),
        kernel_release=KERNEL_RELEASE,
        kernel_version=kernel_version,
        kconfig=KCONFIG_NAME,
        platform='qemu,virt',
        board_name=BOARD_NAME,
        board_description=BOARD_DESC,
        board_soc=BOARD_SOC,
        ncpu=SMP_CPUS,
        cpus_registered=[0, 1],
        machine='QEMU-virt',
        ostype='Darwin',
        root_device='md0',
        root_fs='apfs',
        init_program='/sbin/launchd',
        init_pid=1,
        about_memory_mib=about_mem,
        shell_commands=list(SHELL_COMMANDS),
        ps=procs,
    )
