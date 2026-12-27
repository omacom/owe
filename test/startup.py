import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from daemon import MOCK, call

binary = Path(sys.argv[1]).resolve()


def stage(directory, selected, shell):
    root = Path(directory)
    shutil.copy2(binary, root / 'owed')
    (root / 'owe-render').write_text(MOCK)
    (root / 'owe-render').chmod(0o755)
    current = root / 'omarchy/current'
    current.mkdir(parents=True)
    for name in ('still.png', 'other.png', 'video.mp4', 'intro.mp4'):
        (root / name).write_bytes(b'clip')
    (current / 'background').symlink_to(root / selected)
    (root / 'bin').mkdir()
    helper = root / 'bin/omarchy-shell'
    helper.write_text(shell)
    helper.chmod(0o755)
    env = os.environ.copy()
    env.update(XDG_RUNTIME_DIR=str(root), XDG_STATE_HOME=str(root), XDG_CONFIG_HOME=str(root), XDG_CACHE_HOME=str(root),
               DBUS_SYSTEM_BUS_ADDRESS=f'unix:path={root}/no-system-bus', OWE_DRM_DPMS='0', PATH=str(root / 'bin') + ':' + env['PATH'])
    env.pop('HYPRLAND_INSTANCE_SIGNATURE', None)
    env.pop('OMARCHY_PATH', None)
    return root, env


def wait(condition, seconds, message):
    deadline = time.monotonic() + seconds
    while not condition():
        assert time.monotonic() < deadline, message()
        time.sleep(.01)


# What happens after startup: nothing (the shell never asks for the intro),
# the shell asking for it, or a new still or a video chosen before it asks.
cases = [('still.png', 'intro.mp4', 'request'), ('still.png', 'intro.mp4', 'switch'), ('still.png', 'intro.mp4', 'video'),
         ('still.png', 'intro.mp4', 'unasked'),
         ('still.png', '', None), ('still.png', 'missing.mp4', None), ('video.mp4', 'intro.mp4', None)]
