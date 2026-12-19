"""sheet.py out.png cols files...: PPM screenshots side by side, stretched to 4:3."""
import sys
from PIL import Image, ImageDraw
out,cols,fs=sys.argv[1],int(sys.argv[2]),sys.argv[3:]
w,h=400,300; rows=(len(fs)+cols-1)//cols; s=Image.new('RGB',(w*cols,h*rows))
for i,f in enumerate(fs):
    im=Image.open(f); t=im.resize((w,h)); ImageDraw.Draw(t).text((4,4),f.split('/')[-1]+' '+str(im.size),fill=(255,255,0)); s.paste(t,(i%cols*w,i//cols*h))
s.save(out)
