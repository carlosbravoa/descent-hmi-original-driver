#!/usr/bin/env python3
# Convert a Descent HMIMIDIP .hmp to a standard MIDI file (SMF type 1).
# Then HMI's own midi2hmi.exe can turn it into a MIDISONG that sosplay (the real
# HMI sequencer, with voice management) plays. Decode logic mirrors hmpplay.cpp.
import sys,struct
def rd_hmi_var(d,p):           # HMI little-endian, MSB-terminated
    v=0;s=0
    while not (d[p]&0x80): v|=(d[p])<<s; s+=7; p+=1
    v|=(d[p]&0x7f)<<s; p+=1
    return v,p
def wr_var(n):                 # standard MIDI big-endian varlen
    b=[n&0x7f]; n>>=7
    while n: b.insert(0,(n&0x7f)|0x80); n>>=7
    return bytes(b)
d=open(sys.argv[1],'rb').read()
assert d[:8]==b'HMIMIDIP'
ntr=struct.unpack_from('<I',d,0x30)[0]
tempo=struct.unpack_from('<I',d,0x38)[0]
div=max(1,round(tempo*1.6))    # PPQN = tempo*1.6 (DXX-Rebirth)
# us per quarter for SMF tempo meta: us_per_tick*div ; us_per_tick=1605632/(tempo*1.6)
uspq=round(1605632/(tempo*1.6)*div)
out=[]
p=0x308; trks=[]
for i in range(ntr):
    tl=struct.unpack_from('<I',d,p+4)[0]; trks.append((p+12,tl-12)); p+=tl
def conv_track(td,tlen,is_first):
    ev=bytearray(); pos=0; last=0
    if is_first: ev+=wr_var(0)+bytes([0xFF,0x51,3])+struct.pack('>I',uspq)[1:]  # tempo
    while pos<tlen:
        delta,pos=rd_hmi_var(td,pos)
        if pos>=tlen: break
        st=td[pos]
        if st==0xFF:
            pos+=1; mt=td[pos]; pos+=1
            ml=0
            while True:
                b=td[pos]; pos+=1; ml=(ml<<7)|(b&0x7f)
                if not(b&0x80): break
            data=td[pos:pos+ml]; pos+=ml
            ev+=wr_var(delta)+bytes([0xFF,mt])+wr_var(ml)+data
            if mt==0x2F: break
        else:
            if st&0x80: last=st; pos+=1
            else: st=last
            cmd=(st>>4)&0xF
            if cmd<8: break
            nd=1 if cmd in (0xC,0xD) else 2
            d1=td[pos] if nd>=1 and pos<tlen else 0; pos+= (1 if nd>=1 else 0)
            d2=td[pos] if nd>=2 and pos<tlen else 0; pos+= (1 if nd>=2 else 0)
            ev+=wr_var(delta)+bytes([st]+([d1,d2][:nd]))
    ev+=wr_var(0)+bytes([0xFF,0x2F,0])  # ensure end-of-track
    return ev
mtrks=[]
for i,(o,l) in enumerate(trks):
    mtrks.append(conv_track(d[o:o+l],l,i==0))
with open(sys.argv[2],'wb') as f:
    f.write(b'MThd'+struct.pack('>IHHH',6,1,len(mtrks),div))
    for t in mtrks:
        f.write(b'MTrk'+struct.pack('>I',len(t))+bytes(t))
print("wrote %s : %d tracks, div=%d, tempo=%d us/qn"%(sys.argv[2],len(mtrks),div,uspq))
