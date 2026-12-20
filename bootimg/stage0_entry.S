/* Stage-0 Bare-Metal ramoops Hardware Telemetry Probe for Xiaomi 14T (degas).
 * - Valid 64-byte ARM64 Linux Image header (_start @ 0x40000000, text_offset=0)
 * - Position-independent via ADRP/ADD
 * - Strict alignment (SCTLR_EL1.M=0 safe): zero stur/ldur, zero unaligned ops
 * - Zero drivers, zero flash writes; writes only ramoops console @ 0x480af000
 */

.section .text.header, "ax"
.global _start
_start:
    b       stage0_entry
    .long   0                           /* +0x04: code1 */
    .quad   0                           /* +0x08: text_offset = 0 */
    .quad   __image_end - _start        /* +0x10: image_size */
    .quad   8                           /* +0x18: flags (LE, any 2MiB base) */
    .quad   0                           /* +0x20: res2 */
    .quad   0                           /* +0x28: res3 */
    .quad   0                           /* +0x30: res4 */
    .long   0x644d5241                  /* +0x38: ARM64 Image magic "ARM\x64" */
    .long   0                           /* +0x3c: res5 */

.section .text.entry, "ax"
.global stage0_entry
.global stage0_ok
.global stage0_fail
.global stage0_unsupported
.global stage0_read_icc_sre_el1
.global stage0_read_icc_ctlr_el1

stage0_entry:
    /* Save entry registers before touching anything */
    mov     x19, x0                     /* x0 = live LK DTB PA */
    mov     x20, x1
    mov     x21, x2
    mov     x22, x3
    mov     x23, sp
    mrs     x24, daif
    msr     daifset, #15                /* Mask D, A, I, F */

    /* Ensure ELxh (SPSel = 1) so SP_ELx and +0x200 sync vector are active */
    msr     spsel, #1
    isb

    mrs     x25, CurrentEL
    cmp     x25, #4                     /* EL1 */
    b.eq    .Lel1_check
    cmp     x25, #8                     /* EL2 */
    b.eq    .Lel2_check
    b       stage0_unsupported

.Lel1_check:
    mrs     x26, sctlr_el1
    tbnz    x26, #0, stage0_unsupported /* Require M == 0 */
    tbnz    x26, #25, stage0_unsupported /* Require EE == 0 (LE) */
    mrs     x27, vbar_el1
    adrp    x9, stage0_vectors
    add     x9, x9, :lo12:stage0_vectors
    msr     vbar_el1, x9
    isb
    b       .Lsetup_ctx

.Lel2_check:
    mrs     x26, sctlr_el2
    tbnz    x26, #0, stage0_unsupported /* Require M == 0 */
    tbnz    x26, #25, stage0_unsupported /* Require EE == 0 (LE) */
    mrs     x27, vbar_el2
    adrp    x9, stage0_vectors
    add     x9, x9, :lo12:stage0_vectors
    msr     vbar_el2, x9
    isb
    mrs     x26, sctlr_el1              /* Report SCTLR_EL1 even when at EL2 */

