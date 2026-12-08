#include "munit.h"
#include "linemap.h"
#include "links.h"
#include "markdown.h"
#include "text_layout.h"
#include "tool_status.h"
#include <string.h>
#include <strings.h>

static MunitResult test_scans_urls(const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  const char *text = "see https://example.com/a?b=1 and http://x.dev.";
  LinkSpan spans[8];
  int count = links_scan(text, strlen(text), spans, 8);
  munit_assert_int(count, ==, 2);
  munit_assert_int(spans[0].kind, ==, LINK_URL);
  munit_assert_int((int)spans[0].start, ==, 4);
  munit_assert_int((int)(spans[0].end - spans[0].start), ==,
                   (int)strlen("https://example.com/a?b=1"));
  munit_assert_int(spans[1].kind, ==, LINK_URL);
  /* The sentence dot is not part of the link. */
  munit_assert_int((int)(spans[1].end - spans[1].start), ==,
                   (int)strlen("http://x.dev"));
  return MUNIT_OK;
}

static MunitResult test_scans_paths(const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  const char *text = "open /usr/local/bin/tool, src/tui.c and ~/notes/a.md";
  LinkSpan spans[8];
  int count = links_scan(text, strlen(text), spans, 8);
  munit_assert_int(count, ==, 3);
  for (int i = 0; i < count; i++) munit_assert_int(spans[i].kind, ==, LINK_PATH);
  munit_assert_int((int)spans[0].start, ==, 5);
  munit_assert_int((int)(spans[0].end - spans[0].start), ==,
                   (int)strlen("/usr/local/bin/tool"));
  const char *paths[] = {"/tmp/report:2026.txt", "docs/report:2026.txt",
                         "archive:2026/report.txt", "./archive:/report.txt"};
  for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
    size_t length = strlen(paths[i]);
    munit_assert_int(links_scan(paths[i], length, spans, 8), ==, 1);
    munit_assert_int(spans[0].kind, ==, LINK_PATH);
    munit_assert_size(spans[0].start, ==, 0);
    munit_assert_size(spans[0].end, ==, length);
  }
  return MUNIT_OK;
}

static MunitResult test_rejects_labelled_paths_and_non_paths(const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  const char *text = "и/или 24/7 a/b and https://example.com/x";
  LinkSpan spans[8];
  int count = links_scan(text, strlen(text), spans, 8);
  munit_assert_int(count, ==, 1);
  munit_assert_int(spans[0].kind, ==, LINK_URL);
  /* A label glued to a path ("run:/tmp/x.png") is prose, not a path. */
  const char *labelled = "run:/tmp/capstan-demo-repo/chart-640.png";
  munit_assert_int(links_scan(labelled, strlen(labelled), spans, 8), ==, 0);
  return MUNIT_OK;
}

/* A glued prefix token ("URL=", "--url=", "see:") precedes the scheme; the
 * span covers the whole glued token and the opener strips the prefix. */
static MunitResult test_scans_prefixed_urls(const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  LinkSpan spans[8];
  struct { const char *text; const char *span; } cases[] = {
    {"URL=https://example.com/x", "URL=https://example.com/x"},
    {"curl --url=https://example.com/x", "--url=https://example.com/x"},
    {"see:https://example.com/x", "see:https://example.com/x"},
    {"go to https://example.com/x", "https://example.com/x"},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    size_t length = strlen(cases[i].text);
    munit_assert_int(links_scan(cases[i].text, length, spans, 8), ==, 1);
    munit_assert_int(spans[0].kind, ==, LINK_URL);
    munit_assert_size(spans[0].end - spans[0].start, ==, strlen(cases[i].span));
    munit_assert_memory_equal(strlen(cases[i].span),
                              cases[i].text + spans[0].start, cases[i].span);
  }
  return MUNIT_OK;
}

