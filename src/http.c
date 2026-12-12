#include <curl/curl.h>
#include <curl/easy.h>
#include <curl/multi.h>
#include <curl/typecheck-gcc.h>
#include <lauxlib.h>
#include <limits.h>
#include <lua.h>
#include <ncursesw/curses.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "http.h"
#include "log.h"
#include "telemetry.h"
#include "popup.h"
#include "process_manager.h"
#include "tui.h"

typedef struct {
  char *data;
  size_t size;
  size_t cap;
  size_t max_size;
  int overflow;
} RespBuf;

typedef struct {
  CURL *easy;
  /* Async delivery belongs to the VM's main thread, never the temporary
     coroutine which happened to submit the request. */
  lua_State *L;
  int callback_ref;
  struct curl_slist *headers;
  char *body;
  size_t body_len;
  int response_mode;
  int background;
  int async_id;
  int cancel_requested;
  RespBuf response;
  RespBuf response_headers;
  char err_buf[4096 + 1];
  size_t err_len;
  size_t chunk_count;
  size_t downloaded_bytes;
} StreamCtx;

static CURLM *multi_handle = NULL;
static StreamCtx **streams = NULL;
static int stream_count = 0;
static int stream_cap = 0;
static int g_next_async_id = 1;
static int g_sync_active = 0;
static CURL *g_sync_easy = NULL;
static CURLcode g_sync_result = CURLE_FAILED_INIT;
static int g_curl_performing = 0;

static void perform_transfers(int *running) {
  g_curl_performing++;
  curl_multi_perform(multi_handle, running);
  g_curl_performing--;
}

static void cancel_pending_streams(lua_State *L);
static int g_headless = 0;
static long long g_last_wait_render_ms = 0;

#define HTTP_WAIT_RENDER_INTERVAL_MS 16
#define HTTP_DEFAULT_TIMEOUT_MS 60000L
#define HTTP_CONNECT_TIMEOUT_MS 10000L
#define HTTP_LOW_SPEED_LIMIT 1L
#define HTTP_LOW_SPEED_TIME 60L
#define HTTP_MAX_RESPONSE_BYTES (10L * 1024L * 1024L)
#define HTTP_MAX_HEADER_BYTES (256L * 1024L)

int http_is_loading(void) {
  if (g_sync_active)
    return 1;
  for (int i = 0; i < stream_count; i++) {
    if (streams[i] && !streams[i]->background)
      return 1;
  }
  return 0;
}

int http_has_background_work(void) {
  for (int i = 0; i < stream_count; i++) {
    if (streams[i] && streams[i]->background)
      return 1;
  }
  return 0;
}

void http_set_headless(int headless) { g_headless = headless; }

static long long http_now_ms(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (long long)tv.tv_sec * 1000LL + (long long)tv.tv_usec / 1000LL;
}

static void http_wait_frame(void) {
  telemetry_poll();
  if (g_headless) {
    usleep(10000);
  } else {
    napms(10);
    long long now = http_now_ms();
    if (g_last_wait_render_ms == 0 ||
        now - g_last_wait_render_ms >= HTTP_WAIT_RENDER_INTERVAL_MS) {
      /* Nested waits (notably subagents) must service editor input too.
         This pump never polls HTTP or starts a nested agent dispatch. */
      tui_pump_blocking();
      g_last_wait_render_ms = now;
    }
  }
}

/*
 * CURLOPT_WRITEFUNCTION callback.
 * libcurl may invoke it multiple times per request, once per received chunk.
 * It must return the exact number of consumed bytes or curl will fail the
 * transfer.
 */
static size_t
write_cb(char *chunk_ptr,
         size_t size,
         size_t count,
         void *resp_data_ptr
) {
  RespBuf *buf = resp_data_ptr;
  size_t total = size * count;
  size_t max_size = buf->max_size ? buf->max_size : HTTP_MAX_RESPONSE_BYTES;
  if (total > max_size || buf->size + total > max_size) {
    buf->overflow = 1;
    return 0;
  }
  char *new_ptr = realloc(buf->data, buf->size + total + 1);

  if (!new_ptr)
    return 0;

  buf->data = new_ptr;
  memcpy(buf->data + buf->size, chunk_ptr, total);
  buf->size += total;
  buf->data[buf->size] = '\0';

  return total;
}

static struct curl_slist *parse_headers(lua_State *L, int index) {
  struct curl_slist *headers = NULL;

  if (lua_istable(L, index)) {
    lua_pushnil(L);
    while (lua_next(L, index) != 0) {
      const char *key = lua_tostring(L, -2);
      const char *val = lua_tostring(L, -1);
      if (key && val) {
        size_t header_len = strlen(key) + 2 + strlen(val) + 1;
        char *header = malloc(header_len);
        if (!header) {
          lua_pop(L, 1);
          curl_slist_free_all(headers);
          return NULL;
        }
        snprintf(header, header_len, "%s: %s", key, val);
        headers = curl_slist_append(headers, header);
        free(header);
      }
      lua_pop(L, 1);
    }
  }
  return headers;
}

