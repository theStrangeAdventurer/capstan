#include "http.h"
#include "munit.h"
#include "process_manager.h"
#include <arpa/inet.h>
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int stream_done_calls;
static int stream_last_argc;
static int stream_last_is_done;
static int stream_last_has_err;
static int stream_last_has_body;
static int stream_last_has_headers;
static int stream_last_has_request_id;
static int stream_seen_data;
static int stream_metadata_status;
static int stream_metadata_has_ttfb;
static int stream_metadata_has_tls;
static int stream_metadata_has_upload_wait;
static int stream_metadata_redirect_count;
static int response_done_calls;
static int response_status;
static int response_has_session;

static int wait_pump_calls;
static int wait_render_calls;

void render_all(void) { wait_render_calls++; }
void tui_pump_blocking(void) { wait_pump_calls++; }

int napms(int ms) {
  usleep((useconds_t)ms * 1000);
  return 0;
}

void popup_show_message(const char *title, const char *text, int is_error) {
  (void)title;
  (void)text;
  (void)is_error;
}

static void read_request(int fd) {
  char buf[1024];
  (void)read(fd, buf, sizeof(buf));
}

static void write_all(int fd, const char *s) {
  size_t len = strlen(s);
  while (len > 0) {
    ssize_t n = write(fd, s, len);
    if (n <= 0)
      return;
    s += n;
    len -= (size_t)n;
  }
}

static int accept_one(int server_fd) {
  struct sockaddr_in addr;
  socklen_t addr_len = sizeof(addr);
  return accept(server_fd, (struct sockaddr *)&addr, &addr_len);
}

static pid_t start_redirect_server_mode(int *port_out, int no_follow) {
  int server_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (server_fd < 0)
    return -1;

  int yes = 1;
  setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  addr.sin_port = htons(0);
  if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(server_fd);
    return -1;
  }
  if (listen(server_fd, 2) != 0) {
    close(server_fd);
    return -1;
  }

  socklen_t addr_len = sizeof(addr);
  if (getsockname(server_fd, (struct sockaddr *)&addr, &addr_len) != 0) {
    close(server_fd);
    return -1;
  }
  *port_out = ntohs(addr.sin_port);

  pid_t pid = fork();
  if (pid < 0) {
    close(server_fd);
    return -1;
  }
  if (pid == 0) {
    char redirect[512];
    snprintf(redirect, sizeof(redirect),
             "HTTP/1.1 302 Found\r\n"
             "Location: http://127.0.0.1:%d/final\r\n"
             "Content-Length: 0\r\n"
             "Connection: close\r\n"
             "\r\n",
             *port_out);

    int first = accept_one(server_fd);
    if (first >= 0) {
      read_request(first);
      write_all(first, redirect);
      close(first);
    }

    if (no_follow) {
      struct pollfd pending = {server_fd, POLLIN, 0};
      int ready = poll(&pending, 1, 200);
      close(server_fd);
      _exit(ready == 0 ? 0 : 1);
    }
    int second = accept_one(server_fd);
    if (second >= 0) {
      read_request(second);
      write_all(second,
                "HTTP/1.1 200 OK\r\n"
                "Content-Length: 10\r\n"
                "Connection: close\r\n"
                "\r\n"
                "redirected");
      close(second);
    }

    close(server_fd);
    _exit(0);
  }

  close(server_fd);
  return pid;
}

static pid_t start_redirect_server(int *port_out) {
  return start_redirect_server_mode(port_out, 0);
}

