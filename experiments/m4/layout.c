// Emulator only. The input is the built-in M2 data-only fixture. Never call it.
#ifndef M4_QEMU
#error Requires diskless QEMU lab
#endif
#include "../m3/probe.c"
#define WINDOW (4*LAB_SIZE)
#define TPAGE PAGE_SIZE_MAX
#define TREE_AREA 65536ULL
#define RESERVE_AFTER (64ULL<<20)
_Static_assert(offsetof(struct boot_args,deviceTreeP)==96 &&
               offsetof(struct boot_args,bootFlags)==1136,"Darwin ABI");
_Static_assert(KERNEL_LINK_OFFSET==0x3000000ULL && TPAGE==16384,"Darwin test layout");
static struct span occupied;
static uint64_t offer;

static int usable(uint64_t base){
    struct span all;
    if(!range_of(base,WINDOW,&all) || !contains(&current,all,EfiConventionalMemory) ||
       (occupied.lo && intersects(occupied,all))) return 0;
    for(unsigned i=0;i<4;i++)
        if(!eligible(&current,holes,n_holes,base+LAB_SIZE*i,LAB_SIZE/PAGE)) return 0;
    return 1;
}
// The selector operates only on validated candidates. Cap search on malformed maps.
static uint64_t pick(void){
    uint64_t best=0;
    for(unsigned i=0;i<current.count;i++){
        struct view v=current.item[i];
        if(v.kind!=EfiConventionalMemory || (v.attr&BLOCKED_ATTR) ||
           v.range.hi-v.range.lo<WINDOW) continue;
        uint64_t start=(v.range.hi-WINDOW)&~(LAB_SIZE-1);
        // Keep bounds finite even if a descriptor spans most of the address space.
        for(unsigned j=0;j<64 && start>=v.range.lo && start>best;j++){
            if(usable(start)){best=start;break;}
            if(start<LAB_SIZE) break;
            start-=LAB_SIZE;
        }
    }
    return best;
}
static efi_status filtered(uint64_t *n,void *dst,uint64_t *key,uint64_t *stride,uint32_t *ver){
    if(observed++ || !read_map() || !(offer=pick()) || *n<sizeof(efi_memory_descriptor))
        return EFI_ERROR_BIT|9;
    efi_memory_descriptor d={.type=EfiConventionalMemory,.phys_start=offer,.pages=WINDOW/PAGE};
    *key=0;*stride=sizeof d;*n=sizeof d;*ver=1;
    memcpy(dst,&d,sizeof d);
    return 0;
}
static efi_status guarded(int mode,int kind,uint64_t pages,uint64_t *at){
    if(mode==AllocateMaxAddress){blocked_dma++;return EFI_ERROR_BIT|9;}
    if(mode!=AllocateAddress || kind!=EfiLoaderData || pages!=WINDOW/PAGE ||
       !at || *at!=offer || claims || !read_map() || !usable(*at)) return EFI_ERROR_BIT|2;
    efi_status s=real_bs->allocate_pages(mode,kind,pages,at);
    if(s) return s;
    if(*at!=offer){real_bs->free_pages(*at,pages);return EFI_ERROR_BIT|2;}
    claims++;
    owned=(struct span){offer,offer+WINDOW};
    return 0;
}

static uint32_t checksum(const unsigned char *data,uint64_t count){
    uint32_t c=~0u;
    for(;count--;data++){
        c^=*data;
        for(unsigned i=0;i<8;i++) c=(c>>1)^((0u-(c&1))&0xedb88320u);
    }
    return ~c;
}

