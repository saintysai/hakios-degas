"""Oracle for the fixed M6 fixtures and the M7 transition cases."""
import re
import zlib
from tools.m2_lab import require
from tools.m6_dtb import fixtures

CHANGES=['shift_fb','valid_ramdisk','shrink','over_cap','both_changed','private_changed',
         'other_property','wider_cells','detached_source','clean_retry_after_changes']
OUTCOMES=[4,5,4,4,5,5,5,5,0,0]


def expected():
    samples=fixtures()
    require([samples[i][0] for i in (1,2,4,5,12)]==
            ['after_lk_32','after_lk_64','inner_bound','unrelated','fb_shifted'],'pinned indices')
    return samples+[(name,samples[5 if i==6 else 1][1],code)
                    for i,(name,code) in enumerate(zip(CHANGES,OUTCOMES))]


def check(raw):
    # Ignore firmware banners and control sequences, never ignore additional test markers.
    clean=re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]','',raw)
    items=re.findall(r'\bM[24567]_[A-Z0-9_]+(?: [A-F0-9]{16})*',clean)
    rows=iter(items)
    def take(tag,*numbers):
        want=tag+''.join(' %016X'%x for x in numbers)
        have=next(rows,None)
        require(have==want,('serial',want,have))
    take('M7_BEGIN')
    calls=0
    observed={}
    for i,(name,blob,result) in enumerate(expected()):
        take('M7_CASE',i)
        if name=='detached_source':
            take('M7_SOURCE_DETACHED')
        if result==0:
            take('M7_RX',len(blob),zlib.crc32(blob))
            calls+=1
        take('M7_RESULT',result,calls)
        observed[name]=result
        if i==36:
            take('M7_BASELINE')
    take('M7_COMPLETE')
    require(next(rows,None) is None and len(observed)==47 and calls==8,'extra event')
    return observed
