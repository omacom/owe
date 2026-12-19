"""Bounded shell handoff verification after renderer fallback (#71).

In fallback after the 20s startup renderer takeover, a returning shell A can
acknowledge `shell setPluginEnabled omarchy.background true` with `ok` and exit
before persisting. Shell B then starts with `enabled: false` and never receives
another daemon call if owed blindly parks and stops the renderer.

This regression verifies:
1. After 20s renderer fallback, lost shell A ack -> shell B `enabled: false` is
   detected before parking, re-enabled on shell B, verified via `enabled: true`
   (with bar-only `active: false`), parked only after recovery, with no
   recurring idle polling afterwards.
2. Ordinary successful handoffs via void `background setSuspended` perform no
   extra verification queries.
3. Permanently lost acks (even when `active: true` alongside `enabled: false`)
   stop boundedly without parking the renderer, revert to renderer fallback,
   and preserve opposite video ownership.
4. When `shell listPlugins` is unavailable, void exit-0 `background
   setSuspended false` verifies handoff cleanly.
"""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from daemon import MOCK, call

owed = Path(sys.argv[1]).resolve()

FAKE_SHELL = r"""#!/bin/bash
set -u
echo "$*" >>"$XDG_RUNTIME_DIR/shell.log"
mode=$(cat "$XDG_RUNTIME_DIR/shell-mode" 2>/dev/null || echo down)

case "$mode" in
  down)
    echo 'omarchy-shell is not running' >&2
    exit 1
    ;;
  shell-a)
    case "$*" in
      "background setSuspended "*)
        echo 'Target not found.' >&2
        exit 1
        ;;
      "shell listPlugins")
        printf '[{"id":"omarchy.bar","enabled":true,"active":true},{"id":"omarchy.background","name":"Background","kinds":["service"],"enabled":false,"active":false}]\n'
        exit 0
        ;;
      "shell setPluginEnabled omarchy.background true")
        # Shell A acknowledges with ok, then exits before persisting; shell B
        # takes over with omarchy.background still disabled.
        echo '{"cmd":"shell-a-ack"}' >>"$XDG_RUNTIME_DIR/commands.jsonl"
        echo shell-b >"$XDG_RUNTIME_DIR/shell-mode"
        echo ok
        exit 0
        ;;
      "shell setPluginEnabled omarchy.background false")
        echo ok
        exit 0
        ;;
    esac
    exit 1
    ;;
  shell-b)
    if [[ -e "$XDG_RUNTIME_DIR/bg-enabled" ]]; then
      case "$*" in
        "background setSuspended false"|"background setSuspended true")
          # Intentionally void (empty stdout, exit 0).
          exit 0
          ;;
        "shell listPlugins")
          printf '[{"id":"omarchy.bar","enabled":true,"active":true},{"id":"omarchy.background","name":"Background","kinds":["service"],"enabled":true,"active":false}]\n'
          exit 0
          ;;
      esac
    else
      case "$*" in
        "background setSuspended "*)
          echo 'Target not found.' >&2
          exit 1
          ;;
        "shell listPlugins")
          printf '[{"id":"omarchy.bar","enabled":true,"active":true},{"id":"omarchy.background","name":"Background","kinds":["service"],"enabled":false,"active":false}]\n'
          exit 0
          ;;
        "shell setPluginEnabled omarchy.background true")
          touch "$XDG_RUNTIME_DIR/bg-enabled"
          echo '{"cmd":"shell-b-enabled"}' >>"$XDG_RUNTIME_DIR/commands.jsonl"
          echo ok
          exit 0
          ;;
      esac
    fi
    exit 1
    ;;
  always-disabled)
    case "$*" in
      "background setSuspended "*)
        echo 'Target not found.' >&2
        exit 1
        ;;
      "shell listPlugins")
        # active:true must not be mistaken for enabled:true (active is bar-only).
        printf '[{"id":"omarchy.background","name":"Background","kinds":["service"],"enabled":false,"active":true}]\n'
        exit 0
        ;;
      "shell setPluginEnabled omarchy.background true")
        echo ok
        exit 0
        ;;
    esac
    exit 1
    ;;
  fail-enable)
    case "$*" in
      "background setSuspended true")
        exit 0
        ;;
      "background setSuspended false")
        echo 'Target not found.' >&2
        exit 1
        ;;
      "shell setPluginEnabled omarchy.background true")
        echo unknown
        exit 0
        ;;
      "shell listPlugins")
        printf '[{"id":"omarchy.background","enabled":false,"active":false}]\n'
        exit 0
        ;;
    esac
    exit 1
    ;;
  void-only)
    case "$*" in
      "shell listPlugins")
        echo 'Function not found.' >&2
        exit 1
        ;;
      "background setSuspended false"|"background setSuspended true")
        # Intentionally void (empty stdout, exit 0).
        exit 0
        ;;
    esac
    exit 1
    ;;
  healthy)
    case "$*" in
      "background setSuspended false"|"background setSuspended true")
        # Intentionally void (empty stdout, exit 0).
        exit 0
        ;;
      "shell listPlugins")
        printf '[{"id":"omarchy.background","name":"Background","kinds":["service"],"enabled":true,"active":false}]\n'
        exit 0
        ;;
    esac
    exit 1
    ;;
esac
exit 1
"""