static pid_t start_stream_server(int *port_out, int error_response) {
  int server_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (server_fd < 0)
    return -1;

  int yes = 1;
  setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  addr.sin_port = htons(0);
  if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(server_fd);
    return -1;
  }
  if (listen(server_fd, 1) != 0) {
    close(server_fd);
    return -1;
  }

  socklen_t addr_len = sizeof(addr);
  if (getsockname(server_fd, (struct sockaddr *)&addr, &addr_len) != 0) {
    close(server_fd);
    return -1;
  }
  *port_out = ntohs(addr.sin_port);

  pid_t pid = fork();
  if (pid < 0) {
    close(server_fd);
    return -1;
  }
  if (pid == 0) {
    int client = accept_one(server_fd);
    if (client >= 0) {
      read_request(client);
      if (error_response == 2) {
        const char *body =
            "data: {\"choices\":[{\"delta\":{\"content\":\"not output\"}}]}\n\n";
        char response[512];
        snprintf(response, sizeof(response),
                 "HTTP/1.1 500 Internal Server Error\r\n"
                 "Content-Type: text/event-stream\r\n"
                 "X-Request-Id: req-empty-body\r\n"
                 "Content-Length: %zu\r\n"
                 "Connection: close\r\n"
                 "\r\n%s",
                 strlen(body), body);
        write_all(client, response);
      } else if (error_response) {
        write_all(client,
                  "HTTP/1.1 400 Bad Request\r\n"
                  "Content-Type: application/json\r\n"
                  "X-Request-Id: req-empty-body\r\n"
                  "Content-Length: 0\r\n"
                  "Connection: close\r\n"
                  "\r\n");
      } else {
        write_all(client,
                  "HTTP/1.1 200 OK\r\n"
                  "Content-Type: text/event-stream\r\n"
                  "Connection: close\r\n"
                  "\r\n"
                  "data: hello\n\n");
      }
      close(client);
    }
    close(server_fd);
    _exit(0);
  }

  close(server_fd);
  return pid;
}

static pid_t start_post_response_server(int *port_out) {
  int server_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (server_fd < 0)
    return -1;

  int yes = 1;
  setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  addr.sin_port = htons(0);
  if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(server_fd);
    return -1;
  }
  if (listen(server_fd, 1) != 0) {
    close(server_fd);
    return -1;
  }

  socklen_t addr_len = sizeof(addr);
  if (getsockname(server_fd, (struct sockaddr *)&addr, &addr_len) != 0) {
    close(server_fd);
    return -1;
  }
  *port_out = ntohs(addr.sin_port);

  pid_t pid = fork();
  if (pid < 0) {
    close(server_fd);
    return -1;
  }
  if (pid == 0) {
    int client = accept_one(server_fd);
    if (client >= 0) {
      read_request(client);
      write_all(client,
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Mcp-Session-Id: session-123\r\n"
                "Content-Length: 11\r\n"
                "Connection: close\r\n"
                "\r\n"
                "{\"ok\":true}");
      close(client);
    }
    close(server_fd);
    _exit(0);
  }

  close(server_fd);
  return pid;
}

static int stream_capture_callback(lua_State *L) {
  int argc = lua_gettop(L);
  if (argc >= 1 && lua_isstring(L, 1))
    stream_seen_data = 1;
  if (argc >= 2 && lua_toboolean(L, 2)) {
    stream_done_calls++;
    stream_last_argc = argc;
    stream_last_is_done = 1;
    stream_last_has_err = argc >= 3 && !lua_isnil(L, 3);
    stream_last_has_body = argc >= 4 && !lua_isnil(L, 4);
    stream_last_has_headers = argc >= 5 && lua_istable(L, 5);
    if (stream_last_has_headers) {
      lua_getfield(L, 5, "x-request-id");
      stream_last_has_request_id =
          lua_isstring(L, -1) &&
          strcmp(lua_tostring(L, -1), "req-empty-body") == 0;
      lua_pop(L, 1);
    }
    if (argc >= 6 && lua_istable(L, 6)) {
      lua_getfield(L, 6, "http_status");
      stream_metadata_status =
          lua_isinteger(L, -1) ? (int)lua_tointeger(L, -1) : 0;
      lua_pop(L, 1);
      lua_getfield(L, 6, "ttfb_ms");
      stream_metadata_has_ttfb = lua_isinteger(L, -1);
      lua_pop(L, 1);
      lua_getfield(L, 6, "tls_handshake_ms");
      stream_metadata_has_tls = !lua_isnil(L, -1);
      lua_pop(L, 1);
      lua_getfield(L, 6, "upload_and_server_wait_ms");
      stream_metadata_has_upload_wait = !lua_isnil(L, -1);
      lua_pop(L, 1);
      lua_getfield(L, 6, "redirect_count");
      stream_metadata_redirect_count =
          lua_isinteger(L, -1) ? (int)lua_tointeger(L, -1) : -1;
      lua_pop(L, 1);
    }
  }
  return 0;
}