static int lua_opt_background(lua_State *L, int index) {
  if (!lua_istable(L, index))
    return 0;
  lua_getfield(L, index, "background");
  int background = lua_toboolean(L, -1);
  lua_pop(L, 1);
  return background;
}

static void push_headers_table(lua_State *L, const char *raw_headers) {
  lua_newtable(L);
  if (!raw_headers)
    return;

  const char *line = raw_headers;
  while (*line) {
    const char *end = strstr(line, "\r\n");
    size_t len = end ? (size_t)(end - line) : strlen(line);
    if (len > 0) {
      const char *colon = memchr(line, ':', len);
      if (colon && colon > line) {
        size_t key_len = (size_t)(colon - line);
        size_t val_start = key_len + 1;
        while (val_start < len &&
               (line[val_start] == ' ' || line[val_start] == '\t')) {
          val_start++;
        }

        char key[256];
        size_t copy_key = key_len < sizeof(key) - 1 ? key_len : sizeof(key) - 1;
        for (size_t i = 0; i < copy_key; i++) {
          char c = line[i];
          if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
          key[i] = c;
        }
        key[copy_key] = '\0';

        lua_pushlstring(L, line + val_start, len - val_start);
        lua_setfield(L, -2, key);
      }
    }
    if (!end)
      break;
    line = end + 2;
  }
}

#ifdef CAPSTAN_HTTP_TESTING
static int g_test_failure = 0;
void http_test_fail_next(int failure) { g_test_failure = failure; }
static int http_test_take_failure(int failure) {
  if (g_test_failure != failure)
    return 0;
  g_test_failure = 0;
  return 1;
}
#endif

static CURL *http_easy_init(lua_State *L, struct curl_slist *headers,
                            int callback_ref) {
  CURL *easy;
#ifdef CAPSTAN_HTTP_TESTING
  easy = http_test_take_failure(HTTP_TEST_FAIL_EASY_INIT) ? NULL : curl_easy_init();
#else
  easy = curl_easy_init();
#endif
  if (!easy) {
    luaL_unref(L, LUA_REGISTRYINDEX, callback_ref);
    curl_slist_free_all(headers);
    luaL_error(L, "failed to initialize curl easy handle");
  }
  return easy;
}

static CURLcode http_sync_wait(lua_State *L, CURL *easy) {
  if (curl_multi_add_handle(multi_handle, easy) != CURLM_OK)
    return CURLE_FAILED_INIT;
  g_sync_active = 1;
  g_sync_easy = easy;
  g_sync_result = CURLE_FAILED_INIT;
  int still_running = 1;
  int foreground = !process_manager_task()[0];
  while (still_running) {
    if (foreground && process_manager_stop_requested()) {
      curl_multi_remove_handle(multi_handle, easy);
      g_sync_active = 0;
      g_sync_easy = NULL;
      return CURLE_ABORTED_BY_CALLBACK;
    }
    perform_transfers(&still_running);
    if (still_running)
      http_wait_frame();
  }
  http_poll(L);
  curl_multi_remove_handle(multi_handle, easy);
  g_sync_active = 0;
  g_sync_easy = NULL;
  return g_sync_result;
}

/* get(url, headers, options); post_response(url, body, headers, timeout, options).
   OAuth callers must set both https_only=true and follow_redirects=false. */
typedef struct {
  int https_only;
  int follow_redirects;
  int supplied;
} HttpOptions;

static HttpOptions parse_http_options(lua_State *L, int index, const char *url,
                                      int *background) {
  HttpOptions options = {0, 1, 0};
  if (lua_isnoneornil(L, index))
    return options;
  luaL_checktype(L, index, LUA_TTABLE);
  options.supplied = 1;
  lua_pushnil(L);
  while (lua_next(L, index)) {
    size_t len = 0;
    const char *key = lua_type(L, -2) == LUA_TSTRING ?
                      lua_tolstring(L, -2, &len) : NULL;
    int *value = NULL;
    if (key && len == 10 && memcmp(key, "https_only", 10) == 0)
      value = &options.https_only;
    else if (key && len == 16 && memcmp(key, "follow_redirects", 16) == 0)
      value = &options.follow_redirects;
    else if (background && key && len == 10 && memcmp(key, "background", 10) == 0)
      value = background;
    else
      luaL_argerror(L, index, "unknown HTTP option");
    if (!lua_isboolean(L, -1))
      luaL_argerror(L, index, "HTTP options must be boolean");
    *value = lua_toboolean(L, -1);
    lua_pop(L, 1);
  }
  if (options.https_only && !curl_strnequal(url, "https://", 8))
    luaL_argerror(L, 1, "https_only requires an HTTPS URL");
  return options;
}

static CURLcode apply_http_options(CURL *easy, HttpOptions options) {
  CURLcode rc = curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION,
                                 (long)options.follow_redirects);
  if (rc != CURLE_OK || !options.https_only)
    return rc;
#if LIBCURL_VERSION_NUM >= 0x075500
  rc = curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "https");
  if (rc == CURLE_OK)
    rc = curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
  rc = curl_easy_setopt(easy, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
  if (rc == CURLE_OK)
    rc = curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
#endif
  return rc;
}