for selected, intro, then in cases:
    with tempfile.TemporaryDirectory(prefix='owe-start-') as directory:
        # A shell that is still starting: it takes each request and answers only once released.
        root, env = stage(directory, selected,
                          '#!/bin/bash\necho "$*" >>"$XDG_RUNTIME_DIR/shell.log"\ntouch "$XDG_RUNTIME_DIR/handoff"\n'
                          'while [[ ! -e $XDG_RUNTIME_DIR/release ]]; do sleep 0.01; done\n')
        current = root / 'omarchy/current'
        log_path = root / 'daemon.log'
        commands = root / 'commands.jsonl'
        shell_log = root / 'shell.log'
        if then == 'request':
            (root / 'intro@32x9.mp4').write_bytes(b'wide')
        if intro == 'missing.mp4':
            (root / 'missing@32x9.mp4').write_bytes(b'wide')

        def sent():
            return [json.loads(line) for line in commands.read_text().splitlines()] if commands.exists() else []

        def shell_calls():
            return shell_log.read_text().splitlines() if shell_log.exists() else []

        with log_path.open('w') as log:
            process = subprocess.Popen([str(root / 'owed'), '--prepare-intro', str(root / intro) if intro else ''], env=env, stdout=log, stderr=log)
            try:
                preparing = selected == 'still.png' and intro == 'intro.mp4'
                if preparing:
                    # The shell draws the still by itself at login. The daemon
                    # answers at once, without first asking the shell for it.
                    wait(lambda: (root / 'owe/owed.sock').exists(), 4, lambda: log_path.read_text())
                    status = call(root / 'owe/owed.sock', 'status')
                    assert status['status'] == 'ok' and status['engine'] == 'none', status
                    loads = [command for command in sent() if command['cmd'] == 'load']
                    assert len(loads) == 1 and loads[0].get('prepare') is True and loads[0].get('mute') is True, loads
                    assert not any(command['cmd'] == 'intro-start' for command in sent()), sent()
                    assert not shell_calls(), shell_calls()
                    if then == 'request':
                        assert Path(loads[0]['path']).samefile(root / intro), loads
                        assert Path(loads[0]['panorama']).samefile(root / 'intro@32x9.mp4'), loads
                        reply = call(root / 'owe/owed.sock', 'intro', path=str(root / intro), start='first-frame')
                        assert reply['status'] == 'ok', reply
                        # The shell's cover hides the login, so the shell lets go of its
                        # still first, is asked nothing else, and the clip starts after.
                        wait(lambda: (root / 'handoff').exists(), 4, lambda: log_path.read_text())
                        assert shell_calls() == ['background setSuspended true'], shell_calls()
                        # Whoever reveals the login waits for the clip's first frame on screen,
                        # which comes only once the shell has let go.
                        waiter = socket.socket(socket.AF_UNIX)
                        waiter.connect(str(root / 'owe/owed.sock'))
                        waiter.sendall(b'{"cmd":"intro-wait-shown"}\n')
                        waiter.settimeout(.2)
                        try:
                            early = waiter.recv(4096)
                        except socket.timeout:
                            early = b''
                        assert not early, early
                        assert not any(command['cmd'] == 'intro-start' for command in sent()), sent()
                        # A clip decoded offscreen is ready before it is on screen: only its
                        # first swap after the shell lets go reports it.
                        (root / 'no-swap').touch()
                        (root / 'release').touch()
                        wait(lambda: any(command['cmd'] == 'intro-start' for command in sent()), 4, lambda: log_path.read_text())
                        try:
                            early = waiter.recv(4096)
                        except socket.timeout:
                            early = b''
                        assert not early, early
                        (root / 'no-swap').unlink()
                        waiter.settimeout(4)
                        shown = json.loads(waiter.recv(4096))
                        waiter.close()
                        assert shown == {'status': 'ok', 'shown': True}, shown
                        # It resumes the prepared decoder rather than loading the clip again.
                        wait(lambda: any(command['cmd'] == 'intro-start' for command in sent()), 4, lambda: log_path.read_text())
                        assert not any(command.get('once') for command in sent()), sent()
                        wait(lambda: not call(root / 'owe/owed.sock', 'intro-status')['running'], 4, lambda: log_path.read_text())
                        assert call(root / 'owe/owed.sock', 'intro-status')['result'] == 'ok', log_path.read_text()
                        # The intro ends on the still, which goes back to the shell.
                        wait(lambda: call(root / 'owe/owed.sock', 'status')['engine'] == 'shell', 4, lambda: log_path.read_text())
                        assert shell_calls()[-1] == 'background setSuspended false', shell_calls()
                    elif then == 'switch':
                        (current / 'background').unlink()
                        (current / 'background').symlink_to(root / 'other.png')
                        wait(lambda: (root / 'handoff').exists(), 4, lambda: log_path.read_text())
                        assert shell_calls() == ['background setSuspended false'], shell_calls()
                        (root / 'release').touch()
                        wait(lambda: call(root / 'owe/owed.sock', 'status')['engine'] == 'shell', 4, lambda: log_path.read_text())
                        reply = call(root / 'owe/owed.sock', 'intro', path=str(root / intro), start='first-frame')
                        assert reply['status'] == 'ok', reply
                        assert any(command.get('once') for command in sent()), sent()
                        assert not any(command['cmd'] == 'intro-start' for command in sent()), sent()
                    elif then == 'video':
                        # A video still loads behind the shell's still and
                        # fades in from it, so the shell is handed the still first.
                        (current / 'background').unlink()
                        (current / 'background').symlink_to(root / 'video.mp4')
                        wait(lambda: (root / 'handoff').exists(), 4, lambda: log_path.read_text())
                        assert shell_calls() == ['background setSuspended false'], shell_calls()
                        (root / 'release').touch()
                        wait(lambda: call(root / 'owe/owed.sock', 'status')['engine'] == 'renderer', 4, lambda: log_path.read_text())
                        assert shell_calls() == ['background setSuspended false', 'background setSuspended true'], shell_calls()
                        video = [command for command in sent() if command.get('path') == str(root / 'video.mp4')]
                        assert len(video) == 1 and video[0].get('from') == str(root / 'still.png') and video[0].get('hold') is True, sent()
                    else:
                        # A login that never asks, such as a restart of this
                        # daemon in a running session, hands the still over.
                        time.sleep(12)
                        assert not shell_calls(), shell_calls()
                        wait(lambda: (root / 'handoff').exists(), 6, lambda: log_path.read_text())
                        assert shell_calls() == ['background setSuspended false'], shell_calls()
                        (root / 'release').touch()
                        wait(lambda: call(root / 'owe/owed.sock', 'status')['engine'] == 'shell', 4, lambda: log_path.read_text())
                else:
                    wait(lambda: (root / 'handoff').exists(), 4, lambda: log_path.read_text())
                    assert not [command for command in sent() if command['cmd'] == 'load'], sent()
                    (root / 'release').touch()
                    status = call(root / 'owe/owed.sock', 'status')
                    assert status['status'] == 'ok', status
                    if selected == 'still.png':
                        assert status['engine'] == 'shell', status
                print(f'startup with {selected}, intro {intro!r}, then {then}: ok')
            finally:
                (root / 'release').touch()
                process.terminate()
                process.wait(timeout=8)

