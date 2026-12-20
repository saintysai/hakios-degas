// Firmware-side RAM experiment. No device, driver, raw register, or kernel entry.
#include "../m2/engine.c"
#include "src/window.c"
#include "policy.h"

_Static_assert(BASE_ALIGN==LAB_SIZE,"Darwin alignment");
_Static_assert(sizeof(struct record)==sizeof(efi_memory_descriptor),"map ABI");
static _Alignas(16) unsigned char raw_map[65536];
static struct table current;
static struct span holes[7];
static unsigned n_holes,claims,blocked_dma,observed;
static efi_boot_services *real_bs;
static struct span owned;

static int reserve(const void *p,uint64_t bytes){
    if(!p || n_holes>=sizeof holes/sizeof *holes ||
       !range_of((uintptr_t)p,bytes,&holes[n_holes])) return 0;
    ++n_holes;
    return 1;
}
static int read_map(void){
    uint64_t n=sizeof raw_map,key=0,stride=0;
    uint32_t version=0;
    return real_bs->get_memory_map(&n,raw_map,&key,&stride,&version)==0 &&
           n<=sizeof raw_map && decode(&current,raw_map,n,stride,version);
}
static efi_status allowed_map(uint64_t *n,void *dst,uint64_t *key,uint64_t *stride,uint32_t *ver){
    // Single use. No stale map from a previous run.
    if(observed++ || !read_map()) return EFI_ERROR_BIT|2;
    uint64_t cap=*n;
    *n=0; *key=0; *stride=sizeof(efi_memory_descriptor); *ver=1;
    for(unsigned i=0;i<current.count;i++){
        struct span s;
        if(!candidate(current.item[i],holes,n_holes,&s)) continue;
        efi_memory_descriptor d={.type=EfiConventionalMemory,.phys_start=s.lo,.pages=LAB_SIZE/PAGE};
        if(cap-*n<sizeof d) return EFI_BUFFER_TOO_SMALL;
        uint8_t *place=(uint8_t *)dst+*n;
        // Stable descending order for equally sized candidates.
        while(place!=(uint8_t *)dst){
            efi_memory_descriptor prev;
            memcpy(&prev,place-sizeof d,sizeof d);
            if(prev.phys_start>=s.lo) break;
            memcpy(place,&prev,sizeof prev);
            place-=sizeof d;
        }
        memcpy(place,&d,sizeof d);
        *n+=sizeof d;
    }
    return *n?0:EFI_ERROR_BIT|9;
}
static efi_status claim(int how,int kind,uint64_t pages,uint64_t *at){
    if(how==AllocateMaxAddress){ blocked_dma++; return EFI_ERROR_BIT|9; }
    if(!at || how!=AllocateAddress || kind!=EfiLoaderData || claims ||
       !eligible(&current,holes,n_holes,*at,pages)) return EFI_ERROR_BIT|2;
    uint64_t expected=*at;
    efi_status rc=real_bs->allocate_pages(how,kind,pages,at);
    if(rc) return rc;
    claims++;
    if(*at!=expected) {
        real_bs->free_pages(*at,pages);
        return EFI_ERROR_BIT|2;
    }
    owned=(struct span){expected,expected+LAB_SIZE};
    return 0;
}
static int guard_ok(volatile unsigned char *guard,unsigned char val){
    for(unsigned i=0;i<PAGE;i++) if(guard[i]!=val) return 0;
    return 1;
}
static int stage_copy(const uint8_t *data,uint32_t n){
    if(!n || n>PAGE || !contains(&current,owned,EfiLoaderData) ||
       !safe_span(owned,holes,n_holes)) return 0;
    uint8_t *lo=(void *)(uintptr_t)owned.lo;
    uint8_t *hi=(void *)(uintptr_t)owned.hi;
    uint8_t *copy=lo+PAGE_SIZE_MAX;
    // Exercise both edges of the reserved window and both sides of the fixture.
    memset(lo,0xa5,PAGE);
    memset(copy-PAGE,0x53,PAGE);
    memset(copy+PAGE,0x35,PAGE);
    memset(hi-PAGE,0x5a,PAGE);
    memcpy(copy,data,n);
    int ok=!memcmp(copy,data,n) && !inspect_xnup(copy,n) && !memcmp(copy,data,n) &&
        guard_ok(lo,0xa5) && guard_ok(copy-PAGE,0x53) &&
        guard_ok(copy+PAGE,0x35) && guard_ok(hi-PAGE,0x5a);
    memset(copy,0,n);
    return ok;
}

unsigned m3_preflight(void *fw,const uint8_t *bytes,uint32_t n,
                      const void *parent,uint64_t parent_sz,const void *child,uint64_t child_sz,
                      uint64_t *result){
    unsigned stage=inspect_xnup(bytes,n);
    if(stage) return stage;
    if(!fw || !result || claims || win_size || n_holes) return 6;
    struct payload_info pi={0};
    input=bytes;
    input_bytes=n;
    if(!parse_payload(&pi,0) || pi.forced_base || pi.usb_mode) return 7;
    real_bs=(efi_boot_services *)fw;
    if(!reserve(parent,parent_sz) || !reserve(child,child_sz) || !reserve(bytes,n) ||
       !reserve(raw_map,sizeof raw_map) || !reserve(&current,sizeof current) ||
       !reserve(&pi,sizeof pi) || !reserve(result,2*sizeof(*result))) return 8;
    // Keep the original Darwin chooser, restrict the descriptor set and wrap allocation.
    static efi_boot_services limited;
    limited.get_memory_map=allowed_map;
    limited.allocate_pages=claim;
    BS=&limited;
    int selected=choose_window(&pi);
    BS=0;
    input=0;
    input_bytes=0;
    if(!owned.lo) return 9;
    int ok=selected && win_base==owned.lo && win_size==LAB_SIZE &&
           claims==1 && blocked_dma==1 && !low_dma && observed==1 && read_map();
    if(ok){
        result[0]=win_base;
        result[1]=current.count;
        ok=stage_copy(bytes,n);
    }
    if(real_bs->free_pages(owned.lo,LAB_SIZE/PAGE)) return 10;
    if(!read_map() || !contains(&current,owned,EfiConventionalMemory)) return 11;
    return ok?0:12;
}
