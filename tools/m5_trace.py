"""Check actual firmware messages, including the one expected M4 rejection."""
import re
from tools.m2_lab import require
from tools.m4_model import model, MIB, BUSY_STATUS

CASES=('CRC_ERROR','BAD_BUFFER_SIZE','COMPROMISED_DATA','LOAD_ERROR','ABORTED','SUCCESS')
RC=[(1<<63)|x for x in (27,4,33,1,21)]+[0]
RETRIED=['M4_TRACE','M4_FRAGMENTED','M4_BUSY_DENIED','M4_LAYOUT_OK','M4_RELEASED',
         'M2_XNUP_OK','M2_MACH_LAYOUT_OK','M2_TREE_MATCH']


def sequence():
    names=['M5_READY','M5_DENIED','M5_PREVIEW_0','M5_PREVIEW_RETURN','M5_MANUAL','M5_DENIED','M5_BACK']
    for i in range(1,7):
        names+=['M5_TRY']
        if i==5:
            names+=['M4_ERROR','M5_PAGES']
        elif i==6:
            names+=RETRIED
        names+=['M5_STATUS','M5_CLEAN']
        if i<6:
            names+=['M5_PREVIEW_'+str(i),'M5_PREVIEW_RETURN','M5_RECOVERED','M5_DENIED','M5_BACK']
    return names+['M5_PASS']


def verify(raw,ram):
    text=re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]','',raw)
    markers=re.findall(r'M[245]_[A-Z0-9_]+',text)
    require(markers==sequence(),('message order',markers[-14:]))
    def records(key,n):
        return [[int(x,16) for x in row.split()] for row in
                re.findall(key+r'((?: [0-9A-F]{16}){'+str(n)+r'})(?=\s|$)',text)]
    require(records('M5_TRY',1)==[[i] for i in range(1,7)],'trial ids')
    require(records('M5_STATUS',1)==[[i] for i in RC],'status sequence')
    require(re.findall(r'M4_ERROR=([0-9A-F]{16})(?=\s|$)',text)==['0000000000000009'],
            'only the validated no-window return is expected')
    held,freed=records('M5_PAGES',2)[0]
    require(0<held==freed<=min(ram//32,24),'page leak')
    old,base,denied,length,tree,args,layout=records('M4_TRACE',7)[0]
    require(ram in (512,768) and min(old,base)>=1024*MIB and max(old,base)+128*MIB<=(1024+ram)*MIB
            and old%(32*MIB)==0 and denied==BUSY_STATUS and
            not base<=old+64*MIB<base+128*MIB,'invalid retry window')
    predicted=model(base)
    require((length,tree,args,layout)==tuple(predicted[k] for k in
            ('tree_bytes','tree_crc','args_page_crc','layout_crc')),'retry content')
    return dict(ram_mib=ram,cases=list(CASES),pages_claimed=held,pages_released=freed,
                recovered=markers.count('M5_RECOVERED'),preview_returns=markers.count('M5_PREVIEW_RETURN'),
                denied_keys=markers.count('M5_DENIED'),initial_mib=old//MIB,retry_mib=base//MIB,
                expected_m4_error=9,clean_returns=markers.count('M5_CLEAN'),**predicted)