static int response_capture_callback(lua_State *L) {
  response_done_calls++;
  if (lua_istable(L, 1)) {
    lua_getfield(L, 1, "status");
    response_status = (int)lua_tointeger(L, -1);
    lua_pop(L, 1);

    lua_getfield(L, 1, "headers");
    if (lua_istable(L, -1)) {
      lua_getfield(L, -1, "mcp-session-id");
      response_has_session = lua_isstring(L, -1);
      lua_pop(L, 1);
    }
    lua_pop(L, 1);
  }
  return 0;
}

static lua_Integer start_background_response(lua_State *L) {
  lua_getglobal(L, "http");
  lua_getfield(L, -1, "post_response_async");
  lua_pushliteral(L, "http://127.0.0.1:1/pending");
  lua_pushliteral(L, "{}");
  lua_newtable(L);
  lua_pushinteger(L, 30000);
  lua_pushcfunction(L, response_capture_callback);
  lua_newtable(L);
  lua_pushboolean(L, 1);
  lua_setfield(L, -2, "background");
  munit_assert_int(lua_pcall(L, 6, 1, 0), ==, LUA_OK);
  lua_Integer async_id = lua_tointeger(L, -1);
  lua_pop(L, 2);
  return async_id;
}

static int cancel_async_response(lua_State *L, lua_Integer async_id) {
  lua_getglobal(L, "http");
  lua_getfield(L, -1, "cancel");
  lua_pushinteger(L, async_id);
  munit_assert_int(lua_pcall(L, 1, 1, 0), ==, LUA_OK);
  int canceled = lua_toboolean(L, -1);
  lua_pop(L, 2);
  return canceled;
}

static MunitResult test_http_get_follows_redirect(const MunitParameter params[],
                                                  void *data) {
  (void)params;
  (void)data;

  int port = 0;
  pid_t server_pid = start_redirect_server(&port);
  if (server_pid < 0)
    return MUNIT_SKIP;

  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  http_init(L);

  char url[256];
  snprintf(url, sizeof(url), "http://127.0.0.1:%d/start", port);

  lua_getglobal(L, "http");
  lua_getfield(L, -1, "get");
  lua_pushstring(L, url);
  int rc = lua_pcall(L, 1, 2, 0);
  munit_assert_int(rc, ==, LUA_OK);

  munit_assert_int((int)lua_tointeger(L, -2), ==, 200);
  munit_assert_string_equal(lua_tostring(L, -1), "redirected");

  lua_pop(L, 3);
  http_cleanup();
  lua_close(L);

  int status = 0;
  waitpid(server_pid, &status, 0);
  munit_assert_true(WIFEXITED(status));
  munit_assert_int(WEXITSTATUS(status), ==, 0);

  return MUNIT_OK;
}