.Lsetup_ctx:
    /* Switch to our internal 16-byte-aligned stack */
    adrp    x9, __stage0_stack_end
    add     x9, x9, :lo12:__stage0_stack_end
    mov     sp, x9

    /* Populate aligned Stage0Ctx struct (offsets are all 8-byte aligned) */
    adrp    x0, stage0_ctx
    add     x0, x0, :lo12:stage0_ctx

    /* +0x00: x0..x3 */
    stp     x19, x20, [x0, #0]
    stp     x21, x22, [x0, #16]
    /* +0x20: entry_sp, entry_daif */
    stp     x23, x24, [x0, #32]
    /* +0x30: current_el, sctlr_el1 */
    stp     x25, x26, [x0, #48]
    /* +0x40: old_vbar, load_pa */
    adrp    x10, _start
    add     x10, x10, :lo12:_start
    stp     x27, x10, [x0, #64]
    /* +0x50: image_size, midr_el1 */
    adrp    x11, __image_end
    add     x11, x11, :lo12:__image_end
    sub     x11, x11, x10
    mrs     x12, midr_el1
    stp     x11, x12, [x0, #80]
    /* +0x60: mpidr_el1, cntfrq_el0 */
    mrs     x13, mpidr_el1
    mrs     x14, cntfrq_el0
    stp     x13, x14, [x0, #96]
    /* +0x70: cntvct_el0, sctlr_el2 (0 if EL1) */
    isb
    mrs     x15, cntvct_el0
    mov     x16, #0
    cmp     x25, #8
    b.ne    .Lskip_sctlr2
    mrs     x16, sctlr_el2
.Lskip_sctlr2:
    stp     x15, x16, [x0, #112]

    dsb     sy
    bl      stage0_main
    dsb     sy

    cbnz    w0, stage0_fail
    b       stage0_ok

/* Guarded sysreg readers:
 * uint64_t stage0_read_icc_sre_el1(uint64_t *out_esr);
 * uint64_t stage0_read_icc_ctlr_el1(uint64_t *out_esr);
 * Sets *out_esr = 0 on success, or non-zero ESR value if the MRS trapped.
 */
stage0_read_icc_sre_el1:
    mov     x9, x0
    str     xzr, [x9]
    adrp    x10, stage0_trap_flag
    add     x10, x10, :lo12:stage0_trap_flag
    str     xzr, [x10]
    adrp    x11, stage0_trap_esr
    add     x11, x11, :lo12:stage0_trap_esr
    str     xzr, [x11]
    dsb     sy
    isb
    mov     x0, #0
    mrs     x0, S3_0_C12_C12_5          /* ICC_SRE_EL1 */
    isb
    ldr     x12, [x10]
    cbz     x12, .Lsre_done
    ldr     x13, [x11]
    str     x13, [x9]
    mov     x0, #0
.Lsre_done:
    ret

stage0_read_icc_ctlr_el1:
    mov     x9, x0
    str     xzr, [x9]
    adrp    x10, stage0_trap_flag
    add     x10, x10, :lo12:stage0_trap_flag
    str     xzr, [x10]
    adrp    x11, stage0_trap_esr
    add     x11, x11, :lo12:stage0_trap_esr
    str     xzr, [x11]
    dsb     sy
    isb
    mov     x0, #0
    mrs     x0, S3_0_C12_C12_4          /* ICC_CTLR_EL1 */
    isb
    ldr     x12, [x10]
    cbz     x12, .Lctlr_done
    ldr     x13, [x11]
    str     x13, [x9]
    mov     x0, #0
.Lctlr_done:
    ret

stage0_ok:
    wfe
    b       stage0_ok

stage0_fail:
    wfe
    b       stage0_fail

stage0_unsupported:
    wfe
    b       stage0_unsupported

/* Minimal 2 KiB-aligned exception vector table for safe MRS probing */
.section .text.vectors, "ax"
.balign 2048
.global stage0_vectors
stage0_vectors:
    /* 0x000: Current EL with SP0 */
    .balign 128
    b       .Lvec_sync_spx
    .balign 128
    b       .Lvec_halt
    .balign 128
    b       .Lvec_halt
    .balign 128
    b       .Lvec_halt

    /* 0x200: Current EL with SPx */
    .balign 128
    b       .Lvec_sync_spx
    .balign 128
    b       .Lvec_halt
    .balign 128
    b       .Lvec_halt
    .balign 128
    b       .Lvec_halt

    /* 0x400: Lower EL AArch64 */
    .balign 128
    b       .Lvec_halt
    .balign 128
    b       .Lvec_halt
    .balign 128
    b       .Lvec_halt
    .balign 128
    b       .Lvec_halt

    /* 0x600: Lower EL AArch32 */
    .balign 128
    b       .Lvec_halt
    .balign 128
    b       .Lvec_halt
    .balign 128
    b       .Lvec_halt
    .balign 128
    b       .Lvec_halt

.Lvec_sync_spx:
    /* Record trap and advance ELR by 4 to skip the trapping MRS */
    adrp    x12, stage0_trap_flag
    add     x12, x12, :lo12:stage0_trap_flag
    mov     x13, #1
    str     x13, [x12]
    adrp    x14, stage0_trap_esr
    add     x14, x14, :lo12:stage0_trap_esr
    mrs     x15, CurrentEL
    cmp     x15, #8
    b.eq    .Lvec_el2_sync
    mrs     x13, esr_el1
    str     x13, [x14]
    mrs     x13, elr_el1
    add     x13, x13, #4
    msr     elr_el1, x13
    eret
.Lvec_el2_sync:
    mrs     x13, esr_el2
    str     x13, [x14]
    mrs     x13, elr_el2
    add     x13, x13, #4
    msr     elr_el2, x13
    eret

.Lvec_halt:
    wfe
    b       .Lvec_halt

.section .probe_mem, "aw"
.balign 16
.global stage0_trap_flag
stage0_trap_flag:
    .quad   0
.global stage0_trap_esr
stage0_trap_esr:
    .quad   0

.balign 16
.global stage0_ctx
stage0_ctx:
    .zero   128

.balign 16
.global __stage0_stack_start
.global __stage0_stack_end
__stage0_stack_start:
    .zero   16384
__stage0_stack_end:
    .quad   0x3053414745444b48          /* Materialize full PROGBITS tail: "HKDEGAS0" */
    .quad   0