# A staged theme may move or be copied before the shell asks for its intro.
# Only an unchanged pair can resume the prepared decoder.
with tempfile.TemporaryDirectory(prefix='owe-start-') as directory:
    root, env = stage(directory, 'still.png', '#!/bin/sh\nexit 0\n')
    sock = root / 'owe/owed.sock'
    commands = root / 'commands.jsonl'
    log_path = root / 'daemon.log'
    with log_path.open('w') as log:
        process = subprocess.Popen([str(root / 'owed')], env=env, stdout=log, stderr=log)
        try:
            wait(lambda: sock.exists(), 4, lambda: log_path.read_text())
            def intro_loads():
                return [cmd for cmd in map(json.loads, commands.read_text().splitlines()) if cmd['cmd'] == 'load']

            for case in ('rename', 'copy', 'different-copy', 'replace', 'edit', 'remove', 'add', 'fifo', 'reprepare'):
                staged = root / case / 'staged/intros'
                staged.mkdir(parents=True)
                clip = staged / 'blue "sky".mp4'
                wide = staged / 'blue "sky"@32x9.mp4'
                clip.write_bytes(b'clip')
                if case == 'fifo':
                    os.mkfifo(wide)
                elif case != 'add':
                    wide.write_bytes(b'wide')
                assert call(sock, 'intro-prepare', path=str(clip))['status'] == 'ok', log_path.read_text()
                loads = intro_loads()
                prepared = loads[-1]
                assert prepared.get('prepare') and prepared.get('mute'), prepared
                assert ('panorama' in prepared) == (case not in ('add', 'fifo')), prepared
                live = root / case / 'live/intros'
                if case in ('copy', 'different-copy', 'reprepare'):
                    shutil.copytree(staged, live)
                else:
                    staged.parent.rename(live.parent)
                clip = live / clip.name
                wide = live / wide.name
                pinned = {}
                for field, file in (('path', clip), ('panorama', wide)):
                    if field not in prepared:
                        continue
                    fd = Path(prepared[field])
                    assert fd.parent == Path(f'/proc/{process.pid}/fd'), prepared
                    assert fd.read_bytes() == file.read_bytes(), prepared
                    pinned[fd] = fd.stat()
                if case in ('different-copy', 'add', 'reprepare'):
                    wide.write_bytes(b'edit')
                elif case == 'replace':
                    (live / 'next').write_bytes(b'edit')
                    (live / 'next').replace(wide)
                elif case == 'edit':
                    before = wide.stat()
                    wide.write_bytes(b'edit')
                    os.utime(wide, ns=(before.st_atime_ns, before.st_mtime_ns + 1000000000))
                elif case == 'remove':
                    wide.unlink()

                if case == 'reprepare':
                    assert call(sock, 'intro-prepare', path=str(clip))['status'] == 'ok'
                    fresh = intro_loads()
                    assert len(fresh) == len(loads) + 1 and fresh[-1].get('prepare'), fresh
                    assert Path(fresh[-1]['panorama']).samefile(wide), fresh
                    loads = fresh
                reply = call(sock, 'intro', path=str(clip), start='first-frame')
                assert reply['status'] == 'ok', (case, reply)
                assert call(sock, 'intro-wait-shown').get('shown'), (case, log_path.read_text())
                latest = intro_loads()
                if case in ('rename', 'copy', 'fifo', 'reprepare'):
                    assert latest == loads, (case, latest)
                else:
                    direct = latest[-1]
                    assert len(latest) == len(loads) + 1 and direct.get('once') and direct['path'] == str(clip), (case, latest)
                    if case == 'remove':
                        assert 'panorama' not in direct, direct
                    else:
                        assert direct.get('panorama') == str(wide), (case, direct)
                for fd, saved in pinned.items():
                    try:
                        assert not os.path.samestat(fd.stat(), saved), (case, fd)
                    except FileNotFoundError:
                        pass
                assert call(sock, 'intro-stop')['status'] == 'ok'
        finally:
            process.terminate()
            process.wait(timeout=8)

