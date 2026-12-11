#include "terminal_image.h"
#include "clipboard.h"
#include "utils.h"
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h> /* mkdtemp */

#define IMAGE_FILE_LIMIT (16u * 1024u * 1024u)
#define IMAGE_CACHE_SLOTS 4
#define KITTY_CHUNK 4096
/* Animation playback. */
#define ANIM_PLAYBACK_MS 200
#define ANIM_MAX_FRAMES 32
#define ANIM_CACHE_CAPACITY 8

static long long anim_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

typedef struct {
  char *path;
  unsigned char *data;
  size_t length;
} ImageFile;

static ImageFile g_files[IMAGE_CACHE_SLOTS];
static int g_next_slot;

typedef struct {
  char *path;
  int row, col, cols, rows;
} Placement;

static Placement *g_drawn;
static int g_drawn_count;

static int contains_ci(const char *value, const char *needle) {
  for (; *value; value++) {
    const char *a = value, *b = needle;
    while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) {
      a++;
      b++;
    }
    if (!*b) return 1;
  }
  return 0;
}

static int env_contains(const char *name, const char *needle) {
  const char *value = getenv(name);
  return value && *value && contains_ci(value, needle);
}

static int version_at_least(const char *value, int major, int minor) {
  if (!value || !*value) return 0;
  int seen_major = atoi(value);
  const char *dot = strchr(value, '.');
  int seen_minor = dot ? atoi(dot + 1) : 0;
  return seen_major > major || (seen_major == major && seen_minor >= minor);
}

int terminal_image_enabled(void) {
  static int cached = -1;
  if (cached >= 0) return cached;
  const char *force = getenv("CAPSTAN_TERMINAL_IMAGES");
  if (force && *force) {
    if (!strcmp(force, "off") || !strcmp(force, "0") || !strcmp(force, "none"))
      return cached = 0;
    if (!strcmp(force, "on") || !strcmp(force, "1") || !strcmp(force, "kitty"))
      return cached = 1;
  }
  /* Multiplexers that do not keep graphics pane-local without their own support. */
  if (getenv("TMUX") || getenv("ZELLIJ")) return cached = 0;
  if (getenv("KITTY_WINDOW_ID") || getenv("WEZTERM_EXECUTABLE") ||
      getenv("GHOSTTY_RESOURCES_DIR"))
    return cached = 1;
  if (env_contains("TERM", "kitty") || env_contains("TERM", "ghostty") ||
      env_contains("TERM", "wezterm"))
    return cached = 1;
  if (env_contains("TERM_PROGRAM", "kitty") ||
      env_contains("TERM_PROGRAM", "ghostty") ||
      env_contains("TERM_PROGRAM", "wezterm"))
    return cached = 1;
  if (env_contains("TERM_PROGRAM", "iterm"))
    return cached = version_at_least(getenv("TERM_PROGRAM_VERSION"), 3, 6);
  return cached = 0;
}

void terminal_image_cell_size(int *width, int *height) {
  int w = 8, h = 16;
#ifdef TIOCGWINSZ
  struct winsize size;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0 &&
      size.ws_row > 0 && size.ws_xpixel > 0 && size.ws_ypixel > 0) {
    int cw = (int)size.ws_xpixel / (int)size.ws_col;
    int ch = (int)size.ws_ypixel / (int)size.ws_row;
    if (cw > 0 && ch > 0) {
      w = cw;
      h = ch;
    }
  }
#endif
  *width = w;
  *height = h;
}

static void file_cache_free(void) {
  for (int i = 0; i < IMAGE_CACHE_SLOTS; i++) {
    free(g_files[i].path);
    free(g_files[i].data);
  }
  memset(g_files, 0, sizeof(g_files));
  g_next_slot = 0;
}

static void placement_cache_free(void) {
  for (int i = 0; i < g_drawn_count; i++) free(g_drawn[i].path);
  free(g_drawn);
  g_drawn = NULL;
  g_drawn_count = 0;
}

/* ---------------------------------------------------------------------------
 * Animation playback: frames are pre-decoded by ffmpeg into raw PNG files;
 * each frame is a plain image placed at the animation's box, re-transmitted on
 * the playback clock while the animation is visible.
 * ------------------------------------------------------------------------ */