static MunitResult test_post_stream_success_done_has_no_error_body(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  int port = 0;
  pid_t server_pid = start_stream_server(&port, 0);
  if (server_pid < 0)
    return MUNIT_SKIP;

  stream_done_calls = 0;
  stream_last_argc = 0;
  stream_last_is_done = 0;
  stream_last_has_err = 0;
  stream_last_has_body = 0;
  stream_last_has_headers = 0;
  stream_last_has_request_id = 0;
  stream_seen_data = 0;
  stream_metadata_status = 0;
  stream_metadata_has_ttfb = 0;
  stream_metadata_has_tls = 0;
  stream_metadata_has_upload_wait = 0;
  stream_metadata_redirect_count = -1;

  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  http_init(L);

  char url[256];
  snprintf(url, sizeof(url), "http://127.0.0.1:%d/stream", port);

  lua_getglobal(L, "http");
  lua_getfield(L, -1, "post_stream");
  lua_pushstring(L, url);
  lua_pushstring(L, "{}");
  lua_newtable(L);
  lua_pushcfunction(L, stream_capture_callback);
  int rc = lua_pcall(L, 4, 1, 0);
  munit_assert_int(rc, ==, LUA_OK);
  munit_assert_true(http_is_loading());
  lua_pop(L, 2);
  lua_gc(L, LUA_GCCOLLECT, 0);

  for (int i = 0; i < 100 && stream_done_calls == 0; i++) {
    http_poll(L);
    usleep(10000);
  }

  munit_assert_int(stream_seen_data, ==, 1);
  munit_assert_int(stream_done_calls, ==, 1);
  munit_assert_int(stream_last_is_done, ==, 1);
  munit_assert_int(stream_last_argc, ==, 6);
  munit_assert_int(stream_last_has_err, ==, 0);
  munit_assert_int(stream_last_has_body, ==, 0);
  munit_assert_int(stream_metadata_status, ==, 200);
  munit_assert_true(stream_metadata_has_ttfb);
  munit_assert_false(stream_metadata_has_tls);

  http_cleanup();
  lua_close(L);

  int status = 0;
  waitpid(server_pid, &status, 0);
  munit_assert_true(WIFEXITED(status));
  munit_assert_int(WEXITSTATUS(status), ==, 0);

  return MUNIT_OK;
}

static MunitResult test_post_stream_redirect_omits_derived_phases(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  int port = 0;
  pid_t server_pid = start_redirect_server(&port);
  if (server_pid < 0)
    return MUNIT_SKIP;

  stream_done_calls = 0;
  stream_seen_data = 0;
  stream_metadata_status = 0;
  stream_metadata_has_ttfb = 0;
  stream_metadata_has_tls = 0;
  stream_metadata_has_upload_wait = 0;
  stream_metadata_redirect_count = -1;

  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  http_init(L);

  char url[256];
  snprintf(url, sizeof(url), "http://127.0.0.1:%d/start", port);
  lua_getglobal(L, "http");
  lua_getfield(L, -1, "post_stream");
  lua_pushstring(L, url);
  lua_pushstring(L, "{}");
  lua_newtable(L);
  lua_pushcfunction(L, stream_capture_callback);
  int rc = lua_pcall(L, 4, 1, 0);
  munit_assert_int(rc, ==, LUA_OK);
  lua_pop(L, 2);

  for (int i = 0; i < 100 && stream_done_calls == 0; i++) {
    http_poll(L);
    usleep(10000);
  }

  munit_assert_int(stream_done_calls, ==, 1);
  munit_assert_int(stream_metadata_status, ==, 200);
  munit_assert_true(stream_metadata_has_ttfb);
  munit_assert_int(stream_metadata_redirect_count, ==, 1);
  munit_assert_false(stream_metadata_has_tls);
  munit_assert_false(stream_metadata_has_upload_wait);

  http_cleanup();
  lua_close(L);
  int status = 0;
  waitpid(server_pid, &status, 0);
  munit_assert_true(WIFEXITED(status));
  munit_assert_int(WEXITSTATUS(status), ==, 0);
  return MUNIT_OK;
}

static MunitResult test_post_stream_error_returns_response_headers(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  int port = 0;
  pid_t server_pid = start_stream_server(&port, 1);
  if (server_pid < 0)
    return MUNIT_SKIP;

  stream_done_calls = 0;
  stream_last_argc = 0;
  stream_last_is_done = 0;
  stream_last_has_err = 0;
  stream_last_has_body = 0;
  stream_last_has_headers = 0;
  stream_last_has_request_id = 0;
  stream_seen_data = 0;
  stream_metadata_status = 0;
  stream_metadata_has_ttfb = 0;
  stream_metadata_has_tls = 0;
  stream_metadata_has_upload_wait = 0;
  stream_metadata_redirect_count = -1;

  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  http_init(L);

  char url[256];
  snprintf(url, sizeof(url), "http://127.0.0.1:%d/stream", port);

  lua_getglobal(L, "http");
  lua_getfield(L, -1, "post_stream");
  lua_pushstring(L, url);
  lua_pushstring(L, "{}");
  lua_newtable(L);
  lua_pushcfunction(L, stream_capture_callback);
  int rc = lua_pcall(L, 4, 1, 0);
  munit_assert_int(rc, ==, LUA_OK);
  lua_pop(L, 2);

  for (int i = 0; i < 100 && stream_done_calls == 0; i++) {
    http_poll(L);
    usleep(10000);
  }

  munit_assert_int(stream_done_calls, ==, 1);
  munit_assert_int(stream_last_is_done, ==, 1);
  munit_assert_int(stream_last_argc, ==, 6);
  munit_assert_true(stream_last_has_err);
  munit_assert_false(stream_last_has_body);
  munit_assert_true(stream_last_has_headers);
  munit_assert_true(stream_last_has_request_id);

  http_cleanup();
  lua_close(L);

  int status = 0;
  waitpid(server_pid, &status, 0);
  munit_assert_true(WIFEXITED(status));
  munit_assert_int(WEXITSTATUS(status), ==, 0);
  return MUNIT_OK;
}

