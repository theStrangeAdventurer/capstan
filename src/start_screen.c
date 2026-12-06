#include "start_screen.h"
#include "utils.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char START_SCREEN_WORDMARK[][START_SCREEN_WORDMARK_COLUMNS + 1] = {
    "011111  011110  111110  011111  111111  011110  110011",
    "111111  111111  111111  111111  111111  111111  110011",
    "110000  110011  110011  110000  001100  110011  111011",
    "110000  110011  111111  111110  001100  110011  111011",
    "110000  111111  111110  011111  001100  111111  110111",
    "110000  111111  110000  000011  001100  111111  110111",
    "111111  110011  110000  111111  001100  110011  110011",
    "011111  110011  110000  111110  001100  110011  110011",
};

int start_screen_wordmark_pixel(int row, int column) {
  if (row < 0 || row >= START_SCREEN_WORDMARK_ROWS || column < 0 ||
      column >= START_SCREEN_WORDMARK_COLUMNS)
    return 0;
  return START_SCREEN_WORDMARK[row][column] == '1';
}

int start_screen_wordmark_cell(int row, int column) {
  if (row < 0 || row >= START_SCREEN_WORDMARK_DISPLAY_ROWS)
    return 0;
  return start_screen_wordmark_pixel(row * 2, column) |
         (start_screen_wordmark_pixel(row * 2 + 1, column) << 1);
}

int start_screen_animation_tick(long long elapsed_ms) {
  int phase = (int)(elapsed_ms % START_SCREEN_WAVE_PERIOD_MS);
  return phase < 0 ? phase + START_SCREEN_WAVE_PERIOD_MS : phase;
}

int start_screen_animation_frame(StartScreenAnimation *animation, int visible,
                                 long long now_ms) {
  if (!visible) return 0;
  if (!animation->started) {
    animation->started = 1;
    animation->opened_ms = now_ms;
  }
  long long elapsed = now_ms - animation->opened_ms;
  if (elapsed < 0) return 0;
  if (elapsed < START_SCREEN_INTRO_MS) return (int)elapsed;
  return START_SCREEN_INTRO_MS + start_screen_animation_tick(elapsed - START_SCREEN_INTRO_MS);
}

int start_screen_particle_launch(int row, int column) {
  if (!start_screen_wordmark_pixel(row, column)) return -1;
  /* The promo's diagonal order, with a 48 ms stagger per letter. */
  return (row * 3 + (column % 8) * 2 + (column / 8) * 4) * 12;
}

/* Remaining distance as a fraction of the flight, cubed for ease-out. */
static double flight_remaining(int age) {
  double left = (double)(START_SCREEN_FLIGHT_MS - age) / START_SCREEN_FLIGHT_MS;
  return left * left * left;
}

int start_screen_particle_position(int row, int column, int elapsed, int *y, int *x) {
  int launch = start_screen_particle_launch(row, column);
  *y = row + 2; *x = column + 2;
  if (launch < 0 || elapsed < launch) return 0;
  int age = elapsed - launch;
  if (age >= START_SCREEN_FLIGHT_MS) return 2;
  int direction = (row + column % 8 + column / 8) % 4;
  /* A terminal can only move in whole cells. Round to nearest so a
   * nearly settled particle doesn't wait one cell away before snapping. */
  int distance = direction < 2 ? 2 : 1;
  int offset = (int)(distance * flight_remaining(age) + 0.5);
  if (direction == 0) *x -= offset;
  if (direction == 1) *x += offset;
  if (direction == 2) *y -= offset;
  if (direction == 3) *y += offset;
  return 1;
}

static int intro_sweep_level(int row, int col, int elapsed) {
  if (elapsed < START_SCREEN_SWEEP_START_MS) return 1;
  /* Half-column units tilt the promo's sweep without making it steep. */
  int center = (elapsed - START_SCREEN_SWEEP_START_MS) * 156 / 2200 - 28;
  int distance = abs(2 * col + row - center);
  if (distance <= 12) return 7;
  if (distance >= 26) return 1;
  return 1 + (26 - distance) * 6 / 14;
}

void start_screen_render_frame(int elapsed, StartScreenFrame *frame) {
  memset(frame, 0, sizeof(*frame));
  if (elapsed < 0) elapsed = 0;
  for (int col = 0; col < START_SCREEN_WORDMARK_COLUMNS; col++) {
    for (int row = 0; row < START_SCREEN_WORDMARK_ROWS; row++) {
      if (!start_screen_wordmark_pixel(row, col)) continue;
      int y = row + 2, x = col + 2, level;
      if (elapsed < START_SCREEN_INTRO_MS) {
        int state = start_screen_particle_position(row, col, elapsed, &y, &x);
        if (!state) continue;
        if (state == 1) {
          int age = elapsed - start_screen_particle_launch(row, col);
          level = flight_remaining(age) > 0.5 ? START_SCREEN_ACCENT_DIM_LEVEL : START_SCREEN_ACCENT_LEVEL;
        } else {
          level = intro_sweep_level(row, col, elapsed);
        }
      } else {
        /* The idle ribbon starts in its off-logo gap, matching the end of
         * the intro. It then loops without replaying the particle flight. */
        level = start_screen_wave_level(row, col,
            start_screen_animation_tick((long long)elapsed - START_SCREEN_INTRO_MS + 1670));
      }
      if (level > frame->pixels[y][x]) frame->pixels[y][x] = (unsigned char)level;
    }
  }
}