static int read_small_file(const char *path, unsigned char **out, size_t *out_len);
static int image_file(const char *path, const unsigned char **data, size_t *length);
static const char *image_extension(const char *path);

typedef struct AnimationPlayback AnimationPlayback;
struct AnimationPlayback {
  char *path;
  int frame_index; /* Frame last transmitted; -1 until the first frame. */
  long long due_ms; /* Monotonic time the next frame becomes due. */
  AnimationPlayback *next;
};

typedef struct {
  char *path;
  char **frames; /* NULL-terminated array of frame PNG paths. */
  int frame_count;
  int animated;
} AnimationEntry;

static AnimationEntry g_anim[ANIM_CACHE_CAPACITY];
static int g_anim_count;

static void anim_entry_free(AnimationEntry *entry) {
  free(entry->path);
  for (int i = 0; i < entry->frame_count; i++) {
    unlink(entry->frames[i]);
    free(entry->frames[i]);
  }
  free(entry->frames);
  entry->path = NULL;
  entry->frames = NULL;
  entry->frame_count = 0;
  entry->animated = 0;
}

static AnimationPlayback *g_playback;

static AnimationPlayback *playback_find(const char *path) {
  for (AnimationPlayback *p = g_playback; p; p = p->next)
    if (!strcmp(p->path, path)) return p;
  return NULL;
}

static void playback_free_all(void) {
  while (g_playback) {
    AnimationPlayback *next = g_playback->next;
    free(g_playback->path);
    free(g_playback);
    g_playback = next;
  }
}

static void anim_cache_free(void) {
  for (int i = 0; i < g_anim_count; i++) anim_entry_free(&g_anim[i]);
  g_anim_count = 0;
}

/* Decode frames with ffmpeg into PNG files; used for animated GIF/WebP and
 * MP4 alike. The video path resamples to 5 fps and scales to the target
 * pixel width; the animation path keeps the source frames. */
static int decode_animation_frames(const char *source, int scale_width_px,
                                   AnimationEntry *entry) {
  char dir_template[64];
  snprintf(dir_template, sizeof(dir_template), "/tmp/capstan-anim-%ld",
           (long)getpid());
  if (mkdir(dir_template, 0700) != 0) {
    /* A previous run may have left the directory behind; clean and retry. */
    if (errno != EEXIST || rmdir(dir_template) != 0 ||
        mkdir(dir_template, 0700) != 0)
      return 0;
  }
  char pattern[96];
  snprintf(pattern, sizeof(pattern), "%s/%%03d.png", dir_template);
  char command[1792];
  if (scale_width_px > 0)
    snprintf(command, sizeof(command),
             "exec ffmpeg -nostdin -v error -y -i \"%s\" -vf "
             "\"fps=5,scale=%d:-2:flags=neighbor\" -frames:v %d \"%s\" "
             "2>/dev/null",
             source, scale_width_px, ANIM_MAX_FRAMES, pattern);
  else
    snprintf(command, sizeof(command),
             "exec ffmpeg -nostdin -v error -y -i \"%s\" -frames:v %d \"%s\" "
             "2>/dev/null",
             source, ANIM_MAX_FRAMES, pattern);
  pid_t pid = fork();
  if (pid != 0) {
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) < 0) {
      rmdir(dir_template);
      return 0;
    }
  } else {
    execlp("sh", "sh", "-c", command, (char *)NULL);
    _exit(127);
  }
  char frame_path[192];
  int index = 1; /* ffmpeg numbers image sequences from 1. */
  while (index <= ANIM_MAX_FRAMES) {
    snprintf(frame_path, sizeof(frame_path), pattern, index);
    unsigned char *data = NULL;
    size_t size = 0;
    if (!read_small_file(frame_path, &data, &size)) break;
    free(data);
    char **grown = realloc(entry->frames, (size_t)(index + 1) * sizeof(char *));
    if (!grown) break;
    entry->frames = grown;
    entry->frames[index] = my_strdup(frame_path);
    if (!entry->frames[index]) break;
    index++;
  }
  if (index < 2) {
    for (int i = 0; i < index; i++) {
      unlink(entry->frames[i]);
      free(entry->frames[i]);
    }
    free(entry->frames);
    entry->frames = NULL;
    rmdir(dir_template);
    return 0;
  }
  entry->frame_count = index;
  return 1;
}

