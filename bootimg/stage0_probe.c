/* Stage-0 Bare-Metal ramoops Hardware Telemetry Probe for Xiaomi 14T (degas).
 *
 * Strictly alignment-safe (compiled with -mstrict-align -mgeneral-regs-only
 * -fomit-frame-pointer -ffreestanding -fno-builtin).
 * Zero drivers, zero MMIO/flash writes: writes ONLY to ramoops console
 * (0x480af000, size 0x40000, sig=0x43474244, dsb sy).
 */
#include <stddef.h>
#include <stdint.h>

#define RAMOOPS_CONSOLE_BASE  UINT64_C(0x480af000)
#define RAMOOPS_CONSOLE_SIZE  UINT32_C(0x40000)
#define RAMOOPS_HEADER_SIZE   UINT32_C(12)
#define RAMOOPS_SIG           UINT32_C(0x43474244) /* "DBGC" LE */

#define DRAM_SAFE_MIN         UINT64_C(0x40000000)
#define DRAM_SAFE_MAX         UINT64_C(0x800000000) /* 32 GiB ceiling */
#define FDT_MAGIC             UINT32_C(0xd00dfeed)
#define FDT_MAX_SIZE          UINT32_C(0x00400000) /* 4 MiB mb_dtb ceiling */

#define FDT_BEGIN_NODE        UINT32_C(1)
#define FDT_END_NODE          UINT32_C(2)
#define FDT_PROP              UINT32_C(3)
#define FDT_NOP               UINT32_C(4)
#define FDT_END               UINT32_C(9)

#define LOG_BUF_CAP           8192U

typedef struct {
    uint64_t x0;
    uint64_t x1;
    uint64_t x2;
    uint64_t x3;
    uint64_t entry_sp;
    uint64_t entry_daif;
    uint64_t current_el;
    uint64_t sctlr_el1;
    uint64_t old_vbar;
    uint64_t load_pa;
    uint64_t image_size;
    uint64_t midr_el1;
    uint64_t mpidr_el1;
    uint64_t cntfrq_el0;
    uint64_t cntvct_el0;
    uint64_t sctlr_el2;
} Stage0Ctx;

extern uint64_t stage0_read_icc_sre_el1(uint64_t *out_esr);
extern uint64_t stage0_read_icc_ctlr_el1(uint64_t *out_esr);

/* Materialized inside PROGBITS .probe_mem so image_size == binary size */
static uint8_t g_log_buf[LOG_BUF_CAP] __attribute__((section(".probe_mem"), aligned(16))) = { 0 };

typedef struct {
    uint8_t *buf;
    uint32_t cap;
    uint32_t len;
} LogWriter;

static inline void dsb_sy(void) {
    __asm__ volatile("dsb sy" ::: "memory");
}

static void log_putc(LogWriter *w, char c) {
    if (w->len < w->cap) {
        w->buf[w->len] = (uint8_t)c;
        w->len++;
    }
}

static void log_puts(LogWriter *w, const char *s) {
    while (*s != '\0') {
        log_putc(w, *s);
        s++;
    }
}

static void log_put_hex_nibble(LogWriter *w, uint32_t nib) {
    uint32_t v = nib & 0xfU;
    log_putc(w, (char)(v < 10U ? ('0' + v) : ('a' + (v - 10U))));
}

static void log_put_hex64(LogWriter *w, uint64_t val) {
    int shift;
    log_puts(w, "0x");
    for (shift = 60; shift >= 0; shift -= 4) {
        log_put_hex_nibble(w, (uint32_t)(val >> shift));
    }
}

static void log_put_hex32(LogWriter *w, uint32_t val) {
    int shift;
    log_puts(w, "0x");
    for (shift = 28; shift >= 0; shift -= 4) {
        log_put_hex_nibble(w, val >> shift);
    }
}

static void log_put_hex8(LogWriter *w, uint8_t val) {
    log_put_hex_nibble(w, (uint32_t)(val >> 4U));
    log_put_hex_nibble(w, (uint32_t)(val & 0xfU));
}

static void log_put_u64_dec(LogWriter *w, uint64_t val) {
    char tmp[24];
    uint32_t n = 0;
    if (val == 0U) {
        log_putc(w, '0');
        return;
    }
    while (val > 0U && n < sizeof(tmp)) {
        uint64_t q = val / 10U;
        uint64_t r = val - q * 10U;
        tmp[n++] = (char)('0' + (uint32_t)r);
        val = q;
    }
    while (n > 0U) {
        n--;
        log_putc(w, tmp[n]);
    }
}