static unsigned stage(const struct payload_info *p,uint64_t *r){
    // The M2 sample has a zero-based, read-only segment. Model its placement
    // at the Darwin link offset without changing its bytes or transferring control.
    uint64_t low,high,pc;
    if(!kernel_layout(p->kernel,p->kernel_size,&low,&high,&pc) || low!=0 ||
       high!=416 || pc!=392 || p->kernel_size!=416 || p->ramdisk_size!=12) return 20;
    if(!contains(&current,owned,EfiLoaderData) || intersects(owned,occupied) ||
       win_size!=WINDOW || win_base!=owned.lo) return 21;
    const uint64_t image=win_base+KERNEL_LINK_OFFSET;
    const uint64_t rd=image+TPAGE,dt=rd+TPAGE,args=dt+TREE_AREA,top=args+TPAGE;
    if(top>owned.hi || top+RESERVE_AFTER>owned.hi-PANIC_LOG_RESERVE ||
       top<=args || args<=dt || dt<=rd || rd<=image || image<win_base+PAGE) return 22;
    uint8_t *payload=(void *)(uintptr_t)image,*disk=(void *)(uintptr_t)rd;
    uint8_t *treebuf=(void *)(uintptr_t)dt;
    struct boot_args *ba=(void *)(uintptr_t)args;
    uint8_t *before=payload-PAGE,*after=(void *)(uintptr_t)top;
    memset(before,0xa5,PAGE);memset(after,0x5a,PAGE);
    memset(payload,0,top-image);
    memcpy(payload,p->kernel,p->kernel_size);
    memcpy(disk,p->ramdisk,p->ramdisk_size);
    ba->revision=2;ba->version=2;
    ba->virtBase=KERNEL_VIRT_BASE;ba->physBase=win_base;
    ba->memSize=ba->memSizeActual=win_size-PANIC_LOG_RESERVE;
    ba->topOfKernelData=top;
    memcpy(ba->commandLine,p->cmdline,sizeof("rd=md0"));
    struct dt_writer w={.base=treebuf,.cur=treebuf,.end=treebuf+TREE_AREA};
    dt_begin(&w,"device-tree");
    dt_prop_str(&w,"model","QEMU-M4");
    dt_begin(&w,"chosen");
    dt_prop_str(&w,"darwin-board","degas-lab");
    dt_prop_str(&w,"boot-args",ba->commandLine);
    dt_begin(&w,"memory-map");
    const uint64_t rd_pair[]={rd,TPAGE};
    dt_prop(&w,"RAMDisk",rd_pair,sizeof rd_pair);
    dt_end(&w);dt_end(&w);dt_end(&w);
    ba->deviceTreeP=KERNEL_VIRT_BASE+(dt-win_base);
    ba->deviceTreeLength=(uint32_t)(w.cur-w.base);
    int ok=!w.depth && !w.overflow && ba->deviceTreeLength<=TREE_AREA &&
        ba->physBase+(ba->deviceTreeP-ba->virtBase)==dt &&
        !memcmp(payload,p->kernel,p->kernel_size) && !memcmp(disk,p->ramdisk,p->ramdisk_size) &&
        guard_ok(before,0xa5) && guard_ok(after,0x5a) &&
        guard_ok(payload+PAGE,0) && guard_ok(disk+PAGE,0) && guard_ok(treebuf+TREE_AREA-PAGE,0) &&
        guard_ok((uint8_t *)ba+PAGE,0);
    r[3]=ba->deviceTreeLength;
    r[4]=checksum(treebuf,ba->deviceTreeLength);
    r[5]=checksum((const uint8_t *)ba,TPAGE);
    r[6]=checksum(payload,top-image);
    memset(before,0,top-image+2*PAGE);
    return ok?0:23;
}

unsigned m4_layout(void *fw,const uint8_t *data,uint32_t count,const void *parent,
                   uint64_t ps,const void *child,uint64_t cs,uint64_t *r){
    unsigned result=inspect_xnup(data,count);
    if(result) return result;
    if(!fw || !r || claims || n_holes || win_size) return 6;
    struct payload_info pi={0};
    input=data;input_bytes=count;
    if(!parse_payload(&pi,0) || pi.forced_base || pi.usb_mode) return 7;
    real_bs=fw;
    if(!reserve(parent,ps) || !reserve(child,cs) || !reserve(data,count) ||
       !reserve(raw_map,sizeof raw_map) || !reserve(&current,sizeof current) ||
       !reserve(&pi,sizeof pi) || !reserve(r,7*sizeof(*r))) return 8;
    if(!read_map() || !(r[0]=pick())) return 9;
    uint64_t at=r[0]+WINDOW/2;
    uint64_t addr=at;
    if(real_bs->allocate_pages(AllocateAddress,EfiLoaderData,1,&addr)) return 10;
    occupied=(struct span){addr,addr+PAGE};
    result=11;
    if(addr!=at || !read_map() || !contains(&current,occupied,EfiLoaderData) || usable(r[0])) goto done;
    // Negative control: only the page just acquired by this application.
    uint64_t duplicate=at;
    efi_status denied=real_bs->allocate_pages(AllocateAddress,EfiLoaderData,1,&duplicate);
    r[2]=denied;
    result=12;
    if(!denied && duplicate!=addr) real_bs->free_pages(duplicate,1);
    if(denied!=(EFI_ERROR_BIT|14)) goto done;
    static efi_boot_services fs;
    fs.get_memory_map=filtered;fs.allocate_pages=guarded;
    BS=&fs;
    int selected=choose_window(&pi);
    BS=0;input=0;input_bytes=0;
    result=13;
    if(!selected || !owned.lo || claims!=1 || observed!=1 || blocked_dma!=1 ||
       low_dma || win_base==r[0] || !read_map() || !contains(&current,occupied,EfiLoaderData)) goto done;
    r[1]=win_base;
    result=stage(&pi,r);
done:
    if(owned.lo && real_bs->free_pages(owned.lo,WINDOW/PAGE)) result=24;
    if(real_bs->free_pages(occupied.lo,1)) result=25;
    if(!read_map() || !contains(&current,occupied,EfiConventionalMemory) ||
       (owned.lo && !contains(&current,owned,EfiConventionalMemory))) result=26;
    return result;
}