static AnimationEntry *anim_find(const char *path) {
  for (int i = 0; i < g_anim_count; i++)
    if (!strcmp(g_anim[i].path, path)) return &g_anim[i];
  return NULL;
}

static AnimationEntry *anim_ensure(const char *path, int width_px) {
  AnimationEntry *entry = anim_find(path);
  if (entry) return entry;
  if (g_anim_count >= ANIM_CACHE_CAPACITY) return NULL;
  const char *extension = image_extension(path);
  if (!extension) return NULL;
  const unsigned char *data = NULL;
  size_t size = 0;
  if (!image_file(path, &data, &size)) return NULL;
  int animated = 0;
  if (!strcmp(extension, "gif")) {
    /* More than one Graphic Control Extension means real animation. */
    for (size_t i = 0; i + 1 < size; i++) {
      if (data[i] == 0x21 && data[i + 1] == 0xf9 && ++animated > 1) break;
    }
  } else if (!strcmp(extension, "webp")) {
    animated = size > 20 && !memcmp(data + 12, "ANIM", 4);
  } else if (!strcmp(extension, "mp4")) {
    animated = 1; /* Video always plays; ffmpeg fails loudly enough on errors. */
  }
  if (!animated) return NULL;
  entry = &g_anim[g_anim_count++];
  memset(entry, 0, sizeof(*entry));
  entry->path = my_strdup(path);
  if (!entry->path) {
    g_anim_count--;
    return NULL;
  }
  entry->animated = decode_animation_frames(path,
      !strcmp(extension, "mp4") ? width_px : 0, entry);
  if (!entry->animated) {
    free(entry->path);
    memset(entry, 0, sizeof(*entry));
    g_anim_count--;
  }
  return entry;
}

int terminal_image_animated(const char *path) {
  AnimationEntry *entry = anim_find(path);
  return entry && entry->animated && entry->frame_count > 0;
}

long long terminal_image_playback_interval_ms(void) { return ANIM_PLAYBACK_MS; }

int terminal_image_playback_due(const TerminalImage *items, int count) {
  long long now = anim_now_ms();
  int due = 0;
  for (int i = 0; i < count; i++) {
    AnimationEntry *entry = anim_find(items[i].path);
    if (!entry || !entry->animated) continue;
    AnimationPlayback *p = playback_find(items[i].path);
    if (!p) {
      p = calloc(1, sizeof(*p));
      if (!p) continue;
      p->path = my_strdup(items[i].path);
      if (!p->path) {
        free(p);
        continue;
      }
      p->frame_index = -1;
      p->due_ms = now;
      p->next = g_playback;
      g_playback = p;
    }
    if (now >= p->due_ms) due = 1;
  }
  return due;
}

void terminal_image_reset(void) {
  file_cache_free();
  placement_cache_free();
  anim_cache_free();
  playback_free_all();
}

static int read_small_file(const char *path, unsigned char **out, size_t *out_len) {
  *out = NULL;
  *out_len = 0;
  struct stat info;
  if (stat(path, &info) != 0 || !S_ISREG(info.st_mode)) return 0;
  if (info.st_size <= 0 || (unsigned long long)info.st_size > IMAGE_FILE_LIMIT) return 0;
  FILE *file = fopen(path, "rb");
  if (!file) return 0;
  size_t size = (size_t)info.st_size;
  unsigned char *data = malloc(size);
  if (!data) {
    fclose(file);
    return 0;
  }
  size_t got = fread(data, 1, size, file);
  fclose(file);
  if (got != size) {
    free(data);
    return 0;
  }
  *out = data;
  *out_len = size;
  return 1;
}

/* LRU-less ring: the visible set is tiny, so the newest four entries suffice. */
static int image_file(const char *path, const unsigned char **data, size_t *length) {
  for (int i = 0; i < IMAGE_CACHE_SLOTS; i++) {
    if (g_files[i].path && !strcmp(g_files[i].path, path)) {
      *data = g_files[i].data;
      *length = g_files[i].length;
      return 1;
    }
  }
  unsigned char *bytes = NULL;
  size_t size = 0;
  if (!read_small_file(path, &bytes, &size)) return 0;
  ImageFile *slot = &g_files[g_next_slot];
  g_next_slot = (g_next_slot + 1) % IMAGE_CACHE_SLOTS;
  free(slot->path);
  free(slot->data);
  slot->path = malloc(strlen(path) + 1);
  if (!slot->path) {
    free(bytes);
    slot->data = NULL;
    slot->length = 0;
    return 0;
  }
  memcpy(slot->path, path, strlen(path) + 1);
  slot->data = bytes;
  slot->length = size;
  *data = slot->data;
  *length = slot->length;
  return 1;
}

