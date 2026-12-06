#!/usr/bin/env python3
"""Records a keyless Capstan demo run through a PTY, one timestamped line per chunk.

Usage: record.py <scenario> <out-log>
  scenario: transcript | links
  env CAPSTAN_DEMO_REPO: demo project (default: <tmp>/capstan-demo-repo, created by seed.sh)

Timing is event-driven: the script waits for named output (the prompt, the reply,
the picture placement); SETTLE_S is only a short bounded pause after such an event. The log is "seconds<TAB>hex" per PTY chunk; render.py replays it.
"""
import fcntl
import os
import pty
import select
import shutil
import signal
import struct
import subprocess
import sys
import termios
import time

SETTLE_S = 1.5        # bounded pause after an event so the frame is drawn
INTRO_S = 4.2        # START_SCREEN_INTRO_MS (4000) plus a margin for the first repaint
ROWS, COLS = 34, 110

here = os.path.dirname(os.path.abspath(__file__))
root = os.path.abspath(os.path.join(here, "..", "..", ".."))
scenario, out_path = sys.argv[1], sys.argv[2]
demo_repo = os.environ.get("CAPSTAN_DEMO_REPO",
                           os.path.join(os.environ.get("TMPDIR", "/tmp"), "capstan-demo-repo"))

master, slave = pty.openpty()
fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))
env = {"PATH": os.defpath, "LANG": "en_US.UTF-8", "TERM": "xterm-256color",
       "CAPSTAN_TERMINAL_IMAGES": "on", "CAPSTAN_DEMO_REPO": demo_repo,
       "CAPSTAN_DEMO_SCENARIO": scenario}
proc = subprocess.Popen([os.path.join(here, "run.sh")], stdin=slave, stdout=slave,
                        stderr=slave, env=env, cwd=demo_repo, start_new_session=True)
os.close(slave)

log = open(out_path, "w")
start = time.monotonic()
buffer = bytearray()
last_output = time.monotonic()


def record(chunk):
    log.write(f"{time.monotonic() - start:.4f}\t{chunk.hex()}\n")
    log.flush()


def drain(sec=0.03):
    """Read whatever the PTY has; returns the number of bytes read."""
    global last_output
    if not select.select([master], [], [], sec)[0]:
        return 0
    try:
        chunk = os.read(master, 1 << 16)
    except OSError:
        return 0
    record(chunk)
    buffer.extend(chunk)
    last_output = time.monotonic()
    return len(chunk)


def send(data):
    raw = data.encode() if isinstance(data, str) else data
    os.write(master, raw)
    record(raw)


def wait_for(needle, timeout=20):
    """Block until the byte string appears in the output (event, not a sleep)."""
    needle = needle.encode() if isinstance(needle, str) else needle
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        drain()
        if needle in buffer:
            return
    raise SystemExit(f"timeout waiting for {needle!r}")


def settle(seconds=SETTLE_S):
    """Let the UI run for `seconds` of wall time, draining output. Capstan keeps
    repainting its status animation while idle, so the screen is never silent;
    the wait is therefore bounded by time, and every step before it waits for
    a named event (see wait_for)."""
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        drain()


def wheel(up):
    code = 64 if up else 65
    send(b"\x1b[M" + bytes((32 + code, 32 + 50, 32 + 12)))


try:
    wait_for("Type a message to begin")
    # The start animation runs START_SCREEN_INTRO_MS (4000 ms) from first paint;
    # the prompt is visible before it ends, so wait for the whole intro to finish.
    settle(INTRO_S)
    if scenario == "transcript":
        send("make a chart from build/log.json\r")
        wait_for("Here is the chart")
        wait_for(b"a=T,f=100")        # the picture placement reached the stream
        settle()
        wheel(up=True)
        settle()
        wheel(up=False)
        settle()
    elif scenario == "links":
        send("point me to the link spec and the docs page\r")
        wait_for("github.com")
        settle()
        wheel(up=True)
        settle()
    else:
        raise SystemExit(f"unknown scenario {scenario!r}")
finally:
    log.close()
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    proc.wait(timeout=3)
    os.close(master)
    shutil.rmtree(os.path.join(root, "tmp", "demo-vt"), ignore_errors=True)
