#!/bin/sh
# Creates the tiny demo project the recordings act on. The chart and the spec
# already exist, so the scripted reply only points at them; nothing is faked later.
set -eu
demo="${1:?usage: seed.sh path/to/demo-repo}"
mkdir -p "$demo/src" "$demo/build" "$demo/docs"
cd "$demo"
[ -d .git ] || git init -q

cat > src/chart.py <<'PY'
import json, sys

def read_points(path):
    with open(path) as f:
        data = json.load(f)
    return [(row["t"], row["ms"]) for row in data]

if __name__ == "__main__":
    print(read_points(sys.argv[1]))
PY
cat > src/test_chart.py <<'PY'
from chart import read_points

def test_empty_input():
    assert read_points("build/log.json") == []
PY
cat > build/log.json <<'JSON'
[]
JSON
cat > docs/links.md <<'MD'
# Link rules

Paths open in the file manager, web links in the browser, code stays inert.
MD
# A real bar chart (latency per run, from build/log.json-like data), drawn with
# plain zlib: no third-party deps, matches the terminal palette.
python3 - <<'PY'
import struct, zlib
values = [412, 388, 330, 295, 260, 224, 198, 172]
w, h, pad = 640, 160, 18
bg = (29, 30, 41)
card = (35, 37, 51)
border = (54, 58, 79)
grid = (45, 48, 66)
bar_hi = (175, 135, 255)
bar_lo = (128, 96, 210)
accent = (104, 211, 145)
px = [[bg] * w for _ in range(h)]
for y in range(2, h - 2):
    for x in range(2, w - 2):
        px[y][x] = border if (y in (2, h - 3) or x in (2, w - 3)) else card
for gy in (38, 74, 110):
    for x in range(pad, w - pad):
        if x % 4 != 0:
            px[gy][x] = grid
slot = (w - 2 * pad) / len(values)
top = max(values)
for i, v in enumerate(values):
    x0 = int(pad + i * slot + slot * 0.22)
    x1 = int(pad + (i + 1) * slot - slot * 0.22)
    y0 = h - pad - int((h - 2 * pad - 10) * v / top)
    is_last = i == len(values) - 1
    for y in range(y0, h - pad):
        color = accent if is_last else (bar_hi if y < y0 + 4 else bar_lo)
        for x in range(x0, x1):
            px[y][x] = color
for x in range(pad, w - pad):
    px[h - pad][x] = border
rows = b"".join(b"\x00" + bytes(c for p_ in row for c in p_) for row in px)
def chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
open("chart-640.png", "wb").write(
    b"\x89PNG\r\n\x1a\n"
    + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    + chunk(b"IDAT", zlib.compress(rows))
    + chunk(b"IEND", b""))
PY
git add -A
git -c user.name=demo -c user.email=demo@local -c commit.gpgsign=false commit -qm "demo project"