static const char *image_extension(const char *path) {
  static const char *known[] = {"png", "jpg", "jpeg", "gif", "webp", "mp4"};
  const char *dot = strrchr(path, '.');
  if (!dot || !dot[1]) return NULL;
  for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
    if (!strcasecmp(dot + 1, known[i])) return known[i];
  }
  return NULL;
}

static int magic_matches(const char *extension, const unsigned char *data, size_t size) {
  if (!strcmp(extension, "png"))
    return size >= 8 && !memcmp(data, "\x89PNG\r\n\x1a\n", 8);
  if (!strcmp(extension, "jpg") || !strcmp(extension, "jpeg"))
    return size >= 3 && data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff;
  if (!strcmp(extension, "gif"))
    return size >= 6 && !memcmp(data, "GIF8", 4);
  if (!strcmp(extension, "webp"))
    return size >= 12 && !memcmp(data, "RIFF", 4) && !memcmp(data + 8, "WEBP", 4);
  if (!strcmp(extension, "mp4")) {
    if (size < 12) return 0;
    /* ISO base media: the first box is almost always "ftyp". */
    return !memcmp(data + 4, "ftyp", 4);
  }
  return 0;
}

static int trimmed_char(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '"' || c == '\'' ||
         c == '`' || c == '(' || c == ')' || c == '[' || c == ']' || c == '<' ||
         c == '>' || c == '*' || c == ',';
}

int terminal_image_line(const char *line, size_t len, char *path, size_t cap) {
  if (!line || !len || !cap) return 0;
  size_t start = 0, end = len;
  while (start < end && (line[start] == ' ' || line[start] == '\t')) start++;
  /* Markdown projection prefixes: block quotes and list markers. */
  while (start < end && line[start] == '>') {
    start++;
    while (start < end && (line[start] == ' ' || line[start] == '\t')) start++;
  }
  if (start + 1 < end &&
      (line[start] == '-' || line[start] == '*' || line[start] == '+') &&
      (line[start + 1] == ' ' || line[start + 1] == '\t')) {
    start += 2;
  } else {
    size_t digits = start;
    while (digits < end && isdigit((unsigned char)line[digits])) digits++;
    if (digits > start && digits + 1 < end && line[digits] == '.' &&
        line[digits + 1] == ' ')
      start = digits + 2;
  }
  while (start < end && trimmed_char(line[start])) start++;
  while (end > start && trimmed_char(line[end - 1])) end--;
  while (end > start && (line[end - 1] == '.' || line[end - 1] == ':')) end--;
  size_t length = end - start;
  if (!length || length >= cap) return 0;
  for (size_t i = 0; i < length; i++) {
    if (line[start + i] == ' ' || line[start + i] == '\t') return 0;
  }
  memcpy(path, line + start, length);
  path[length] = '\0';
  const char *extension = image_extension(path);
  if (!extension) return 0;
  const unsigned char *data = NULL;
  size_t size = 0;
  if (!image_file(path, &data, &size)) return 0;
  return magic_matches(extension, data, size);
}

static unsigned be32(const unsigned char *p) {
  return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 8) |
         (unsigned)p[3];
}

static int parse_png(const unsigned char *data, size_t size, int *w, int *h) {
  if (size < 24 || memcmp(data + 12, "IHDR", 4) != 0) return 0;
  *w = (int)be32(data + 16);
  *h = (int)be32(data + 20);
  return 1;
}

