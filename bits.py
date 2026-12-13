import struct
def bits(f):
    d=open(f,"rb").read()
    def walk(off,end):
        while off+8<=end:
            cid=d[off:off+4]; sz=struct.unpack("<I",d[off+4:off+8])[0]
            if cid==b"LIST":
                r=walk(off+12,off+8+sz)
                if r: return r
            elif cid==b"shdr":
                return off+8,sz
            off+=8+sz+(sz&1)
    off,sz=walk(12,len(d))
    n16=n8=nmono=nst=0
    for i in range(0,sz-46,46):
        t=struct.unpack("<H",d[off+i+44:off+i+46])[0]
        if t&1: n16+=1
        else: n8+=1
        if t&2: nmono+=1
        else: nst+=1
    print("%-46s 16bit=%d 8bit=%d mono=%d stereo=%d" % (f,n16,n8,nmono,nst))
for f in ["sf2/Eternal Hydrogen II - 3MGMGS.sf2","sf2/GM_Roland.sf2","sf2/Microsoft GS Wavetable Synth.sf2","sf2/SC-55 Deemster [GZDoom].sf2"]:
    bits(f)
