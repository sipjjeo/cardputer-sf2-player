import io,tarfile,os,sys
d=open(os.path.expandvars(r"%TEMP%\timgm.deb"),"rb").read()
assert d[:8]==b"!<arch>\n"
off=8
while off+60<=len(d):
    hdr=d[off:off+60]
    name=hdr[:16].decode().strip()
    size=int(hdr[48:58].decode().strip())
    body=d[off+60:off+60+size]
    if name.startswith("data.tar"):
        print("member",name,size)
        tf=tarfile.open(fileobj=io.BytesIO(body))
        for m in tf.getmembers():
            if m.name.endswith(".sf2"):
                print("sf2",m.name,m.size)
                out=os.path.join(r"C:\Users\dx\Doubao\chats\2026-12-10\new-chat-5\cardputer-sf2-player\sf2","TimGM6mb.sf2")
                open(out,"wb").write(tf.extractfile(m).read())
                print("saved",out)
    off+=60+size+(size&1)