static int parse_jpeg(const unsigned char *data, size_t size, int *w, int *h) {
  size_t pos = 2;
  while (pos + 9 < size) {
    if (data[pos] != 0xff) {
      pos++;
      continue;
    }
    unsigned marker = data[pos + 1];
    if (marker == 0xff) {
      pos++;
      continue;
    }
    if (marker == 0xd8 || marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7)) {
      pos += 2;
      continue;
    }
    if (marker == 0xd9 || marker == 0xda) return 0;
    unsigned length = ((unsigned)data[pos + 2] << 8) | data[pos + 3];
    if (length < 2) return 0;
    if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 &&
        marker != 0xcc) {
      *h = ((int)data[pos + 5] << 8) | data[pos + 6];
      *w = ((int)data[pos + 7] << 8) | data[pos + 8];
      return *w > 0 && *h > 0;
    }
    pos += 2 + length;
  }
  return 0;
}

static int parse_gif(const unsigned char *data, size_t size, int *w, int *h) {
  if (size < 10) return 0;
  *w = data[6] | (data[7] << 8);
  *h = data[8] | (data[9] << 8);
  return *w > 0 && *h > 0;
}

static int parse_webp(const unsigned char *data, size_t size, int *w, int *h) {
  if (size < 30) return 0;
  if (!memcmp(data + 12, "VP8 ", 4)) {
    if (memcmp(data + 23, "\x9d\x01\x2a", 3) != 0) return 0;
    *w = (data[26] | (data[27] << 8)) & 0x3fff;
    *h = (data[28] | (data[29] << 8)) & 0x3fff;
    return *w > 0 && *h > 0;
  }
  if (!memcmp(data + 12, "VP8L", 4)) {
    if (data[20] != 0x2f) return 0;
    unsigned bits = (unsigned)data[21] | ((unsigned)data[22] << 8) |
                    ((unsigned)data[23] << 16) | ((unsigned)data[24] << 24);
    *w = (int)(bits & 0x3fff) + 1;
    *h = (int)((bits >> 14) & 0x3fff) + 1;
    return 1;
  }
  if (!memcmp(data + 12, "VP8X", 4)) {
    *w = 1 + (data[24] | (data[25] << 8) | (data[26] << 16));
    *h = 1 + (data[27] | (data[28] << 8) | (data[29] << 16));
    return 1;
  }
  return 0;
}

static int find_tkhd(const unsigned char *data, size_t size, size_t pos,
                     size_t end, size_t *out) {
  (void)size;
  for (size_t p = pos; p + 8 <= end; p++) {
    if (memcmp(data + p, "tkhd", 4) != 0) continue;
    size_t box = p - 4;
    size_t box_end = box + be32(data + box);
    if (box_end <= end) {
      *out = p;
      return 1;
    }
  }
  return 0;
}

static int parse_mp4(const unsigned char *data, size_t size, int *w, int *h) {
  /* moov -> trak -> tkhd carries the fixed 16.16 width/height. */
  size_t pos = 0;
  while (pos + 8 <= size) {
    size_t box_size = be32(data + pos);
    if (box_size < 8 || pos + box_size > size) return 0;
    if (!memcmp(data + pos + 4, "moov", 4)) {
      size_t inner = pos + 8;
      size_t moov_end = pos + box_size;
      while (inner + 8 <= moov_end) {
        size_t inner_size = be32(data + inner);
        if (inner_size < 8 || inner + inner_size > moov_end) break;
        if (!memcmp(data + inner + 4, "trak", 4)) {
          size_t tkhd = 0;
          if (find_tkhd(data, size, inner + 8, inner + inner_size, &tkhd)) {
            *w = (int)(be32(data + tkhd + 80) >> 16);
            *h = (int)(be32(data + tkhd + 84) >> 16);
            return *w > 0 && *h > 0;
          }
        }
        inner += inner_size;
      }
      return 0;
    }
    pos += box_size;
  }
  return 0;
}

int terminal_image_mime(const char *path, char *out, size_t cap) {
  const char *extension = image_extension(path);
  if (!extension || !out || !cap) return 0;
  const unsigned char *data = NULL;
  size_t size = 0;
  if (!image_file(path, &data, &size)) return 0;
  if (!magic_matches(extension, data, size)) return 0;
  const char *mime = !strcmp(extension, "png")    ? "image/png"
                     : !strcmp(extension, "gif")  ? "image/gif"
                     : !strcmp(extension, "webp") ? "image/webp"
                     : !strcmp(extension, "mp4")  ? "video/mp4"
                                                  : "image/jpeg";
  if (strlen(mime) + 1 > cap) return 0;
  memcpy(out, mime, strlen(mime) + 1);
  return 1;
}