static MunitResult test_post_stream_error_body_is_not_streamed(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  int port = 0;
  pid_t server_pid = start_stream_server(&port, 2);
  if (server_pid < 0)
    return MUNIT_SKIP;

  stream_done_calls = 0;
  stream_last_has_err = 0;
  stream_last_has_body = 0;
  stream_seen_data = 0;

  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  http_init(L);

  char url[256];
  snprintf(url, sizeof(url), "http://127.0.0.1:%d/stream", port);
  lua_getglobal(L, "http");
  lua_getfield(L, -1, "post_stream");
  lua_pushstring(L, url);
  lua_pushstring(L, "{}");
  lua_newtable(L);
  lua_pushcfunction(L, stream_capture_callback);
  munit_assert_int(lua_pcall(L, 4, 1, 0), ==, LUA_OK);
  lua_pop(L, 2);

  for (int i = 0; i < 100 && stream_done_calls == 0; i++) {
    http_poll(L);
    usleep(10000);
  }

  munit_assert_false(stream_seen_data);
  munit_assert_int(stream_done_calls, ==, 1);
  munit_assert_true(stream_last_has_err);
  munit_assert_true(stream_last_has_body);

  http_cleanup();
  lua_close(L);
  int status = 0;
  waitpid(server_pid, &status, 0);
  munit_assert_true(WIFEXITED(status));
  munit_assert_int(WEXITSTATUS(status), ==, 0);
  return MUNIT_OK;
}

static MunitResult test_background_post_response_does_not_set_loading(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  int port = 0;
  pid_t server_pid = start_post_response_server(&port);
  if (server_pid < 0)
    return MUNIT_SKIP;

  response_done_calls = 0;
  response_status = 0;
  response_has_session = 0;

  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  http_init(L);

  char url[256];
  snprintf(url, sizeof(url), "http://127.0.0.1:%d/rpc", port);

  lua_getglobal(L, "http");
  lua_getfield(L, -1, "post_response_async");
  lua_pushstring(L, url);
  lua_pushstring(L, "{}");
  lua_newtable(L);
  lua_pushinteger(L, 1000);
  lua_pushcfunction(L, response_capture_callback);
  lua_newtable(L);
  lua_pushboolean(L, 1);
  lua_setfield(L, -2, "background");
  int rc = lua_pcall(L, 6, 1, 0);
  munit_assert_int(rc, ==, LUA_OK);
  munit_assert_false(http_is_loading());
  munit_assert_true(http_has_background_work());
  lua_pop(L, 2);

  process_manager_request_stop();
  for (int i = 0; i < 100 && response_done_calls == 0; i++) {
    http_poll_limited(L, 1);
    usleep(10000);
  }
  process_manager_clear_stop_request();

  munit_assert_int(response_done_calls, ==, 1);
  munit_assert_int(response_status, ==, 200);
  munit_assert_int(response_has_session, ==, 1);
  munit_assert_false(http_has_background_work());

  http_cleanup();
  lua_close(L);

  int status = 0;
  waitpid(server_pid, &status, 0);
  munit_assert_true(WIFEXITED(status));
  munit_assert_int(WEXITSTATUS(status), ==, 0);

  return MUNIT_OK;
}