static void configure_http_handle(CURL *easy, const char *url) {
  curl_easy_setopt(easy, CURLOPT_URL, url);
  curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 10L);
  curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, HTTP_CONNECT_TIMEOUT_MS);
  curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, HTTP_LOW_SPEED_LIMIT);
  curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, HTTP_LOW_SPEED_TIME);
#if LIBCURL_VERSION_NUM >= 0x075500
  curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
  curl_easy_setopt(easy, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
  curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif
}

static void stream_ctx_free(StreamCtx *ctx) {
  if (!ctx)
    return;
  free(ctx->body);
  free(ctx->response.data);
  free(ctx->response_headers.data);
  free(ctx);
}

static lua_State *http_callback_state(lua_State *L) {
  lua_rawgeti(L, LUA_REGISTRYINDEX, LUA_RIDX_MAINTHREAD);
  lua_State *main = lua_tothread(L, -1);
  lua_pop(L, 1);
  return main;
}

/* libcurl progress hook: returning nonzero aborts the transfer mid-flight, so
 * Esc ends a long response instead of waiting for the next chunk. */
static int stream_progress_cb(void *userdata, curl_off_t dltotal,
                              curl_off_t dlnow, curl_off_t ultotal,
                              curl_off_t ulnow) {
  StreamCtx *ctx = userdata;
  (void)dltotal;
  (void)dlnow;
  (void)ultotal;
  (void)ulnow;
  return ctx && (ctx->cancel_requested ||
                 (!ctx->background && process_manager_stop_requested()));
}

/* Streaming callback: forwards raw bytes to the Lua handler immediately. */
static size_t stream_write_cb(char *chunk_ptr, size_t size, size_t count,
                              void *userdata) {
  StreamCtx *ctx = userdata;
  size_t total = size * count;
  if (total == 0)
    return 0;
  ctx->chunk_count++;
  ctx->downloaded_bytes += total;

  if (ctx->response_mode)
    return write_cb(chunk_ptr, size, count, &ctx->response);

  long http_status = 0;
  (void)curl_easy_getinfo(ctx->easy, CURLINFO_RESPONSE_CODE, &http_status);
  int error_response = http_status > 0 &&
                       (http_status < 200 || http_status >= 300);

  size_t room = sizeof(ctx->err_buf) - 1 - ctx->err_len;
  if (room > 0) {
    size_t copy = total < room ? total : room;
    memcpy(ctx->err_buf + ctx->err_len, chunk_ptr, copy);
    ctx->err_len += copy;
    ctx->err_buf[ctx->err_len] = '\0';
  }
  if (error_response)
    return total;

  lua_getglobal(ctx->L, "debug");
  lua_getfield(ctx->L, -1, "traceback");
  lua_remove(ctx->L, -2);
  lua_rawgeti(ctx->L, LUA_REGISTRYINDEX, ctx->callback_ref);
  lua_pushlstring(ctx->L, chunk_ptr, total);
  lua_pushboolean(ctx->L, 0);

  int msgh = lua_gettop(ctx->L) - 3;
  if (lua_pcall(ctx->L, 2, 0, msgh) != LUA_OK) {
    if (g_headless)
      fprintf(stderr, "capstan stream error: %s\n", lua_tostring(ctx->L, -1));
    else
      popup_show_message("Stream Error", lua_tostring(ctx->L, -1), 1);
    lua_settop(ctx->L, msgh - 1);
    return 0;
  }
  lua_settop(ctx->L, msgh - 1);
  return total;
}

#ifdef CAPSTAN_HTTP_TESTING
/* Exercise the actual curl callback without a network server. */
int http_test_deliver_chunk(int async_id, const char *chunk) {
  for (int i = 0; i < stream_count; i++) {
    if (streams[i] && streams[i]->async_id == async_id) {
      size_t len = strlen(chunk);
      g_curl_performing++;
      size_t written = stream_write_cb((char *)chunk, 1, len, streams[i]);
      g_curl_performing--;
      return written == len;
    }
  }
  return 0;
}
#endif

/*
 * http.post_stream(url, body, headers, callback[, timeout_ms[, options]])
 * callback(raw_chunk, is_done) is invoked for every received chunk. Completion
 * uses callback(nil, true, error, body_or_nil, headers, metadata); metadata
 * contains status, transport timings, byte counts, and chunk count.
 * options.background keeps metadata/background streams out of the visible
 * loading state and user-triggered stream cancellation.
 * Returns async_id.
 */
static void stream_dispose(StreamCtx *ctx) {
  luaL_unref(ctx->L, LUA_REGISTRYINDEX, ctx->callback_ref);
  curl_slist_free_all(ctx->headers);
  curl_easy_cleanup(ctx->easy);
  stream_ctx_free(ctx);
}

