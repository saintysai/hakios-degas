#include <stdio.h>
#include "policy.h"
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"test failed on line %d\n",__LINE__); return 1; } checks++; } while(0)
int main(void){
    unsigned checks=0;
    const uint64_t unit=LAB_SIZE;
    struct table m;
    struct span a;
    struct span holes[]={{4*unit-1,4*unit+1},{2*unit,3*unit}};
    struct { struct record r; uint64_t trailing; } d[]={
        {{7,0,unit,0,4*unit/PAGE,0},0xbabe},
        {{0,0,5*unit,0,1,0},1}};
    CHECK(decode(&m,d,sizeof d,48,1));
    CHECK(m.count==2 && m.item[1].kind==0);
    CHECK(candidate(m.item[0],holes,2,&a) && a.lo==unit);
    CHECK(candidate(m.item[0],holes,0,&a) && a.lo==4*unit);
    CHECK(eligible(&m,holes,2,unit,unit/PAGE));
    CHECK(!eligible(&m,holes,2,unit+PAGE,unit/PAGE));
    CHECK(!eligible(&m,holes,2,2*unit,unit/PAGE));
    CHECK(!eligible(&m,holes,2,3*unit,unit/PAGE));
    CHECK(!eligible(&m,holes,0,unit,UINT64_MAX));
    CHECK(!eligible(&m,holes,0,0,unit/PAGE));
    CHECK(!eligible(&m,holes,0,5*unit,unit/PAGE));
    CHECK(!candidate(m.item[1],holes,0,&a));
    CHECK(!range_of(UINT64_MAX-unit+1,unit,&a));
    CHECK(!range_of(unit,0,&a));
    CHECK(!decode(&m,d,0,48,1));
    CHECK(!decode(&m,d,sizeof d,0,1));
    CHECK(!decode(&m,d,sizeof d,24,1));
    CHECK(!decode(&m,d,sizeof d-1,48,1));
    CHECK(!decode(&m,d,sizeof d,48,2));
    CHECK(!decode(&m,d,(LIMIT+1)*48,48,1));
    d[1].r.start=3*unit;
    CHECK(!decode(&m,d,sizeof d,48,1));
    d[1].r.start=5*unit+1;
    CHECK(!decode(&m,d,sizeof d,48,1));
    d[1].r.start=5*unit;
    d[1].r.pages=0;
    CHECK(!decode(&m,d,sizeof d,48,1));
    d[1].r.pages=UINT64_MAX;
    CHECK(!decode(&m,d,sizeof d,48,1));
    d[1].r.pages=1;
    const uint64_t attrs[]={0x8000000000000000ULL,0x8000,0x20000,0x1000,0x2000};
    for(unsigned i=0;i<sizeof attrs/sizeof *attrs;i++){
        d[0].r.attr=attrs[i];
        CHECK(decode(&m,d,sizeof d,48,1));
        CHECK(!candidate(m.item[0],holes,0,&a));
    }
    d[0].r.attr=0;
    d[0].r.pages=unit/PAGE-1;
    CHECK(decode(&m,d,sizeof d,48,1) && !candidate(m.item[0],holes,0,&a));
    d[0].r.pages=unit/PAGE;
    CHECK(decode(&m,d,sizeof d,48,1) && candidate(m.item[0],holes,2,&a));
    CHECK(!intersects(a,holes[1]));
    struct span invalid={unit,unit};
    CHECK(!candidate(m.item[0],&invalid,1,&a));
    printf("POLICY_CHECKS=%u\n",checks);
    return 0;
}
