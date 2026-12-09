#!/usr/bin/env python3
"""Owner-operated native review of prepared, build-specific scenarios.

Usage: python -B tools/review_selector.py /private/review/manifest.json
Use --check to verify the manifest and its inputs without opening a window.

The private manifest supplies format_version=1, title, workspace, source,
executable={path,sha256}, input={path,sha256}, and cases. A case may override
source, executable and input to review several games in one panel. Optional
workspaces adds explicit task-owned roots alongside the primary workspace.
Each case supplies
id, label, steps, expected, cwd, config={path,sha256}, optional files with
{path,sha256,destination}, and an optional state with
{path,sha256,slot,destination,build_sha256}. Optional read-only scene checks
are {command,equals:{reply_field:value}}. Paths are manifest-relative or
absolute. All write destinations and executables stay in the declared workspaces.

Opening this tool does not launch a game. The owner launches each case and
presses Play in its normal launcher. This tool then restores its prepared
scene and pauses through the runtime TCP controls, without a setup script or
headless launch. Observations are human decisions, never inferred by code.
"""
from __future__ import annotations

import argparse
import configparser
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import queue
import shutil
import socket
import subprocess
import threading
import time

from sneslib.client import DebugClient


def stamp():
    return datetime.now(timezone.utc).isoformat(timespec="milliseconds")


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def atomic_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")
    temporary.replace(path)


class Manifest:
    def __init__(self, path):
        self.path = path.resolve(strict=True)
        self.data = json.loads(self.path.read_text(encoding="utf-8"))
        if self.data.get("format_version") != 1:
            raise ValueError("Unsupported review manifest")
        self.workspace = self.path_of(self.data["workspace"])
        self.workspaces = [self.workspace] + [self.path_of(path)
            for path in self.data.get("workspaces", [])]
        if os.name == "nt" and any(path.drive.lower() == "c:" for path in self.workspaces):
            raise ValueError("Review workspace must be outside C:")
        self.executable = self.inside(self.data["executable"]["path"])
        self.cases = self.data["cases"]
        ids = [case["id"] for case in self.cases]
        if not ids or len(set(ids)) != len(ids) or any(
                not value or any(c not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-" for c in value)
                for value in ids):
            raise ValueError("Cases need unique simple identifiers")
        for case in self.cases:
            self.inside(self.record(case, "executable")["path"])
            self.inside(case["cwd"])
            for record in case.get("files", []):
                self.inside(record["destination"])
            state = case.get("state")
            if state:
                self.inside(state["destination"])
                if not isinstance(state["slot"], int) or not 0 <= state["slot"] <= 11:
                    raise ValueError("Prepared state slot must be 0-11")
                if state["build_sha256"].lower() != self.record(case, "executable")["sha256"].lower():
                    raise ValueError("Prepared state belongs to a different build")
            for check in case.get("checks", []):
                if check["command"].split()[0] not in (
                        "ping", "frame", "read_ram", "get_ppu_state", "get_controller", "runtime_status"):
                    raise ValueError("Scene checks must be read-only runtime queries")

    def path_of(self, value):
        path = Path(value).expanduser()
        return (path if path.is_absolute() else self.path.parent / path).resolve()

    def inside(self, value):
        path = self.path_of(value)
        if not any(path != root and path.is_relative_to(root) for root in self.workspaces):
            raise ValueError(f"Review write path leaves its private workspace: {path}")
        return path

    def record(self, case, key):
        return case[key] if key in case else self.data[key]

    def verify_record(self, record):
        path = self.path_of(record["path"])
        if digest(path).lower() != record["sha256"].lower():
            raise ValueError(f"Prepared input changed: {path}")
        return path

    def verify(self, case):
        self.verify_record(self.record(case, "executable"))
        self.verify_record(self.record(case, "input"))
        config = self.verify_record(case["config"])
        settings = configparser.ConfigParser(strict=False, interpolation=None)
        settings.read(config, encoding="utf-8-sig")
        if settings.getint("Graphics", "Fullscreen", fallback=0) != 0:
            raise ValueError("Owner review must use a normal window")
        if (settings.getint("Sound", "EnableAudio", fallback=1) == 0 or
                settings.getint("Sound", "Volume", fallback=100) <= 0):
            raise ValueError("Owner review must have normal audio")
        for record in case.get("files", []):
            self.verify_record(record)
        if case.get("state"):
            self.verify_record(case["state"])
        return self.binding(case)

    def binding(self, case):
        identity = {"source": self.record(case, "source"),
                    "executable": self.record(case, "executable"),
                    "input": self.record(case, "input"), "case": case}
        return identity, hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()

    def copy_record(self, record, destination):
        source = self.verify_record(record)
        destination = self.inside(str(destination))
        if source == destination:
            raise ValueError("Prepared source and writable runtime copy must differ")
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, destination)