static int stream_register(lua_State *L, StreamCtx *ctx) {
  if (stream_count >= stream_cap) {
    int new_cap = stream_cap ? stream_cap * 2 : 4;
    StreamCtx **new_streams;
#ifdef CAPSTAN_HTTP_TESTING
    new_streams = http_test_take_failure(HTTP_TEST_FAIL_REGISTRY) ? NULL :
        realloc(streams, new_cap * sizeof(StreamCtx *));
#else
    new_streams = realloc(streams, new_cap * sizeof(StreamCtx *));
#endif
    if (!new_streams) {
      stream_dispose(ctx);
      return luaL_error(L, "failed to allocate stream registry");
    }
    streams = new_streams;
    stream_cap = new_cap;
  }

  CURLMcode rc;
#ifdef CAPSTAN_HTTP_TESTING
  rc = http_test_take_failure(HTTP_TEST_FAIL_ADD_HANDLE) ? CURLM_OUT_OF_MEMORY :
      curl_multi_add_handle(multi_handle, ctx->easy);
#else
  rc = curl_multi_add_handle(multi_handle, ctx->easy);
#endif
  if (rc != CURLM_OK) {
    stream_dispose(ctx);
    return luaL_error(L, "failed to register curl easy handle: %s",
                      curl_multi_strerror(rc));
  }
  ctx->async_id = g_next_async_id;
  g_next_async_id = g_next_async_id == INT_MAX ? 1 : g_next_async_id + 1;
  streams[stream_count++] = ctx;
  lua_pushinteger(L, ctx->async_id);
  return 1;
}

static int http_post_async(lua_State *L, int response_mode) {
  const char *url = luaL_checkstring(L, 1);
  const char *body = NULL;
  size_t body_len = 0;

  if (lua_gettop(L) >= 2 && !lua_isnil(L, 2)) {
    body = luaL_checklstring(L, 2, &body_len);
  }

  lua_Integer timeout_ms = luaL_optinteger(L, response_mode ? 4 : 5,
                                          response_mode ? 30000 : 0);
  luaL_argcheck(L, timeout_ms <= LONG_MAX, response_mode ? 4 : 5,
                "timeout out of range");
  int background = 0;
  HttpOptions options = {0, 1, 0};
  if (response_mode)
    background = lua_opt_background(L, 6);
  else
    options = parse_http_options(L, 6, url, &background);
  int callback_index = response_mode ? 5 : 4;

  luaL_checktype(L, callback_index, LUA_TFUNCTION);
  struct curl_slist *headers = parse_headers(L, 3);
  lua_pushvalue(L, callback_index);
  int callback_ref = luaL_ref(L, LUA_REGISTRYINDEX);

  CURL *easy = http_easy_init(L, headers, callback_ref);

  StreamCtx *ctx = calloc(1, sizeof(StreamCtx));
  if (!ctx) {
    luaL_unref(L, LUA_REGISTRYINDEX, callback_ref);
    curl_slist_free_all(headers);
    curl_easy_cleanup(easy);
    return luaL_error(L, "%s", response_mode ?
                      "failed to allocate async response context" :
                      "failed to allocate stream context");
  }
  ctx->easy = easy;
  ctx->L = http_callback_state(L);
  ctx->callback_ref = callback_ref;
  ctx->headers = headers;
  ctx->response_mode = response_mode;
  ctx->background = background;
  ctx->response.max_size = HTTP_MAX_RESPONSE_BYTES;
  ctx->response_headers.max_size = HTTP_MAX_HEADER_BYTES;

  configure_http_handle(easy, url);
  curl_easy_setopt(easy, CURLOPT_POST, 1L);
  if (timeout_ms > 0)
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, (long)timeout_ms);
  if (body) {
    ctx->body = malloc(body_len + 1);
    if (!ctx->body) {
      stream_dispose(ctx);
      return luaL_error(L, "%s", response_mode ?
                        "failed to allocate async response body" :
                        "failed to allocate stream request body");
    }
    memcpy(ctx->body, body, body_len);
    ctx->body[body_len] = '\0';
    ctx->body_len = body_len;
    curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE, (long)body_len);
    curl_easy_setopt(easy, CURLOPT_POSTFIELDS, ctx->body);
  }
  if (headers) {
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
  }

  curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, stream_progress_cb);
  curl_easy_setopt(easy, CURLOPT_XFERINFODATA, ctx);
  curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, stream_write_cb);
  curl_easy_setopt(easy, CURLOPT_WRITEDATA, ctx);
  curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, write_cb);
  curl_easy_setopt(easy, CURLOPT_HEADERDATA, &ctx->response_headers);

  CURLcode rc = apply_http_options(easy, options);
  if (rc != CURLE_OK) {
    stream_dispose(ctx);
    return luaL_error(L, "failed to configure HTTP options: %s",
                      curl_easy_strerror(rc));
  }
  return stream_register(L, ctx);
}

