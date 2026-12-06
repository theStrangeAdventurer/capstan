# Demo recordings

Keyless, offline recordings of the real Capstan binary for the promo in
`~/narnia/capstan-video`. Replies come from a scripted fixture provider
(`run.sh`), so no API key is needed or read.

## Files

- `seed.sh` — creates the demo project (`src/chart.py`, `chart-640.png`, `docs/links.md`).
- `run.sh` — launches `build/capstan` with an isolated `HOME` under `tmp/`,
  `CAPSTAN_WORKDIR` pointing at the demo project and the fixture plugin.
- `record.py` — drives the run through a PTY and writes a timestamped log
  (`seconds<TAB>hex` per chunk). Waits on named output, not fixed sleeps.
- `dec_filter.py` — translates DEC line-drawing (`ESC ( 0`) to Unicode box
  characters, and drops kitty APC blocks and X10 mouse reports before the screen
  emulator sees them.
- `render.py` — replays the log with `pyte`, composites kitty placements from
  the raw stream and writes an MP4 with `ffmpeg`.

## Recording

```sh
make                                                # builds build/capstan, the binary being filmed
export CAPSTAN_DEMO_REPO="$PWD/tmp/capstan-demo-repo"
docs/assets/demo/seed.sh "$CAPSTAN_DEMO_REPO"
/tmp/vtenv/bin/python docs/assets/demo/record.py transcript /tmp/demo-transcript.log
/tmp/vtenv/bin/python docs/assets/demo/render.py /tmp/demo-transcript.log /tmp/demo-transcript.mp4
```

`pyte` and `Pillow` are required (`pip install pyte pillow`); `ffmpeg` must be on `PATH`.

## Checks

- The log must contain `a=T,f=100` (the picture placement) before the picture is shown.
- A frame must not contain `ESC`-text (`Ga=`), X10 mouse text (`[M`), or block glyphs
  left over from the start animation after the reply.
- The footer must show the demo project path, not the Capstan checkout.

## Rules

- `run.sh` isolates `HOME`/`XDG_*` under ignored `tmp/`: no personal sessions or keys
  appear in a frame.
- Waits are cut, never staged: a long wait is shortened in the edit, not faked here.
- A click on a link is not part of a recording: the pointer and popup are drawn on
  top of the footage by the promo (`LinksScene`).
- The Capstan window is captured by its own id only. Do not record the whole screen:
  it can show unrelated sessions.
