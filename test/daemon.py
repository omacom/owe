#!/usr/bin/env python3
# The daemon must keep pause policy in control of the renderer after a load
# fails: the renderer keeps the previous media, so pause still has to reach it.
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

MOCK = """#!/usr/bin/env python3
import json
import os
import socket
import time
import sys
from pathlib import Path

root = Path(os.environ["XDG_RUNTIME_DIR"])
path = Path(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[1] == "--socket" else root / "owe/render.sock"
slow_start = root / "slow-start"
if slow_start.exists():
    delay = float(slow_start.read_text())
    slow_start.unlink()
    time.sleep(delay)
path.parent.mkdir(parents=True, exist_ok=True)
path.unlink(missing_ok=True)
server = socket.socket(socket.AF_UNIX)
server.bind(str(path))
server.listen()
log = (root / "commands.jsonl").open("a")
state = {"status": "ok", "paused": False, "path": "", "kind": "", "outputs": 1,
         "ready": False, "error": "", "has_transition": False,
         "transition_busy": False, "transition_done": False, "presented": 0}
if os.environ.get("OWE_MOCK_MAX_WIDTH") and os.environ.get("OWE_MOCK_MAX_HEIGHT"):
    state["max_width"] = int(os.environ["OWE_MOCK_MAX_WIDTH"])
    state["max_height"] = int(os.environ["OWE_MOCK_MAX_HEIGHT"])
# Whether the surface has something to show, and so swaps a frame at every status;
# a no-swap file holds its frames back, as a failing swap would.
showing = False
pending = None
intro_end = None
transition_end = None
while True:
    client, _ = server.accept()
    with client:
        data = b""
        while not data.endswith(b"\\n"):
            chunk = client.recv(65536)
            if not chunk:
                break
            data += chunk
        if not data:
            continue
        request = json.loads(data)
        log.write(json.dumps(request) + "\\n")
        log.flush()
        command = request["cmd"]
        reply = {"status": "ok"}
        crash = False
        if command == "load":
            showing = not request.get("prepare")
            if request.get("once"):
                state["presented"] = 0
            intro_end = time.monotonic() + 0.3 if request.get("once") else None
            state["eof"] = False
            state.update(has_transition=bool(request.get("from")), transition_busy=False,
                         transition_done=False)
            # A file that kills the decoder: the load is accepted, then the
            # renderer dies before it is ready. The second time it dies before
            # it answers the load at all.
            crash = "crash" in request["path"]
            if crash and (root / "commands.jsonl").read_text().count("crash.mp4") == 2:
                os._exit(1)
            if "reject" in request["path"]:
                reply = {"status": "error", "message": "rejected"}
            elif "slow" in request["path"]:
                if request.get("async"):
                    pending = (time.monotonic() + 7, request["path"], request["kind"])
                else:
                    time.sleep(7)
                    state.update(path=request["path"], kind=request["kind"], ready=True)
            else:
                pending = None
                state.update(path=request["path"], kind=request["kind"], error="")
                if "bad" in request["path"]:
                    state["error"] = "decode failed"
                    state["ready"] = False
                else:
                    state["ready"] = request["kind"] == "video"
        elif command == "pause":
            state["paused"] = True
        elif command == "resume":
            state["paused"] = False
        elif command == "cancel-load":
            pending = None
        elif command == "intro-show":
            pass
        elif command == "park":
            pending = intro_end = transition_end = None
            state.update(path="", kind="", ready=False, paused=False, has_transition=False)
        elif command == "intro-start":
            showing = True
            state["presented"] = 0
            state["paused"] = False
            intro_end = time.monotonic() + 0.3
        elif command == "intro-hold":
            showing = True
            state["presented"] = 0
        elif command == "intro-finish":
            state.update(has_transition=True, transition_busy=False, transition_done=False)
            transition_end = time.monotonic() + 0.3
        elif command == "status":
            # Playback that fails long after it started.
            if (root / "lose-video").exists():
                (root / "lose-video").unlink()
                state.update(ready=False, error="decode failed")
            if showing and not (root / "no-swap").exists():
                state["presented"] += 1
            if intro_end and time.monotonic() >= intro_end:
                state["eof"] = True
            if transition_end and time.monotonic() >= transition_end:
                state["transition_done"] = True
            if pending and time.monotonic() >= pending[0]:
                state.update(path=pending[1], kind=pending[2], ready=True)
                pending = None
            reply = dict(state)
            if pending:
                reply["ready"] = False
        try:
            client.sendall(json.dumps(reply).encode() + b"\\n")
        except BrokenPipeError:
            pass
        if crash:
            os._exit(1)
"""


def call(socket_path, command, **fields):
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(10)
        client.connect(str(socket_path))
        client.sendall(json.dumps(dict(cmd=command, **fields)).encode() + b"\n")
        data = b""
        while not data.endswith(b"\n"):
            chunk = client.recv(65536)
            if not chunk:
                raise RuntimeError(f"{command}: daemon closed the connection")
            data += chunk
        return json.loads(data)


def check(condition, message, detail=""):
    if not condition:
        print(f"FAIL: {message} {detail}".rstrip(), file=sys.stderr)
        sys.exit(1)


class Hyprland:
    def __init__(self, root):
        directory = root / "hypr/test"
        directory.mkdir(parents=True)
        self.events = socket.socket(socket.AF_UNIX)
        self.events.bind(str(directory / ".socket2.sock"))
        self.events.listen()
        self.events.settimeout(10)
        self.commands = socket.socket(socket.AF_UNIX)
        self.commands.bind(str(directory / ".socket.sock"))
        self.commands.listen()
        self.commands.settimeout(0.1)
        self.stopped = threading.Event()
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def serve(self):
        while not self.stopped.is_set():
            try:
                client, _ = self.commands.accept()
            except socket.timeout:
                continue
            with client:
                client.settimeout(1)
                request = client.recv(4096)
                client.sendall(b'{"int":1}' if request.startswith(b"j/getoption") else b"[]")

    def close(self):
        self.stopped.set()
        self.thread.join(timeout=2)
        self.commands.close()
        self.events.close()