static int l_http_post(lua_State *L) {
  const char *url = luaL_checkstring(L, 1);
  const char *body = NULL;
  size_t body_len = 0;

  if (lua_gettop(L) >= 2 && !lua_isnil(L, 2)) {
    body = luaL_checklstring(L, 2, &body_len);
  }

  struct curl_slist *headers = parse_headers(L, 3);

  CURL *easy = http_easy_init(L, headers, LUA_NOREF);
  configure_http_handle(easy, url);
  curl_easy_setopt(easy, CURLOPT_POST, 1L);
  curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, HTTP_DEFAULT_TIMEOUT_MS);

  if (body) {
    curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE, (long)body_len);
    curl_easy_setopt(easy, CURLOPT_POSTFIELDS, body);
  }

  if (headers) {
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
  }

  RespBuf response = {0};
  response.max_size = HTTP_MAX_RESPONSE_BYTES;
  curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write_cb);
  curl_easy_setopt(easy, CURLOPT_WRITEDATA, &response);

  http_sync_wait(L, easy);

  long status = 0;
  curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
  if (response.overflow) {
    lua_pushinteger(L, 0);
    lua_pushliteral(L, "Response too large");
  } else {
    lua_pushinteger(L, status);
    lua_pushstring(L, response.data ? response.data : "");
  }
  free(response.data);
  curl_slist_free_all(headers);
  curl_easy_cleanup(easy);
  return 2;
}

static int l_http_post_response(lua_State *L) {
  const char *url = luaL_checkstring(L, 1);
  const char *body = NULL;
  size_t body_len = 0;

  if (lua_gettop(L) >= 2 && !lua_isnil(L, 2)) {
    body = luaL_checklstring(L, 2, &body_len);
  }

  HttpOptions options = parse_http_options(L, 5, url, NULL);
  lua_Integer timeout_ms = luaL_optinteger(L, 4, 30000);
  luaL_argcheck(L, timeout_ms <= LONG_MAX, 4, "timeout out of range");
  struct curl_slist *headers = parse_headers(L, 3);

  CURL *easy = http_easy_init(L, headers, LUA_NOREF);
  configure_http_handle(easy, url);
  curl_easy_setopt(easy, CURLOPT_POST, 1L);
  curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS,
                   (long)(timeout_ms > 0 ? timeout_ms : HTTP_DEFAULT_TIMEOUT_MS));

  if (body) {
    curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE, (long)body_len);
    curl_easy_setopt(easy, CURLOPT_POSTFIELDS, body);
  }

  if (headers) {
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
  }

  RespBuf response = {0};
  RespBuf response_headers = {0};
  response.max_size = HTTP_MAX_RESPONSE_BYTES;
  response_headers.max_size = HTTP_MAX_HEADER_BYTES;
  curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write_cb);
  curl_easy_setopt(easy, CURLOPT_WRITEDATA, &response);
  curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, write_cb);
  curl_easy_setopt(easy, CURLOPT_HEADERDATA, &response_headers);

  CURLcode rc = apply_http_options(easy, options);
  if (rc == CURLE_OK)
    rc = http_sync_wait(L, easy);
  const char *error = response.overflow ? "Response too large" :
      response_headers.overflow ? "Response headers too large" :
      rc != CURLE_OK ? curl_easy_strerror(rc) : NULL;

  long status = 0;
  curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);

  lua_newtable(L);
  if (error) {
    lua_pushstring(L, error);
    lua_setfield(L, -2, "error");
  }

  lua_pushinteger(L, error ? 0 : status);
  lua_setfield(L, -2, "status");

  lua_pushstring(L, error ? error : (response.data ? response.data : ""));
  lua_setfield(L, -2, "body");

  push_headers_table(L, error ? NULL : response_headers.data);
  lua_setfield(L, -2, "headers");

  free(response.data);
  free(response_headers.data);
  curl_slist_free_all(headers);
  curl_easy_cleanup(easy);
  return 1;
}

static int l_http_delete_response(lua_State *L) {
  const char *url = luaL_checkstring(L, 1);
  struct curl_slist *headers = parse_headers(L, 2);
  lua_Integer timeout_ms = luaL_optinteger(L, 3, 30000);

  CURL *easy = http_easy_init(L, headers, LUA_NOREF);
  configure_http_handle(easy, url);
  curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, "DELETE");
  curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS,
                   (long)(timeout_ms > 0 ? timeout_ms : HTTP_DEFAULT_TIMEOUT_MS));
  if (headers)
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);

  RespBuf response = {0};
  RespBuf response_headers = {0};
  response.max_size = HTTP_MAX_RESPONSE_BYTES;
  response_headers.max_size = HTTP_MAX_HEADER_BYTES;
  curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write_cb);
  curl_easy_setopt(easy, CURLOPT_WRITEDATA, &response);
  curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, write_cb);
  curl_easy_setopt(easy, CURLOPT_HEADERDATA, &response_headers);

  http_sync_wait(L, easy);

  long status = 0;
  curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
  lua_newtable(L);
  lua_pushinteger(L, response.overflow ? 0 : status);
  lua_setfield(L, -2, "status");
  lua_pushstring(L, response.overflow ? "Response too large" :
                                      (response.data ? response.data : ""));
  lua_setfield(L, -2, "body");
  push_headers_table(L, response_headers.data);
  lua_setfield(L, -2, "headers");

  free(response.data);
  free(response_headers.data);
  curl_slist_free_all(headers);
  curl_easy_cleanup(easy);
  return 1;
}

static int l_http_post_response_async(lua_State *L) {
  return http_post_async(L, 1);
}