int terminal_image_size(const char *path, int *width, int *height) {
  if (!path || !width || !height) return 0;
  const char *extension = image_extension(path);
  if (!extension) return 0;
  const unsigned char *data = NULL;
  size_t size = 0;
  if (!image_file(path, &data, &size)) return 0;
  if (!magic_matches(extension, data, size)) return 0;
  int w = 0, h = 0;
  int ok = !strcmp(extension, "png")   ? parse_png(data, size, &w, &h)
           : !strcmp(extension, "gif") ? parse_gif(data, size, &w, &h)
           : !strcmp(extension, "mp4") ? parse_mp4(data, size, &w, &h)
           : !strcmp(extension, "webp") ? parse_webp(data, size, &w, &h)
                                        : parse_jpeg(data, size, &w, &h);
  if (!ok || w <= 0 || h <= 0) return 0;
  *width = w;
  *height = h;
  return 1;
}

int terminal_image_box(int avail_cols, int max_rows, int cell_w, int cell_h,
                       int img_w, int img_h, TerminalImageBox *out) {
  if (avail_cols < 1 || cell_w < 1 || cell_h < 1 || img_w < 1 || img_h < 1 ||
      !out)
    return 0;
  long budget = (long)avail_cols * cell_w;
  long px = budget < TERMINAL_IMAGE_MAX_PX ? budget : TERMINAL_IMAGE_MAX_PX;
  if (px < 1) return 0;
  long scaled_h = px * img_h / img_w;
  if (scaled_h < 1) scaled_h = 1;
  long cols = (px + cell_w - 1) / cell_w;
  long rows = (scaled_h + cell_h - 1) / cell_h;
  if (cols < 1) cols = 1;
  if (rows < 1) rows = 1;
  if (cols > avail_cols) cols = avail_cols;
  /* Tall images shrink instead of overflowing the pane: keep the aspect ratio. */
  if (max_rows > 0 && rows > max_rows) {
    cols = cols * max_rows / rows;
    if (cols < 1) cols = 1;
    rows = max_rows;
    px = cols * cell_w;
  }
  out->cols = (int)cols;
  out->rows = (int)rows;
  out->width_px = (int)px;
  return 1;
}

static int placements_match(const TerminalImage *items, int count) {
  if (count != g_drawn_count) return 0;
  for (int i = 0; i < count; i++) {
    const Placement *drawn = &g_drawn[i];
    if (drawn->row != items[i].row || drawn->col != items[i].col ||
        drawn->cols != items[i].box.cols || drawn->rows != items[i].box.rows ||
        strcmp(drawn->path, items[i].path) != 0)
      return 0;
  }
  return 1;
}

static int remember_placements(const TerminalImage *items, int count) {
  placement_cache_free();
  if (count <= 0) return 1;
  g_drawn = calloc((size_t)count, sizeof(*g_drawn));
  if (!g_drawn) return 0;
  for (int i = 0; i < count; i++) {
    size_t length = strlen(items[i].path);
    g_drawn[i].path = malloc(length + 1);
    if (!g_drawn[i].path) {
      g_drawn_count = i;
      placement_cache_free();
      return 0;
    }
    memcpy(g_drawn[i].path, items[i].path, length + 1);
    g_drawn[i].row = items[i].row;
    g_drawn[i].col = items[i].col;
    g_drawn[i].cols = items[i].box.cols;
    g_drawn[i].rows = items[i].box.rows;
  }
  g_drawn_count = count;
  return 1;
}

/* Kitty graphics: transmit-and-display the pixels in 4096-byte chunks, sized in
 * cells so the reserved rows match the placement exactly. */
static void emit_image(FILE *out, const TerminalImage *item) {
  const unsigned char *data = NULL;
  size_t size = 0;
  if (!image_file(item->path, &data, &size)) return;
  char *payload = clipboard_base64_encode(data, size);
  if (!payload) return;
  fprintf(out, "\0337\033[%d;%dH", item->row, item->col);
  size_t length = strlen(payload);
  size_t offset = 0;
  do {
    size_t chunk = length - offset < KITTY_CHUNK ? length - offset : KITTY_CHUNK;
    int more = offset + chunk < length;
    if (offset == 0)
      fprintf(out, "\033_Ga=T,f=100,c=%d,r=%d,q=2,m=%d;", item->box.cols,
              item->box.rows, more);
    else
      fprintf(out, "\033_Gm=%d;", more);
    fwrite(payload + offset, 1, chunk, out);
    fputs("\033\\", out);
    offset += chunk;
  } while (offset < length);
  fputs("\0338", out);
  free(payload);
}

