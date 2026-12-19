import sys
from PIL import Image
out,cols,w=sys.argv[1],int(sys.argv[2]),int(sys.argv[3]); F=[Image.open(f).convert('RGB') for f in sys.argv[4:]]
h=w*3//4; S=Image.new('RGB',(cols*w,((len(F)+cols-1)//cols)*h))
for i,f in enumerate(F): S.paste(f.resize((w,h)),(i%cols*w,i//cols*h))
S.save(out)