class ReviewSession:
    def __init__(self, manifest, status):
        self.manifest, self.status = manifest, status
        self.process = self.client = self.case = None
        self.identity = self.fingerprint = None
        self.log = None
        self.ready = False
        self.cancel = threading.Event()

    def command(self, command):
        if not self.client:
            raise RuntimeError("Start a test and press Play in its launcher first")
        reply = self.client.query(command, retry=False)
        if "error" in reply or reply.get("ok") is False:
            raise RuntimeError(f"{command}: {reply}")
        return reply

    def parked(self):
        while not self.cancel.is_set():
            self.check_process()
            reply = self.command("runtime_status")
            if reply.get("paused") and reply.get("pending", 0) == 0:
                return reply
            self.cancel.wait(.05)
        raise RuntimeError("Review action cancelled")

    def check_process(self):
        if not self.process or self.process.poll() is not None:
            raise RuntimeError("The test game exited. Launch the selected case again.")

    def stop(self):
        if self.process and self.process.poll() is None:
            if not self.client:
                raise RuntimeError("Close the test launcher normally before switching or closing this panel.")
            self.command("runtime_quit")
            self.status("Waiting for the test game to close normally...")
            while self.process.poll() is None:
                self.cancel.wait(.1)
        if self.client:
            self.client.close()
        if self.log:
            self.log.close()
            self.log = None
        self.process = self.client = self.case = None
        self.ready = False

    def start(self, case):
        self.stop()
        self.ready = False
        self.identity, self.fingerprint = self.manifest.verify(case)
        self.case = case
        cwd = self.manifest.inside(case["cwd"])
        cwd.mkdir(parents=True, exist_ok=True)
        config = cwd / "config.ini"
        self.manifest.copy_record(case["config"], config)
        for record in case.get("files", []):
            self.manifest.copy_record(record, record["destination"])
        if case.get("state"):
            self.manifest.copy_record(case["state"], case["state"]["destination"])
        env = os.environ.copy()
        for key in list(env):
            if key.startswith(("SNESRECOMP_", "SDL_", "LNG_")):
                env.pop(key)
        for key, name in (("TEMP", "temp"), ("TMP", "temp"), ("TMPDIR", "temp"),
                          ("APPDATA", "appdata"), ("LOCALAPPDATA", "localappdata"),
                          ("XDG_CACHE_HOME", "cache"), ("XDG_CONFIG_HOME", "config"),
                          ("XDG_DATA_HOME", "data"), ("XDG_STATE_HOME", "state")):
            directory = cwd / "profile" / name
            directory.mkdir(parents=True, exist_ok=True)
            env[key] = str(directory)
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            port = reservation.getsockname()[1]
        env["SNESRECOMP_DEBUG_PORT"] = str(port)
        executable = self.manifest.inside(self.manifest.record(case, "executable")["path"])
        args = [str(executable), "--launcher", "--rom",
                str(self.manifest.path_of(self.manifest.record(case, "input")["path"])),
                "--config", str(config)]
        logs = cwd / "logs"
        logs.mkdir(exist_ok=True)
        log_path = logs / ("review-" + datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ") + ".log")
        self.log = log_path.open("wb")
        try:
            self.process = subprocess.Popen(args, cwd=cwd, env=env,
                stdout=self.log, stderr=subprocess.STDOUT,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        except Exception:
            self.log.close()
            self.log = None
            raise
        self.status("Choose Play in the game launcher. The prepared scene will then pause here.")
        while not self.cancel.is_set():
            self.check_process()
            client = DebugClient(port, timeout=.5, name="Review game")
            try:
                client.query("ping", retry=False)
                client.close()
                self.client = DebugClient(port, timeout=5, name="Review game")
                break
            except (OSError, ConnectionError, ValueError):
                client.close()
                self.cancel.wait(.25)
        if self.cancel.is_set():
            raise RuntimeError("Review action cancelled")
        self.restore()

    def restore(self):
        self.ready = False
        self.command("runtime_pause")
        self.parked()
        self.command("clear_controller")
        state = self.case.get("state")
        if state:
            self.manifest.copy_record(state, state["destination"])
            self.command(f"loadstate {state['slot']}")
        self.command("runtime_refresh")
        self.parked()
        for check in self.case.get("checks", []):
            reply = self.command(check["command"])
            for key, value in check["equals"].items():
                if reply.get(key) != value:
                    raise RuntimeError(f"Prepared scene check failed: {check['command']} / {key}")
        self.ready = True
        self.status("Prepared scene is paused. Read the steps, then choose Play here.")

    def play(self):
        self.command("clear_controller")
        self.command("runtime_resume")
        self.status("Playing. Pause here when you want to inspect or record an observation.")

    def pause(self):
        self.command("runtime_pause")
        self.parked()
        self.status("Paused.")

    def capture(self):
        self.pause()
        name = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")
        directory = self.manifest.workspace / "captures" / self.case["id"]
        directory.mkdir(parents=True, exist_ok=True)
        path = directory / (name + ".bmp")
        reply = self.command("screenshot " + path.as_posix())
        actual = {"config_sha256": digest(self.manifest.inside(self.case["cwd"]) / "config.ini"),
                  "files": {str(self.manifest.inside(row["destination"])):
                            digest(self.manifest.inside(row["destination"]))
                            for row in self.case.get("files", [])}}
        return {"path": str(path), "sha256": digest(path), "runtime": self.command("runtime_status"),
                "reply": reply, "settings": actual, "identity": self.identity,
                "fingerprint": self.fingerprint}

    def save_checkpoint(self):
        state = self.case.get("state")
        if not state:
            raise RuntimeError("This case has no prepared native save slot")
        self.pause()
        source = self.manifest.inside(state["destination"])
        before = source.stat().st_mtime_ns if source.exists() else None
        self.command(f"savestate {state['slot']}")
        # The refresh acknowledgement is published after the main thread has
        # serviced the save and presented a frame. A queued reply alone is not
        # evidence that the file has finished writing.
        self.command("runtime_refresh")
        self.parked()
        if not source.is_file() or source.stat().st_mtime_ns == before:
            raise RuntimeError("The native save slot was not updated; the prepared state was preserved")
        name = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")
        destination = self.manifest.workspace / "captures" / self.case["id"] / (name + ".sav")
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, destination)
        atomic_json(destination.with_suffix(".json"), {"at": stamp(), "path": str(destination),
            "sha256": digest(destination), "identity": self.identity,
            "fingerprint": self.fingerprint, "runtime": self.command("runtime_status")})
        self.status("Current-build checkpoint saved. The game remains paused.")


def run_ui(manifest):
    import tkinter as tk
    from tkinter import messagebox, ttk

    root = tk.Tk()
    root.title(manifest.data["title"])
    root.geometry("760x720")
    root.minsize(680, 620)
    messages = queue.Queue()
    session = ReviewSession(manifest, lambda value: messages.put(("status", value)))
    notes_path = manifest.workspace / "observations.json"
    notes = json.loads(notes_path.read_text(encoding="utf-8")) if notes_path.exists() else {
        "format_version": 1, "cases": {}}
    busy = False
    selected = manifest.cases[0]
    body = ttk.Frame(root, padding=16)
    body.pack(fill="both", expand=True)
    ttk.Label(body, text=manifest.data["title"], font=("Segoe UI", 16, "bold")).pack(anchor="w")
    ttk.Label(body, text="Each case keeps its own result. The first game launch is yours.").pack(anchor="w", pady=(4, 10))
    choice = ttk.Combobox(body, state="readonly", values=[case["label"] for case in manifest.cases])
    choice.current(0)
    choice.pack(fill="x")
    steps = tk.StringVar()
    expected = tk.StringVar()
    history = tk.StringVar()
    status = tk.StringVar(value="Choose a case, then Launch selected. No game has been started.")
    ttk.Label(body, textvariable=steps, wraplength=710, justify="left").pack(fill="x", pady=(12, 6))
    ttk.Label(body, textvariable=expected, wraplength=710, justify="left").pack(fill="x", pady=6)
    controls = ttk.Frame(body)
    controls.pack(fill="x", pady=10)
    ttk.Label(body, textvariable=history, wraplength=710).pack(anchor="w", pady=6)
    ttk.Label(body, text="Your notes").pack(anchor="w")
    text = tk.Text(body, height=7, wrap="word", font=("Segoe UI", 11), undo=True)
    text.pack(fill="both", expand=True, pady=6)
    verdicts = ttk.Frame(body)
    verdicts.pack(fill="x", pady=8)
    ttk.Label(body, textvariable=status, wraplength=710, foreground="#174e7a").pack(fill="x", pady=6)
    buttons = []

    def save_draft():
        row = notes["cases"].setdefault(selected["id"], {"observations": []})
        row["draft"] = text.get("1.0", "end-1c")
        notes["updated"] = stamp()
        atomic_json(notes_path, notes)

    def describe():
        value = selected["steps"]
        steps.set("\n".join(value) if isinstance(value, list) else value)
        expected.set("Expected: " + selected["expected"])
        row = notes["cases"].get(selected["id"], {})
        events = row.get("observations", [])
        fingerprint = manifest.binding(selected)[1]
        current = [event for event in events if event.get("fingerprint") == fingerprint]
        history.set(("Not reviewed for this prepared build." if not current else
                     f"Latest observation for this build: {current[-1]['status']}.") +
                    f" {len(events)} total observations retained.")
        text.delete("1.0", "end")
        text.insert("1.0", row.get("draft", ""))

    def launch_action(function):
        nonlocal busy
        if busy:
            return
        save_draft()
        busy = True
        choice.configure(state="disabled")
        for button in buttons:
            button.configure(state="disabled")
        def worker():
            try:
                function()
                messages.put(("done", None))
            except Exception as error:
                messages.put(("error", str(error)))
        threading.Thread(target=worker, daemon=True).start()

    def require_active():
        if not session.ready or session.case is not selected:
            raise RuntimeError("Launch this case and finish its prepared scene first")

    def action(function):
        def perform():
            require_active()
            function()
        launch_action(perform)

    def record(value):
        note = text.get("1.0", "end-1c")
        def perform():
            if value == "Deferred" and (not session.ready or session.case is not selected):
                identity, fingerprint = manifest.verify(selected)
                evidence = None
            else:
                require_active()
                evidence = session.capture()
                identity, fingerprint = session.identity, session.fingerprint
            messages.put(("observation", {"at": stamp(), "status": value, "note": note,
                "fingerprint": fingerprint, "identity": identity, "capture": evidence}))
        launch_action(perform)

    def add_button(parent, label, command):
        button = ttk.Button(parent, text=label, command=command)
        button.pack(side="left", padx=(0, 6))
        buttons.append(button)

    add_button(controls, "Launch selected", lambda: launch_action(lambda: session.start(selected)))
    add_button(controls, "Play", lambda: action(session.play))
    add_button(controls, "Pause", lambda: action(session.pause))
    add_button(controls, "Restart", lambda: action(session.restore))
    add_button(controls, "Capture", lambda: action(lambda: messages.put(("capture", session.capture()))))
    add_button(controls, "Save checkpoint", lambda: action(session.save_checkpoint))
    for label in ("Pass", "Bug found", "Deferred"):
        add_button(verdicts, label, lambda value=label: record(value))
    add_button(verdicts, "Save notes", save_draft)

    def changed(event=None):
        nonlocal selected
        save_draft()
        selected = manifest.cases[choice.current()]
        describe()
        status.set("Choose Launch selected to load this case. The previous test stays open until then.")
    choice.bind("<<ComboboxSelected>>", changed)

    def pump():
        nonlocal busy
        while not messages.empty():
            kind, value = messages.get_nowait()
            if kind == "status":
                status.set(value)
            elif kind in ("done", "error"):
                busy = False
                choice.configure(state="readonly")
                for button in buttons:
                    button.configure(state="normal")
                if kind == "error":
                    status.set(value)
                    messagebox.showerror("Review setup", value, parent=root)
            elif kind == "observation":
                row = notes["cases"].setdefault(selected["id"], {"observations": []})
                row["observations"].append(value)
                atomic_json(notes_path, notes)
                history.set(f"Saved {value['status']}. Earlier observations remain in history.")
                status.set("Observation and screenshot saved. The game remains paused.")
            elif kind == "capture":
                record_path = Path(value["path"]).with_suffix(".json")
                atomic_json(record_path, value)
                status.set("Screenshot and runtime details saved. The game remains paused.")
            elif kind == "close":
                save_draft()
                root.destroy()
                return
        root.after(100, pump)

    def close():
        if busy:
            status.set("Finish the current action, or close the test launcher normally first.")
            return
        if session.process and session.process.poll() is None:
            def stop_and_close():
                session.stop()
                messages.put(("close", None))
            launch_action(stop_and_close)
            status.set("Closing the owned test game normally...")
            return
        save_draft()
        root.destroy()
    root.protocol("WM_DELETE_WINDOW", close)
    describe()
    root.after(100, pump)
    root.mainloop()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--check", action="store_true", help="verify inputs without launching a game or UI")
    args = parser.parse_args()
    manifest = Manifest(args.manifest)
    if args.check:
        for case in manifest.cases:
            manifest.verify(case)
        print(f"Verified {len(manifest.cases)} prepared review cases; no game launched.")
    else:
        run_ui(manifest)


if __name__ == "__main__":
    main()
