"""Turn a BizHawk TAS segment into an --input-script on the game-frame clock.

    python3 -I tas_to_script.py "Input Log.txt" TRACE DUMP_FRAME C_INJ OUT [SYNC_SETTINGS]

"Input Log.txt" is from the .bk2 (a zip); TRACE is trace.txt from bizhawk_dump_loads.lua (its 5th column marks lag
frames). The script starts after BizHawk frame DUMP_FRAME, whose RAM dump is loaded with SNESRECOMP_RAM_LOAD; C_INJ is
the target build's game-frame count at the swap (SNESRECOMP_INPUT_CLOCK_LOG). Lag frames are dropped, so the k-th
controller read after the swap gets the input of BizHawk's k-th non-lag frame. Replay with SNESRECOMP_INPUT_CLOCK=joypad.
SYNC_SETTINGS is SyncSettings.json from the .bk2: its LeftPort/RightPort (0 none, 1 gamepad) become the script's
"ports" line. Games can tell an empty port from a pad (some read both ports every NMI and store which holds a pad), so a replay needs the movie's setup; without the file both ports hold a pad, the runner's default.
"""
import json
import sys
names=['UP','DOWN','LEFT','RIGHT','SELECT','START','Y','B','X','A','L','R']
log,trace,dump,cinj,out=sys.argv[1],sys.argv[2],int(sys.argv[3]),int(sys.argv[4]),sys.argv[5]
rows=['+'.join(n for n,c in zip(names,l.split('|')[2]) if c!='.') or '-' for l in open(log) if l.startswith('|')]
lag={int(p[0]):p[4]=='1' for p in (l.split() for l in open(trace))}
lines=[]
if len(sys.argv) > 6:
    sync=json.load(open(sys.argv[6]))['o']
    kinds={0:'none',1:'pad'}
    for key in ('LeftPort','RightPort'):
        if sync.get(key) not in kinds: sys.exit(f'{key}={sync.get(key)}: only 0 (none) and 1 (gamepad) are supported')
    lines.append(f"ports {kinds[sync['LeftPort']]} {kinds[sync['RightPort']]}\n")
lines+=['1 -\n']; last='-'; c=cinj
for f in range(dump+1, len(rows)+1):
    if lag.get(f): continue
    b=rows[f-1]
    if b!=last: lines.append(f'{c} {b}\n'); last=b
    c+=1
open(out,'w').writelines(lines); print(len(lines),'lines, last game frame',c-1)