# At login owed can start before the shell answers: first the shell is not
# running, then it is busy loading and calls time out after they went out. The
# still waits for the shell, which takes it as soon as it answers. Suspending
# the shell for a renderer fallback would land late and hide the wallpaper
# until the next retry. The busy shell fails both commands of one handoff, so
# the still must also wait through a failure of a shell that is up.
with tempfile.TemporaryDirectory(prefix='owe-start-') as directory:
    root, env = stage(directory, 'still.png', '''#!/bin/bash
echo "$*" >> "$XDG_RUNTIME_DIR/shell-calls"
if [[ ! -e $XDG_RUNTIME_DIR/shell-up ]]; then echo 'omarchy-shell is not running' >&2; exit 1; fi
echo "$*" >> "$XDG_RUNTIME_DIR/shell-busy"
if (( $(wc -l < "$XDG_RUNTIME_DIR/shell-busy") <= 2 )); then sleep 0.2; echo 'omarchy-shell is not responding' >&2; exit 1; fi
''')
    with (root / 'daemon.log').open('w') as log:
        process = subprocess.Popen([str(root / 'owed'), '--prepare-intro', ''], env=env, stdout=log, stderr=log)
        try:
            calls = root / 'shell-calls'
            deadline = time.monotonic() + 4
            while not calls.exists():
                assert process.poll() is None and time.monotonic() < deadline, (root / 'daemon.log').read_text()
                time.sleep(.01)
            time.sleep(1.5)
            (root / 'shell-up').touch()
            deadline = time.monotonic() + 6
            while call(root / 'owe/owed.sock', 'status').get('engine') != 'shell':
                assert process.poll() is None and time.monotonic() < deadline, (root / 'daemon.log').read_text()
                time.sleep(.1)
            sent = calls.read_text().splitlines()
            busy = (root / 'shell-busy').read_text().splitlines()
            assert len(busy) >= 3 and busy[-1] == 'background setSuspended false', busy
            assert 'background setSuspended true' not in sent, sent
            assert 'shell setPluginEnabled omarchy.background false' not in sent, sent
            print('a still waits for a starting shell instead of suspending it')
        finally:
            process.terminate()
            process.wait(timeout=8)