/* Byte-only FDT readers: strictly alignment-safe even on unaligned addresses */
static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24U) |
           ((uint32_t)p[1] << 16U) |
           ((uint32_t)p[2] << 8U) |
           ((uint32_t)p[3]);
}

static uint32_t read_le32(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8U) |
           ((uint32_t)p[2] << 16U) |
           ((uint32_t)p[3] << 24U);
}

static uint64_t read_be_cells(const uint8_t *p, uint32_t cells) {
    uint64_t v = 0;
    uint32_t i;
    for (i = 0; i < cells; i++) {
        v = (v << 32U) | (uint64_t)read_be32(p + i * 4U);
    }
    return v;
}

static int str_eq(const char *a, const char *b) {
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) {
            return 0;
        }
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

static int str_starts_with(const char *s, const char *prefix) {
    while (*prefix != '\0') {
        if (*s != *prefix) {
            return 0;
        }
        s++;
        prefix++;
    }
    return 1;
}

static int str_contains(const char *s, const char *needle) {
    const char *p = s;
    if (*needle == '\0') {
        return 1;
    }
    while (*p != '\0') {
        if (str_starts_with(p, needle)) {
            return 1;
        }
        p++;
    }
    return 0;
}

static uint32_t align4(uint32_t v) {
    return (v + 3U) & ~3U;
}

static uint32_t bounded_cstr_len(const uint8_t *base, uint32_t off, uint32_t limit) {
    uint32_t cur = off;
    while (cur < limit && base[cur] != 0U) {
        cur++;
    }
    if (cur >= limit) {
        return UINT32_MAX;
    }
    return cur - off;
}

static uint32_t crc32_ieee(const uint8_t *data, uint32_t len) {
    uint32_t crc = UINT32_C(0xffffffff);
    uint32_t i;
    for (i = 0; i < len; i++) {
        uint32_t bit;
        crc ^= (uint32_t)data[i];
        for (bit = 0; bit < 8U; bit++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1U);
            crc = (crc >> 1U) ^ (UINT32_C(0xedb88320) & mask);
        }
    }
    return ~crc;
}

static void log_ascii_slice(LogWriter *w, const uint8_t *p, uint32_t len, uint32_t max_chars) {
    uint32_t i;
    uint32_t lim = (len < max_chars) ? len : max_chars;
    for (i = 0; i < lim; i++) {
        uint8_t c = p[i];
        if (c == 0U) {
            break;
        }
        if (c >= 0x20U && c <= 0x7eU) {
            log_putc(w, (char)c);
        } else {
            log_putc(w, '.');
        }
    }
    if (len > lim) {
        log_puts(w, "...");
    }
}

