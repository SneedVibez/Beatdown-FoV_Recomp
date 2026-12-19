# Decodes every RenderWare raster in a 32 MB memory dump into a contact sheet. textures.py DUMP OUT.png
import struct,sys
import numpy as np
from PIL import Image,ImageDraw
m=open(sys.argv[1],'rb').read(); a8=np.frombuffer(m,np.uint8); u=lambda a:struct.unpack_from('<I',m,a&0x1ffffff)[0]
def perm(w,h):
    lw=w.bit_length()-1; Y,X=np.mgrid[0:h,0:w]; y1=(Y>>1)&1; y2=(Y>>2)&1; x=X^((y1^y2)<<2)
    nx=(x&7)|((x>>1)&~7); ny=(Y&1)|((Y>>1)&~1); n=y1|(((x>>3)&1)<<1)
    return (((n|nx<<2|ny<<(lw+1))&((1<<(lw+2))-1))+((Y&~3)<<lw))
def decode(r):
    px,pal,w,h,d=[u(r+4*i) for i in range(1,6)]; f=m[r+0x23]; fl=m[r+0x34+0x36]
    if not px: return None
    if d in(4,8):
        s=perm(w,h) if fl&(2 if d==8 else 4) else np.arange(w*h).reshape(h,w)
        b=a8[px:px+w*h*d//8]
        if d==8: ix=b[s]
        else: ix=np.where(s&1,b[s>>1]>>4,b[s>>1]&15)
        n=1<<d; p=a8[pal:pal+n*4].reshape(n,4) if f&15==5 else None
        if p is None: return None
        if d==8: ix=(ix&0xe7)|((ix&8)<<1)|((ix&16)>>1)
        return p[ix]
    if d==32: return a8[px:px+w*h*4].reshape(h,w,4)
    if d==16:
        v=a8[px:px+w*h*2].view('<u2').reshape(h,w).astype(int); return np.stack([(v&31)<<3,(v>>5&31)<<3,(v>>10&31)<<3,(v>>15)*128],2).astype(np.uint8)
if __name__=='__main__':
    R=[]; skipped=[]
    for a in range(0x600000,0x2000000,4):
        if u(a)==a and 0<u(a+12)<=1024 and 0<u(a+16)<=1024 and u(a+20) in(4,8,16,24,32) and m[a+0x20]==4:
            t=None
            try: t=decode(a)
            except Exception as e: skipped.append((hex(a),str(e)))
            if t is not None: R.append((a,t))
    N=20; C=96; S=Image.new('RGB',(N*C,((len(R)+N-1)//N)*C),(90,0,90)); d=ImageDraw.Draw(S)
    for i,(a,t) in enumerate(R):
        im=Image.fromarray(t[...,:3].copy()); im.thumbnail((C-4,C-4)); S.paste(im,(i%N*C,i//N*C))
    S.save(sys.argv[2]); print(len(R),skipped[:5]); import collections; print(collections.Counter((u(a+20),hex(m[a+0x23]),m[a+0x6a],m[a+0x21]) for a,_ in R))
