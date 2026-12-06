# Start Screen

## Behavior

When the conversation is empty, Capstan shows a borderless, typographic start
screen. The wordmark, runtime status, and hints share one left edge within a
centered content block, rather than being centered independently.

The wide `CAPSTAN` wordmark keeps the original 54×8 bitmap: geometric 6×8
letters with chamfered corners and two blank columns between letters. Each
occupied pixel is a small square glyph (`■`) in one terminal cell. The gaps
inside the logo are set by the terminal's font metrics and line height; Capstan
cannot change them independently without a graphics protocol.

The opening follows the promo animation. Squares launch diagonally within each
letter, staggered by 48 ms per letter from left to right. Each purple square
approaches along one axis over 360 ms, easing into position and brightening in
two steps. Travel is rounded to terminal cells, up to two columns or one row.

A slightly tilted white sweep begins off the left edge at 550 ms. It lights
only settled pixels, so it overlaps the tail of the assembly. It runs once,
across the logo over about 2.2 seconds, then clears the right edge. At 3 seconds
the normal idle ribbon takes over while both effects are outside the logo,
without a jump in brightness. The idle ribbon repeats every 2.5 seconds.

The timeline starts on the first display, including compact layouts, and never
restarts on resize or after leaving/reopening the start screen. A clock failure
shows the complete word. All frames use the existing event loop: no waits,
threads, allocations or new runtime dependencies. Input interrupts normally.

A silk-like wave of light travels left to right inside the unchanged letter
strokes, repeating in the same direction without a return pass.
A broad curved ribbon (22-pixel half-width) uses a smoothstep
brightness envelope rather than a narrow glint. Its center bends with row
position and loops over a 108-pixel span in 2500 ms,
including an off-screen gap so it exits before reappearing smoothly on the left.
Travel follows cubic Bezier control points (0,0), (1/3,0), (2/3,1), (1,1),
equivalent to `3t² - 2t³`: it accelerates across the letters, reaches the
right edge around 1250 ms, and slows off-screen. Peak speed is 64.8 pixels/second;
velocity is zero at the loop boundary. After the intro there are no particles
or isolated blinking pixels; only brightness changes, not letter geometry.

Start-screen terminal updates wrap `doupdate()` in synchronized-output mode
(DEC private mode 2026) and hide the hardware cursor (`?25l`) before the update,
restoring cursor visibility (`?25h`) before releasing mode 2026 when input focus
is active. Supporting terminals present the completed frame rather than
intermediate stroke brightness updates, and terminals that split a multi-chunk
PTY write (or ignore mode 2026) never flash the block cursor on wordmark cells
mid-flush. The mode is released immediately, including when ncurses has nothing
to paint; ordinary chat frames are unchanged. PTY tests assert that intro and
wave glyph writes stay inside paired synchronization markers with the cursor
hidden for both 256-color and limited-color palettes.

The TUI consumes a padded 58×12 shaded canvas. Gray levels 1–6 use colors
245–250 on 256-color terminals; white 255 is reserved for the intro sweep.
Particles use the terminal's purple accent with dim/bold variants, or just
dim/bold with no color. Limited-color terminals use dim/normal/bold for gray
levels. All square glyphs use foreground color only.

One blank row separates the wide wordmark from the muted `version: <version>`,
with one blank row before the settings. Labels and version use gray 245 on
256-color terminals, dim default foreground otherwise. Values retain normal
foreground; the active profile is bold purple. Shortcut keys
(`/` and `Shift+Tab`, not explanations) also use purple. One blank row separates
settings from keyboard hints. There is no static `ready` indicator: it did not
represent runtime readiness. The empty input contains the
muted `Type a message to begin` hint, hidden on typing or once history exists.
Input geometry is unchanged; only its border is quieter (gray 240 with an
attribute-only dim fallback).

The status column shows current runtime information that is already available to
the TUI:

- active provider/model, or `not configured`
- effective reasoning effort, or `default` when the provider/model chooses it
- active profile, falling back to `implement`
- active workspace directory, collapsed under `$HOME` as `~/...`
- keyboard hints: `/ commands · Shift+Tab profiles`

The compact layout uses plain `CAPSTAN` with the dim version beside it and the
same status/footer rendering as the wide layout. Local builds default to
`local`; release builds receive the Git tag through `APP_VERSION`.

The start screen disappears as soon as the first user or agent message exists.

## Layout

The renderer chooses among three layouts based on the available message window:

- wide: animated wordmark for at least 20 rows and 64 columns; content is
  17 rows high and 56 columns wide
- compact: borderless text/status view for at least 12 rows and 48 columns;
  content is 9 rows high and up to 56 columns wide
- minimal: unchanged centered title for very small terminals

Wide and compact content is centered as one block with at least two columns
of horizontal padding. Long status values and versions are UTF-8-aware and
truncated with `...` within the content width. Both keyboard hints fit even in
the smallest compact layout.

## Architecture

`src/start_screen.c` owns testable formatting, layout selection, and content
geometry. The ncurses-specific drawing stays in `src/tui.c`, using a single
renderer for wide/compact status and hints. This change is presentation-only:
model context, logs, persisted state, CLI mode, and plugin APIs are unchanged.

The bitmap, axis-only trajectories, intro timeline and original wave live in
`src/start_screen.c`. TUI and `tools/preview_start_spin.c` consume the same frame;
`tools/preview_start_spin.py` uses Pillow solely to create preview artifacts.
Model context, runtime logs, persisted state and plugin APIs are unaffected.

Tests cover staggered launch order, axis-only motion without overshoot, overlap
of the white sweep and purple flight, diagonal tilt, a jump-free handoff to
the idle wave, and no intro replay.
PTY tests check the square glyphs, palette, compact resize, input during assembly and chat transition.
Record the real terminal intro with `make && vhs docs/assets/start-screen/start-screen.tape`
from the repository root. Output: `docs/assets/start-screen.gif` (Dracula,
900×600, 20 fps, real-time playback). The launcher creates a fresh isolated HOME
under ignored `tmp/`, with no personal configuration or existing session and no
model requests. Recording workspaces remain there for diagnostics.

The GIF exports a single opening plus two wave cycles; replaying the GIF repeats
the recording, not the runtime intro.
