import struct,glob,hashlib,os
dev=open("hdr.bin","rb").read(4096)
print("device first4k md5", hashlib.md5(dev).hexdigest()[:16])
for f in glob.glob("sf2/*.sf2"):
    d=open(f,"rb").read(4096)
    full=os.path.getsize(f)
    riff=struct.unpack("<I",d[4:8])[0]+8
    i=d.find(b"INAM"); name=d[i+8:i+8+30].split(b"\x00")[0].decode("latin1") if i>0 else "?"
    print("%-45s size=%8d riff=%8d md5=%s INAM=%s" % (os.path.basename(f), full, riff, hashlib.md5(d).hexdigest()[:16], name))