static MunitResult test_post_response_returns_headers(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  int port = 0;
  pid_t server_pid = start_post_response_server(&port);
  if (server_pid < 0)
    return MUNIT_SKIP;

  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  http_init(L);

  char url[256];
  snprintf(url, sizeof(url), "http://127.0.0.1:%d/rpc", port);

  lua_getglobal(L, "http");
  lua_getfield(L, -1, "post_response");
  lua_pushstring(L, url);
  lua_pushstring(L, "{}");
  lua_newtable(L);
  lua_pushinteger(L, 1000);
  int rc = lua_pcall(L, 4, 1, 0);
  munit_assert_int(rc, ==, LUA_OK);

  lua_getfield(L, -1, "status");
  munit_assert_int((int)lua_tointeger(L, -1), ==, 200);
  lua_pop(L, 1);

  lua_getfield(L, -1, "body");
  munit_assert_string_equal(lua_tostring(L, -1), "{\"ok\":true}");
  lua_pop(L, 1);

  lua_getfield(L, -1, "headers");
  lua_getfield(L, -1, "mcp-session-id");
  munit_assert_string_equal(lua_tostring(L, -1), "session-123");
  lua_pop(L, 2);

  lua_pop(L, 2);
  http_cleanup();
  lua_close(L);

  int status = 0;
  waitpid(server_pid, &status, 0);
  munit_assert_true(WIFEXITED(status));
  munit_assert_int(WEXITSTATUS(status), ==, 0);

  return MUNIT_OK;
}

static MunitResult test_cancel_uses_stable_async_id(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  response_done_calls = 0;
  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  http_init(L);

  lua_Integer first = start_background_response(L);
  lua_Integer second = start_background_response(L);
  munit_assert_int(first, !=, second);
  munit_assert_true(http_has_background_work());
  munit_assert_true(cancel_async_response(L, first));
  munit_assert_true(cancel_async_response(L, second));
  munit_assert_false(cancel_async_response(L, first));
  munit_assert_false(http_has_background_work());
  munit_assert_int(response_done_calls, ==, 0);

  http_cleanup();
  lua_close(L);
  return MUNIT_OK;
}

static MunitResult test_wait_frame_services_input_only_in_tui(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  http_init(L);
  http_set_headless(0);
  wait_pump_calls = 0;
  wait_render_calls = 0;
  munit_assert_int(luaL_dostring(L,
      "for i = 1, 10 do http.wait_frame() end"), ==, LUA_OK);
  munit_assert_int(wait_pump_calls, >, 0);
  munit_assert_int(wait_render_calls, ==, 0);
  munit_assert_int(lua_gettop(L), ==, 0);

  process_manager_request_stop();
  int rc = luaL_dostring(L,
      "local status, err = http.get('http://127.0.0.1:1'); "
      "assert(status == 0 and err:lower():find('abort', 1, true), err)");
  process_manager_clear_stop_request();
  munit_assert_int(rc, ==, LUA_OK);

  http_set_headless(1);
  wait_pump_calls = 0;
  munit_assert_int(luaL_dostring(L,
      "for i = 1, 10 do http.wait_frame() end"), ==, LUA_OK);
  munit_assert_int(wait_pump_calls, ==, 0);
  munit_assert_int(wait_render_calls, ==, 0);
  munit_assert_int(lua_gettop(L), ==, 0);
  http_set_headless(0);
  http_cleanup();
  lua_close(L);
  return MUNIT_OK;
}

static MunitResult test_http_options(const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  http_init(L);
  munit_assert_int(luaL_dostring(L,
      "local calls = {function(u,o) return http.get(u,nil,o) end,"
      " function(u,o) return http.post_response(u,'',nil,100,o) end,"
      " function(u,o) return http.post_stream(u,'',nil,function() end,100,o) end} "
      "for _,call in ipairs(calls) do "
      " local ok,err=pcall(call,'http://127.0.0.1:1',{https_only=true});"
      " assert(not ok and err:find('requires an HTTPS URL',1,true));"
      " for _,o in ipairs({false,1,'bad',{unknown=true},{https_only=1},"
      " {follow_redirects='false'},{[1]=true},{['https_only\\0']=true}}) do"
      "  assert(not pcall(call,'https://127.0.0.1:1',o)) end "
      "end "
      "local s,e=http.get('https://127.0.0.1:1',nil,"
      " {https_only=true,follow_redirects=false}); assert(s==0 and #e>0);"
      "local r=http.post_response('https://127.0.0.1:1','',nil,100,"
      " {https_only=true,follow_redirects=false});"
      "assert(r.status==0 and #r.error>0 and r.body==r.error)"), ==, LUA_OK);
  http_cleanup();
  lua_close(L);
  return MUNIT_OK;
}

