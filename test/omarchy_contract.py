#!/usr/bin/env python3
# Omarchy's shell and scripts call owe with these exact commands, options and
# sockets. Renaming or reshaping one breaks the desktop, not this repository,
# so each check runs the call the way Omarchy makes it.
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from daemon import MOCK, call, check

owed, owe = (Path(arg).resolve() for arg in sys.argv[1:3])


def until(condition, message, detail=lambda: "", seconds=6):
    deadline = time.monotonic() + seconds
    while not condition():
        check(time.monotonic() < deadline, message, detail())
        time.sleep(0.01)


class Session:
    """owed as its unit starts it, with a shell that answers at once."""

    def __init__(self, directory, prepare):
        self.root = Path(directory)
        shutil.copy2(owed, self.root / "owed")
        for path, text in ((self.root / "owe-render", MOCK),
                           (self.root / "bin/omarchy-shell",
                            '#!/bin/sh\necho "$*" >>"$XDG_RUNTIME_DIR/shell.log"\n')):
            path.parent.mkdir(exist_ok=True)
            path.write_text(text)
            path.chmod(0o755)
        for name in ("still.png", "other.png", "video.mp4", "intro.mp4"):
            (self.root / name).write_bytes(name.encode())
        (self.root / "omarchy/current").mkdir(parents=True)
        self.select("still.png")
        self.env = dict(os.environ, DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={self.root}/no-system-bus",
                        OWE_DRM_DPMS="0", PATH=f"{self.root}/bin:{os.environ['PATH']}")
        for name in ("RUNTIME_DIR", "STATE_HOME", "CONFIG_HOME", "CACHE_HOME"):
            self.env[f"XDG_{name}"] = str(self.root)
        self.env.pop("HYPRLAND_INSTANCE_SIGNATURE", None)
        self.env.pop("OMARCHY_PATH", None)
        self.socket = self.root / "owe/owed.sock"
        with (self.root / "daemon.log").open("w") as log:
            self.process = subprocess.Popen(
                [str(self.root / "owed"), "--prepare-intro", str(self.root / prepare) if prepare else ""],
                env=self.env, stdout=log, stderr=log)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.process.terminate()
        self.process.wait(timeout=10)

    def select(self, name):
        link = self.root / "next"
        link.symlink_to(self.root / name)
        link.rename(self.root / "omarchy/current/background")

    def cli(self, *args):
        return subprocess.run([str(owe), *args], env=self.env, capture_output=True, text=True, timeout=12)

    def send_and_leave(self, line):
        """One line from a client that hangs up without reading the answer."""
        with socket.socket(socket.AF_UNIX) as client:
            client.connect(str(self.socket))
            client.sendall(line)

    def lines(self, name):
        path = self.root / name
        return path.read_text().splitlines() if path.exists() else []

    def sent(self, command):
        return [entry for entry in map(json.loads, self.lines("commands.jsonl")) if entry["cmd"] == command]

    def log(self):
        return (self.root / "daemon.log").read_text()

    def engine(self, name):
        def drawn():
            try:
                return call(self.socket, "status")["engine"] == name
            except (FileNotFoundError, ConnectionRefusedError):
                return False  # owed is still starting
        until(drawn, f"the {name} draws the background", self.log)


