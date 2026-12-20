"""Independent byte model of the synthetic, non-executable QEMU fixture."""
import re
import struct
import zlib
from tools.m2_lab import macho,MARKS as M2,require

MIB=1024*1024
SPAN=128*MIB
ALIGN=32*MIB
PAGE=16384
LINK=48*MIB
VIRTUAL=0xfffffff004000000
TREE_CAP=65536
BUSY_STATUS=(1<<63)|14
MENU=['M4_MENU_READY','M4_KEY_DENIED','M4_ANDROID_BLOCKED','M4_KEY_DENIED','M4_BACK','M4_LAB_ONLY']
EXPECTED=MENU+M2[:6]+['M4_FRAGMENTED','M4_BUSY_DENIED','M4_LAYOUT_OK','M4_RELEASED']+M2[6:]+['M4_COMPLETE']


def encode_tree(ramdisk):
    def prop(name,value):
        b=value.encode()+b'\0' if isinstance(value,str) else value
        return struct.pack('<32sI',name.encode(),len(b))+b+bytes(-len(b)%4)
    def node(name,values,children):
        return struct.pack('<II',len(values)+1,len(children))+prop('name',name)+b''.join(values+children)
    mem=node('memory-map',[prop('RAMDisk',struct.pack('<QQ',ramdisk,PAGE))],[])
    chosen=node('chosen',[prop('darwin-board','degas-lab'),prop('boot-args','rd=md0')],[mem])
    return node('device-tree',[prop('model','QEMU-M4')],[chosen])


def model(base):
    require(0<base<(1<<64)-SPAN and not base%ALIGN,'guest alignment')
    k=base+LINK
    rd=k+PAGE
    dt=rd+PAGE
    args=dt+TREE_CAP
    top=args+PAGE
    usable=SPAN-MIB
    tree=encode_tree(rd)
    require(len(tree)<TREE_CAP and top+64*MIB<=base+usable,'bounds')
    ba=bytearray(PAGE)
    struct.pack_into('<HH4xQQQQ',ba,0,2,2,VIRTUAL,base,usable,top)
    struct.pack_into('<QI7s',ba,96,VIRTUAL+dt-base,len(tree),b'rd=md0\0')
    struct.pack_into('<QQ',ba,1136,0,usable)
    image=(macho().ljust(PAGE,b'\0')+b'M2-RAM-DATA\0'.ljust(PAGE,b'\0')+
           tree.ljust(TREE_CAP,b'\0')+ba)
    require(len(image)==top-k,'layout extent')
    return dict(tree_bytes=len(tree),tree_crc=zlib.crc32(tree),args_page_crc=zlib.crc32(ba),
                layout_crc=zlib.crc32(image),layout_bytes=len(image))


def verify_trace(raw,ram):
    text=re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]','',raw)
    marks=re.findall(r'M[24]_[A-Z_]+',text)
    require(marks==EXPECTED[:12]+['M4_TRACE']+EXPECTED[12:],('serial order',marks))
    trace=re.findall(r'M4_TRACE((?: [A-F0-9]{16}){7})(?:\s|$)',text)
    require(len(trace)==1,'one layout')
    old,base,denied,length,tree,args,layout=[int(v,16) for v in trace[0].split()]
    require(old>0 and old%ALIGN==0 and old!=base,'must relocate')
    blocked=old+SPAN//2
    require(not (base<blocked+4096 and blocked<base+SPAN),'occupied page')
    require(denied==BUSY_STATUS,'EFI_NOT_FOUND expected')
    predicted=model(base)
    require((length,tree,args,layout)==tuple(predicted[k] for k in
            ('tree_bytes','tree_crc','args_page_crc','layout_crc')),'host layout mismatch')
    return dict(ram_mib=ram,original_mib=old//MIB,occupied_mib=blocked//MIB,selected_mib=base//MIB,
                claim='EFI_NOT_FOUND',window_mib=128,independent_crc_match=True,
                nodes_before=[],nodes_after=[],markers=marks,**predicted)