static void log_videolfb_prop(LogWriter *w, const char *name, const uint8_t *val, uint32_t plen) {
    uint32_t i;
    uint32_t dump_len = (plen < 64U) ? plen : 64U;

    log_puts(w, "CHOSEN ");
    log_puts(w, name);
    log_puts(w, " len=");
    log_put_u64_dec(w, (uint64_t)plen);

    if (plen == 4U) {
        log_puts(w, " be32=");
        log_put_hex32(w, read_be32(val));
        log_puts(w, " le32=");
        log_put_hex32(w, read_le32(val));
    } else if (plen == 8U) {
        uint64_t be64 = ((uint64_t)read_be32(val) << 32U) | (uint64_t)read_be32(val + 4U);
        uint64_t le64 = ((uint64_t)read_le32(val + 4U) << 32U) | (uint64_t)read_le32(val);
        log_puts(w, " be64=");
        log_put_hex64(w, be64);
        log_puts(w, " le64=");
        log_put_hex64(w, le64);
    } else if (str_eq(name, "atag,videolfb") && plen >= 32U) {
        /* MediaTek tag_videolfb LE words (verified in FRAMEBUFFER-CONTRACT.md) */
        log_puts(w, " le_w0=");
        log_put_hex32(w, read_le32(val + 0U));
        log_puts(w, " le_w1=");
        log_put_hex32(w, read_le32(val + 4U));
        log_puts(w, " le_w2=");
        log_put_hex32(w, read_le32(val + 8U));
        log_puts(w, " le_w3=");
        log_put_hex32(w, read_le32(val + 12U));
        log_puts(w, " le_w4=");
        log_put_hex32(w, read_le32(val + 16U));
        log_puts(w, " le_w5=");
        log_put_hex32(w, read_le32(val + 20U));
        log_puts(w, " le_w6=");
        log_put_hex32(w, read_le32(val + 24U));
        log_puts(w, " le_w7=");
        log_put_hex32(w, read_le32(val + 28U));
    }

    log_puts(w, " hex=");
    for (i = 0; i < dump_len; i++) {
        log_put_hex8(w, val[i]);
    }
    if (plen > dump_len) {
        log_puts(w, "...");
    }
    log_putc(w, '\n');

    /* If raw atag,videolfb carries a trailing LCM driver ASCII string, print it */
    if (str_eq(name, "atag,videolfb") && plen > 36U) {
        uint32_t off;
        for (off = 32U; off + 4U < plen; off++) {
            if (val[off] >= 'a' && val[off] <= 'z' &&
                val[off + 1U] >= 0x20U && val[off + 1U] <= 0x7eU &&
                val[off + 2U] >= 0x20U && val[off + 2U] <= 0x7eU) {
                log_puts(w, "CHOSEN atag,videolfb_ascii[@");
                log_put_u64_dec(w, (uint64_t)off);
                log_puts(w, "]=");
                log_ascii_slice(w, val + off, plen - off, 64U);
                log_putc(w, '\n');
                break;
            }
        }
    }
}

static void log_memory_reg(LogWriter *w, const char *node_tag, const char *node_name,
                           const uint8_t *val, uint32_t plen,
                           uint32_t addr_cells, uint32_t size_cells) {
    uint32_t entry_bytes = (addr_cells + size_cells) * 4U;
    uint32_t off = 0U;
    uint32_t idx = 0U;

    if (addr_cells == 0U || addr_cells > 2U || size_cells == 0U || size_cells > 2U) {
        log_puts(w, node_tag);
        log_puts(w, " bad_cells\n");
        return;
    }

    while (off + entry_bytes <= plen && idx < 16U) {
        uint64_t base = read_be_cells(val + off, addr_cells);
        uint64_t size = read_be_cells(val + off + addr_cells * 4U, size_cells);
        log_puts(w, node_tag);
        log_putc(w, ' ');
        log_puts(w, node_name);
        log_puts(w, "[");
        log_put_u64_dec(w, (uint64_t)idx);
        log_puts(w, "] base=");
        log_put_hex64(w, base);
        log_puts(w, " size=");
        log_put_hex64(w, size);
        log_putc(w, '\n');
        off += entry_bytes;
        idx++;
    }
}

