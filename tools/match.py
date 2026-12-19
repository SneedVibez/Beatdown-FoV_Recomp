# Pairs each trial picture (vN.ppm) with the native picture most like it: match.py TRIAL_DIR NATIVE_DIR OUT.png [V...]
import sys,glob,re
from PIL import Image, ImageChops, ImageStat
T={int(re.findall(r'v(\d+)\.',f)[0]):f for f in glob.glob(sys.argv[1]+'/v*.ppm')}
N={int(re.findall(r'(\d+)\.png',f)[0]):f for f in glob.glob(sys.argv[2]+'/frame_*.png')}
sm=lambda f:Image.open(f).convert('RGB').resize((64,48),Image.BOX)
n={k:sm(f) for k,f in N.items()}; out={}
for v in sorted(T):
    a=sm(T[v])
    if sum(ImageStat.Stat(a).mean)<6: continue
    c=[(sum(ImageStat.Stat(ImageChops.difference(a,b)).mean)/3,k) for k,b in n.items() if v-330<=k<=v+10]
    if c: out[v]=min(c)
print(' | '.join('%d %d %.2f'%(v,k,d) for v,(d,k) in out.items()))
pick=[int(x) for x in sys.argv[4:]] or sorted(out,key=lambda v:-out[v][0])[:8]
S=Image.new('RGB',(1600,300*((len(pick)+1)//2)))
for i,v in enumerate(pick):
    for j,f in enumerate((T[v],N[out[v][1]])): S.paste(Image.open(f).convert('RGB').resize((400,300)),((i%2*2+j)*400,i//2*300))
S.save(sys.argv[3])