def wait(condition, seconds):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if condition():
            return True
        time.sleep(0.05)
    return condition()


def fail(message, root):
    print(f"FAIL: {message}", file=sys.stderr)
    for name in ("daemon.log", "shell.log", "commands.jsonl"):
        path = root / name
        if path.exists():
            print(f"--- {name}\n{path.read_text()}", file=sys.stderr)
    sys.exit(1)


def stage(directory, initial_mode):
    root = Path(directory)
    shutil.copy2(owed, root / "owed")
    (root / "owe-render").write_text(MOCK)
    (root / "owe-render").chmod(0o755)
    current = root / "omarchy/current"
    current.mkdir(parents=True)
    for name in ("still.png", "video.mp4"):
        (root / name).write_bytes(b"clip")
    (current / "background").symlink_to(root / "still.png")
    (root / "bin").mkdir()
    (root / "bin/omarchy-shell").write_text(FAKE_SHELL)
    (root / "bin/omarchy-shell").chmod(0o755)
    (root / "shell-mode").write_text(initial_mode)
    env = os.environ.copy()
    env.update(
        XDG_RUNTIME_DIR=str(root),
        XDG_STATE_HOME=str(root),
        XDG_CONFIG_HOME=str(root),
        XDG_CACHE_HOME=str(root),
        DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={root}/no-system-bus",
        OWE_DRM_DPMS="0",
        PATH=str(root / "bin") + ":" + env["PATH"],
    )
    env.pop("HYPRLAND_INSTANCE_SIGNATURE", None)
    env.pop("OMARCHY_PATH", None)
    return root, env


def read_cmds(root, start=0):
    path = root / "commands.jsonl"
    if not path.exists():
        return []
    return [json.loads(line)["cmd"] for line in path.read_text().splitlines()[start:]]


def read_shell_calls(root, start=0):
    path = root / "shell.log"
    if not path.exists():
        return []
    return path.read_text().splitlines()[start:]


# Case 1: Exact #71 scenario — 20s startup fallback, returning shell A acks
# setPluginEnabled true with "ok" and exits before persisting, shell B starts
# with enabled:false and active:false, owed verifies before parking, recovers B,
# parks only after recovery, and stops polling once handed off.
with tempfile.TemporaryDirectory(prefix="owe-fallback-71-") as directory:
    root, env = stage(directory, "down")
    sock = root / "owe/owed.sock"
    with (root / "daemon.log").open("w") as log:
        process = subprocess.Popen([str(root / "owed")], env=env, stdout=log, stderr=log)
        try:
            if not wait(lambda: sock.exists(), 8):
                fail("daemon socket appeared", root)
            if not wait(
                lambda: call(sock, "status").get("engine") == "renderer"
                and call(sock, "status").get("loaded_path", "").endswith("still.png"),
                28,
            ):
                fail(f"renderer took over still after 20s startup wait; status={call(sock, 'status')}", root)

            cmds_before = len(read_cmds(root))
            (root / "shell-mode").write_text("shell-a")
            reply = call(sock, "refresh")
            if reply.get("status") != "ok":
                fail(f"refresh accepted: {reply}", root)

            if not wait(lambda: "park" in read_cmds(root, cmds_before), 15):
                fail(f"renderer parked after verifying shell B recovery; status={call(sock, 'status')}", root)

            sent = read_cmds(root, cmds_before)
            if "shell-a-ack" not in sent or "shell-b-enabled" not in sent:
                fail(f"expected shell A ack followed by shell B recovery; sent={sent}", root)
            if sent.index("shell-b-enabled") > sent.index("park"):
                fail(f"renderer parked before shell B enabled background; sent={sent}", root)
            if not (root / "bg-enabled").exists():
                fail("shell B background was enabled", root)
            status = call(sock, "status")
            if status.get("engine") != "shell":
                fail(f"daemon engine is shell after recovery; status={status}", root)

            # No recurring idle polling after handoff is verified and parked.
            calls_after_park = len(read_shell_calls(root))
            time.sleep(3.5)
            extra = read_shell_calls(root, calls_after_park)
            if extra:
                fail(f"unexpected idle shell polling after verified handoff: {extra}", root)
            print("ok: 20s fallback recovers lost shell A ack on shell B before parking with no idle polling")
        finally:
            process.terminate()
            try:
                process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                process.kill()