static void scan_dtb(LogWriter *w, uint64_t dtb_pa) {
    const uint8_t *fdt;
    uint32_t magic, totalsize, off_struct, off_strings, version, size_strings, size_struct;
    uint32_t pos, end_struct;
    uint32_t depth = 0U;
    uint32_t root_addr_cells = 2U;
    uint32_t root_size_cells = 2U;
    uint32_t rsv_addr_cells = 2U;
    uint32_t rsv_size_cells = 2U;
    int in_chosen = 0;
    int in_memory = 0;
    int in_reserved_mem = 0;
    int in_rsv_interesting = 0;
    const char *cur_node_name = "";
    uint32_t chosen_videolfb_hits = 0U;
    uint32_t memory_node_hits = 0U;
    uint32_t steps = 0U;

    if (dtb_pa < DRAM_SAFE_MIN || dtb_pa >= DRAM_SAFE_MAX) {
        log_puts(w, "FDT status=OUT_OF_RANGE pa=");
        log_put_hex64(w, dtb_pa);
        log_putc(w, '\n');
        return;
    }

    fdt = (const uint8_t *)(uintptr_t)dtb_pa;
    magic = read_be32(fdt + 0U);
    totalsize = read_be32(fdt + 4U);
    off_struct = read_be32(fdt + 8U);
    off_strings = read_be32(fdt + 12U);
    version = read_be32(fdt + 20U);
    size_strings = read_be32(fdt + 32U);
    size_struct = read_be32(fdt + 36U);

    log_puts(w, "FDT magic=");
    log_put_hex32(w, magic);
    log_puts(w, " totalsize=");
    log_put_hex32(w, totalsize);
    log_puts(w, " (");
    log_put_u64_dec(w, (uint64_t)totalsize);
    log_puts(w, " B) ver=");
    log_put_u64_dec(w, (uint64_t)version);
    log_putc(w, '\n');

    if (magic != FDT_MAGIC || totalsize < 40U || totalsize > FDT_MAX_SIZE ||
        off_struct > totalsize || size_struct > totalsize - off_struct ||
        off_strings > totalsize || size_strings > totalsize - off_strings) {
        log_puts(w, "FDT status=INVALID_HEADER\n");
        return;
    }

    pos = off_struct;
    end_struct = off_struct + size_struct;

    while (pos + 4U <= end_struct && steps < 200000U) {
        uint32_t token = read_be32(fdt + pos);
        pos += 4U;
        steps++;

        if (token == FDT_NOP) {
            continue;
        } else if (token == FDT_END) {
            break;
        } else if (token == FDT_BEGIN_NODE) {
            uint32_t nlen = bounded_cstr_len(fdt, pos, end_struct);
            const char *name;
            if (nlen == UINT32_MAX) {
                log_puts(w, "FDT status=TRUNCATED_NODE\n");
                return;
            }
            name = (const char *)(fdt + pos);
            pos += align4(nlen + 1U);
            depth++;

            if (depth == 2U) {
                in_chosen = str_eq(name, "chosen");
                in_memory = str_eq(name, "memory") || str_starts_with(name, "memory@");
                in_reserved_mem = str_eq(name, "reserved-memory");
                in_rsv_interesting = 0;
                cur_node_name = name;
                if (in_memory) {
                    memory_node_hits++;
                }
            } else if (depth == 3U && in_reserved_mem) {
                cur_node_name = name;
                in_rsv_interesting = str_contains(name, "ramoops") ||
                                     str_contains(name, "pstore") ||
                                     str_contains(name, "fb") ||
                                     str_contains(name, "frame") ||
                                     str_contains(name, "disp") ||
                                     str_contains(name, "logo");
            }
        } else if (token == FDT_END_NODE) {
            if (depth == 3U) {
                in_rsv_interesting = 0;
            } else if (depth == 2U) {
                in_chosen = 0;
                in_memory = 0;
                in_reserved_mem = 0;
            }
            if (depth > 0U) {
                depth--;
            }
        } else if (token == FDT_PROP) {
            uint32_t plen, nameoff, namelen;
            const char *pname;
            const uint8_t *pval;
            if (pos + 8U > end_struct) {
                log_puts(w, "FDT status=TRUNCATED_PROP_HDR\n");
                return;
            }
            plen = read_be32(fdt + pos);
            nameoff = read_be32(fdt + pos + 4U);
            pos += 8U;
            if (plen > end_struct - pos || nameoff >= size_strings) {
                log_puts(w, "FDT status=TRUNCATED_PROP_VAL\n");
                return;
            }
            namelen = bounded_cstr_len(fdt, off_strings + nameoff, off_strings + size_strings);
            if (namelen == UINT32_MAX) {
                log_puts(w, "FDT status=BAD_PROP_NAME\n");
                return;
            }
            pname = (const char *)(fdt + off_strings + nameoff);
            pval = fdt + pos;
            pos += align4(plen);

            if (depth == 1U) {
                if (str_eq(pname, "#address-cells") && plen == 4U) {
                    root_addr_cells = read_be32(pval);
                    rsv_addr_cells = root_addr_cells;
                } else if (str_eq(pname, "#size-cells") && plen == 4U) {
                    root_size_cells = read_be32(pval);
                    rsv_size_cells = root_size_cells;
                }
            } else if (depth == 2U && in_reserved_mem) {
                if (str_eq(pname, "#address-cells") && plen == 4U) {
                    rsv_addr_cells = read_be32(pval);
                } else if (str_eq(pname, "#size-cells") && plen == 4U) {
                    rsv_size_cells = read_be32(pval);
                }
            } else if (depth == 2U && in_chosen) {
                if (str_starts_with(pname, "atag,videolfb")) {
                    chosen_videolfb_hits++;
                    log_videolfb_prop(w, pname, pval, plen);
                } else if (str_eq(pname, "linux,initrd-start") ||
                           str_eq(pname, "linux,initrd-end")) {
                    log_puts(w, "CHOSEN ");
                    log_puts(w, pname);
                    log_puts(w, "=");
                    if (plen == 4U) {
                        log_put_hex32(w, read_be32(pval));
                    } else if (plen == 8U) {
                        log_put_hex64(w, read_be_cells(pval, 2U));
                    } else {
                        log_put_u64_dec(w, (uint64_t)plen);
                    }
                    log_putc(w, '\n');
                } else if (str_eq(pname, "bootargs")) {
                    uint32_t off;
                    log_puts(w, "CHOSEN bootargs len=");
                    log_put_u64_dec(w, (uint64_t)plen);
                    log_puts(w, " head=");
                    log_ascii_slice(w, pval, plen, 140U);
                    log_putc(w, '\n');
                    for (off = 0U; off + 8U < plen; off++) {
                        if (pval[off] == 'r' && pval[off + 1U] == 'a' &&
                            pval[off + 2U] == 'm' && pval[off + 3U] == 'o' &&
                            pval[off + 4U] == 'o' && pval[off + 5U] == 'p' &&
                            pval[off + 6U] == 's' && pval[off + 7U] == '.') {
                            log_puts(w, "CHOSEN bootargs_ramoops=");
                            log_ascii_slice(w, pval + off, plen - off, 128U);
                            log_putc(w, '\n');
                            break;
                        }
                    }
                }
            } else if (depth == 2U && in_memory) {
                if (str_eq(pname, "reg")) {
                    log_memory_reg(w, "MEMORY", cur_node_name, pval, plen,
                                   root_addr_cells, root_size_cells);
                }
            } else if (depth == 3U && in_rsv_interesting) {
                if (str_eq(pname, "reg")) {
                    log_memory_reg(w, "RSVMEM", cur_node_name, pval, plen,
                                   rsv_addr_cells, rsv_size_cells);
                }
            }
        } else {
            log_puts(w, "FDT status=UNKNOWN_TOKEN\n");
            return;
        }
    }

    log_puts(w, "FDT summary cells=");
    log_put_u64_dec(w, (uint64_t)root_addr_cells);
    log_putc(w, '/');
    log_put_u64_dec(w, (uint64_t)root_size_cells);
    log_puts(w, " videolfb_props=");
    log_put_u64_dec(w, (uint64_t)chosen_videolfb_hits);
    log_puts(w, " memory_nodes=");
    log_put_u64_dec(w, (uint64_t)memory_node_hits);
    log_putc(w, '\n');
}