static int l_http_post_stream(lua_State *L) {
  return http_post_async(L, 0);
}

static int l_http_get(lua_State *L) {
  const char *url = luaL_checkstring(L, 1);
  HttpOptions options = parse_http_options(L, 3, url, NULL);
  struct curl_slist *headers = parse_headers(L, 2);

  CURL *easy = http_easy_init(L, headers, LUA_NOREF);
  configure_http_handle(easy, url);
  if (headers) {
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
  }

  RespBuf response = {0};
  response.max_size = HTTP_MAX_RESPONSE_BYTES;
  curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write_cb);
  curl_easy_setopt(easy, CURLOPT_WRITEDATA, &response);

  RespBuf response_headers = {0};
  response_headers.max_size = HTTP_MAX_HEADER_BYTES;
  if (options.supplied) {
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, HTTP_DEFAULT_TIMEOUT_MS);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, write_cb);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, &response_headers);
  }
  CURLcode rc = apply_http_options(easy, options);
  if (rc == CURLE_OK)
    rc = http_sync_wait(L, easy);
  const char *error = response.overflow ? "Response too large" :
      response_headers.overflow ? "Response headers too large" :
      rc != CURLE_OK ? curl_easy_strerror(rc) : NULL;

  long status = 0;
  curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
  lua_pushinteger(L, error ? 0 : status);
  lua_pushstring(L, error ? error : (response.data ? response.data : ""));

  free(response_headers.data);
  free(response.data);
  curl_slist_free_all(headers);
  curl_easy_cleanup(easy);
  return 2;
}

static int l_http_background_wait_safe(lua_State *L) {
  lua_pushboolean(L, !g_curl_performing && !g_sync_active);
  return 1;
}

static int l_http_poll(lua_State *L) {
  lua_pushinteger(L, http_poll(L));
  return 1;
}

static int l_http_wait_frame(lua_State *L) {
  (void)L;
  http_wait_frame();
  return 0;
}

static int l_http_is_loading(lua_State *L) {
  lua_pushboolean(L, http_is_loading());
  return 1;
}

/*
 * Called from the main loop on each iteration.
 * Advances curl_multi, delivers Lua callbacks for new chunks, and on stream
 * completion invokes the callback with (nil, true) before releasing resources.
 */
static void set_stream_ms(lua_State *L, const char *name, double seconds) {
  if (seconds < 0.0)
    return;
  lua_pushinteger(L, (lua_Integer)(seconds * 1000.0));
  lua_setfield(L, -2, name);
}

static void set_stream_phase_ms(lua_State *L, const char *name,
                                double started, double finished) {
  if (started < 0.0 || finished < started)
    return;
  lua_pushinteger(L, (lua_Integer)((finished - started) * 1000.0));
  lua_setfield(L, -2, name);
}

static void push_stream_metadata(lua_State *L, long http_status,
                                 CURLcode curl_rc, double name_lookup,
                                 double connect, double app_connect,
                                 double pre_transfer, double start_transfer,
                                 double total, curl_off_t uploaded_bytes,
                                 curl_off_t downloaded_bytes,
                                 size_t chunk_count, long redirect_count) {
  lua_newtable(L);
  if (http_status > 0) {
    lua_pushinteger(L, http_status);
    lua_setfield(L, -2, "http_status");
  }
  lua_pushinteger(L, (lua_Integer)curl_rc);
  lua_setfield(L, -2, "curl_code");
  set_stream_ms(L, "namelookup_elapsed_ms", name_lookup);
  set_stream_ms(L, "connect_elapsed_ms", connect);
  set_stream_ms(L, "appconnect_elapsed_ms", app_connect);
  set_stream_ms(L, "pretransfer_elapsed_ms", pre_transfer);
  set_stream_ms(L, "starttransfer_elapsed_ms", start_transfer);
  set_stream_ms(L, "total_ms", total);
  if (redirect_count == 0) {
    set_stream_ms(L, "dns_ms", name_lookup);
    set_stream_phase_ms(L, "tcp_connect_ms", name_lookup, connect);
    set_stream_phase_ms(L, "tls_handshake_ms", connect, app_connect);
    double setup_base = app_connect > 0.0 ? app_connect : connect;
    set_stream_phase_ms(L, "request_setup_ms", setup_base, pre_transfer);
    set_stream_phase_ms(L, "upload_and_server_wait_ms", pre_transfer,
                        start_transfer);
    set_stream_phase_ms(L, "download_ms", start_transfer, total);
  }
  set_stream_ms(L, "ttfb_ms", start_transfer);
  lua_pushinteger(L, (lua_Integer)uploaded_bytes);
  lua_setfield(L, -2, "uploaded_bytes");
  lua_pushinteger(L, (lua_Integer)downloaded_bytes);
  lua_setfield(L, -2, "downloaded_bytes");
  lua_pushinteger(L, (lua_Integer)chunk_count);
  lua_setfield(L, -2, "chunk_count");
  lua_pushinteger(L, (lua_Integer)redirect_count);
  lua_setfield(L, -2, "redirect_count");
}

