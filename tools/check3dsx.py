"""Every relocated word of a 3DSX must point inside the program: the loaders read its top bits as a type.
GCC folding `array + guest address` into one constant broke this once (see HOST_BASE in runtime/cpu.h)."""
import struct,sys
d=open(sys.argv[1],'rb').read()
hs,rhs,fv,fl,cs,rs,ds,bs=struct.unpack('<HHIIIIII',d[4:32])
bss=bs
segs=[cs,rs,ds]; o=hs
rh=[]
for i in range(3):
    rh.append(struct.unpack('<%dI'%(rhs//4),d[o:o+rhs])); o+=rhs
load=[]
al=lambda x:(x+0xfff)&~0xfff
total=al(cs)+al(rs)+al(ds)
files=[cs,rs,ds-bs]; off=[]
for f in files: off.append(o); o+=f
bad=0;n=0
for i in range(3):
    for k,c in enumerate(rh[i]):
        pos=0
        for _ in range(c):
            sk,pa=struct.unpack('<HH',d[o:o+4]); o+=4
            pos+=sk
            for _ in range(pa):
                w=struct.unpack('<I',d[off[i]+pos*4:off[i]+pos*4+4])[0]; n+=1
                if (w>>28) or (w&0xfffffff)>total:
                    bad+=1
                    if bad<9: print('seg',i,'type',k,'at %#x'%(pos*4),'word %#x'%w)
                pos+=1
print(n,'relocations,',bad,'out of range; image %#x'%total)
sys.exit(bad != 0)