static int write_ramoops_console(const uint8_t *msg, uint32_t msg_len) {
    volatile uint32_t *hdr = (volatile uint32_t *)(uintptr_t)RAMOOPS_CONSOLE_BASE;
    volatile uint8_t *data = (volatile uint8_t *)(uintptr_t)(RAMOOPS_CONSOLE_BASE + RAMOOPS_HEADER_SIZE);
    uint32_t cap = RAMOOPS_CONSOLE_SIZE - RAMOOPS_HEADER_SIZE;
    uint32_t i;

    if (msg_len == 0U || msg_len > cap) {
        return 1;
    }

    /* 1) Invalidate signature before modifying buffer */
    hdr[0] = 0U;
    dsb_sy();

    /* 2) Byte-by-byte writes (100% strict-alignment safe on Device-nGnRnE) */
    for (i = 0U; i < msg_len; i++) {
        data[i] = msg[i];
    }
    dsb_sy();

    /* 3) Commit start & size metadata */
    hdr[1] = msg_len;
    hdr[2] = msg_len;
    dsb_sy();

    /* 4) Publish valid Linux persistent_ram_buffer signature last */
    hdr[0] = RAMOOPS_SIG;
    dsb_sy();

    /* 5) Read-back verification */
    if (hdr[0] != RAMOOPS_SIG || hdr[1] != msg_len || hdr[2] != msg_len) {
        return 2;
    }
    for (i = 0U; i < msg_len; i++) {
        if (data[i] != msg[i]) {
            return 3;
        }
    }
    return 0;
}