static void emit_png_payload(FILE *out, const unsigned char *data, size_t size,
                             const TerminalImage *item) {
  char *payload = clipboard_base64_encode(data, size);
  if (!payload) return;
  size_t length = strlen(payload);
  size_t offset = 0;
  do {
    size_t chunk = length - offset < KITTY_CHUNK ? length - offset : KITTY_CHUNK;
    int more = offset + chunk < length;
    if (offset == 0)
      fprintf(out, "\033_Ga=T,f=100,c=%d,r=%d,q=2,m=%d;", item->box.cols,
              item->box.rows, more);
    else
      fprintf(out, "\033_Gm=%d;", more);
    fwrite(payload + offset, 1, chunk, out);
    fputs("\033\\", out);
    offset += chunk;
  } while (offset < length);
  fputs("\0338", out);
  free(payload);
}

/* Kitty graphics: transmit-and-display the pixels in 4096-byte chunks, sized in
 * cells so the reserved rows match the placement exactly. Animated sources
 * (GIF/WebP/MP4) are pre-decoded into frames and one frame is placed like a
 * still image; terminal_image_playback_due decides when the next frame goes. */
static void anim_emit_frame(FILE *out, AnimationEntry *entry,
                            AnimationPlayback *p, const TerminalImage *item) {
  p->frame_index = (p->frame_index + 1) % entry->frame_count;
  unsigned char *data = NULL;
  size_t size = 0;
  if (!read_small_file(entry->frames[p->frame_index], &data, &size)) {
    return;
  }
  emit_png_payload(out, data, size, item);
  free(data);
}

void terminal_image_draw(FILE *out, const TerminalImage *items, int count) {
  if (!out) return;
  if (count < 0) count = 0;
  for (int i = 0; i < count; i++)
    anim_ensure(items[i].path, items[i].box.width_px);
  if (placements_match(items, count)) {
    /* Same placements: only advance playback frames when one is due. */
    long long now = anim_now_ms();
    int advanced = 0;
    for (int i = 0; i < count; i++) {
      AnimationEntry *entry = anim_find(items[i].path);
      AnimationPlayback *p = playback_find(items[i].path);
      if (!entry || !p || !entry->animated) continue;
      if (now < p->due_ms) continue;
      do {
        p->due_ms += ANIM_PLAYBACK_MS;
      } while (now - p->due_ms >= ANIM_PLAYBACK_MS);
      anim_emit_frame(out, entry, p, &items[i]);
      advanced = 1;
    }
    if (advanced) fflush(out);
    return;
  }
  /* Clearing first keeps scrolled-away placements from lingering. */
  fputs("\033_Ga=d,d=A,q=2;\033\\", out);
  long long placed_at = anim_now_ms();
  for (int i = 0; i < count; i++) {
    AnimationEntry *entry = anim_find(items[i].path);
    if (entry && entry->animated) {
      /* Animated placement: frame 0 with the placement, then the playback
       * clock drives the rest. */
      AnimationPlayback *p = playback_find(items[i].path);
      if (!p) {
        p = calloc(1, sizeof(*p));
        if (!p) {
          emit_image(out, &items[i]);
          continue;
        }
        p->path = my_strdup(items[i].path);
        if (!p->path) {
          free(p);
          emit_image(out, &items[i]);
          continue;
        }
        p->next = g_playback;
        g_playback = p;
      }
      p->due_ms = placed_at + ANIM_PLAYBACK_MS;
      if (p->frame_index < 0) p->frame_index = 0;
      unsigned char *data = NULL;
      size_t size = 0;
      if (!read_small_file(entry->frames[p->frame_index], &data, &size))
        continue;
      emit_png_payload(out, data, size, &items[i]);
      free(data);
      continue;
    }
    emit_image(out, &items[i]);
  }
  fflush(out);
  remember_placements(items, count);
}
