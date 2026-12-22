"""tools/snes_cosim.py: a side that stops replying is a harness failure (exit 2),
never the divergence result (exit 1)."""
from pathlib import Path
import socket
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def test_silent_side_is_a_harness_failure():
    # A listening socket accepts the connection and never answers "step 1".
    with socket.create_server(("127.0.0.1", 0)) as a, \
            socket.create_server(("127.0.0.1", 0)) as b:
        run = subprocess.run(
            [sys.executable, str(ROOT / "tools/snes_cosim.py"),
             "--a-port", str(a.getsockname()[1]),
             "--b-port", str(b.getsockname()[1]),
             "--max", "1", "--sock-timeout", "0.2"],
            capture_output=True, text=True)
    assert run.returncode == 2, run.stdout + run.stderr
    assert "no reply within 0.2 s" in run.stderr
