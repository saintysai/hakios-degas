// Parser-only test build. No run.c, platform mappings, USB, identity or storage backend.
#ifndef M2_QEMU_ONLY
#error Emulator harness required
#endif
#include "efi.h"
#include "src/xnu.h"
#include "src/base.c"
#include "expected.inc"

static const uint8_t *input;
static uint32_t input_bytes;
// replace fixed reservation with the bounded in-memory EFI options of this invocation.
#define PAYLOAD_BASE ((uintptr_t)input)
#define PAYLOAD_MAX_SIZE ((uint64_t)input_bytes)
#include "src/conventions.h"

static void print(const char *msg, ...) { (void)msg; }
struct identity_prop { const char *name; unsigned offset, length; };
#include "src/payload.c"
#include "src/devicetree.c"

_Static_assert(sizeof(struct payload_header)==8 && sizeof(struct payload_entry)==24,"XNUP");
_Static_assert(BOOT_LINE_LENGTH==1024 && sizeof(struct boot_args)==1152 &&
               offsetof(struct boot_args,commandLine)==108,"boot_args layout");

// A deliberately narrow fixture profile. No command line from an outside source.
static int canonical(const uint8_t *bytes, uint32_t count) {
    static const char names[][16]={"kernel","ramdisk","cmdline"};
    const uint32_t sizes[]={416,sizeof("M2-RAM-DATA"),sizeof("rd=md0")};
    static const unsigned char zero[24]={0};
    uint32_t pos=8;
    for (unsigned i=0;i<3;i++) {
        if(count-pos<24) return 0;
        const struct payload_entry *e=(const void *)(bytes+pos);
        if(memcmp(e->name,names[i],16) || e->reserved || e->size!=sizes[i]) return 0;
        pos+=24;
        const uint32_t padded=(sizes[i]+15u)&~15u;
        if(count-pos<padded || memcmp(bytes+pos+sizes[i],zero,padded-sizes[i])) return 0;
        pos+=padded;
    }
    return count-pos==24 && !memcmp(bytes+pos,zero,24);
}

// Check the actual Apple DT writer against independently serialized fixture bytes.
// No physical pointers are fabricated. This partial boot_args is never passed to XNU.
static int tree(const struct payload_info *p) {
    _Alignas(8) uint8_t buf[512]={0};
    struct dt_writer w={.base=buf,.cur=buf,.end=buf+sizeof buf};
    struct boot_args args={0};
    args.revision=2;
    args.version=2;
    memcpy(args.commandLine,p->cmdline,sizeof("rd=md0"));
    dt_begin(&w,"device-tree");
    dt_prop_str(&w,"model","QEMU-M2");
    dt_begin(&w,"chosen");
    dt_prop_str(&w,"darwin-board","degas-lab");
    dt_prop_str(&w,"boot-args",args.commandLine);
    dt_prop_u32(&w,"fixture-size",p->ramdisk_size);
    dt_end(&w);
    dt_end(&w);
    args.deviceTreeLength=(uint32_t)(w.cur-w.base);
    return !w.depth && !w.overflow && args.deviceTreeLength==sizeof(expected_tree)
           && !memcmp(buf,expected_tree,sizeof(expected_tree));
}

// Return a diagnostic stage only. Neither the Mach-O entry nor the data is executable.
unsigned inspect_xnup(const uint8_t *bytes,uint32_t count) {
    if(!bytes || ((uintptr_t)bytes&7) || count<8 || count>4096) return 1;
    const struct payload_header *h=(const void *)bytes;
    if(h->magic!=PAYLOAD_MAGIC || h->size!=count-8) return 1;
    struct payload_info p;
    input=bytes;
    input_bytes=count;
    int parsed=parse_payload(&p,0);
    input=0;
    input_bytes=0;
    if(!parsed) return 2;
    if(!canonical(bytes,count) || !p.kernel || !p.ramdisk || p.usb_mode ||
       p.resident || p.identity || p.logo || p.resident_rd || p.forced_base ||
       p.checkpoint || p.kernel_size!=416 || p.ramdisk_size!=sizeof("M2-RAM-DATA") ||
       memcmp(p.ramdisk,"M2-RAM-DATA",sizeof("M2-RAM-DATA")) ||
       memcmp(p.cmdline,"rd=md0",sizeof("rd=md0"))) return 3;
    uint64_t lo,hi,entry;
    if(!kernel_layout(p.kernel,p.kernel_size,&lo,&hi,&entry) ||
       lo!=0 || hi!=416 || entry!=392 ||
       memcmp(p.kernel+392,"M2-DATA-ONLY",sizeof("M2-DATA-ONLY"))) return 4;
    return tree(&p)?0:5;
}
