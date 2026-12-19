"""compare_cut.py: the opening warehouse cutscene, original (ref_opening_cutscene.csv) against the rewrite (its BD_TRACE)."""
import csv,collections,math,sys
rw=sys.argv[1]
R=collections.defaultdict(list)
for r in csv.DictReader(open('ref_opening_cutscene.csv')):
    t=int(r['v'])/59.94
    if t>=89.6: R[int(r['i'])].append((t-89.64,r['motion'],float(r['x']),float(r['y']),float(r['z']),float(r['heading']),int(r['frame'])/60,float(r['rate'])))
t=0;T={};W=collections.defaultdict(list)
for l in open(rw):
    r=l.rstrip('\n').split(',')
    if r[0]=='frame': continue
    if r[1]=='FRAME': t+=float(r[4]); T[r[0]]=t; continue
    if t>=93.5 and r[1].startswith('scene'): W[r[1]].append((t-93.51,r[7],float(r[14]),float(r[15]),float(r[16]),float(r[17]),float(r[9]),float(r[13])))
pairs=[(1,'scene-PLAYER'),(0,'scene0-Raven'),(3,'scene1-Gina'),(4,'scene2-Jason G'),(5,'scene3-Lola'),(6,'scene4-NPC1')]
def ch(a):
    o=[];last=None
    for x in a:
        if x[1]!=last: o.append((x[0],x[1],x[7])); last=x[1]
    return o
for i,n in pairs:
    a,b=R[i],W[n]
    print('\n##',n); print(' orig',' '.join(f"{x[0]:.2f}:{x[1]}x{x[2]:.2g}" for x in ch(a))); print(' rewr',' '.join(f"{x[0]:.2f}:{int(x[1][-8:],16)&0xfffff}x{x[2]:.2g}" for x in ch(b)))
    j=0;out=[]
    for s in range(0,62,3):
        pa=min(a,key=lambda x:abs(x[0]-s)); pb=min(b,key=lambda x:abs(x[0]-s))
        if abs(pa[0]-s)>.1 or abs(pb[0]-s)>.1: continue
        dh=(pa[5]-pb[5]+180)%360-180
        out.append(f"{s}s:{math.hypot(pa[2]-pb[2],pa[4]-pb[4]):.1f}/{dh:.0f}deg")
    print(' apart',' '.join(out))