static MunitResult test_code_spans(const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  const char *text = "run `docs/notes.md` or `https://example.com/x`";
  LinkSpan spans[8];
  int count = links_scan(text, strlen(text), spans, 8);
  munit_assert_int(count, ==, 2);
  munit_assert_int(spans[0].kind, ==, LINK_PATH);
  munit_assert_int(spans[1].kind, ==, LINK_URL);
  /* A path named in inline code is a real target; sample text in a fenced
   * block, tool status, shell output or a diff is not. Web links are always
   * actionable. */
  munit_assert_int(links_allowed(&spans[0], MARKDOWN_LITERAL), ==, 0);
  munit_assert_int(links_allowed(&spans[0], MARKDOWN_LITERAL | MARKDOWN_CODE_INLINE), ==, 1);
  munit_assert_int(links_allowed(&spans[0], MARKDOWN_CODE_INLINE), ==, 1);
  munit_assert_int(links_allowed(&spans[0], 0), ==, 1);
  munit_assert_int(links_allowed(&spans[1], MARKDOWN_LITERAL), ==, 1);
  munit_assert_int(links_allowed(NULL, 0), ==, 0);
  return MUNIT_OK;
}

static int has_url_prefix(const char *text, size_t length) {
  const char *prefixes[] = {"http://", "https://"};
  for (size_t i = 0; i < 2; i++)
    if (length >= strlen(prefixes[i]) && strncasecmp(text, prefixes[i], strlen(prefixes[i])) == 0)
      return 1;
  return 0;
}

/* Diff-state machine mirroring tui.c update_diff_state: raw diff lines and a
 * fenced ```diff block are literal without the inline-code bit. */
static int diff_line_literal(const char *line, int len, int *state) {
  int is_fence = len >= 3 && memcmp(line, "```", 3) == 0;
  int diff_fence = 0;
  if (is_fence) {
    int i = 3;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) i++;
    diff_fence = len - i >= 4 && memcmp(line + i, "diff", 4) == 0 &&
                 (i + 4 == len || line[i + 4] == ' ' || line[i + 4] == '\t');
  }
  if (*state == 4) { *state = is_fence ? 0 : 4; return 1; }
  if (diff_fence) { *state = 4; return 1; }
  if (is_fence) { *state = 0; return 0; }
  if (len >= 4 && memcmp(line, "--- ", 4) == 0) { *state = 1; return 1; }
  if (*state == 1 && len >= 4 && memcmp(line, "+++ ", 4) == 0) { *state = 2; return 1; }
  if (*state >= 2 && len >= 3 && memcmp(line, "@@ ", 3) == 0) { *state = 3; return 1; }
  if (*state == 3 && (len == 0 || line[0] == ' ' || line[0] == '+' ||
                      line[0] == '-' || line[0] == '\\')) return 1;
  *state = 0;
  return 0;
}

typedef struct { const char *text; int tool, diff; } LiteralFixture;

static int literal_callback(size_t start, size_t end, void *data) {
  LiteralFixture *ctx = data;
  const char *line = ctx->text + start;
  int len = (int)(end - start);
  if (tool_status_starts_line(line, len)) ctx->tool = 1;
  int diff_literal = diff_line_literal(line, len, &ctx->diff);
  int raw = ctx->tool || diff_literal;
  if (tool_status_ends_line(line, len)) ctx->tool = 0;
  return raw;
}

/* End-to-end gate with the real literal markers the TUI applies: a web URL in
 * a fenced block, tool status or diff keeps MARKDOWN_LITERAL (no inline-code
 * bit) and is still clickable. Only path-looking tokens lose clickability. */
static MunitResult test_urls_clickable_in_sample_text(const MunitParameter params[],
                                                      void *data) {
  (void)params;
  (void)data;
  const char *sources[] = {
    /* Fenced block: MARKDOWN_LITERAL comes from the parser itself. */
    "curl it:\n\n```sh\ncurl https://example.com/api | jq .url\n```\ndone",
    /* Tool status lines and raw diff hunks: the literal callback marks them. */
    "  $ npm run demo\n  $ curl https://npm.dev/pkg\n  $ ok — done",
    "--- a/notes.md\n+++ b/notes.md\n@@ -1 +1 @@\n-see https://old.dev/x\n+see https://new.dev/y",
  };
  for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
    const char *source = sources[i];
    LiteralFixture ctx = {source, 0, 0};
    /* The first two lines of the diff case are raw only after "--- "/"+++ "
     * arms the state machine, so every line runs through the callback. */
    MarkdownView v = {0};
    munit_assert_true(markdown_build(&v, source, 120, literal_callback, &ctx));
    LinkSpan spans[8];
    int count = links_scan(v.text, strlen(v.text), spans, 8);
    int url_count = 0;
    for (int s = 0; s < count; s++) {
      if (has_url_prefix(v.text + spans[s].start, spans[s].end - spans[s].start)) {
        munit_assert_int(spans[s].kind, ==, LINK_URL);
        int style = v.styles[spans[s].start];
        munit_assert_int(style & MARKDOWN_LITERAL, !=, 0);
        munit_assert_int(style & MARKDOWN_CODE_INLINE, ==, 0);
        /* Sample text is literal, yet the URL is still clickable. */
        munit_assert_int(links_allowed(&spans[s], style), ==, 1);
        url_count++;
      }
    }
    munit_assert_int(url_count, ==, i == 2 ? 2 : 1);
    markdown_free(&v);
  }
  return MUNIT_OK;
}