uint32_t stage0_main(const Stage0Ctx *ctx) {
    LogWriter w;
    uint64_t sre_esr = 0U;
    uint64_t ctlr_esr = 0U;
    uint64_t icc_sre = 0U;
    uint64_t icc_ctlr = 0U;
    uint32_t crc;

    w.buf = g_log_buf;
    w.cap = LOG_BUF_CAP;
    w.len = 0U;

    icc_sre = stage0_read_icc_sre_el1(&sre_esr);
    icc_ctlr = stage0_read_icc_ctlr_el1(&ctlr_esr);

    log_puts(&w, "=== HakiOS-degas Stage-0 Telemetry Probe ===\n");
    log_puts(&w, "CurrentEL=");
    log_put_hex64(&w, ctx->current_el);
    log_puts(&w, " (EL");
    log_put_u64_dec(&w, (ctx->current_el >> 2U) & 3U);
    log_puts(&w, ")\n");

    log_puts(&w, "SCTLR_EL1=");
    log_put_hex64(&w, ctx->sctlr_el1);
    log_puts(&w, " M=");
    log_put_u64_dec(&w, ctx->sctlr_el1 & 1U);
    log_puts(&w, " C=");
    log_put_u64_dec(&w, (ctx->sctlr_el1 >> 2U) & 1U);
    log_puts(&w, " I=");
    log_put_u64_dec(&w, (ctx->sctlr_el1 >> 12U) & 1U);
    log_puts(&w, " EE=");
    log_put_u64_dec(&w, (ctx->sctlr_el1 >> 25U) & 1U);
    if (ctx->current_el == 8U) {
        log_puts(&w, " SCTLR_EL2=");
        log_put_hex64(&w, ctx->sctlr_el2);
    }
    log_putc(&w, '\n');

    log_puts(&w, "MIDR_EL1=");
    log_put_hex64(&w, ctx->midr_el1);
    log_puts(&w, " MPIDR_EL1=");
    log_put_hex64(&w, ctx->mpidr_el1);
    log_putc(&w, '\n');

    log_puts(&w, "CNTFRQ_EL0=");
    log_put_hex64(&w, ctx->cntfrq_el0);
    log_puts(&w, " (");
    log_put_u64_dec(&w, ctx->cntfrq_el0);
    log_puts(&w, " Hz) CNTVCT_EL0=");
    log_put_hex64(&w, ctx->cntvct_el0);
    log_putc(&w, '\n');

    log_puts(&w, "ICC_SRE_EL1=");
    if (sre_esr == 0U) {
        log_put_hex64(&w, icc_sre);
    } else {
        log_puts(&w, "TRAP(ESR=");
        log_put_hex64(&w, sre_esr);
        log_putc(&w, ')');
    }
    log_puts(&w, " ICC_CTLR_EL1=");
    if (ctlr_esr == 0U) {
        log_put_hex64(&w, icc_ctlr);
        log_puts(&w, " EOImode=");
        log_put_u64_dec(&w, (icc_ctlr >> 1U) & 1U);
    } else {
        log_puts(&w, "TRAP(ESR=");
        log_put_hex64(&w, ctlr_esr);
        log_putc(&w, ')');
    }
    log_putc(&w, '\n');

    log_puts(&w, "LOAD_PA=");
    log_put_hex64(&w, ctx->load_pa);
    log_puts(&w, " IMAGE_SIZE=");
    log_put_hex64(&w, ctx->image_size);
    log_puts(&w, " SP=");
    log_put_hex64(&w, ctx->entry_sp);
    log_puts(&w, " DAIF=");
    log_put_hex64(&w, ctx->entry_daif);
    log_puts(&w, " VBAR_ORIG=");
    log_put_hex64(&w, ctx->old_vbar);
    log_putc(&w, '\n');

    log_puts(&w, "X0_DTB_PA=");
    log_put_hex64(&w, ctx->x0);
    log_puts(&w, " X1=");
    log_put_hex64(&w, ctx->x1);
    log_puts(&w, " X2=");
    log_put_hex64(&w, ctx->x2);
    log_puts(&w, " X3=");
    log_put_hex64(&w, ctx->x3);
    log_putc(&w, '\n');

    scan_dtb(&w, ctx->x0);

    crc = crc32_ieee(w.buf, w.len);
    log_puts(&w, "CRC32=");
    log_put_hex32(&w, crc);
    log_puts(&w, "\n=== DEGAS_STAGE0_END ===\n");

    return (uint32_t)write_ramoops_console(w.buf, w.len);
}
