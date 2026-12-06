"""A stand-in for a reference emulator speaking tools/tas_explore.py's PROTOCOL.

The "game" is a position that pad presses move through 5000 places and that
idles through 40 when no button is held. Each position visited is an executed
instruction; positions divisible by 5 are call landings at $8000 + position.
What is found survives loads; the machine (frame, position) does not.
"""
import sys


def main():
    machine = {"frame": 0, "pos": 0}
    slots, insns, landings = {}, set(), {}
    out = sys.stdout
    lines = iter(sys.stdin.readline, "")
    for line in lines:
        cmd, _, arg = line.strip().partition(" ")
        if cmd == "quit":
            break
        if cmd == "save":
            slots[int(arg)] = dict(machine)
            out.write(f"ok {machine['frame']} {len(slots) * 1024}\n")
        elif cmd == "load":
            if int(arg) not in slots:
                out.write("err empty\n")
            else:
                machine = dict(slots[int(arg)])
                out.write(f"ok {machine['frame']}\n")
        elif cmd == "free":
            slots.pop(int(arg), None)
            out.write(f"ok {len(slots) * 1024}\n")
        elif cmd == "run":
            before_l, before_i = len(landings), len(insns)
            for _ in range(int(arg)):
                p1 = int(next(lines).split()[0], 16)
                machine["frame"] += 1
                pos = machine["pos"]
                machine["pos"] = (pos * 31 + p1 + 1) % 5000 if p1 else (pos + 1) % 40
                insns.add(machine["pos"])
                if machine["pos"] % 5 == 0:
                    row = landings.setdefault(machine["pos"], [machine["frame"], 0])
                    row[1] += 1
            out.write(f"ok {machine['frame']} {len(landings) - before_l} {len(landings)} "
                      f"{len(insns) - before_i} {len(insns)}\n")
        elif cmd == "dump":
            with open(arg, "w", encoding="ascii") as stream:
                stream.write("kind,target_pc24,entry_mx,emulation,site_pc24,first_frame,last_frame,hits\n")
                for pos, (first, hits) in sorted(landings.items()):
                    stream.write(f"call,0x{0x8000 + pos:06X},M1X1,0,0x008000,{first},{first},{hits}\n")
            out.write(f"ok {len(landings)}\n")
        else:
            out.write("err command\n")
        out.flush()


if __name__ == "__main__":
    main()