def main():
    owed = Path(sys.argv[1]).resolve()
    owe = Path(sys.argv[2]).resolve()
    check(owed.exists(), "owed binary exists", str(owed))
    with tempfile.TemporaryDirectory(prefix="owe-daemon-") as directory:
        root = Path(directory)
        shutil.copy2(owed, root / "owed")
        mock = root / "owe-render"
        mock.write_text(MOCK)
        mock.chmod(0o755)
        current = root / "omarchy/current"
        current.mkdir(parents=True)
        (root / "good.mp4").write_bytes(b"test")
        (root / "reject.mp4").write_bytes(b"not a video")
        (root / "bad.mp4").write_bytes(b"test")
        (root / "crash.mp4").write_bytes(b"test")
        (root / "still.png").write_bytes(b"test")
        (root / "slow.png").write_bytes(b"test")
        (current / "background").symlink_to(root / "good.mp4")
        bin_dir = root / "bin"
        bin_dir.mkdir()
        shell_stub = bin_dir / "omarchy-shell"
        shell_stub.write_text(
            "#!/bin/sh\nprintf '%s timeout=%s\\n' \"$*\" \"$OMARCHY_SHELL_IPC_TIMEOUT\" >>\"$OWE_TEST_SHELL_LOG\"\n"
            "if [ -e \"$XDG_RUNTIME_DIR/suspend-fail\" ] && { [ \"$4\" = false ] || { [ \"$2\" = setSuspended ] && [ \"$3\" = true ]; }; }; then exit 1; fi\n"
            "if [ -e \"$OWE_TEST_SHELL_FAIL\" ] && { [ \"$4\" = true ] || { [ \"$2\" = setSuspended ] && [ \"$3\" = false ]; }; }; then exit 1; fi\n"
            "exit 0\n")
        shell_stub.chmod(0o755)
        shell_log = root / "shell.log"
        env = os.environ.copy()
        env.update(XDG_RUNTIME_DIR=str(root), XDG_CONFIG_HOME=str(root),
                   XDG_STATE_HOME=str(root), XDG_CACHE_HOME=str(root),
                   DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={root}/no-system-bus", OWE_DRM_DPMS="0")
        env["OWE_TEST_SHELL_LOG"] = str(shell_log)
        env["OWE_TEST_SHELL_FAIL"] = str(root / "shell-fail")
        env["PATH"] = f"{bin_dir}:{env.get('PATH', '')}"
        env["HYPRLAND_INSTANCE_SIGNATURE"] = "test"
        hypr = Hyprland(root)
        daemon_socket = root / "custom/control.sock"
        render_socket = root / "custom/render.sock"
        cli = [str(owe), "--socket", str(daemon_socket)]
        with (root / "daemon.log").open("w") as log:
            daemon = subprocess.Popen([str(root / "owed"), "--socket", str(daemon_socket)],
                                      env=env, stdout=log, stderr=log)
            events = None
            try:
                events, _ = hypr.events.accept()
                def suspended_calls():
                    return shell_log.read_text().count("background setSuspended true")

                def wait_suspended(count):
                    deadline = time.monotonic() + 8
                    while time.monotonic() < deadline:
                        if shell_log.exists() and suspended_calls() >= count:
                            return
                        time.sleep(0.02)
                    check(False, "restarted shell is suspended again", shell_log.read_text())

                deadline = time.monotonic() + 10
                while not render_socket.exists():
                    if daemon.poll() is not None or time.monotonic() > deadline:
                        print((root / "daemon.log").read_text(), file=sys.stderr)
                        check(False, "renderer socket appeared")
                    time.sleep(0.05)
                deadline = time.monotonic() + 10
                loaded = False
                commands_path = root / "commands.jsonl"
                while time.monotonic() < deadline:
                    lines = commands_path.read_text().splitlines() if commands_path.exists() else []
                    if any(json.loads(line).get("cmd") == "load" for line in lines):
                        loaded = True
                        break
                    time.sleep(0.05)
                check(loaded, "daemon loaded the initial video")
                disable = False
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    text = shell_log.read_text() if shell_log.exists() else ""
                    if "setSuspended true" in text:
                        disable = True
                        break
                    time.sleep(0.1)
                check(disable, "daemon disabled the shell background for the video")
                check("setSuspended true timeout=4s" in text,
                      "the shell gets longer than omarchy-shell's default to answer", text)
                before_restart = suspended_calls()
                commands_before_restart = commands_path.read_text().splitlines()
                events.sendall(b"openlayer>>unrelated\nopenlayer>>omarchy-background-extra\n")
                time.sleep(0.1)
                check(suspended_calls() == before_restart, "unrelated layers leave the shell alone")
                events.sendall(b"openlayer>>omarchy-back")
                time.sleep(0.05)
                events.sendall(b"ground\n")
                wait_suspended(before_restart + 1)
                before_repeat = suspended_calls()
                events.sendall(b"openlayer>>omarchy-background\n")
                wait_suspended(before_repeat + 1)
                (root / "suspend-fail").touch()
                before_failure = suspended_calls()
                events.sendall(b"openlayer>>omarchy-background\n")
                wait_suspended(before_failure + 1)
                # The replacement may draw its layer before its IPC is ready.
                # A failed call must be retried even without another event.
                deadline = time.monotonic() + 5
                while "shell background disable failed" not in (root / "daemon.log").read_text():
                    check(time.monotonic() < deadline, "the shell failure reached the daemon")
                    time.sleep(0.02)
                (root / "suspend-fail").unlink()
                wait_suspended(before_failure + 2)
                new_commands = [json.loads(line) for line in commands_path.read_text().splitlines()
                                [len(commands_before_restart):]]
                check(not any(command["cmd"] in ("load", "fade") for command in new_commands),
                      "shell restart does not reload the video or resend its fade", json.dumps(new_commands))
                result = subprocess.run(cli + ["status"], env=env, capture_output=True, text=True, timeout=5)
                check(result.returncode == 0 and json.loads(result.stdout)["status"] == "ok",
                      "the CLI reaches a custom daemon socket", result.stderr)
                check(json.loads(result.stdout)["drm_dpms"] is False,
                      "the daemon reports the DRM diagnostic override")
                result = subprocess.run(cli + ["render", '{"cmd":"status"}'], env=env,
                                        capture_output=True, text=True, timeout=5)
                check(result.returncode == 0 and json.loads(result.stdout)["path"].endswith("good.mp4"),
                      "the CLI finds the renderer beside the custom daemon socket", result.stderr)

                check(call(daemon_socket, "set", path=str(root / "reject.mp4"))["status"] == "ok",
                      "daemon accepts a video the renderer rejects")
                time.sleep(0.3)
                check(call(daemon_socket, "pause")["status"] == "ok", "pause command accepted")
                time.sleep(0.3)
                renderer = call(render_socket, "status")
                status = call(daemon_socket, "status")
                check(status["paused"] is True, "daemon reports paused")
                check(status["manual_pause"] is True, "daemon reports manual pause")
                check(renderer["paused"] is True, "pause reached the renderer after a failed load",
                      json.dumps({"renderer": renderer, "daemon": status}))
                check(renderer["kind"] == "video", "renderer kept the previous video")

                check(call(daemon_socket, "idle-pause")["status"] == "ok", "idle pause accepted")
                time.sleep(0.2)
                check(call(daemon_socket, "idle-resume")["status"] == "ok", "idle resume accepted")
                time.sleep(0.3)
                status = call(daemon_socket, "status")
                check(status["idle_pause"] is False and status["manual_pause"] is True,
                      "idle resume keeps the manual pause", json.dumps(status))
                renderer = call(render_socket, "status")
                check(renderer["paused"] is True, "renderer stays paused after idle resume")

                check(call(daemon_socket, "set", path=str(root / "bad.mp4"))["status"] == "ok",
                      "daemon accepts a video that fails to decode")
                recovered = False
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    lines = commands_path.read_text().splitlines()
                    loads = [json.loads(line).get("path", "") for line in lines
                             if json.loads(line).get("cmd") == "load"]
                    if len(loads) >= 2 and loads[-1].endswith("good.mp4"):
                        recovered = True
                        break
                    time.sleep(0.1)
                check(recovered, "daemon recovered to the last good video")
                status = {}
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    status = call(daemon_socket, "status")
                    if status["media_ready"] and status["loaded_path"].endswith("good.mp4"):
                        break
                    time.sleep(0.1)
                check(status["failed_path"].endswith("bad.mp4"), "failed path reported",
                      json.dumps(status))
                check(status["media_ready"] is True and status["loaded_path"].endswith("good.mp4"),
                      "last good media is loaded and ready", json.dumps(status))

                # A video that kills the renderer each time it loads is given
                # up on after a few restarts, and the last good video comes back.
                def loads_of(name):
                    requests = map(json.loads, commands_path.read_text().splitlines())
                    return [request["path"] for request in requests
                            if request["cmd"] == "load" and request["path"].endswith(name)]
                good_loads = len(loads_of("/good.mp4"))
                check(call(daemon_socket, "set", path=str(root / "crash.mp4"))["status"] == "ok",
                      "daemon accepts a video that crashes the renderer")
                # The renderer after the second death misses the start wait,
                # and that death must count all the same.
                deadline = time.monotonic() + 10
                while time.monotonic() < deadline and len(loads_of("/crash.mp4")) < 2:
                    time.sleep(0.05)
                (root / "slow-start").write_text("8")
                deadline = time.monotonic() + 30
                while time.monotonic() < deadline:
                    status = call(daemon_socket, "status")
                    if (status["failed_path"].endswith("crash.mp4") and status["media_ready"] and
                            status["loaded_path"].endswith("good.mp4")):
                        break
                    time.sleep(0.2)
                check(status["failed_path"].endswith("crash.mp4"),
                      "a video that keeps crashing the renderer is reported failed", json.dumps(status))
                check(status["media_ready"] and status["loaded_path"].endswith("good.mp4") and
                      len(loads_of("/good.mp4")) > good_loads,
                      "the daemon goes back to the last good video after the crashes", json.dumps(status))
                crashes = len(loads_of("/crash.mp4"))
                # A restart comes two seconds after a death, so this would see another load.
                time.sleep(3)
                check(len(loads_of("/crash.mp4")) == crashes == 3,
                      "the crashing video is not loaded again", f"{len(loads_of('/crash.mp4'))} loads")

                (root / "shell-fail").touch()
                # A still with a theme loop beside it plays the loop in its place.
                (root / "backgrounds/loops").mkdir(parents=True)
                (root / "backgrounds/road.png").write_bytes(b"test")
                (root / "backgrounds/loops/road.mp4").write_bytes(b"test")
                check(call(daemon_socket, "set", path=str(root / "backgrounds/road.png"))["status"] == "ok",
                      "daemon accepts a still with a theme loop")
                looped = False
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    loads = [json.loads(line).get("path", "") for line in commands_path.read_text().splitlines()
                             if json.loads(line).get("cmd") == "load"]
                    if loads and loads[-1].endswith("backgrounds/loops/road.mp4"):
                        looped = True
                        break
                    time.sleep(0.1)
                check(looped, "a still with a theme loop plays the loop")
                check(os.readlink(current / "background").endswith("backgrounds/road.png"),
                      "the background link keeps naming the still")
                check(call(daemon_socket, "config")["loops_mode"] == "auto",
                      "default loops_mode is auto")

                # [loops] mode = "off" in loops.toml (even with no config.toml)
                # hands the loop back to its still, and mode = "on" or removing
                # loops.toml brings it back on reload-config.
                loops_config = root / "owe/loops.toml"
                loops_config.parent.mkdir(parents=True, exist_ok=True)
                loops_config.write_text('[loops]\nmode = "off"\n')
                check(call(daemon_socket, "reload-config")["status"] == "ok",
                      "daemon reloads loops mode off from loops.toml")
                check(call(daemon_socket, "config")["loops_mode"] == "off",
                      "config reports loops_mode off")
                still_restored = False
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    if call(daemon_socket, "status")["source_path"].endswith("backgrounds/road.png"):
                        still_restored = True
                        break
                    time.sleep(0.1)
                check(still_restored, "loops mode off gives way to the still")

                loops_config.write_text('[loops]\nmode = "on"\n')
                check(call(daemon_socket, "reload-config")["status"] == "ok",
                      "daemon reloads loops mode on")
                check(call(daemon_socket, "config")["loops_mode"] == "on",
                      "config reports loops_mode on")
                restarted_loop = False
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    if call(daemon_socket, "status")["source_path"].endswith("backgrounds/loops/road.mp4"):
                        restarted_loop = True
                        break
                    time.sleep(0.1)
                check(restarted_loop, "loops mode on resumes the theme loop")

                loops_config.unlink()
                check(call(daemon_socket, "reload-config")["status"] == "ok",
                      "daemon reloads after removing loops.toml")
                check(call(daemon_socket, "config")["loops_mode"] == "auto",
                      "removing loops.toml restores loops_mode auto")

                # An intro still plays from a still whose loop is playing, and
                # the loop comes back once the intro ends.
                result = subprocess.run(cli + ["intro", "good.mp4"], env=env, cwd=root,
                                        capture_output=True, text=True, timeout=15)
                check(result.returncode == 0, "a still with a theme loop still plays its intro", result.stderr)
                resumed = False
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    if call(daemon_socket, "status")["source_path"].endswith("backgrounds/loops/road.mp4"):
                        resumed = True
                        break
                    time.sleep(0.1)
                check(resumed, "the theme loop resumes after the intro")

                # The theme-set hook's refresh leaves a loop alone that already
                # plays, unless a theme put another file at the same path.
                def road_loads():
                    commands = map(json.loads, commands_path.read_text().splitlines())
                    return sum(1 for request in commands if request.get("cmd") == "load" and
                               request.get("path", "").endswith("loops/road.mp4"))

                def loop_ready(loads):
                    deadline = time.monotonic() + 8
                    while time.monotonic() < deadline:
                        status = call(daemon_socket, "status")
                        if (road_loads() == loads and status["media_ready"] and status["engine"] == "renderer" and
                                status["loaded_path"].endswith("loops/road.mp4")):
                            return True
                        time.sleep(0.05)
                    return False
                loads = road_loads()
                check(loop_ready(loads), "the theme loop plays")
                check(call(daemon_socket, "refresh")["status"] == "ok", "the daemon accepts a refresh during a loop")
                check(call(daemon_socket, "status")["source_path"].endswith("loops/road.mp4"),
                      "a refresh keeps an unchanged loop playing")
                for name in ("road.png", "loops/road.mp4"):
                    (root / "backgrounds/new").write_bytes(b"test")
                    (root / "backgrounds/new").rename(root / "backgrounds" / name)
                    check(call(daemon_socket, "refresh")["status"] == "ok", "the daemon accepts a refresh")
                    loads += 1
                    check(loop_ready(loads), f"a refresh reloads the loop after {name} was replaced",
                          f"{road_loads()} loads, expected {loads}")

                loop = root / "backgrounds/loops/road.mp4"
                previous = loop.stat()
                loop.write_bytes(b"edit")
                os.utime(loop, ns=(previous.st_atime_ns, previous.st_mtime_ns))
                check(call(daemon_socket, "refresh")["status"] == "ok", "the daemon accepts a refresh")
                loads += 1
                check(loop_ready(loads), "a refresh reloads an edited loop with its mtime preserved")

                check(call(render_socket, "load", path=str(loop.with_name("other.mp4")), kind="video")["status"] == "ok",
                      "the renderer accepts a different video")
                check(call(daemon_socket, "refresh")["status"] == "ok", "the daemon accepts a refresh")
                loads += 1
                check(loop_ready(loads), "a refresh restores the selected loop when the renderer reports another video")

                (root / "lose-video").touch()
                check(call(daemon_socket, "refresh")["status"] == "ok", "the daemon accepts a refresh")
                loads += 1
                check(loop_ready(loads), "a refresh reloads a loop whose playback failed after it started",
                      f"{road_loads()} loads, expected {loads}")

                # owe refresh rebuilds the source from the still during a loop.
                result = subprocess.run(cli + ["refresh"], env=env, capture_output=True, text=True, timeout=5)
                check(result.returncode == 0, "owe refresh succeeds during a loop", result.stderr)
                check(not call(daemon_socket, "status")["source_path"].endswith("loops/road.mp4"),
                      "owe refresh rebuilds the source from the still")
                status = call(daemon_socket, "status")
                check(status["source_path"], "a refresh during a loop keeps a source", json.dumps(status))
                resumed = False
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    if call(daemon_socket, "status")["source_path"].endswith("backgrounds/loops/road.mp4"):
                        resumed = True
                        break
                    time.sleep(0.1)
                check(resumed, "the theme loop comes back after a refresh")

                # A loop the renderer cannot play gives way to its own still.
                (root / "backgrounds/reject-road.png").write_bytes(b"test")
                (root / "backgrounds/loops/reject-road.mp4").write_bytes(b"not a video")
                check(call(daemon_socket, "set", path=str(root / "backgrounds/reject-road.png"))["status"] == "ok",
                      "daemon accepts a still with a broken theme loop")
                time.sleep(4)
                status = call(daemon_socket, "status")
                check(status["source_path"].endswith("backgrounds/reject-road.png"),
                      "a failed theme loop gives way to its still", json.dumps(status))

                # Choosing that still again tries its loop again.
                def loop_loads():
                    return sum(1 for line in commands_path.read_text().splitlines()
                               if json.loads(line).get("cmd") == "load" and
                               json.loads(line).get("path", "").endswith("loops/reject-road.mp4"))
                tries = loop_loads()
                check(call(daemon_socket, "set", path=str(root / "backgrounds/road.png"))["status"] == "ok",
                      "daemon accepts another still")
                time.sleep(0.5)
                check(call(daemon_socket, "set", path=str(root / "backgrounds/reject-road.png"))["status"] == "ok",
                      "daemon accepts the broken loop's still again")
                retried = False
                deadline = time.monotonic() + 6
                while time.monotonic() < deadline:
                    if loop_loads() > tries:
                        retried = True
                        break
                    time.sleep(0.1)
                check(retried, "choosing a still again retries its failed loop")

                check(call(daemon_socket, "set", path=str(root / "slow.png"))["status"] == "ok",
                      "daemon accepts a slow fallback still")
                deadline = time.monotonic() + 2
                while time.monotonic() < deadline:
                    start = time.monotonic()
                    status = call(daemon_socket, "status")
                    check(time.monotonic() - start < 0.5, "status stays responsive during still decode")
                    if status["loaded_path"].endswith("slow.png") and not status["media_ready"]:
                        break
                    time.sleep(0.05)
                check(status["loaded_path"].endswith("slow.png") and not status["media_ready"],
                      "the daemon waits for asynchronous still completion", json.dumps(status))
                start = time.monotonic()
                check(call(daemon_socket, "pause")["status"] == "ok", "pause accepted during still decode")
                check(time.monotonic() - start < 0.5, "pause does not wait for still decode")
                deadline = time.monotonic() + 9
                while time.monotonic() < deadline:
                    status = call(daemon_socket, "status")
                    if status["media_ready"]:
                        break
                    time.sleep(0.1)
                check(not status["failed_path"] and status["loaded_path"].endswith("slow.png") and status["media_ready"],
                      "a still can complete after the old five-second IPC timeout", json.dumps(status))
                (root / "shell-fail").unlink()
                # A new still selection must retry the shell after the earlier failure.

                check(call(daemon_socket, "set", path=str(root / "still.png"))["status"] == "ok",
                      "daemon accepts a still")
                enabled = False
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    text = shell_log.read_text() if shell_log.exists() else ""
                    if "setSuspended false" in text:
                        enabled = True
                        break
                    time.sleep(0.1)
                check(enabled, "daemon handed a still back to the shell")
                status = {}
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    status = call(daemon_socket, "status")
                    if status["engine"] == "shell":
                        break
                    time.sleep(0.1)
                check(status["engine"] == "shell", "daemon reports the shell engine",
                      json.dumps(status))
                before_still = suspended_calls()
                events.sendall(b"openlayer>>omarchy-background\n")
                time.sleep(0.1)
                check(suspended_calls() == before_still, "a shell-owned still is never suspended")
                renderer_parked = False
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    try:
                        renderer = call(render_socket, "status")
                        if not renderer["path"] and not renderer["kind"]:
                            renderer_parked = True
                            break
                    except (ConnectionRefusedError, FileNotFoundError, OSError):
                        renderer_parked = True
                        break
                    time.sleep(0.1)
                check(renderer_parked, "renderer releases its media while the shell draws the still")

                # A video that fails while it loads behind the shell's still
                # leaves the shell with the still, and the daemon goes quiet:
                # it neither starts another renderer for it nor keeps waking.
                check(call(daemon_socket, "set", path=str(root / "bad.mp4"))["status"] == "ok",
                      "daemon accepts a video that fails behind the shell's still")
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    status = call(daemon_socket, "status")
                    if status["failed_path"].endswith("bad.mp4"):
                        break
                    time.sleep(0.1)
                check(status["failed_path"].endswith("bad.mp4") and status["engine"] == "shell",
                      "a video that fails behind the still leaves the shell engine", json.dumps(status))
                time.sleep(0.5)

                def wakeups():
                    fields = dict(line.split(":", 1) for line in
                                  Path(f"/proc/{daemon.pid}/status").read_text().splitlines())
                    return (int(fields["voluntary_ctxt_switches"]) +
                            int(fields["nonvoluntary_ctxt_switches"]))
                before = wakeups()
                time.sleep(1)
                woken = wakeups() - before
                check(woken < 50, "the daemon stays idle after a video fails behind the still",
                      f"{woken} wakeups in one second")

                check(call(daemon_socket, "set", path=str(root / "still.png"))["status"] == "ok",
                      "daemon accepts the still again")
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    status = call(daemon_socket, "status")
                    if status["source_path"].endswith("still.png") and status["engine"] == "shell":
                        break
                    time.sleep(0.1)
                check(status["engine"] == "shell", "the shell keeps the still", json.dumps(status))

                result = subprocess.run(cli + ["intro", "good.mp4"], env=env, cwd=root,
                                        capture_output=True, text=True, timeout=8)
                check(result.returncode == 0, "the CLI resolves relative intro paths and detects EOF", result.stderr)
                intro_commands = [json.loads(line) for line in commands_path.read_text().splitlines()]
                intro_load = next(command for command in reversed(intro_commands)
                                  if command.get("cmd") == "load" and command.get("once"))
                check(intro_load.get("from") == str(root / "still.png"),
                      "the intro prepares from the exact shell still", json.dumps(intro_load))
                check(any(command.get("cmd") == "intro-show" for command in intro_commands) and
                      any(command.get("cmd") == "intro-finish" and command.get("path") == str(root / "still.png")
                          for command in intro_commands),
                      "the daemon reveals the intro over its still and brackets both transitions",
                      json.dumps(intro_commands))

                # Omarchy's theme-set hook refreshes the background. While an
                # intro plays it names the intro's own still, so the intro
                # plays on to its end.
                intro = subprocess.Popen(cli + ["intro", "good.mp4"], env=env, cwd=root,
                                         stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline and not call(daemon_socket, "intro-status").get("running"):
                    time.sleep(0.02)
                check(call(daemon_socket, "refresh")["status"] == "ok", "the daemon accepts a refresh during an intro")
                check(intro.wait(timeout=8) == 0, "a refresh of the intro's own still leaves it playing",
                      intro.stderr.read())

                # A login starts its intro on a fresh renderer, after the
                # previous intro's renderer has handed the still back.
                renderer_parked = False
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    try:
                        renderer = call(render_socket, "status")
                        if not renderer["path"] and not renderer["kind"]:
                            renderer_parked = True
                            break
                    except (ConnectionRefusedError, FileNotFoundError, OSError):
                        renderer_parked = True
                        break
                    time.sleep(0.1)
                check(renderer_parked, "the intro's renderer releases its media after handing the still back")
                commands_before = len(commands_path.read_text().splitlines())
                result = subprocess.run(cli + ["intro", "--start", "first-frame", "good.mp4"], env=env, cwd=root,
                                        capture_output=True, text=True, timeout=8)
                check(result.returncode == 0, "an intro started on its first frame plays to its end", result.stderr)
                direct_commands = [json.loads(line) for line in
                                   commands_path.read_text().splitlines()[commands_before:]]
                direct_load = next((command for command in direct_commands
                                    if command.get("cmd") == "load" and command.get("once")), {})
                check(direct_load and "from" not in direct_load,
                      "an intro started on its first frame prepares no still", json.dumps(direct_commands))
                check(not any(command.get("cmd") == "intro-show" for command in direct_commands) and
                      any(command.get("cmd") == "intro-finish" and command.get("path") == str(root / "still.png")
                          for command in direct_commands),
                      "an intro started on its first frame starts on its video and still fades into the still",
                      json.dumps(direct_commands))
                # A launcher reveals the intro the moment its first frame is
                # on screen, and learns of a clip that never showed one.
                result = subprocess.run(cli + ["intro", "--start", "first-frame", "--print-shown", "good.mp4"], env=env,
                                        cwd=root, capture_output=True, text=True, timeout=8)
                check(result.returncode == 0 and result.stdout == "shown\n",
                      "an intro reports its first frame on screen, then plays to its end", result.stdout + result.stderr)
                result = subprocess.run(cli + ["intro", "--start", "first-frame", "--print-shown", "bad.mp4"], env=env,
                                        cwd=root, capture_output=True, text=True, timeout=8)
                check(result.returncode == 1 and result.stdout == "",
                      "an intro that fails to decode reports no first frame", result.stdout + result.stderr)
                reply = call(daemon_socket, "intro-wait-shown")
                check(reply.get("status") == "error", "waiting for the first frame of no intro answers at once",
                      json.dumps(reply))
                # A renderer restarted under an intro has none of it: whoever waits is told so.
                (root / "no-swap").touch()
                intro = subprocess.Popen(cli + ["intro", "--start", "first-frame", "--print-shown", "good.mp4"], env=env,
                                         cwd=root, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline and not call(daemon_socket, "intro-status").get("running"):
                    time.sleep(0.05)
                check(call(daemon_socket, "render-restart")["status"] == "ok", "the renderer restarts during an intro")
                (root / "no-swap").unlink()
                reply = call(daemon_socket, "intro-wait-shown")
                check(reply.get("status") == "error", "an intro whose renderer restarted is never reported shown",
                      json.dumps(reply))
                call(daemon_socket, "intro-stop")
                out, err = intro.communicate(timeout=10)
                check("shown" not in out, "the waiting launcher hears the intro was not shown", out + err)
                usage = "owe intro [--start still|first-frame] [--refresh] [--hold] [--print-shown] <video>"
                for args, case in ((["intro"], "without a video"),
                                   (["intro", "--start", "first-frame"], "without a video after --start"),
                                   (["intro", "--start"], "without a start value"),
                                   (["intro", "--start", "bogus", "good.mp4"], "with an unknown start value"),
                                   (["intro", "good.mp4", "--start", "first-frame"], "with --start after the video")):
                    result = subprocess.run(cli + args, env=env, cwd=root,
                                            capture_output=True, text=True, timeout=8)
                    check(result.returncode == 1 and usage in result.stderr,
                          "the CLI prints its usage for an intro " + case, result.stderr)
                reply = call(daemon_socket, "intro", path=str(root / "good.mp4"), start="bogus")
                check(reply.get("status") == "error" and "still or first-frame" in reply.get("message", ""),
                      "the daemon rejects an unknown intro start", json.dumps(reply))

                previous_loads = [json.loads(line) for line in commands_path.read_text().splitlines()
                                  if json.loads(line).get("cmd") == "load"]
                check(call(daemon_socket, "resume")["status"] == "ok", "resume command accepted")
                check(call(daemon_socket, "set", path=str(root / "good.mp4"))["status"] == "ok",
                      "daemon accepts a video after a shell still")
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    loads = [json.loads(line) for line in commands_path.read_text().splitlines()
                             if json.loads(line).get("cmd") == "load"]
                    if len(loads) > len(previous_loads):
                        break
                    time.sleep(0.05)
                check(len(loads) == len(previous_loads) + 1,
                      "still-to-video handoff sends one load", json.dumps(loads))
                check(loads[-1].get("from") == str(root / "still.png"),
                      "renderer receives the outgoing shell still", json.dumps(loads[-1]))
                check(loads[-1]["path"] == str(root / "good.mp4") and loads[-1]["kind"] == "video",
                      "transition loads the selected video", json.dumps(loads[-1]))
                check(not any(load["kind"] == "still" and load["path"].endswith("/still.png") for load in loads),
                      "the shell retains normal still wallpaper ownership")
                print("daemon still-to-video transition command passed")

                # A renderer that needs longer than the 7 second start wait
                # keeps running, and the daemon reloads the video on it.
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline and call(daemon_socket, "status")["engine"] != "renderer":
                    time.sleep(0.05)
                (root / "slow-start").write_text("8")
                reply = call(daemon_socket, "render-restart")
                check(reply.get("status") == "ok" and reply.get("starting") is True,
                      "a slow renderer restart reports that it still starts", json.dumps(reply))
                deadline = time.monotonic() + 10
                restarted = []
                while time.monotonic() < deadline and not restarted:
                    restarted = [json.loads(line) for line in commands_path.read_text().splitlines()
                                 if json.loads(line).get("cmd") == "load"][len(loads):]
                    time.sleep(0.1)
                check(restarted and restarted[0]["path"] == str(root / "good.mp4"),
                      "the daemon reloads the video on the slow renderer", json.dumps(restarted))
                check("socket never appeared" not in (root / "daemon.log").read_text(),
                      "the daemon does not stop the slow renderer")

                # Video downscaling end-to-end: oversized real video is downscaled
                # once into the cache under the configured cap, and increasing the
                # cap re-evaluates the original source and swaps back to it.
                big_mp4 = root / "big-loop.mp4"
                subprocess.run(
                    ["ffmpeg", "-y", "-v", "error", "-nostdin", "-f", "lavfi", "-i",
                     "testsrc2=size=1280x960:rate=24:duration=1", "-c:v", "libx264",
                     "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-threads", "1",
                     str(big_mp4)],
                    check=True, timeout=15,
                )
                cfg_dir = root / "owe"
                cfg_dir.mkdir(parents=True, exist_ok=True)
                cfg_path = cfg_dir / "config.toml"
                cfg_path.write_text("[transcode]\nvideo_downscale = true\nvideo_crf = 18\n"
                                    "video_max_width = 640\nvideo_max_height = 360\n")
                check(call(daemon_socket, "reload-config")["status"] == "ok",
                      "daemon reloads video downscale config")
                cfg = call(daemon_socket, "config")
                check(cfg.get("video_downscale") is True and cfg.get("video_crf") == 18 and
                      cfg.get("video_max_width") == 640 and cfg.get("video_max_height") == 360,
                      "config IPC exposes video downscale settings", json.dumps(cfg))
                check(call(daemon_socket, "set", path=str(big_mp4))["status"] == "ok",
                      "daemon accepts oversized video")
                deadline = time.monotonic() + 15
                cached_loaded = ""
                while time.monotonic() < deadline:
                    st = call(daemon_socket, "status")
                    lp = st.get("loaded_path", "")
                    if st.get("media_ready") and "/owe/gif/video-" in lp and lp.endswith(".mp4"):
                        cached_loaded = lp
                        break
                    time.sleep(0.1)
                check(bool(cached_loaded), "daemon downscaled oversized video into cache",
                      json.dumps(call(daemon_socket, "status")))
                check(call(daemon_socket, "status")["source_path"] == str(big_mp4),
                      "daemon keeps original video as source_path")
                probe = json.loads(subprocess.check_output(
                    ["ffprobe", "-v", "error", "-show_entries",
                     "stream=codec_name,pix_fmt,width,height,has_b_frames",
                     "-of", "json", cached_loaded], text=True, timeout=5))
                s0 = probe["streams"][0]
                check(s0["codec_name"] == "h264" and s0["pix_fmt"] == "yuv420p" and
                      s0["width"] == 640 and s0["height"] == 480 and s0["has_b_frames"] == 0,
                      "cached video has cover-cropped even H.264 0-B-frame dimensions",
                      json.dumps(s0))

                # Omarchy removes the old theme before it moves the link. The
                # video on screen outlives its source without a failed load.
                gone = big_mp4.rename(root / "gone.mp4")
                failures = (root / "daemon.log").read_text().count("using original")
                for command in ("pause", "resume"):
                    check(call(daemon_socket, command)["status"] == "ok", f"{command} works without the source")
                time.sleep(0.5)
                st = call(daemon_socket, "status")
                check(st["loaded_path"] == cached_loaded and st["media_ready"] and not st["failed_path"] and
                      (root / "daemon.log").read_text().count("using original") == failures,
                      "a removed source leaves its downscaled copy playing", json.dumps(st))
                gone.rename(big_mp4)

                # Copying the same video to a new path with new timestamps (as a
                # theme switch does) hits the existing downscaled cache entry.
                copied_mp4 = root / "big-copy.mp4"
                shutil.copyfile(big_mp4, copied_mp4)
                os.utime(copied_mp4, (1000, 1000))
                transcodes_before = (root / "daemon.log").read_text().count("video downscale check started")
                check(call(daemon_socket, "set", path=str(copied_mp4))["status"] == "ok",
                      "daemon accepts copied oversized video")
                deadline = time.monotonic() + 10
                copy_hit = False
                while time.monotonic() < deadline:
                    st = call(daemon_socket, "status")
                    if st.get("media_ready") and st.get("source_path") == str(copied_mp4) and \
                       st.get("loaded_path") == cached_loaded:
                        copy_hit = True
                        break
                    time.sleep(0.1)
                check(copy_hit and
                      (root / "daemon.log").read_text().count("video downscale check started") == transcodes_before,
                      "copied video hits existing downscaled cache without re-transcoding",
                      json.dumps(call(daemon_socket, "status")))
                check(call(daemon_socket, "set", path=str(big_mp4))["status"] == "ok",
                      "restore original oversized video before cap check")

                # Raising the cap past the source resolution swaps back to the original.
                cfg_path.write_text("[transcode]\nvideo_downscale = true\nvideo_crf = 18\n"
                                    "video_max_width = 1920\nvideo_max_height = 1080\n")
                check(call(daemon_socket, "reload-config")["status"] == "ok",
                      "daemon reloads larger video cap")
                deadline = time.monotonic() + 10
                swapped_orig = False
                while time.monotonic() < deadline:
                    st = call(daemon_socket, "status")
                    if st.get("media_ready") and st.get("loaded_path") == str(big_mp4):
                        swapped_orig = True
                        break
                    time.sleep(0.1)
                check(swapped_orig, "raising output cap re-evaluates and loads original video",
                      json.dumps(call(daemon_socket, "status")))

                # Lowering back to 640x360 hits the existing cache entry cleanly.
                cfg_path.write_text("[transcode]\nvideo_downscale = true\nvideo_crf = 18\n"
                                    "video_max_width = 640\nvideo_max_height = 360\n")
                check(call(daemon_socket, "reload-config")["status"] == "ok",
                      "daemon reloads smaller video cap")
                deadline = time.monotonic() + 10
                swapped_cache = False
                while time.monotonic() < deadline:
                    st = call(daemon_socket, "status")
                    if st.get("media_ready") and st.get("loaded_path") == cached_loaded:
                        swapped_cache = True
                        break
                    time.sleep(0.1)
                check(swapped_cache, "lowering output cap hits existing downscaled cache",
                      json.dumps(call(daemon_socket, "status")))
                print("daemon video downscale and cap reload checks passed")
            finally:
                daemon.send_signal(signal.SIGTERM)
                try:
                    daemon.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    daemon.kill()
                    daemon.wait()
                if events is not None:
                    events.close()
                hypr.close()

    # Without Hyprland and with default video_max_width/height = 0, owed must
    # query owe-render's output dimensions and downscale an oversized initial
    # video before ever sending a load for the full-resolution source.
    with tempfile.TemporaryDirectory(prefix="owe-daemon-nohypr-") as directory:
        root = Path(directory)
        shutil.copy2(owed, root / "owed")
        mock = root / "owe-render"
        mock.write_text(MOCK)
        mock.chmod(0o755)
        current = root / "omarchy/current"
        current.mkdir(parents=True)
        big_mp4 = root / "startup-big.mp4"
        subprocess.run(
            ["ffmpeg", "-y", "-v", "error", "-nostdin", "-f", "lavfi", "-i",
             "testsrc2=size=1280x960:rate=24:duration=1", "-c:v", "libx264",
             "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-threads", "1",
             str(big_mp4)],
            check=True, timeout=15,
        )
        (current / "background").symlink_to(big_mp4)
        bin_dir = root / "bin"
        bin_dir.mkdir()
        shell_stub = bin_dir / "omarchy-shell"
        shell_stub.write_text("#!/bin/sh\nexit 0\n")
        shell_stub.chmod(0o755)
        env = os.environ.copy()
        env.update(XDG_RUNTIME_DIR=str(root), XDG_CONFIG_HOME=str(root),
                   XDG_STATE_HOME=str(root), XDG_CACHE_HOME=str(root),
                   DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={root}/no-system-bus", OWE_DRM_DPMS="0",
                   OWE_MOCK_MAX_WIDTH="640", OWE_MOCK_MAX_HEIGHT="360",
                   PATH=f"{bin_dir}:{env.get('PATH', '')}")
        env.pop("HYPRLAND_INSTANCE_SIGNATURE", None)
        daemon_socket = root / "owe/owed.sock"
        commands_path = root / "commands.jsonl"
        with (root / "daemon.log").open("w") as log:
            daemon = subprocess.Popen([str(root / "owed"), "--socket", str(daemon_socket)],
                                      env=env, stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + 15
                cached_loaded = ""
                while time.monotonic() < deadline:
                    if daemon_socket.exists():
                        st = call(daemon_socket, "status")
                        lp = st.get("loaded_path", "")
                        if st.get("media_ready") and "/owe/gif/video-" in lp and lp.endswith(".mp4"):
                            cached_loaded = lp
                            break
                    time.sleep(0.1)
                check(bool(cached_loaded),
                      "startup without Hyprland downscales oversized video using renderer output size",
                      (root / "daemon.log").read_text())
                commands = [json.loads(line) for line in commands_path.read_text().splitlines()]
                loads = [c for c in commands if c.get("cmd") == "load"]
                check(len(loads) == 1 and loads[0].get("path") == cached_loaded,
                      "oversized startup video is never loaded at full size before downscaling",
                      json.dumps(commands))
                status_idx = next((i for i, c in enumerate(commands) if c.get("cmd") == "status"), -1)
                load_idx = next((i for i, c in enumerate(commands) if c.get("cmd") == "load"), -1)
                check(0 <= status_idx < load_idx,
                      "renderer status is queried before the first video load",
                      json.dumps(commands))
                probe = json.loads(subprocess.check_output(
                    ["ffprobe", "-v", "error", "-show_entries",
                     "stream=codec_name,pix_fmt,width,height,has_b_frames",
                     "-of", "json", cached_loaded], text=True, timeout=5))
                s0 = probe["streams"][0]
                check(s0["codec_name"] == "h264" and s0["pix_fmt"] == "yuv420p" and
                      s0["width"] == 640 and s0["height"] == 480 and s0["has_b_frames"] == 0,
                      "startup cached video matches renderer output cap", json.dumps(s0))
                print("daemon non-Hyprland startup downscale check passed")
            finally:
                daemon.send_signal(signal.SIGTERM)
                try:
                    daemon.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    daemon.kill()
                    daemon.wait()
    print("daemon pause after failed load passed")


if __name__ == "__main__":
    main()
