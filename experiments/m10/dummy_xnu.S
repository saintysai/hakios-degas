.section .text
.global _start
.balign 4

/*
 * Bare-metal EL1 MMU-off Mach-O64 payload for HakiOS M10 handoff verification.
 * Linked into __TEXT at VA 0xFFFFFFF007004000, _start at entry_off 0x1000 (0xFFFFFFF007005000).
 * __DATA sits at VA 0xFFFFFFF007008000 (filesize=0x1000 initialized, vmsize=0x4000 -> 0x3000 BSS).
 * Ramdisk sits at kern_hi = VA 0xFFFFFFF00700C000 + slide.
 * Runs at PA = VA + slide with MMU/D-cache/I-cache OFF. Pure PC-relative, stack-free.
 */
_start:
    mov     x19, x0
    movz    x27, #0x0900, lsl #16

    /* 1. CurrentEL >> 2 == 1 */
    mrs     x23, CurrentEL
    lsr     x23, x23, #2
    cmp     x23, #1
    b.ne    fail_01

    /* 2. (SCTLR_EL1 & 0x1005) == 0 (M=0, C=0, I=0) */
    mrs     x24, sctlr_el1
    movz    x0, #0x1005
    tst     x24, x0
    b.ne    fail_02

    /* 3. (DAIF & 0x3c0) == 0x3c0 (D, A, I, F all masked) */
    mrs     x25, daif
    and     x0, x25, #0x3c0
    cmp     x0, #0x3c0
    b.ne    fail_03

    /* 4. (ICC_CTLR_EL1 & 0x2) == 0 (EOImode=0) */
    mrs     x26, s3_0_c12_c12_4
    tst     x26, #0x2
    b.ne    fail_04

    /* 5. ba_pa nonzero and 16-byte aligned */
    cbz     x19, fail_05
    tst     x19, #0xf
    b.ne    fail_05

    /* 6. boot_args.revision == 2 */
    ldrh    w0, [x19, #0]
    cmp     w0, #2
    b.ne    fail_06

    /* 7. boot_args.version == 2 */
    ldrh    w0, [x19, #2]
    cmp     w0, #2
    b.ne    fail_07

    /* 8. boot_args.virtBase == 0xFFFFFFF004000000 */
    ldr     x0, [x19, #8]
    movz    x1, #0x0400, lsl #16
    movk    x1, #0xfff0, lsl #32
    movk    x1, #0xffff, lsl #48
    cmp     x0, x1
    b.ne    fail_08

    /* 9. boot_args.physBase != 0 and 32 MiB aligned ((physBase & 0x1FFFFFF) == 0) */
    ldr     x20, [x19, #16]
    cbz     x20, fail_09
    movz    x2, #0xffff
    movk    x2, #0x01ff, lsl #16
    tst     x20, x2
    b.ne    fail_09

    /* Compute slide = physBase - virtBase */
    sub     x28, x20, x1

    /* 10. memSize > 0 and memSize == memSizeActual (offset +1144) */
    ldr     x0, [x19, #24]
    cbz     x0, fail_0a
    ldr     x2, [x19, #1144]
    cmp     x0, x2
    b.ne    fail_0a

    /* 11. topOfKernelData == ba_pa + 0x4000 */
    ldr     x0, [x19, #32]
    add     x2, x19, #0x4000
    cmp     x0, x2
    b.ne    fail_0b

    /* 12. bootFlags == 0 (offset +1136, Darwin 27 BOOT_LINE_LENGTH=1024 ABI) */
    ldr     x0, [x19, #1136]
    cbnz    x0, fail_0c

    /* 13. dt_pa = deviceTreeP + slide; 64 <= deviceTreeLength <= 0x10000 */
    ldr     x0, [x19, #96]
    add     x21, x0, x28
    ldr     w22, [x19, #104]
    cmp     x22, #64
    b.lo    fail_0d
    movz    x2, #0x0001, lsl #16
    cmp     x22, x2
    b.hi    fail_0d
    cmp     x21, x20
    b.lo    fail_0d
    cmp     x21, x19
    b.hs    fail_0d

    /* 14. Root ADT header: nProperties >= 2, nChildren >= 6 */
    ldr     w0, [x21, #0]
    cmp     w0, #2
    b.lo    fail_0e
    ldr     w1, [x21, #4]
    cmp     w1, #6
    b.lo    fail_0e

    /* 15. Root ADT first prop: name == "name", length == 12, value == "device-tree\0" */
    add     x0, x21, #8
    adr     x1, str_prop_name
    mov     x2, #5
    bl      mem_eq
    cbz     x0, fail_0f

    ldr     w0, [x21, #40]
    cmp     w0, #12
    b.ne    fail_0f

    add     x0, x21, #44
    adr     x1, str_device_tree
    mov     x2, #12
    bl      mem_eq
    cbz     x0, fail_0f

    /* 16. Verify current PC (_start) == 0xFFFFFFF007005000 + slide */
    adr     x0, _start
    movz    x1, #0x5000
    movk    x1, #0x0700, lsl #16
    movk    x1, #0xfff0, lsl #32
    movk    x1, #0xffff, lsl #48
    add     x1, x1, x28
    cmp     x0, x1
    b.ne    fail_10

    /* 17. Verify __DATA initialized sentinel at _start + 0x3000 == 0x4D31305F44415441 */
    adr     x3, _start
    add     x3, x3, #0x3000
    ldr     x0, [x3, #0]
    movz    x1, #0x5441
    movk    x1, #0x4441, lsl #16
    movk    x1, #0x305f, lsl #32
    movk    x1, #0x4d31, lsl #48
    cmp     x0, x1
    b.ne    fail_11

    /* 18. Verify __DATA BSS tail [_start + 0x4000, _start + 0x7000) is all zeros */
    adr     x3, _start
    add     x3, x3, #0x4000
    add     x4, x3, #0x3000
1:
    ldr     x0, [x3], #8
    cbnz    x0, fail_12
    cmp     x3, x4
    b.lo    1b

    /* 19. Verify __DATA BSS is writable RAM (write/readback/restore zero) */
    adr     x3, _start
    add     x3, x3, #0x4000
    movz    x0, #0x5a5a
    str     x0, [x3]
    ldr     x1, [x3]
    cmp     x0, x1
    b.ne    fail_13
    str     xzr, [x3]

    /* 20. Verify boot_args.commandLine (offset +108) starts with "debug=0x8" */
    add     x0, x19, #108
    adr     x1, str_cmdline_pfx
    mov     x2, #9
    bl      mem_eq
    cbz     x0, fail_14

    /* 21. Verify ramdisk at kern_hi (_start + 0x7000) starts with "M10-RAMDISK-OK" */
    adr     x0, _start
    add     x0, x0, #0x7000
    adr     x1, str_ramdisk_pfx
    mov     x2, #14
    bl      mem_eq
    cbz     x0, fail_15

    /* 22. Verify CNTV_CTL_EL0 masked & disabled ((CNTV_CTL_EL0 & 0x3) == 0x2) */
    mrs     x0, cntv_ctl_el0
    and     x1, x0, #3
    cmp     x1, #2
    b.ne    fail_16

    /* 23. Verify /pram at physBase + memSize (first 4 KiB) is zeroed after dc civac */
    ldr     x3, [x19, #24]
    add     x3, x20, x3
    add     x4, x3, #0x1000
2:
    ldr     x0, [x3], #8
    cbnz    x0, fail_17
    cmp     x3, x4
    b.lo    2b

    /* All invariants passed! Emit M10_XNU_ENTRY_OK diagnostics to PL011 UART */
    adr     x0, str_ok_hdr
    bl      uart_puts
    mov     x0, x20
    bl      uart_puthex64

    adr     x0, str_ba_pa
    bl      uart_puts
    mov     x0, x19
    bl      uart_puthex64

    adr     x0, str_dt_pa
    bl      uart_puts
    mov     x0, x21
    bl      uart_puthex64

    adr     x0, str_dt_len
    bl      uart_puts
    mov     x0, x22
    bl      uart_puthex32

    adr     x0, str_cur_el
    bl      uart_puts
    mov     x0, x23
    bl      uart_puthex4

    adr     x0, str_sctlr_low
    bl      uart_puts
    mov     w0, w24
    bl      uart_puthex32

    adr     x0, str_daif
    bl      uart_puts
    mov     w0, w25
    bl      uart_puthex32

    adr     x0, str_icc
    bl      uart_puts
    mov     w0, w26
    bl      uart_puthex32

    adr     x0, str_cntv
    bl      uart_puts
    mrs     x0, cntv_ctl_el0
    bl      uart_puthex32

    adr     x0, str_nprops
    bl      uart_puts
    ldr     w0, [x21, #0]
    bl      uart_puthex32

    adr     x0, str_nchildren
    bl      uart_puts
    ldr     w0, [x21, #4]
    bl      uart_puthex32

    adr     x0, str_tail_ok
    bl      uart_puts

    b       psci_system_off

/* Failure handlers */
fail_01: mov x10, #0x01; b fail_common
fail_02: mov x10, #0x02; b fail_common
fail_03: mov x10, #0x03; b fail_common
fail_04: mov x10, #0x04; b fail_common
fail_05: mov x10, #0x05; b fail_common
fail_06: mov x10, #0x06; b fail_common
fail_07: mov x10, #0x07; b fail_common
fail_08: mov x10, #0x08; b fail_common
fail_09: mov x10, #0x09; b fail_common
fail_0a: mov x10, #0x0a; b fail_common
fail_0b: mov x10, #0x0b; b fail_common
fail_0c: mov x10, #0x0c; b fail_common
fail_0d: mov x10, #0x0d; b fail_common
fail_0e: mov x10, #0x0e; b fail_common
fail_0f: mov x10, #0x0f; b fail_common
fail_10: mov x10, #0x10; b fail_common
fail_11: mov x10, #0x11; b fail_common
fail_12: mov x10, #0x12; b fail_common
fail_13: mov x10, #0x13; b fail_common
fail_14: mov x10, #0x14; b fail_common
fail_15: mov x10, #0x15; b fail_common
fail_16: mov x10, #0x16; b fail_common
fail_17: mov x10, #0x17; b fail_common

fail_common:
    mov     x11, x0
    adr     x0, str_fail_hdr
    bl      uart_puts
    mov     x0, x10
    bl      uart_puthex32
    adr     x0, str_fail_val
    bl      uart_puts
    mov     x0, x11
    bl      uart_puthex64
    adr     x0, str_crlf
    bl      uart_puts

psci_system_off:
    /* Flush PL011 TX FIFO / BUSY before powering off */
1:
    ldr     w9, [x27, #0x18]
    tst     w9, #0x08
    b.ne    1b
    dsb     sy

    /* PSCI_0_2_FN_SYSTEM_OFF = 0x84000008 via HVC #0 */
    movz    x0, #0x0008
    movk    x0, #0x8400, lsl #16
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    hvc     #0
2:
    wfi
    b       2b

/* mem_eq(x0=a, x1=b, x2=len) -> x0=1 if equal else 0 */
mem_eq:
    cbz     x2, 2f
1:
    ldrb    w9, [x0], #1
    ldrb    w10, [x1], #1
    cmp     w9, w10
    b.ne    3f
    subs    x2, x2, #1
    b.ne    1b
2:
    mov     x0, #1
    ret
3:
    mov     x0, #0
    ret

/* uart_putc(w0=byte) -- leaf, clobbers w9 */
uart_putc:
1:
    ldr     w9, [x27, #0x18]
    tst     w9, #0x20
    b.ne    1b
    strb    w0, [x27, #0x00]
    ret

/* uart_puts(x0=cstr) -- saves lr in x14, clobbers x0, x13, w9 */
uart_puts:
    mov     x14, x30
    mov     x13, x0
1:
    ldrb    w0, [x13], #1
    cbz     w0, 2f
    bl      uart_putc
    b       1b
2:
    ret     x14

/* uart_puthex_n(x0=val, x12=shift_start) -- saves lr in x14 */
uart_puthex64:
    mov     x12, #60
    b       uart_puthex_loop
uart_puthex32:
    mov     x12, #28
    b       uart_puthex_loop
uart_puthex4:
    mov     x12, #0
uart_puthex_loop:
    mov     x14, x30
    mov     x13, x0
1:
    lsr     x0, x13, x12
    and     x0, x0, #0xf
    cmp     x0, #10
    b.lo    2f
    add     x0, x0, #('a' - 10)
    b       3f
2:
    add     x0, x0, #'0'
3:
    bl      uart_putc
    cbz     x12, 4f
    sub     x12, x12, #4
    b       1b
4:
    ret     x14

.balign 4
str_prop_name:   .asciz "name"
str_device_tree: .asciz "device-tree"
str_cmdline_pfx: .ascii "debug=0x8"
str_ramdisk_pfx: .ascii "M10-RAMDISK-OK"
str_ok_hdr:      .asciz "M10_XNU_ENTRY_OK physBase=0x"
str_ba_pa:       .asciz " ba_pa=0x"
str_dt_pa:       .asciz " dt_pa=0x"
str_dt_len:      .asciz " dt_len=0x"
str_cur_el:      .asciz " current_el=0x"
str_sctlr_low:   .asciz " sctlr_low=0x"
str_daif:        .asciz " daif=0x"
str_icc:         .asciz " icc_ctlr=0x"
str_cntv:        .asciz " cntv_ctl=0x"
str_nprops:      .asciz " nprops=0x"
str_nchildren:   .asciz " nchildren=0x"
str_tail_ok:     .asciz " bss_ok=1 rd_ok=1 pram_ok=1\r\nM10_XNU_PSCI_OFF\r\n"
str_fail_hdr:    .asciz "M10_XNU_FAIL code=0x"
str_fail_val:    .asciz " val=0x"
str_crlf:        .asciz "\r\n"