static MunitResult test_http_no_follow(const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  for (int post = 0; post < 2; post++) {
    int port;
    pid_t pid = start_redirect_server_mode(&port, 1);
    if (pid < 0)
      return MUNIT_SKIP;
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);
    http_init(L);
    char script[512];
    snprintf(script, sizeof(script), post ?
        "local r=http.post_response('http://127.0.0.1:%d/start','',nil,1000,"
        "{follow_redirects=false}); assert(r.status==302 and not r.error);"
        "assert(r.headers.location and r.body=='')" :
        "local s,b=http.get('http://127.0.0.1:%d/start',nil,"
        "{follow_redirects=false}); assert(s==302 and b=='')", port);
    int rc = luaL_dostring(L, script);
    http_cleanup();
    lua_close(L);
    int status;
    waitpid(pid, &status, 0);
    munit_assert_int(rc, ==, LUA_OK);
    munit_assert_true(WIFEXITED(status));
    munit_assert_int(WEXITSTATUS(status), ==, 0);
  }
  return MUNIT_OK;
}

static MunitResult test_stream_no_follow(const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  int port;
  pid_t pid = start_redirect_server_mode(&port, 1);
  if (pid < 0) return MUNIT_SKIP;
  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  http_init(L);
  char script[1024];
  snprintf(script, sizeof(script),
      "done=false; http.post_stream('http://127.0.0.1:%d/start','',nil,"
      "function(chunk,finish,err,body,headers,meta) "
      "assert(chunk==nil); if finish then "
      "assert(err=='HTTP 302' and headers.location and meta.http_status==302 "
      "and meta.redirect_count==0); done=true end end,1000,"
      "{follow_redirects=false,background=true})", port);
  munit_assert_int(luaL_dostring(L, script), ==, LUA_OK);
  munit_assert_false(http_is_loading());
  munit_assert_true(http_has_background_work());
  for (int i = 0; i < 100 && http_has_background_work(); i++) {
    http_poll(L);
    usleep(10000);
  }
  munit_assert_int(luaL_dostring(L, "assert(done)"), ==, LUA_OK);
  munit_assert_false(http_has_background_work());
  http_cleanup();
  lua_close(L);
  int status;
  waitpid(pid, &status, 0);
  munit_assert_true(WIFEXITED(status));
  munit_assert_int(WEXITSTATUS(status), ==, 0);
  return MUNIT_OK;
}

static MunitTest tests[] = {
    {"/stream_no_follow", test_stream_no_follow, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/options", test_http_options, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/no_follow", test_http_no_follow, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/wait_frame_services_input_only_in_tui",
     test_wait_frame_services_input_only_in_tui, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/get_follows_redirect", test_http_get_follows_redirect, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/post_stream_success_done_has_no_error_body",
     test_post_stream_success_done_has_no_error_body, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/post_stream_redirect_omits_derived_phases",
     test_post_stream_redirect_omits_derived_phases, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/post_stream_error_returns_response_headers",
     test_post_stream_error_returns_response_headers, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/post_stream_error_body_is_not_streamed",
     test_post_stream_error_body_is_not_streamed, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/background_post_response_does_not_set_loading",
     test_background_post_response_does_not_set_loading, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/post_response_returns_headers", test_post_response_returns_headers, NULL,
     NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/cancel_uses_stable_async_id", test_cancel_uses_stable_async_id, NULL,
     NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL}};

MunitSuite http_redirect_suite = {"/http_redirect", tests, NULL, 1,
                                  MUNIT_SUITE_OPTION_NONE};
