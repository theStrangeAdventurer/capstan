#!/usr/bin/env python3
"""Renders a recorded demo log into an MP4: pyte for cells, PIL for pixels,
kitty graphics composited back on top.

Usage: render_demo.py <log> <out.mp4> [fps]
"""
import base64
import io
import re
import subprocess
import sys
import tempfile
import os

import pyte
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dec_filter import DecFilter
from PIL import Image, ImageDraw, ImageFont

CELL_W, CELL_H = 18, 36
FPS = int(sys.argv[3]) if len(sys.argv) > 3 else 30

# --- load the recording -------------------------------------------------------
events = []
with open(sys.argv[1]) as f:
    for line in f:
        t, hexdata = line.split("\t")
        events.append((float(t), bytes.fromhex(hexdata.strip())))
total = max(t for t, _ in events) + 0.5

# --- kitty image timeline, parsed once over the concatenated stream -----------
KITTY_START = re.compile(
    rb"\x1b7\x1b\[(\d+);(\d+)H\x1b_Ga=T,f=100,c=(\d+),r=(\d+),q=2,m=(\d);([A-Za-z0-9+/=]*)")
KITTY_CONT = re.compile(rb"\x1b_Gm=(\d);([A-Za-z0-9+/=]*)")
KITTY_CLEAR = re.compile(b"\x1b_Ga=d,d=A,q=2;\x1b\\\\")

def build_image_timeline(events):
    """One pass over the concatenated stream; chunk borders cannot split a match
    because the stream is contiguous. Each timeline entry carries the time of the
    chunk that completed the match."""
    data = b"".join(chunk for _, chunk in events)
    spans, pos = [], 0
    for t, chunk in events:
        spans.append((pos, pos + len(chunk), t))
        pos += len(chunk)

    def time_of(match_end):
        for a, b, t in spans:
            if a < match_end <= b:
                return t
        return 0.0

    timeline, pending, pos = [], None, 0
    while pos < len(data):
        clear = KITTY_CLEAR.search(data, pos)
        start = KITTY_START.search(data, pos)
        cont = KITTY_CONT.search(data, pos)
        nxt = min((m for m in (clear, start, cont) if m), key=lambda m: m.start(), default=None)
        if nxt is None:
            break
        if nxt is clear:
            timeline.append((time_of(nxt.end()), "clear", None))
        elif nxt is start:
            row, col, cols, rows, more, payload = nxt.groups()
            if int(more):
                pending = {"row": int(row), "col": int(col), "cols": int(cols),
                           "rows": int(rows), "payload": payload}
            else:
                png = base64.b64decode(payload + b"=" * (-len(payload) % 4))
                timeline.append((time_of(nxt.end()), "place",
                                 {"row": int(row), "col": int(col), "cols": int(cols),
                                  "rows": int(rows), "png": png}))
        elif pending is not None:
            more, payload = nxt.groups()
            pending["payload"] += payload
            if not int(more):
                png = base64.b64decode(pending["payload"] + b"=" * (-len(pending["payload"]) % 4))
                timeline.append((time_of(nxt.end()), "place",
                                 {"row": pending["row"], "col": pending["col"],
                                  "cols": pending["cols"], "rows": pending["rows"],
                                  "png": png}))
                pending = None
        pos = nxt.end()
    return timeline

IMAGE_TIMELINE = build_image_timeline(events)

def images_at(seconds):
    images = []
    for t, kind, item in IMAGE_TIMELINE:
        if t > seconds:
            break
        if kind == "clear":
            images.clear()
        else:
            images.append(item)
    return images

# --- pyte replay --------------------------------------------------------------
screen = pyte.Screen(110, 34)
stream = pyte.ByteStream(screen)
filt = DecFilter()

def frame_at(seconds):
    for t, chunk in events:
        if t <= seconds:
            try:
                stream.feed(filt.feed(chunk))
            except Exception:
                pass
        else:
            break
    return screen

# --- painting -----------------------------------------------------------------
# The terminal's own face (CaskaydiaCove Nerd Font Mono, the WezTerm config). At
# 30 px its advance is exactly CELL_W, so glyphs line up with the cell grid.
FONT_PATH = os.path.expanduser("~/Library/Fonts/CaskaydiaCoveNerdFontMono-Regular.ttf")
font = ImageFont.truetype(FONT_PATH, 30)
def hex_color(name, fallback):
    # pyte already normalises 256-color indices to hex strings.
    if not name or name == "default":
        return fallback
    return name if name.startswith("#") else fallback

def dim(hexcolor):
    r, g, b = int(hexcolor[1:3], 16), int(hexcolor[3:5], 16), int(hexcolor[5:7], 16)
    return f"#{r // 2:02x}{g // 2:02x}{b // 2:02x}"

def render(seconds, out_path):
    frame_at(seconds)
    img = Image.new("RGB", (110 * CELL_W, 34 * CELL_H), "#12161c")
    draw = ImageDraw.Draw(img)
    for y in range(34):
        for x in range(110):
            cell = screen.buffer[y][x]
            ch = cell.data
            if not ch or ch == " ":
                continue
            fg = hex_color(cell.fg, "#d5dae1")
            bg = hex_color(cell.bg, None)
            if cell.reverse:
                fg, bg = bg or "#d5dae1", fg
            if cell.bold:
                fg = "#ffffff"
            if bg:
                draw.rectangle([x * CELL_W, y * CELL_H, (x + 1) * CELL_W - 1,
                                (y + 1) * CELL_H - 1], fill=bg)
            draw.text((x * CELL_W + 3, y * CELL_H + 4), ch, font=font, fill=fg)
            if cell.underscore:
                draw.line([x * CELL_W, (y + 1) * CELL_H - 3,
                           (x + 1) * CELL_W - 1, (y + 1) * CELL_H - 3], fill=fg, width=2)
    for placement in images_at(seconds):
        picture = Image.open(io.BytesIO(placement["png"])).convert("RGBA")
        picture = picture.resize((placement["cols"] * CELL_W,
                                  placement["rows"] * CELL_H))
        img.paste(picture, ((placement["col"] - 1) * CELL_W,
                            (placement["row"] - 1) * CELL_H), picture)
    img.save(out_path)

# --- frames to mp4 ------------------------------------------------------------
work = tempfile.mkdtemp(prefix="demo-frames-")
step = 1.0 / FPS
count = int(total * FPS)
for i in range(count):
    render(i * step, f"{work}/f{i:05d}.png")
    if i % 60 == 0:
        print(f"{i}/{count}", flush=True)
subprocess.run(["ffmpeg", "-y", "-loglevel", "error", "-framerate", str(FPS),
                "-i", f"{work}/f%05d.png", "-pix_fmt", "yuv420p", sys.argv[2]],
               check=True)
print("wrote", sys.argv[2])
