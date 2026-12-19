"""The scripted controller input up to the first level (USA disc); arguments are added as they are."""
import sys
e=[f'{f}:CROSS/6' for f in range(800,1700,90)]+['2400:START/6']+[f'{f}:CROSS/6' for f in range(2520,2700,90)]
e+=[f'{f}:START/6' for f in range(2900,3400,120)]+[f'{f}:CROSS/6' for f in range(3600,3900,90)]
print(','.join(e+sys.argv[1:]))