static int http_poll_impl(lua_State *L, int max_callbacks) {
  /* Chunk and completion callbacks must use the same durable VM stack even
     when a coroutine pumps HTTP during a cooperative wait. */
  L = http_callback_state(L);
  telemetry_poll();
  if (!multi_handle)
    return 0;

  int still_running;
  perform_transfers(&still_running);

  int had_events = 0;
  CURLMsg *msg;
  int msgs_in_queue;
  int callbacks = 0;

  while ((msg = curl_multi_info_read(multi_handle, &msgs_in_queue))) {
    if (msg->msg != CURLMSG_DONE)
      continue;

    StreamCtx *found = NULL;
    int found_idx = -1;
    for (int i = 0; i < stream_count; i++) {
      if (streams[i] && streams[i]->easy == msg->easy_handle) {
        found = streams[i];
        found_idx = i;
        break;
      }
    }

    if (!found) {
      if (msg->easy_handle == g_sync_easy)
        g_sync_result = msg->data.result;
      continue;
    }

    int cb_ref = found->callback_ref;
    struct curl_slist *h = found->headers;
    CURL *e = found->easy;
    char *err_body = NULL;
    if (found->err_len > 0) {
      err_body = malloc(found->err_len + 1);
      memcpy(err_body, found->err_buf, found->err_len + 1);
    }

    long http_status = 0;
    curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &http_status);
    CURLcode curl_rc = msg->data.result;
    int response_mode = found->response_mode;
    double name_lookup = -1.0, connect = -1.0, app_connect = -1.0;
    double pre_transfer = -1.0, start_transfer = -1.0, total = -1.0;
    curl_off_t uploaded_bytes = 0, downloaded_bytes = 0;
    long redirect_count = 0;
    curl_easy_getinfo(e, CURLINFO_NAMELOOKUP_TIME, &name_lookup);
    curl_easy_getinfo(e, CURLINFO_CONNECT_TIME, &connect);
    curl_easy_getinfo(e, CURLINFO_APPCONNECT_TIME, &app_connect);
    curl_easy_getinfo(e, CURLINFO_PRETRANSFER_TIME, &pre_transfer);
    curl_easy_getinfo(e, CURLINFO_STARTTRANSFER_TIME, &start_transfer);
    curl_easy_getinfo(e, CURLINFO_TOTAL_TIME, &total);
    curl_easy_getinfo(e, CURLINFO_SIZE_UPLOAD_T, &uploaded_bytes);
    curl_easy_getinfo(e, CURLINFO_SIZE_DOWNLOAD_T, &downloaded_bytes);
    curl_easy_getinfo(e, CURLINFO_REDIRECT_COUNT, &redirect_count);

    curl_multi_remove_handle(multi_handle, e);
    streams[found_idx] = NULL;
    curl_slist_free_all(h);
    curl_easy_cleanup(e);

    lua_getglobal(L, "debug");
    lua_getfield(L, -1, "traceback");
    lua_remove(L, -2);
    lua_rawgeti(L, LUA_REGISTRYINDEX, cb_ref);

    int nargs = 0;
    if (response_mode) {
      if (found->response.overflow) {
        lua_pushnil(L);
        lua_pushliteral(L, "Response too large");
        nargs = 2;
      } else if (curl_rc != CURLE_OK) {
        lua_pushnil(L);
        lua_pushfstring(L, "Connection error: %s", curl_easy_strerror(curl_rc));
        nargs = 2;
      } else {
        lua_newtable(L);
        lua_pushinteger(L, http_status);
        lua_setfield(L, -2, "status");
        lua_pushstring(L, found->response.data ? found->response.data : "");
        lua_setfield(L, -2, "body");
        push_headers_table(L, found->response_headers.data);
        lua_setfield(L, -2, "headers");
        lua_pushnil(L);
        nargs = 2;
      }
    } else {
      lua_pushnil(L);
      lua_pushboolean(L, 1);

      nargs = 2;
      int has_error = 0;
      if (curl_rc != CURLE_OK) {
        nargs = 3;
        has_error = 1;
        lua_pushfstring(L, "Connection error: %s", curl_easy_strerror(curl_rc));
      } else if (http_status > 0 && (http_status < 200 || http_status >= 300)) {
        nargs = 3;
        has_error = 1;
        lua_pushfstring(L, "HTTP %d", (int)http_status);
      }

      if (has_error) {
        if (err_body)
          lua_pushstring(L, err_body);
        else
          lua_pushnil(L);
        push_headers_table(L, found->response_headers.data);
      } else {
        lua_pushnil(L);
        lua_pushnil(L);
        lua_pushnil(L);
      }
      push_stream_metadata(L, http_status, curl_rc, name_lookup, connect,
                           app_connect, pre_transfer, start_transfer, total,
                           uploaded_bytes, downloaded_bytes, found->chunk_count,
                           redirect_count);
      nargs = 6;
    }

    int msgh = lua_gettop(L) - nargs - 1;

    if (lua_pcall(L, nargs, 0, msgh) != LUA_OK) {
      if (g_headless)
        fprintf(stderr, "capstan stream error: %s\n", lua_tostring(L, -1));
      else
        popup_show_message("Stream Error", lua_tostring(L, -1), 1);
      lua_settop(L, lua_gettop(L) - 2);
    } else {
      lua_settop(L, lua_gettop(L) - 1);
    }

    free(err_body);
    stream_ctx_free(found);

    luaL_unref(L, LUA_REGISTRYINDEX, cb_ref);

    had_events = 1;
    callbacks++;
    if (max_callbacks > 0 && callbacks >= max_callbacks)
      break;
  }

  int write_idx = 0;
  for (int i = 0; i < stream_count; i++) {
    if (streams[i] != NULL) {
      streams[write_idx++] = streams[i];
    }
  }
  stream_count = write_idx;

  return had_events;
}

