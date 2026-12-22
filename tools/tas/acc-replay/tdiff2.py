"""tdiff2.py OURS BZ [FROM_CLOCK [MAXSHOWN [ANCHOR_PC24]]] : first S-CPU instruction where (PC, master clock) differs between our beam trace
(cpu_trace.c, 'bank/addr ... M:clock') and BizHawk bz/trace.lua ('PC24 clock'). Prints context and the delta changes."""
import sys,re
ours_f,bz_f=sys.argv[1],sys.argv[2]; a=int(sys.argv[3]) if len(sys.argv)>3 else 0
rx=re.compile(r'^([0-9A-F]{2})/([0-9A-F]{4}) .* M:(\d+)')
o=[]
for l in open(ours_f):
    m=rx.match(l)
    if m:
        e=(m.group(1)+m.group(2),int(m.group(3)))
        if e[1]>=a:
            if o and o[-1][0]==e[0] and e[1]-o[-1][1] in (0,40): o[-1]=e   # a refresh stall before the fetch logs the block twice
            else: o.append(e)
z=[]
for l in open(bz_f):
    p=l.split()
    if len(p)==2 and p[0]!='frame' and int(p[1])>=a: z.append((p[0],int(p[1])))
if len(sys.argv)>5:   # anchor: start both at the first instruction at PC24 ARG5 (hex) at or after FROM_CLOCK
    ap=sys.argv[5]
    io=next(k for k,x in enumerate(o) if x[0]==ap); iz=next(k for k,x in enumerate(z) if x[0]==ap)
    o=o[io:]; z=z[iz:]
n=min(len(o),len(z)); last=None; shown=0
for i in range(n):
    if o[i][0]!=z[i][0]:
        print('PC differs at #%d'%i)
        for k in range(-4,5):
            if 0<=i+k<n: print('  ours %s %d   bz %s %d'%(o[i+k]+z[i+k]))
        break
    d=z[i][1]-o[i][1]
    if d!=last:
        print('#%d %s ours %d bz %d delta(bz-ours) %d (prev %s %d)'%(i,o[i][0],o[i][1],z[i][1],d,o[i-1][0] if i else '',(o[i-1][1] if i else 0)))
        last=d; shown+=1
        if shown>int(sys.argv[4] if len(sys.argv)>4 else 15): break
else: print('no PC divergence in %d instructions'%n)
