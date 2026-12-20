"""Independent checks for the diskless M6 timer and dual failure exercise."""
import re
from tools.m2_lab import require

TAGS=['idle','crc','double','manual']
RC=[0,(1<<63)|27,(1<<63)|2,0]
STOPS=['prelaunch','idle','crc','double','manual','summary']


def markers():
    order=[]
    for i in range(4):
        order+=['M6_ARM']
        if i==1:
            order+=['M6_IGNORED']
        order+=['M6_CLOSED',['M6_TIMEOUT','M6_TIMEOUT','M6_H_KEY','M6_A_KEY'][i]]
        if i==2:
            order+=['M6_LAYOUT_REJECTED']
        order+=['M6_ONCE']
        if i in (0,3):
            order+=['M5_PREVIEW_'+str(i)]
        order+=['M6_RC','M6_CLEAN','M6_HOLD','M6_BLOCKED']
        if i in (1,2):
            order+=['M6_EXPLICIT','M5_PREVIEW_'+str(i),'M5_PREVIEW_RETURN','M6_RETRIED']
        order+=['M6_NEXT']
    return order+['M6_PASS']


def verify(raw):
    text=re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]','',raw)
    seen=re.findall(r'M[2456]_[A-Z0-9_]+',text)
    require(seen==markers(),('unexpected events',seen[-20:]))
    rc=[int(n,16) for n in re.findall(r'M6_RC ([A-F0-9]{16})(?=\s|$)',text)]
    require(rc==RC,('preview status',rc))
    return dict(cases=TAGS,rc=rc,expired=seen.count('M6_TIMEOUT'),closed=seen.count('M6_CLOSED'),
                launches=seen.count('M6_ONCE'),retries=seen.count('M6_EXPLICIT'),
                clean=seen.count('M6_CLEAN'),blocked=seen.count('M6_BLOCKED'))


def timing(delay,holds):
    require(len(delay)==4 and len(holds)==4,'timer records')
    require(all(type(x) is int for x in delay+holds),'milliseconds')
    require(all(1600<=x<4500 for x in delay[:2]),'unexpected expiry')
    require(all(0<=x<1900 for x in delay[2:]),'key did not preempt timer')
    require(all(2200<=x<=8000 for x in holds[:3]) and 0<=holds[3]<=8000,'observation window')
