import sys
ours_log, bzrng, ourd, bzd, cps = sys.argv[1:6]
ours=[]; lo=None
for line in open(ours_log, errors='replace'):
    if not line.startswith('[ppur] 213'): continue
    p=line.split()
    if p[1]=='213C': lo=(int(p[2],16),int(p[3]))
    elif p[1]=='213D' and lo: ours.append((int(p[2],16)<<8|lo[0],lo[1])); lo=None
bz=[(int(l.split()[0],16),int(l.split()[1]),int(l.split()[2])) for l in open(bzrng)]
n=min(len(ours),len(bz)); first=next((i for i in range(n) if ours[i][0]!=bz[i][0]),None)
mm=sum(1 for i in range(n) if ours[i][0]!=bz[i][0])
print('RNG calls ours %d bz %d; first mismatch #%s; %d of %d mismatch'%(len(ours),len(bz),first,mm,n))
if first is not None: print('  ours %04X@%d bz %04X@%d (bz game frame %d)'%(ours[first][0],ours[first][1],bz[first][0],bz[first][1],bz[first][2]))
import os
for c in cps.split(','):
    for tag,nm,sz in (('W','wram',0x20000),('B','sram',None),('I','iram',None)):
        a=open('%s/%s_%06d.bin'%(ourd,nm,int(c)),'rb').read(); b=open('%s/%s_%06d.bin'%(bzd,nm,int(c)),'rb').read()
        ign=(lambda k:k<0x10 or 0x100<=k<=0x1ff) if tag=='W' else (lambda k:0x100<=k<=0x1ff) if tag=='B' else (lambda k:k<0x10)
        d=[k for k in range(min(len(a),len(b))) if a[k]!=b[k] and not ign(k)]
        print('frame %5s %s: %d bytes differ %s'%(c,tag,len(d),' '.join('%05X(%02X/%02X)'%(k,a[k],b[k]) for k in d[:8])))
