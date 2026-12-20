.section .text
.global handoff_el1
.balign 64

/*
 * struct handoff_params {
 *     uint64_t entry_pa;    // +0
 *     uint64_t ba_pa;       // +8
 *     uint64_t kern_lo;     // +16 (physBase)
 *     uint64_t kern_hi;     // +24 (end of kernel + payload ramdisk)
 *     uint64_t pram_lo;     // +32 (PANIC_LOG_BASE)
 *     uint64_t pram_hi;     // +40 (PANIC_LOG_BASE + PANIC_LOG_RESERVE)
 *     uint64_t fb_lo;       // +48 (framebuffer base, or 0)
 *     uint64_t fb_hi;       // +56 (framebuffer end, or 0)
 *     uint64_t ramoops_lo;  // +64 (ramoops base, or 0)
 *     uint64_t ramoops_hi;  // +72 (ramoops end, or 0)
 *     uint64_t dt_lo;       // +80 (DeviceTree + boot_args base, or 0)
 *     uint64_t dt_hi;       // +88 (topOfKernelData, or 0)
 * };
 *
 * void handoff_el1(const struct handoff_params *params);
 * Executed after UEFI ExitBootServices(). No stack reads or writes.
 */
handoff_el1:
    ldp     x19, x20, [x0, #0]     /* entry_pa, ba_pa */
    ldp     x2,  x3,  [x0, #16]    /* kern_lo, kern_hi */
    ldp     x4,  x5,  [x0, #32]    /* pram_lo, pram_hi */
    ldp     x6,  x7,  [x0, #48]    /* fb_lo, fb_hi */
    ldp     x12, x13, [x0, #64]    /* ramoops_lo, ramoops_hi */
    ldp     x14, x15, [x0, #80]    /* dt_lo, dt_hi */

    /* 1. Mask D, A, I, F interrupts (DAIF = 0x3c0) */
    msr     daifset, #0xf
    isb

    /* 2. Mask ARM generic virtual and physical timers (IMASK=1, ENABLE=0) */
    mov     x9, #2
    msr     cntv_ctl_el0, x9
    msr     cntp_ctl_el0, x9
    isb

    /* 3. Ensure GICv3 SRE=1 and clear ICC_CTLR_EL1.EOImode (bit 1) + CBPR (bit 0) */
    mrs     x9, s3_0_c12_c12_5
    orr     x9, x9, #1
    msr     s3_0_c12_c12_5, x9
    isb
    mrs     x9, s3_0_c12_c12_4
    bic     x9, x9, #3
    msr     s3_0_c12_c12_4, x9
    isb

    /* 4. D-cache line size from CTR_EL0.DminLine: 4 << ((ctr >> 16) & 0xf) */
    mrs     x9, ctr_el0
    ubfx    x9, x9, #16, #4
    mov     x10, #4
    lsl     x10, x10, x9
    sub     x11, x10, #1

    /* 5. Clean + invalidate D-cache (dc civac) over [kern_lo, kern_hi) */
    bic     x2, x2, x11
1:
    cmp     x2, x3
    b.hs    2f
    dc      civac, x2
    add     x2, x2, x10
    b       1b
2:
    dsb     sy

    /* 5b. Clean + invalidate D-cache over [dt_lo, dt_hi) if present */
    cbz     x14, 10f
    bic     x14, x14, x11
9:
    cmp     x14, x15
    b.hs    10f
    dc      civac, x14
    add     x14, x14, x10
    b       9b
10:
    dsb     sy

    /* 6. Clean + invalidate D-cache (dc civac) over PRAM [pram_lo, pram_hi) */
    bic     x4, x4, x11
3:
    cmp     x4, x5
    b.hs    4f
    dc      civac, x4
    add     x4, x4, x10
    b       3b
4:
    dsb     sy

    /* 7. Clean + invalidate D-cache over framebuffer [fb_lo, fb_hi) if present */
    cbz     x6, 6f
    bic     x6, x6, x11
5:
    cmp     x6, x7
    b.hs    6f
    dc      civac, x6
    add     x6, x6, x10
    b       5b
6:
    dsb     sy

    /* 8. Clean + invalidate D-cache over ramoops [ramoops_lo, ramoops_hi) if present */
    cbz     x12, 8f
    bic     x12, x12, x11
7:
    cmp     x12, x13
    b.hs    8f
    dc      civac, x12
    add     x12, x12, x10
    b       7b
8:
    dsb     sy

    /* 9. Disable SCTLR_EL1.{M, C, I} (bits 0, 2, 12) */
    mrs     x9, sctlr_el1
    bic     x9, x9, #0x1
    bic     x9, x9, #0x4
    bic     x9, x9, #0x1000
    msr     sctlr_el1, x9
    isb

    /* 10. Invalidate TLB and I-cache, synchronize */
    tlbi    vmalle1
    ic      iallu
    dsb     sy
    isb

    /* 11. Jump to bare-metal EL1 Mach-O64 entry with x0 = ba_pa */
    mov     x0, x20
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    br      x19