int http_poll_limited(lua_State *L, int max_callbacks) {
  if (g_curl_performing) return 0;
  cancel_pending_streams(L);
  static int poll_depth = 0;
  int outer = poll_depth++ == 0;
  /* Never enter Lua scheduling from rendering, a modal HTTP wait, or a
     recursively pumped tool callback. Run before curl owns callback memory. */
  if (outer && !g_sync_active) {
    int top = lua_gettop(L);
    lua_getglobal(L, "agent_background_poll");
    if (lua_isfunction(L, -1) && lua_pcall(L, 0, 0, 0) != LUA_OK) {
      log_event("background", lua_tostring(L, -1) ? lua_tostring(L, -1) : "background poll failed");
    }
    lua_settop(L, top);
  }
  int events = http_poll_impl(L, max_callbacks);
  cancel_pending_streams(L);
  poll_depth--;
  return events;
}

int http_poll(lua_State *L) { return http_poll_limited(L, 0); }

static void compact_streams(void) {
  int write_idx = 0;
  for (int i = 0; i < stream_count; i++) {
    if (streams[i] != NULL)
      streams[write_idx++] = streams[i];
  }
  stream_count = write_idx;
}

static void cancel_stream_at(lua_State *L, int index) {
  StreamCtx *ctx = streams[index];
  if (g_curl_performing) {
    ctx->cancel_requested = 1;
    return;
  }
  curl_multi_remove_handle(multi_handle, ctx->easy);
  (void)L;
  stream_dispose(ctx);
  streams[index] = NULL;
}

static void cancel_pending_streams(lua_State *L) {
  if (g_curl_performing) return;
  for (int i = 0; i < stream_count; i++)
    if (streams[i] && streams[i]->cancel_requested) cancel_stream_at(L, i);
  compact_streams();
}

static int l_http_cancel(lua_State *L) {
  lua_Integer requested_id = luaL_checkinteger(L, 1);
  if (requested_id < 1 || requested_id > INT_MAX) {
    lua_pushboolean(L, 0);
    return 1;
  }
  int async_id = (int)requested_id;
  for (int i = 0; i < stream_count; i++) {
    if (streams[i] && streams[i]->async_id == async_id) {
      cancel_stream_at(L, i);
      compact_streams();
      lua_pushboolean(L, 1);
      return 1;
    }
  }
  lua_pushboolean(L, 0);
  return 1;
}

int http_cancel_streams(lua_State *L) {
  if (!multi_handle || stream_count == 0)
    return 0;

  int canceled = 0;
  for (int i = 0; i < stream_count; i++) {
    StreamCtx *ctx = streams[i];
    if (!ctx || ctx->background)
      continue;
    cancel_stream_at(L, i);
    canceled++;
  }

  compact_streams();
  return canceled;
}

void http_init(lua_State *L) {
  curl_global_init(CURL_GLOBAL_DEFAULT);
  multi_handle = curl_multi_init();

  lua_newtable(L);

  lua_pushcfunction(L, l_http_get);
  lua_setfield(L, -2, "get");

  lua_pushcfunction(L, l_http_post);
  lua_setfield(L, -2, "post");

  lua_pushcfunction(L, l_http_post_response);
  lua_setfield(L, -2, "post_response");

  lua_pushcfunction(L, l_http_delete_response);
  lua_setfield(L, -2, "delete_response");

  lua_pushcfunction(L, l_http_post_response_async);
  lua_setfield(L, -2, "post_response_async");

  lua_pushcfunction(L, l_http_post_stream);
  lua_setfield(L, -2, "post_stream");

  lua_pushcfunction(L, l_http_poll);
  lua_setfield(L, -2, "poll");

  lua_pushcfunction(L, l_http_background_wait_safe);
  lua_setfield(L, -2, "background_wait_safe");

  lua_pushcfunction(L, l_http_cancel);
  lua_setfield(L, -2, "cancel");

  lua_pushcfunction(L, l_http_wait_frame);
  lua_setfield(L, -2, "wait_frame");

  lua_pushcfunction(L, l_http_is_loading);
  lua_setfield(L, -2, "is_loading");

  lua_setglobal(L, "http");
}

void http_cleanup(void) {
  if (multi_handle) {
    curl_multi_cleanup(multi_handle);
    multi_handle = NULL;
  }
  free(streams);
  streams = NULL;
  stream_count = 0;
  stream_cap = 0;
  g_next_async_id = 1;
  curl_global_cleanup();
}