# The same login race with a video background: the renderer is ready, but the
# shell that has to let go of the background is not up yet. owed asks again
# about every second while the shell starts, instead of leaving the screen
# black until the 30 s retry.
with tempfile.TemporaryDirectory(prefix='owe-start-') as directory:
    root, env = stage(directory, 'video.mp4', '''#!/bin/bash
echo "$*" >> "$XDG_RUNTIME_DIR/shell-calls"
if [[ ! -e $XDG_RUNTIME_DIR/shell-up ]]; then echo 'omarchy-shell is not running' >&2; exit 1; fi
''')
    with (root / 'daemon.log').open('w') as log:
        process = subprocess.Popen([str(root / 'owed'), '--prepare-intro', ''], env=env, stdout=log, stderr=log)
        try:
            calls = root / 'shell-calls'
            deadline = time.monotonic() + 4
            while not calls.exists():
                assert process.poll() is None and time.monotonic() < deadline, (root / 'daemon.log').read_text()
                time.sleep(.01)
            time.sleep(1.5)
            (root / 'shell-up').touch()
            deadline = time.monotonic() + 4
            while call(root / 'owe/owed.sock', 'status').get('engine') != 'renderer':
                assert process.poll() is None and time.monotonic() < deadline, (root / 'daemon.log').read_text()
                time.sleep(.1)
            sent = calls.read_text().splitlines()
            assert len(sent) >= 2 and sent[-1] == 'background setSuspended true', sent
            print('a video takes over as soon as a starting shell answers')
        finally:
            process.terminate()
            process.wait(timeout=8)

# If setPluginEnabled replies "unknown" (with exit 0) while the shell's plugin
# scan is still running after a prepared intro, owed must not treat it as
# accepted; it retries during startup until the shell answers "ok".
with tempfile.TemporaryDirectory(prefix='owe-start-') as directory:
    root, env = stage(directory, 'still.png', '''#!/bin/bash
echo "$*" >> "$XDG_RUNTIME_DIR/shell-calls"
case "$*" in
  "background setSuspended "*)
    echo 'Target not found.' >&2
    exit 1
    ;;
  "shell setPluginEnabled omarchy.background false")
    echo disabled > "$XDG_RUNTIME_DIR/bg-plugin"
    echo ok
    exit 0
    ;;
  "shell setPluginEnabled omarchy.background true")
    n=0
    [[ -f $XDG_RUNTIME_DIR/enable-tries ]] && n=$(<"$XDG_RUNTIME_DIR/enable-tries")
    n=$((n + 1))
    echo "$n" > "$XDG_RUNTIME_DIR/enable-tries"
    if (( n <= 2 )); then
      echo unknown
      exit 0
    fi
    echo enabled > "$XDG_RUNTIME_DIR/bg-plugin"
    echo ok
    exit 0
    ;;
esac
exit 1
''')
    with (root / 'daemon.log').open('w') as log:
        process = subprocess.Popen([str(root / 'owed'), '--prepare-intro', str(root / 'intro.mp4')], env=env, stdout=log, stderr=log)
        try:
            wait(lambda: (root / 'owe/owed.sock').exists(), 4, lambda: (root / 'daemon.log').read_text())
            reply = call(root / 'owe/owed.sock', 'intro', path=str(root / 'intro.mp4'), start='first-frame')
            assert reply['status'] == 'ok', reply
            wait(lambda: (root / 'bg-plugin').exists(), 4, lambda: (root / 'daemon.log').read_text())
            assert (root / 'bg-plugin').read_text().strip() == 'disabled'
            wait(lambda: not call(root / 'owe/owed.sock', 'intro-status')['running'], 4, lambda: (root / 'daemon.log').read_text())
            wait(lambda: call(root / 'owe/owed.sock', 'status').get('engine') == 'shell', 8, lambda: (root / 'daemon.log').read_text())
            assert (root / 'bg-plugin').read_text().strip() == 'enabled', (root / 'daemon.log').read_text()
            assert int((root / 'enable-tries').read_text().strip()) >= 3, (root / 'shell-calls').read_text()
            print('a boot intro retries setPluginEnabled after unknown until ok')
        finally:
            process.terminate()
            process.wait(timeout=8)
