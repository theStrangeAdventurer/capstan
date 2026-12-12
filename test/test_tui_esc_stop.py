#!/usr/bin/env python3
"""Esc-in-flight regression for the real binary: run after building.

The main input loop is blocked while a tool runs, so only tui_pump_blocking()
sees Esc. This drives the real TUI over a PTY and asserts the running command
group dies, the editor survives, and the next submission still runs (a stale
stop request must not leak into the following turn).
No provider, network or inherited credentials: the run never reaches a model.
"""
import fcntl
import os
from pathlib import Path
import pty
import re
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time

ANSI = re.compile(rb"\x1b(?:\[[0-?]*[ -/]*[@-~]|\][^\x07]*\x07|[()][A-Z0-9]|[=>])")


def run(binary):
    binary = Path(binary).resolve()
    with tempfile.TemporaryDirectory(prefix="tui-esc-", dir="/tmp") as tmp:
        root = Path(tmp).resolve()
        home = root / "home"
        config = home / ".config/capstan"
        (config / "plugins").mkdir(parents=True)
        (home / ".local/state").mkdir(parents=True)
        # A provider is required to boot the TUI; the checked paths never use it.
        (config / "config.lua").write_text(
            'return {provider = "fixture", providers = {fixture = {model = "fixture",'
            ' context_limit = 4096, models = {{id = "fixture", context_limit = 4096}}}}}\n'
        )
        env = {
            "HOME": str(home),
            "TERM": "xterm-256color",
            "PATH": os.defpath,
            "LANG": "en_US.UTF-8",
            "XDG_CONFIG_HOME": str(home / ".config"),
            "XDG_STATE_HOME": str(home / ".local/state"),
        }
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 110, 0, 0))
        proc = subprocess.Popen(
            [str(binary), "--no-mcp", "--no-wiki", "--workdir", str(root),
             "--workspace", str(root)],
            stdin=slave, stdout=slave, stderr=slave, cwd=root, env=env,
            start_new_session=True)
        os.close(slave)
        screen = bytearray()

        def pump(timeout):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                if select.select([master], [], [], 0.02)[0]:
                    try:
                        screen.extend(os.read(master, 65536))
                    except OSError:
                        return
                else:
                    time.sleep(0.005)

        def plain():
            return ANSI.sub(b"", bytes(screen)).decode("utf-8", "replace")

        def until(predicate, label, timeout=15):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                if select.select([master], [], [], 0.02)[0]:
                    try:
                        screen.extend(os.read(master, 65536))
                    except OSError:
                        pass
                if predicate():
                    return True
                if proc.poll() is not None:
                    raise AssertionError(
                        f"capstan exited during {label}: {proc.returncode}\n{plain()[-2000:]}")
            raise AssertionError(f"timeout: {label}\n{plain()[-2000:]}")

        def alive(pid):
            try:
                os.kill(pid, 0)
                return True
            except ProcessLookupError:
                return False

        def send(text):
            os.write(master, text.encode())

        try:
            until(lambda: "Shift+Tab" in plain(), "startup", timeout=25)
            send(" /shell echo $$ > esc.pid; sleep 30\r")
            pid_file = root / "esc.pid"

            def shell_pid():
                try:
                    text = pid_file.read_text().strip()
                except FileNotFoundError:
                    return None
                return int(text) if text.isdigit() else None

            until(lambda: shell_pid() is not None, "command started")
            pid = shell_pid()
            assert alive(pid), "shell never started"

            send("\x1b")
            until(lambda: not alive(pid), "Esc killed the running process group", timeout=8)
            assert proc.poll() is None, "Esc must not exit the editor"

            # The following submission must run: a stale stop request would kill it.
            send(" /shell echo done > second.marker\r")
            marker = root / "second.marker"
            until(lambda: marker.exists() and marker.read_text().strip() == "done",
                  "next submission runs after Esc", timeout=10)
            assert proc.poll() is None, "editor exited after the second command"
        finally:
            os.close(master)
            try:
                proc.send_signal(signal.SIGKILL)
            except ProcessLookupError:
                pass
            proc.wait(timeout=10)


if __name__ == "__main__":
    run(sys.argv[1] if len(sys.argv) > 1 else "build/capstan")
    print("tui esc stop: passed")
