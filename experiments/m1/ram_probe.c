// QEMU virt lab only. No UFS, filesystem, persistent variable or device code.
// ARM64 subset of UEFI 2.10 tables. No platform addresses.
typedef unsigned long long Word;
typedef __WCHAR_TYPE__ Char;
typedef struct { unsigned a; unsigned short b,c; unsigned char tail[8]; } Guid;
typedef struct Console Console;
struct Console { void *reset; Word (*print)(Console *,const Char *); };
typedef struct {
    Word header[3];
    void *beforeLocate[19];
    Word (*locate)(unsigned, Guid *, void *, Word *, void **);
    void *beforeLoad[2];
    Word (*load)(unsigned char, void *, void *, void *, Word, void **);
    Word (*start)(void *, Word *, Char **);
} Boot;
typedef struct {
    Word header[3];
    Char *vendor;
    unsigned version;
    void *inputHandle, *input, *outHandle;
    Console *out;
    void *errHandle, *err, *runtime;
    Boot *boot;
} System;
_Static_assert(sizeof(Char)==2 && __builtin_offsetof(Boot,locate)==176 &&
    __builtin_offsetof(Boot,load)==200 && __builtin_offsetof(System,boot)==96,"EFI ABI");

static Guid block_io={0x964e5b21,0x6459,0x11d2,{0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b}};
#define NOT_FOUND (0x800000000000000eULL)
#define FAIL (0x8000000000000015ULL)
#define SAY(s) t->out->print(t->out,L##s)
#ifdef PARENT
static unsigned char child[] __attribute__((aligned(16)))={
#include "child.inc"
};
#endif

Word efi_main(void *self, System *t) {
    if (!t || t->header[0]!=0x5453595320494249ULL || !t->boot || !t->out) return FAIL;
    Word n=0;
    // ByProtocol, zero capacity. Only EFI_NOT_FOUND is accepted.
    if (t->boot->locate(2,&block_io,0,&n,0)!=NOT_FOUND || n!=0) {
        SAY("M1_DENY_BLOCK_IO\r\n");
        return FAIL;
    }
#ifdef PARENT
    SAY("M1_NO_BLOCK_IO\r\n");
    void *nested=0;
    if (t->boot->load(0,self,0,child,sizeof(child),&nested) || !nested) {
        SAY("M1_FAIL_LOAD\r\n");
        return FAIL;
    }
    if (t->boot->start(nested,0,0)) {
        SAY("M1_FAIL_START\r\n");
        return FAIL;
    }
    SAY("M1_CHILD_RETURNED\r\n");
#else
    (void)self;
    SAY("M1_RAM_CHILD_OK\r\n");
#endif
    return 0;
}
