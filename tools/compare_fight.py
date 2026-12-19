"""compare_fight.py ORIG.csv REWRITE.csv...: per move, which motions play, with blend (frames) and rate, in both."""
import csv,collections,sys
def add(D,mv,mo,bl,ra): D[mv][(mo,bl,ra)]+=1
O=collections.defaultdict(collections.Counter);W=collections.defaultdict(collections.Counter)
last={}
for r in csv.DictReader(open(sys.argv[1])):
    k=(r['move'],r['motion'])
    if last.get(r['i'])!=k:
        last[r['i']]=k; add(O,int(r['move']),int(r['motion']),round(float(r['transdur'])*60),round(float(r['rate']),2))
for f in sys.argv[2:]:
    last={}
    for l in open(f):
        r=l.rstrip('\n').split(',')
        if r[0]=='frame' or r[1]=='FRAME' or r[1].startswith('scene') or len(r)<18: continue
        k=(r[3],r[5])
        if last.get(r[1])!=k:
            last[r[1]]=k; add(W,int(r[3]),int(r[5]),round(float(r[12])*60),round(float(r[13]),2))
print('moves: original',len(O),'rewrite',len(W),'both',len(set(O)&set(W)))
for m in sorted(set(O)&set(W)): print(m,'\n  orig',dict(O[m]),'\n  rewr',dict(W[m]))
print('only original',sorted(set(O)-set(W))); print('only rewrite',sorted(set(W)-set(O)))
