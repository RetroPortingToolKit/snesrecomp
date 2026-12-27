"""tools/snes_cosim.py: a transient divergence that settles into dead residue
inside --ram-mask counts as reconverged within --transient-grace."""
from pathlib import Path
import socket
import subprocess
import sys
import threading

ROOT = Path(__file__).resolve().parents[1]
WRAM = 0x20000


def _serve(server, ram_for_cp):
    """A cosim side: `ram_for_cp(cp)` is its WRAM after checkpoint cp."""
    conn, _ = server.accept()
    with conn, conn.makefile("rwb", buffering=0) as io:
        cp = 0
        for raw in io:
            line = raw.decode().strip()
            ram = ram_for_cp(cp)
            if line == "step 1":
                cp += 1
                reply = f"cp={cp} chain=x"
            elif line == "sub":
                reply = f"cpu=1 ram={hash(ram) & 0xFFFFFFFF:08x}"
            elif line.startswith("dumpram "):
                Path(line.split(" ", 1)[1]).write_bytes(ram)
                reply = "ok"
            elif line.startswith("window"):
                reply = "win-end"
            else:
                reply = "ok"
            io.write((reply + "\n").encode())


def test_grace_step_with_only_masked_residue_reconverges(tmp_path):
    clean = bytes(WRAM)
    # B: identical at cp 1; at cp 2 a live byte ($0020) and a dead one ($0010)
    # differ; from cp 3 on only the dead byte does.
    transient = bytearray(WRAM); transient[0x10] = 1; transient[0x20] = 1
    residue = bytearray(WRAM); residue[0x10] = 1

    def b_ram(cp):
        return clean if cp <= 1 else bytes(transient) if cp == 2 else bytes(residue)

    with socket.create_server(("127.0.0.1", 0)) as a, \
            socket.create_server(("127.0.0.1", 0)) as b:
        threads = [threading.Thread(target=_serve, args=(a, lambda cp: clean), daemon=True),
                   threading.Thread(target=_serve, args=(b, b_ram), daemon=True)]
        for t in threads:
            t.start()
        run = subprocess.run(
            [sys.executable, str(ROOT / "tools/snes_cosim.py"),
             "--a-port", str(a.getsockname()[1]),
             "--b-port", str(b.getsockname()[1]),
             "--compare", "cpu,ram", "--ram-mask", "0x10",
             "--transient-grace", "1", "--max", "4", "--sock-timeout", "10"],
            cwd=tmp_path, capture_output=True, text=True, timeout=60)
    out = run.stdout + run.stderr
    assert run.returncode == 0, out
    assert "TRANSIENT divergence at cp 2" in out
    assert "GATE PASS" in out