int start_screen_wave_level(int row, int column, int tick) {
  if (!start_screen_wordmark_pixel(row, column)) return 0;
  /* A broad diagonal ribbon accelerates left to right, then slows off-screen.
   * Cubic Bezier (0,0), (1/3,0), (2/3,1), (1,1): linear time,
   * eased distance, with zero velocity at the seamless loop boundary. */
  int phase = start_screen_animation_tick(tick);
  double span = 2.0 * START_SCREEN_WORDMARK_COLUMNS;
  double t_phase = (double)phase / START_SCREEN_WAVE_PERIOD_MS;
  double travel = t_phase * t_phase * (3.0 - 2.0 * t_phase);
  double y = (row / 2) * 2 + 0.5 - (START_SCREEN_WORDMARK_ROWS - 1) / 2.0;
  double bend = 0.9 * y + 0.10 * y * y;
  double distance = column - (span * travel + bend);
  if (distance < -span / 2) distance += span;
  if (distance > span / 2) distance -= span;
  if (distance < 0) distance = -distance;
  if (distance >= 22) return 1;
  double t = distance / 22.0;
  double light = 1 - t * t * (3 - 2 * t);
  return 1 + (int)(5 * light + 0.5);
}

StartScreenLayout start_screen_layout_for_size(int height, int width) {
  if (height >= 20 && width >= 64)
    return START_SCREEN_WIDE;
  if (height >= 12 && width >= 48)
    return START_SCREEN_COMPACT;
  return START_SCREEN_MINIMAL;
}

StartScreenContent start_screen_content_for_size(int height, int width) {
  StartScreenContent content = {0};
  StartScreenLayout layout = start_screen_layout_for_size(height, width);
  if (layout == START_SCREEN_MINIMAL)
    return content;

  content.width = width - 4;
  if (content.width > 56)
    content.width = 56;
  content.height = layout == START_SCREEN_WIDE
                       ? START_SCREEN_CANVAS_DISPLAY_ROWS + 9 : 9;
  content.x = (width - content.width) / 2;
  content.y = (height - content.height) / 2;
  content.version_y = layout == START_SCREEN_WIDE
                          ? content.y + START_SCREEN_CANVAS_DISPLAY_ROWS + 1
                          : content.y;
  content.status_y = content.y + content.height - 6;
  content.shortcuts_y = content.y + content.height - 1;
  return content;
}

void start_screen_collapse_home(const char *path, char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  out[0] = '\0';
  if (!path || !path[0])
    return;

  const char *home = getenv("HOME");
  if (home && home[0]) {
    size_t home_len = strlen(home);
    if (strcmp(path, home) == 0) {
      snprintf(out, out_size, "~");
      return;
    }
    if (strncmp(path, home, home_len) == 0 && path[home_len] == '/') {
      snprintf(out, out_size, "~%s", path + home_len);
      return;
    }
  }
  snprintf(out, out_size, "%s", path);
}

void start_screen_truncate(const char *value, char *out, size_t out_size,
                           int max_chars) {
  utf8_truncate(value, out, out_size,
                max_chars > 0 ? (size_t)max_chars : 0, "...");
}

void start_screen_build_status(const StartScreenStatus *status,
                               StartScreenStatusLines *out) {
  if (!out)
    return;
  memset(out, 0, sizeof(*out));

  const char *provider = status ? status->provider : NULL;
  const char *model = status ? status->model : NULL;
  const char *reasoning_effort = status ? status->reasoning_effort : NULL;
  const char *profile = status ? status->profile : NULL;
  const char *workdir = status ? status->workdir : NULL;

  char model_line[sizeof(out->model)];
  if (provider && provider[0] && model && model[0])
    snprintf(model_line, sizeof(model_line), "%s/%s", provider, model);
  else if (provider && provider[0])
    snprintf(model_line, sizeof(model_line), "%s/(model unset)", provider);
  else
    snprintf(model_line, sizeof(model_line), "not configured");
  start_screen_truncate(model_line, out->model, sizeof(out->model), 32);

  start_screen_truncate(reasoning_effort && reasoning_effort[0]
                            ? reasoning_effort
                            : "default",
                        out->reasoning_effort,
                        sizeof(out->reasoning_effort), 16);

  start_screen_truncate(profile && profile[0] ? profile : "implement",
                        out->profile, sizeof(out->profile), 24);

  char collapsed[sizeof(out->workdir)];
  start_screen_collapse_home(workdir, collapsed, sizeof(collapsed));
  start_screen_truncate(collapsed[0] ? collapsed : ".", out->workdir,
                        sizeof(out->workdir), 32);

  snprintf(out->shortcuts, sizeof(out->shortcuts),
           "/ commands · Shift+Tab profiles");
}
