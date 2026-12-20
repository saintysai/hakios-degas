// Only QEMU uses this 32 MiB test policy. All intervals are half-open.
#ifndef M3_LAB
#error Requires the isolated M3 test harness
#endif
#include <stdint.h>
#include <stddef.h>
#define LAB_SIZE (32ULL << 20)
#define PAGE 4096ULL
#define LIMIT 512
#define BLOCKED_ATTR (0x8000000000000000ULL | 0x8000ULL | 0x20000ULL | 0x1000ULL | 0x2000ULL)
struct span { uint64_t lo,hi; };
struct record { uint32_t kind,pad; uint64_t start,virtual_start,pages,attr; };
struct view { struct span range; uint32_t kind; uint64_t attr; };
struct table { struct view item[LIMIT]; unsigned count; };
_Static_assert(sizeof(struct record)==40,"EFI map prefix");

static int range_of(uint64_t base,uint64_t bytes,struct span *v){
    if(!bytes || bytes>UINT64_MAX-base) return 0;
    *v=(struct span){base,base+bytes};
    return 1;
}
static int intersects(struct span a,struct span b){
    return a.lo<b.hi && b.lo<a.hi;
}
static int decode(struct table *map,const void *buf,uint64_t n,uint64_t stride,uint32_t version){
    map->count=0;
    if(!buf || version!=1 || stride<sizeof(struct record) || stride%8 ||
       !n || n%stride || n/stride>LIMIT || n>65536) return 0;
    for(uint64_t pos=0;pos<n;pos+=stride){
        struct record r;
        __builtin_memcpy(&r,(const unsigned char *)buf+pos,sizeof r);
        struct view v;
        if(r.start%PAGE || r.pages>UINT64_MAX/PAGE ||
           !range_of(r.start,r.pages*PAGE,&v.range)) return 0;
        v.kind=r.kind;
        v.attr=r.attr;
        for(unsigned j=0;j<map->count;j++)
            if(intersects(v.range,map->item[j].range)) return 0;
        map->item[map->count++]=v;
    }
    return 1;
}
static int contains(const struct table *m,struct span target,unsigned kind){
    if(target.lo>=target.hi) return 0;
    for(unsigned j=0;j<m->count;j++){
        const struct view *v=&m->item[j];
        if(v->kind==kind && !(v->attr&BLOCKED_ATTR) &&
           v->range.lo<=target.lo && target.hi<=v->range.hi) return 1;
    }
    return 0;
}
static int safe_span(struct span a,const struct span *reserved,unsigned count){
    if(!a.lo || a.lo%LAB_SIZE || a.hi<=a.lo || a.hi-a.lo!=LAB_SIZE) return 0;
    for(unsigned i=0;i<count;i++)
        if(reserved[i].lo>=reserved[i].hi || intersects(a,reserved[i])) return 0;
    return 1;
}
// Provide at most one fully aligned candidate per firmware descriptor. The
// Darwin selector then chooses from these candidates, highest address first.
static int candidate(struct view v,const struct span *holes,unsigned n,struct span *answer){
    if(v.kind!=7 || (v.attr&BLOCKED_ATTR) || v.range.lo>=v.range.hi) return 0;
    uint64_t hi=v.range.hi & ~(LAB_SIZE-1);
    for(unsigned k=0;k<=n;k++){
        if(hi<LAB_SIZE || hi-LAB_SIZE<v.range.lo) return 0;
        struct span s={hi-LAB_SIZE,hi};
        if(safe_span(s,holes,n)) { *answer=s; return 1; }
        uint64_t next=hi;
        for(unsigned i=0;i<n;i++){
            if(holes[i].lo>=holes[i].hi) return 0;
            if(intersects(s,holes[i]) && holes[i].lo<next) next=holes[i].lo;
        }
        if(next>=hi) return 0;
        hi=next & ~(LAB_SIZE-1);
    }
    return 0;
}
static int eligible(const struct table *m,const struct span *holes,unsigned n,
                    uint64_t base,uint64_t pages){
    struct span area;
    return pages==LAB_SIZE/PAGE && range_of(base,LAB_SIZE,&area)
           && safe_span(area,holes,n) && contains(m,area,7);
}
