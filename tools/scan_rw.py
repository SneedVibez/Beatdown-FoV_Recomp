import struct,sys,collections
m=open(sys.argv[1],'rb').read(); u=lambda a:struct.unpack_from('<I',m,a&0x1ffffff)[0]; h=lambda a:struct.unpack_from('<H',m,a&0x1ffffff)[0]
fl=lambda a:struct.unpack_from('<f',m,a&0x1ffffff)[0]; ok=lambda p:0x600000<=p<0x2000000 and p%4==0
geos={}; sectors=[]; worlds=[]; atom=[]
for a in range(0x600000,0x1fff000,4):
    if m[a]==8 and m[a+1]==0 and u(a)&0xffffff00==0 and 0<u(a+0x10)<20000 and 0<u(a+0x14)<20000 and 0<u(a+0x18)<20 and ok(u(a+0x20)) and ok(u(a+0x54)): geos[a]=1
for a in range(0x600000,0x1fff000,4):
    if m[a]==1 and u(a+0x18) in geos and ok(u(a+4)): atom.append(a)
    if m[a]==7 and u(a)&0xffff00==0 and ok(u(a+0x1c)) : worlds.append(a)
print(len(geos),'geometries',len(atom),'atomics'); print('flags',collections.Counter(hex(u(g+8)) for g in geos)); print('mt',collections.Counter(u(g+0x18) for g in geos),'meshflags',collections.Counter(u(u(g+0x54)) for g in geos))
print('pipes',collections.Counter(hex(u(a+0x6c)) for a in atom),'cb',collections.Counter(hex(u(a+0x48)) for a in atom))
mp=collections.Counter()
for g in geos:
    for i in range(u(g+0x24)):
        mt=u(u(g+0x20)+4*i)
        if ok(mt): mp[hex(u(mt+8))]+=1
print('matpipes',mp)
for a in list(geos)[:3]+[g for g in geos if u(g+8)>>24][:3]: print(hex(a),' '.join(f'{u(a+4*i):x}' for i in range(0x1c)),'mesh',' '.join(f'{u(u(a+0x54)+4*i):x}' for i in range(10)))
for w in worlds[:6]: print('world?',hex(w),' '.join(f'{u(w+4*i):x}' for i in range(0x24)))