# Case 2: Ordinary handoffs stay verification-free, permanently lost acks
# (even with active:true) stop boundedly and revert without parking, opposite
# video ownership is preserved, and void setSuspended verifies when listPlugins
# is unavailable.
with tempfile.TemporaryDirectory(prefix="owe-fallback-bound-") as directory:
    root, env = stage(directory, "healthy")
    sock = root / "owe/owed.sock"
    with (root / "daemon.log").open("w") as log:
        process = subprocess.Popen([str(root / "owed")], env=env, stdout=log, stderr=log)
        try:
            if not wait(lambda: sock.exists() and call(sock, "status").get("engine") == "shell", 8):
                fail("healthy shell takes still at startup", root)
            time.sleep(2.5)
            if read_shell_calls(root) != ["background setSuspended false"]:
                fail(f"ordinary startup handoff must not run verification: {read_shell_calls(root)}", root)

            # Ordinary still -> video -> still handoff stays verification-free.
            if call(sock, "set", path=str(root / "video.mp4")).get("status") != "ok":
                fail("video accepted", root)
            if not wait(lambda: call(sock, "status").get("engine") == "renderer", 8):
                fail("renderer takes over for video", root)
            calls_before = len(read_shell_calls(root))
            cmds_before = len(read_cmds(root))
            if call(sock, "set", path=str(root / "still.png")).get("status") != "ok":
                fail("still accepted", root)
            if not wait(
                lambda: call(sock, "status").get("engine") == "shell"
                and "park" in read_cmds(root, cmds_before),
                8,
            ):
                fail("ordinary video-to-still handoff parks renderer", root)
            ordinary_calls = read_shell_calls(root, calls_before)
            if ordinary_calls != ["background setSuspended false"]:
                fail(f"ordinary video-to-still handoff made unexpected shell calls: {ordinary_calls}", root)

            # Trigger fast renderer fallback for a still.
            if call(sock, "set", path=str(root / "video.mp4")).get("status") != "ok":
                fail("video accepted before fallback", root)
            if not wait(lambda: call(sock, "status").get("engine") == "renderer", 8):
                fail("renderer owns video before fallback", root)
            (root / "shell-mode").write_text("fail-enable")
            if call(sock, "set", path=str(root / "still.png")).get("status") != "ok":
                fail("fallback still accepted", root)
            if not wait(
                lambda: call(sock, "status").get("engine") == "renderer"
                and call(sock, "status").get("loaded_path", "").endswith("still.png"),
                8,
            ):
                fail(f"renderer took over fallback still; status={call(sock, 'status')}", root)

            # Permanently lost ack with active:true / enabled:false must bound
            # verification, never park the renderer, and revert to renderer.
            (root / "shell-mode").write_text("always-disabled")
            cmds_before = len(read_cmds(root))
            calls_before = len(read_shell_calls(root))
            if call(sock, "refresh").get("status") != "ok":
                fail("refresh accepted for permanent lost ack", root)
            if not wait(lambda: "shell listPlugins" in read_shell_calls(root, calls_before), 8):
                fail("daemon verified handoff with listPlugins", root)
            if not wait(
                lambda: call(sock, "status").get("engine") == "renderer"
                and call(sock, "status").get("loaded_path", "").endswith("still.png"),
                18,
            ):
                fail(f"bounded verification reverted to renderer; status={call(sock, 'status')}", root)
            if "park" in read_cmds(root, cmds_before):
                fail(f"renderer must not park when verification fails: {read_cmds(root, cmds_before)}", root)
            if not call(sock, "status").get("render_alive"):
                fail("renderer stayed alive after failed verification revert", root)

            # Opposite video ownership after revert still suspends the shell.
            (root / "shell-mode").write_text("healthy")
            calls_before = len(read_shell_calls(root))
            if call(sock, "set", path=str(root / "video.mp4")).get("status") != "ok":
                fail("video accepted after fallback revert", root)
            if not wait(
                lambda: call(sock, "status").get("engine") == "renderer"
                and call(sock, "status").get("loaded_path", "").endswith("video.mp4"),
                8,
            ):
                fail(f"renderer took over video after revert; status={call(sock, 'status')}", root)
            if "background setSuspended true" not in read_shell_calls(root, calls_before):
                fail(
                    f"video after revert must suspend shell; calls={read_shell_calls(root, calls_before)}",
                    root,
                )

            # Fallback handoff verified via void setSuspended when listPlugins is missing.
            (root / "shell-mode").write_text("fail-enable")
            if call(sock, "set", path=str(root / "still.png")).get("status") != "ok":
                fail("still accepted for void-only fallback", root)
            if not wait(
                lambda: call(sock, "status").get("engine") == "renderer"
                and call(sock, "status").get("loaded_path", "").endswith("still.png"),
                8,
            ):
                fail("renderer took over still before void-only verify", root)
            (root / "shell-mode").write_text("void-only")
            cmds_before = len(read_cmds(root))
            if call(sock, "refresh").get("status") != "ok":
                fail("refresh accepted for void-only verify", root)
            if not wait(
                lambda: call(sock, "status").get("engine") == "shell"
                and "park" in read_cmds(root, cmds_before),
                8,
            ):
                fail(f"void setSuspended verified fallback handoff; status={call(sock, 'status')}", root)
            calls_after = len(read_shell_calls(root))
            time.sleep(3)
            if read_shell_calls(root, calls_after):
                fail(f"unexpected idle polling after void-only verify: {read_shell_calls(root, calls_after)}", root)
            print("ok: bounded failure revert, ordinary handoffs, video ownership, and void setSuspended verified")
        finally:
            process.terminate()
            try:
                process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                process.kill()