with tempfile.TemporaryDirectory(prefix="owe-contract-") as directory, Session(directory, "intro.mp4") as session:
    # omarchy-theme-bg-boot-intro polls status until owed answers, then plays
    # the prepared login intro held on its first frame.
    until(lambda: session.cli("status").returncode == 0, "owe status succeeds once owed is up", session.log)
    clip = str(session.root / "intro.mp4")
    intro = subprocess.Popen([str(owe), "intro", "--start", "first-frame", "--hold", "--print-shown", clip],
                             env=session.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        # The shell reveals the login on this line, so it has to come while the clip is held.
        check(intro.stdout.readline() == "shown\n", "a held login intro prints shown", session.log())
        check(session.sent("intro-hold") and not session.sent("intro-start"), "the held intro does not play yet")
        check(json.loads(session.cli("status").stdout)["intro"] is True, "status reports a running intro as true")
        # The shell's socket writes one line and disconnects.
        session.send_and_leave(b'{"cmd":"intro-play"}\n')
        until(lambda: session.sent("intro-start"), "intro-play from a client that hung up starts the intro", session.log)
        # owed gives up on a held clip after a while and plays it anyway.
        check("intro held too long" not in session.log(), "intro-play started the clip, not the hold's timeout")
        out, err = intro.communicate(timeout=12)
        check(intro.returncode == 0 and out == "", "owe intro returns 0 at the end of the clip", out + err)
    finally:
        intro.kill()
        intro.wait()
    session.engine("shell")
    check(session.lines("shell.log") == ["background setSuspended true", "background setSuspended false"],
          "the shell hides its background for the intro and shows it after", str(session.lines("shell.log")))
    print("login intro: ok")

with tempfile.TemporaryDirectory(prefix="owe-contract-") as directory, Session(directory, "") as session:
    session.engine("shell")
    check(json.loads(session.cli("status").stdout)["intro"] is False, "status reports no intro as false")

    # A theme switch warms the renderer and decodes the clip while the shell
    # keeps the background, then repoints the background and plays it.
    calls = session.lines("shell.log")
    result = session.cli("warm")
    check(result.returncode == 0, "owe warm succeeds behind a still", result.stdout + result.stderr)
    result = session.cli("intro-prepare", str(session.root / "intro.mp4"))
    check(result.returncode == 0, "owe intro-prepare succeeds behind a still", result.stdout + result.stderr)
    check([load.get("prepare") for load in session.sent("load")] == [True], "the clip is prepared, not shown",
          str(session.sent("load")))
    check(session.lines("shell.log") == calls, "preparing leaves the shell's background alone")
    session.select("other.png")
    result = session.cli("intro", "--start", "first-frame", "--refresh", str(session.root / "intro.mp4"))
    check(result.returncode == 0, "owe intro --refresh plays to the end", result.stdout + result.stderr + session.log())
    check([finish.get("path") for finish in session.sent("intro-finish")] == [str(session.root / "other.png")],
          "the intro ends on the background selected just before it", str(session.sent("intro-finish")))
    session.engine("shell")
    print("theme intro: ok")

    # The shell polls render-status, and reads these fields and the exit code.
    result = session.cli("render-status")
    status = json.loads(result.stdout)
    check(result.returncode == 0 and status["kind"] == "still" and status["ready"] is True,
          "render-status describes a still the shell draws", result.stdout)
    session.select("video.mp4")
    session.engine("renderer")
    status = json.loads(session.cli("render-status").stdout)
    check(status["kind"] == "video" and status["ready"] is True and "has_transition" in status,
          "render-status passes on the renderer's own fields", str(status))

    # A failed snapshot has to fail the command: the caller then skips its cover.
    snapshot = {"cmd": "snapshot", "path": str(session.root / "frame.ppm")}
    result = session.cli("render", json.dumps(snapshot))
    check(result.returncode == 0 and session.sent("snapshot") == [snapshot],
          "owe render passes the snapshot request on unchanged", result.stdout + result.stderr)
    result = session.cli("render", json.dumps({"cmd": "load", "kind": "video", "path": "reject.mp4"}))
    check(result.returncode != 0, "owe render fails when the renderer refuses", result.stdout)
    print("render-status and snapshot: ok")

    # The background loops switch writes this file, then asks owed to read it.
    for mode in ("off", "on"):
        (session.root / "owe/loops.toml").write_text(f'[loops]\nmode = "{mode}"\n')
        result = session.cli("reload-config")
        check(result.returncode == 0, "owe reload-config succeeds", result.stdout + result.stderr)
        check(call(session.socket, "config")["loops_mode"] == mode, f"owe reload-config turns loops {mode}")
    (session.root / "owe/loops.toml").unlink()
    result = session.cli("reload-config")
    check(result.returncode == 0 and call(session.socket, "config")["loops_mode"] == "auto",
          "owe reload-config without loops.toml goes back to auto", result.stdout + result.stderr)
    print("background loops: ok")

# With owed stopped, every call the shell makes has to fail rather than hang.
for args in (["status"], ["warm"], ["render-status"], ["render", '{"cmd":"status"}']):
    with tempfile.TemporaryDirectory(prefix="owe-contract-") as directory:
        result = subprocess.run([str(owe), *args], env=dict(os.environ, XDG_RUNTIME_DIR=directory),
                                capture_output=True, text=True, timeout=5)
        check(result.returncode != 0, f"owe {args[0]} fails without owed", result.stdout)
print("without owed: ok")
