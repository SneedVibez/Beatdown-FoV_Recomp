"""split_modules.py MODULE.BIN outdir: the disc's IOP modules as separate .irx files, with their import tables listed."""
import struct,sys,re,os
d=open(sys.argv[1],'rb').read(); out=sys.argv[2]; os.makedirs(out,exist_ok=True)
at=[m.start() for m in re.finditer(b'\x7fELF',d)]+[len(d)]
for a,b in zip(at,at[1:]):
    e=d[a:b]; shoff=struct.unpack_from('<I',e,32)[0]; n=struct.unpack_from('<H',e,48)[0]; size=shoff+40*n
    phoff,=struct.unpack_from('<I',e,28)
    # .iopmod: entry of type 0x70000080
    name='?'
    for k in range(struct.unpack_from('<H',e,44)[0]):
        t,o,*_=struct.unpack_from('<8I',e,phoff+32*k)
        if t==0x70000080:
            name=e[o+26:o+60].split(b'\0')[0].decode('latin1')
    fn='%05x_%s.irx'%(a,re.sub(r'\W','_',name)); open(os.path.join(out,fn),'wb').write(e)
    imps={}
    for m in re.finditer(b'\x00\x00\xe0\x41',e):
        o=m.start()
        lib=e[o+12:o+20].split(b'\0')[0].decode('latin1'); p=o+20; ids=[]
        while p+8<=len(e):
            j,s=struct.unpack_from('<2I',e,p)
            if j!=0x03e00008: break
            ids.append(s&0xffff); p+=8
        imps[lib]=ids
    exps=[e[m.start()+12:m.start()+20].split(b'\0')[0].decode('latin1') for m in re.finditer(b'\x00\x00\xc0\x41',e)]
    print(fn,hex(a),size,'exports',exps); 
    for l,i in imps.items(): print('     ',l,i)