static MunitResult test_find_by_offset(const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  const char *text = "x https://a.dev y";
  LinkSpan spans[8];
  int count = links_scan(text, strlen(text), spans, 8);
  munit_assert_int(count, ==, 1);
  munit_assert_int(links_find(spans, count, 0), ==, -1);
  munit_assert_int(links_find(spans, count, spans[0].start), ==, 0);
  munit_assert_int(links_find(spans, count, spans[0].end - 1), ==, 0);
  munit_assert_int(links_find(spans, count, spans[0].end), ==, -1);
  return MUNIT_OK;
}

/* A link wrapped across rows keeps one span and stays hit-testable per row. */
static MunitResult test_wrapped_link(const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  const char *texts[] = {"go https://example.com/very/long/path/here now"};
  int roles[] = {0};
  linemap_build(NULL, roles, 1, texts, 20);
  LinkSpan spans[8];
  int count = links_scan(texts[0], strlen(texts[0]), spans, 8);
  munit_assert_int(count, ==, 1);
  int rows_with_link = 0;
  for (int i = 0; i < linemap_count(); i++) {
    const LineInfo *line = linemap_get(i);
    if (line->role < 0) continue;
    int hit = 0;
    for (int offset = line->byte_start; offset < line->byte_end; offset++)
      if (links_find(spans, count, (size_t)offset) >= 0) hit = 1;
    rows_with_link += hit;
  }
  munit_assert_int(rows_with_link, >, 1);
  linemap_free();
  return MUNIT_OK;
}

static MunitResult test_rejects_unknown_targets(const MunitParameter params[],
                                                void *data) {
  (void)params;
  (void)data;
  char error[64];
  /* A non-web scheme is refused before any command runs. */
  munit_assert_int(links_open("file:///etc/passwd", 17, LINK_URL, NULL, error,
                              sizeof(error)), ==, 0);
  munit_assert_string_equal(error, "Not a web link");
  munit_assert_int(links_open("/definitely/not/here.txt", 23, LINK_PATH, NULL,
                              error, sizeof(error)), ==, 0);
  munit_assert_string_equal(error, "Path not found");
  /* A prefix token ("URL=") or a wrapper ("<") never smuggles a non-web
   * scheme past the check. */
  munit_assert_int(links_open("URL=file:///etc/passwd", 21, LINK_URL, NULL, error,
                              sizeof(error)), ==, 0);
  munit_assert_string_equal(error, "Not a web link");
  munit_assert_int(links_open("ftp://example.com/x", 18, LINK_URL, NULL, error,
                              sizeof(error)), ==, 0);
  munit_assert_string_equal(error, "Not a web link");
  return MUNIT_OK;
}

static MunitTest tests[] = {
    {"/scans_urls", test_scans_urls, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/scans_paths", test_scans_paths, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/rejects_non_paths", test_rejects_labelled_paths_and_non_paths, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/scans_prefixed_urls", test_scans_prefixed_urls, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/code_spans", test_code_spans, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/urls_clickable_in_sample_text", test_urls_clickable_in_sample_text, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/find_by_offset", test_find_by_offset, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/wrapped_link", test_wrapped_link, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/rejects_unknown_targets", test_rejects_unknown_targets, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL}};

MunitSuite links_suite = {"/links", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE};
