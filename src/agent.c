#include "agent.h"
#include "dyn_arr.h"
#include "popup.h"
#include "session_manager.h"
#include "telemetry.h"
#include "utils.h"
#include <lauxlib.h>
#include <limits.h>
#include <math.h>
#include <lua.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static Messages messages = {0};
static unsigned long g_messages_revision = 0;
static int g_shell_output_enabled = 0;
static int g_session_visible = 0;
int agent_session_visible(void) { return g_session_visible; }
void agent_set_session_visible(int visible) { g_session_visible = !!visible; }
static int l_agent_show_session(lua_State *L) {
  (void)L;
  agent_set_session_visible(1);
  return 0;
}

void agent_enable_shell_output(int enabled) { g_shell_output_enabled = enabled; }

void message_tag_shell_output(Message *message, size_t start) {
  if (!g_shell_output_enabled || !message || !message->text)
    return;
  size_t end = strlen(message->text);
  if (start >= end)
    return;
  shell_output_add(&message->shell_output, message->text, start, end);
}

Messages *get_messages(void) { return &messages; }
unsigned long agent_messages_revision(void) { return g_messages_revision; }

static char *g_provider_name = NULL;
static char *g_provider_model = NULL;
static char *g_reasoning_effort = NULL;
static char *g_profile_name = NULL;
static char *g_activity = NULL;
static long long g_activity_started_ms = 0;
static int g_thinking = 0;
static int g_running = 0;
static lua_State *g_agent_lua = NULL;
static char *g_review_status = NULL;
static unsigned long g_output_generation = 0;

const char *agent_review_status(void) {
  return g_review_status ? g_review_status : "";
}

static void clear_review_status(void) {
  free(g_review_status);
  g_review_status = NULL;
}

static int l_agent_set_review_status(lua_State *L) {
  const char *label = NULL;
  if (!lua_isnoneornil(L, 1)) {
    luaL_checktype(L, 1, LUA_TSTRING);
    label = lua_tostring(L, 1);
  }
  clear_review_status();
  if (label && label[0]) {
    g_review_status = my_strdup(label);
    /* A status is one plain-text row, never terminal control input. */
    if (g_review_status)
      for (unsigned char *p = (unsigned char *)g_review_status; *p; p++)
        if (*p < 32 || *p == 127) *p = ' ';
  }
  return 0;
}

int agent_root_pending(lua_State *L) {
  if (!L) return 0;
  lua_getglobal(L, "agent_root_pending");
  int pending = lua_isboolean(L, -1) && lua_toboolean(L, -1);
  lua_pop(L, 1);
  return pending;
}
static UsageStats g_usage = {0};
static char *g_usage_provider = NULL;
static char *g_usage_model = NULL;

void agent_set_thinking(int active) { g_thinking = active; }
int  agent_is_thinking(void)      { return g_thinking; }
/* Lua's live-review registry owns this independent background status. */
void agent_begin_run(void) { g_running = 1; }
void agent_finish_run(void) { g_running = 0; }
int agent_is_running(void) { return g_running || agent_root_pending(g_agent_lua); }

static long long monotonic_ms(void);

static int l_agent_finish_run(lua_State *L) {
  /* The submission owns its session even when telemetry is disabled. A late
     completion must not save a newly selected session under the old run. */
  const char *id = lua_tostring(L, 2);
  int ok = 1;
  if (id && id[0] && strcmp(id, session_manager_active_id()) == 0) {
    int ref = session_manager_persistence_begin(L, 1);
    long long started = monotonic_ms();
    ok = session_manager_save();
    session_manager_persistence_end(L, ref, ok, monotonic_ms() - started);
  }
  agent_finish_run();
  if (!ok) popup_show_message("Session", "Session could not be saved", 1);
  lua_pushboolean(L, ok);
  return 1;
}

static int l_agent_tasks_get(lua_State *L) {
  lua_pushstring(L, session_manager_tasks());
  return 1;
}

static int l_agent_tasks_set(lua_State *L) {
  size_t len = 0;
  if (lua_type(L, 1) != LUA_TSTRING) {
    lua_pushboolean(L, 0);
    return 1;
  }
  const char *json = lua_tolstring(L, 1, &len);
  lua_pushboolean(L, len <= SESSION_TASKS_MAX_BYTES &&
                     !memchr(json, '\0', len) &&
                     session_manager_set_tasks(json));
  return 1;
}

static int l_agent_issues_get(lua_State *L) {
  lua_pushstring(L, session_manager_issues());
  lua_pushinteger(L, (lua_Integer)session_manager_issues_token());
  return 2;
}

static int l_agent_issues_set(lua_State *L) {
  size_t len = 0;
  if (lua_type(L, 1) != LUA_TSTRING || !lua_isinteger(L, 2) ||
      lua_tointeger(L, 2) < 1) {
    lua_pushboolean(L, 0);
    return 1;
  }
  const char *json = lua_tolstring(L, 1, &len);
  lua_pushboolean(L, !memchr(json, '\0', len) &&
                     session_manager_set_issues(json, (unsigned long)lua_tointeger(L, 2)));
  return 1;
}

static int l_agent_session_id(lua_State *L) {
  const char *id = session_manager_active_id();
  if (!id || !id[0])
    return 0;
  lua_pushstring(L, id);
  return 1;
}

static int l_agent_session_title_context(lua_State *L) {
  const char *id = NULL;
  const char *user_text = NULL;
  const char *assistant_text = NULL;
  if (!session_manager_title_context(&id, &user_text, &assistant_text))
    return 0;
  lua_pushstring(L, id);
  lua_pushstring(L, user_text);
  lua_pushstring(L, assistant_text);
  return 3;
}

static int l_agent_set_session_title(lua_State *L) {
  const char *id = luaL_checkstring(L, 1);
  const char *title = luaL_checkstring(L, 2);
  int ref = LUA_NOREF;
  if (strcmp(id, session_manager_active_id()) == 0)
    ref = session_manager_persistence_begin(L, 3);
  long long started = monotonic_ms();
  int ok = session_manager_set_generated_title(id, title);
  session_manager_persistence_end(L, ref, ok, monotonic_ms() - started);
  lua_pushboolean(L, ok);
  return 1;
}

static int l_agent_set_thinking(lua_State *L) {
  agent_set_thinking(lua_toboolean(L, 1));
  return 0;
}

static long long monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

void agent_set_activity(const char *label) {
  free(g_activity);
  g_activity = NULL;
  g_activity_started_ms = 0;
  if (label && label[0]) {
    g_activity = my_strdup(label);
    if (g_activity)
      g_activity_started_ms = monotonic_ms();
  }
}

const char *agent_activity(void) { return g_activity ? g_activity : ""; }

long long agent_activity_elapsed_seconds(void) {
  if (!g_activity || g_activity_started_ms <= 0)
    return 0;
  long long elapsed_ms = monotonic_ms() - g_activity_started_ms;
  return elapsed_ms > 0 ? elapsed_ms / 1000LL : 0;
}

static int l_agent_set_activity(lua_State *L) {
  if (lua_isnoneornil(L, 1))
    agent_set_activity(NULL);
  else
    agent_set_activity(luaL_checkstring(L, 1));
  return 0;
}

static int l_agent_set_provider_info(lua_State *L) {
  free(g_provider_name);
  free(g_provider_model);
  free(g_reasoning_effort);
  g_provider_name = NULL;
  g_provider_model = NULL;
  g_reasoning_effort = NULL;
  if (!lua_isnoneornil(L, 1))
    g_provider_name = my_strdup(luaL_checkstring(L, 1));
  if (!lua_isnoneornil(L, 2))
    g_provider_model = my_strdup(luaL_checkstring(L, 2));
  if (!lua_isnoneornil(L, 3))
    g_reasoning_effort = my_strdup(luaL_checkstring(L, 3));
  return 0;
}

static int l_agent_set_profile_info(lua_State *L) {
  free(g_profile_name);
  g_profile_name = NULL;
  if (!lua_isnoneornil(L, 1))
    g_profile_name = my_strdup(luaL_checkstring(L, 1));
  return 0;
}

const char *agent_provider_name(void) { return g_provider_name; }
const char *agent_provider_model(void) { return g_provider_model; }
const char *agent_reasoning_effort(void) { return g_reasoning_effort; }
const char *agent_profile_name(void) { return g_profile_name; }
UsageStats agent_usage(void) { return g_usage; }
void agent_restore_usage(UsageStats usage) {
  g_usage = usage;
  free(g_usage_provider);
  free(g_usage_model);
  g_usage_provider = g_usage_model = NULL;
}
void agent_reset_usage(void) { agent_restore_usage((UsageStats){0, 0, 0, 0}); }

/* UI/session counters use int. Clamp before conversion so an oversized
 * provider measurement cannot wrap or abort an otherwise valid stream. */
static int usage_argument(lua_State *L, int index) {
  lua_Number value = luaL_optnumber(L, index, 0);
  if (!isfinite(value) || value <= 0) return 0;
  if (value >= INT_MAX) return INT_MAX;
  return (int)value;
}

static int l_agent_set_usage(lua_State *L) {
  UsageStats usage = {
      usage_argument(L, 1), usage_argument(L, 2),
      usage_argument(L, 3), usage_argument(L, 4)};
  g_usage = usage;
  free(g_usage_provider);
  free(g_usage_model);
  g_usage_provider = g_provider_name ? my_strdup(g_provider_name) : NULL;
  g_usage_model = g_provider_model ? my_strdup(g_provider_model) : NULL;
  return 0;
}

static int l_agent_get_usage(lua_State *L) {
  lua_newtable(L);
  lua_pushinteger(L, g_usage.total_tokens > 0 ? g_usage.total_tokens :
                  (lua_Integer)g_usage.prompt_tokens + g_usage.completion_tokens);
  lua_setfield(L, -2, "total_tokens");
  lua_pushinteger(L, g_usage.context_limit);
  lua_setfield(L, -2, "context_limit");
  lua_pushstring(L, g_usage_provider);
  lua_setfield(L, -2, "provider");
  lua_pushstring(L, g_usage_model);
  lua_setfield(L, -2, "model");
  return 1;
}

static Message *find_last_message_by_role(MessageRole role) {
  if (!messages.items || !messages.size)
    return NULL;

  for (int i = messages.size - 1; i >= 0; i--) {
    Message *m = messages.items[i];
    if (m->role == role) {
      return m;
    }
  }
  return NULL;
}

static char *appended_copy(const char *existing, const char *suffix) {
  size_t old_len = existing ? strlen(existing) : 0;
  size_t add_len = strlen(suffix);
  if (add_len > ((size_t)-1) - old_len - 1)
    return NULL;

  char *result = malloc(old_len + add_len + 1);
  if (!result)
    return NULL;
  if (old_len > 0)
    memcpy(result, existing, old_len);
  memcpy(result + old_len, suffix, add_len + 1);
  return result;
}

static void append_to_message(Message *m, const char *text) {
  if (m->text == m->raw_text) {
    size_t old_len = m->raw_text ? strlen(m->raw_text) : 0;
    size_t add_len = strlen(text);
    if (add_len > ((size_t)-1) - old_len - 1)
      return;
    char *combined = realloc(m->raw_text, old_len + add_len + 1);
    if (!combined)
      return;
    memcpy(combined + old_len, text, add_len + 1);
    m->raw_text = combined;
    m->text = combined;
  } else {
    char *new_raw = appended_copy(m->raw_text, text);
    char *new_ui = appended_copy(m->text, text);
    if (!new_raw || !new_ui) {
      free(new_raw);
      free(new_ui);
      return;
    }
    free(m->raw_text);
    free(m->text);
    m->raw_text = new_raw;
    m->text = new_ui;
  }
  g_messages_revision++;
}

void append_to_last_message(const char *text, MessageRole role) {
  if (!text) return;
  Message *m = find_last_message_by_role(role);
  if (m) { append_to_message(m, text); return; }
  char *copy = appended_copy(NULL, text);
  if (copy) add_message(copy, copy, role);
}

void append_to_last_message_ui(const char *text, MessageRole role) {
  if (!text)
    return;

  Message *m = find_last_message_by_role(role);
  if (!m) {
    char *ui = appended_copy(NULL, text);
    char *raw = appended_copy(NULL, "");
    if (!ui || !raw) {
      free(ui);
      free(raw);
      return;
    }
    add_message(ui, raw, role);
    return;
  }

  char *new_ui = appended_copy(m->text, text);
  if (!new_ui)
    return;
  if (m->text != m->raw_text)
    free(m->text);
  m->text = new_ui;
  g_messages_revision++;
}

void add_message(char *text, char *raw_text, MessageRole role) {

  Message *message = malloc(sizeof(Message));
  if (!message) {
    free(text);
    if (raw_text && raw_text != text)
      free(raw_text);
    return;
  }

  message->text = text;
  message->raw_text = raw_text;
  message->model_history_json = NULL;
  message->role = role;
  message->images = NULL;
  message->image_count = 0;
  message->shell_output = (ShellOutput){0};

  da_append(&messages, message);
  g_messages_revision++;
}

int message_add_image(Message *message, const char *mime_type,
                      const char *base64_data) {
  if (!message || !mime_type || !mime_type[0] || !base64_data ||
      !base64_data[0])
    return 0;
  MessageImage *grown =
      realloc(message->images,
              (message->image_count + 1) * sizeof(MessageImage));
  if (!grown)
    return 0;
  message->images = grown;
  MessageImage *image = &message->images[message->image_count];
  image->mime_type = my_strdup(mime_type);
  image->data = my_strdup(base64_data);
  if (!image->mime_type || !image->data) {
    free(image->mime_type);
    free(image->data);
    return 0;
  }
  message->image_count++;
  g_messages_revision++;
  return 1;
}

void message_images_free(MessageImage *images, size_t count) {
  for (size_t i = 0; i < count; i++) {
    free(images[i].mime_type);
    free(images[i].data);
  }
  free(images);
}

void free_message(Message *m) {
  if (m->text)
    free(m->text);
  if (m->raw_text && m->raw_text != m->text)
    free(m->raw_text);
  free(m->model_history_json);
  message_images_free(m->images, m->image_count);
  shell_output_free(&m->shell_output);
  free(m);
}

void clear_messages(void) {
  g_output_generation++;
  da_free_each(&messages, free_message);
  g_messages_revision++;
}

static int l_agent_replace_compacted_context(lua_State *L) {
  const char *summary = luaL_checkstring(L, 1);
  size_t raw_len = snprintf(NULL, 0,
                            "Previous conversation was compacted. Continue "
                            "from this state:\n\n%s",
                            summary);
  char *raw = malloc(raw_len + 1);
  if (!raw)
    return 0;
  snprintf(raw, raw_len + 1,
           "Previous conversation was compacted. Continue from this state:\n\n%s",
           summary);

  size_t ui_len = snprintf(NULL, 0, "[context compacted]\n\n%s", summary);
  char *ui = malloc(ui_len + 1);
  if (!ui) {
    free(raw);
    return 0;
  }
  snprintf(ui, ui_len + 1, "[context compacted]\n\n%s", summary);

  clear_messages();
  add_message(ui, raw, MSG_USER);
  return 0;
}

static MessageRole l_agent_message_role(lua_State *L) {
  if (lua_gettop(L) >= 2) {
    const char *role = luaL_checkstring(L, 2);
    if (strcmp(role, "agent") == 0)
      return MSG_AGENT;
  }
  return MSG_USER;
}

/* An output sink is bound to the original message, never the latest reply.
   Clearing/reloading history invalidates it even if an index is reused. */
static int l_agent_bound_append(lua_State *L) {
  const char *text = luaL_optstring(L, 1, NULL);
  size_t index = (size_t)lua_tointeger(L, lua_upvalueindex(1));
  unsigned long generation = (unsigned long)lua_tointeger(L, lua_upvalueindex(2));
  int valid = generation == g_output_generation && index < messages.size;
  if (valid && text) append_to_message(messages.items[index], text);
  lua_pushboolean(L, valid);
  return 1;
}

static int l_agent_output_sink(lua_State *L) {
  if (lua_toboolean(L, 1)) {
    char *empty = my_strdup("");
    if (!empty) return luaL_error(L, "output segment allocation failed");
    size_t previous = messages.size;
    add_message(empty, empty, MSG_AGENT);
    if (messages.size == previous)
      return luaL_error(L, "output segment allocation failed");
  }
  size_t index = messages.size;
  while (index > 0 && messages.items[index - 1]->role != MSG_AGENT) index--;
  if (!index) { lua_pushnil(L); return 1; }
  lua_pushinteger(L, (lua_Integer)(index - 1));
  lua_pushinteger(L, (lua_Integer)g_output_generation);
  lua_pushcclosure(L, l_agent_bound_append, 2);
  return 1;
}

static int l_agent_bound_history(lua_State *L) {
  size_t length;
  const char *json = luaL_checklstring(L, 1, &length);
  size_t index = (size_t)lua_tointeger(L, lua_upvalueindex(1));
  unsigned long generation = (unsigned long)lua_tointeger(L, lua_upvalueindex(2));
  if (generation != g_output_generation || index >= messages.size) {
    lua_pushboolean(L, 0); return 1;
  }
  if (length > SESSION_HISTORY_MAX_BYTES || strlen(json) != length)
    return luaL_error(L, "model history exceeds storage limit or contains NUL");
  char *copy = my_strdup(json);
  if (!copy) return luaL_error(L, "model history allocation failed");
  free(messages.items[index]->model_history_json);
  messages.items[index]->model_history_json = copy;
  g_messages_revision++;
  lua_pushboolean(L, 1); return 1;
}
static int l_agent_history_sink(lua_State *L) {
  size_t index = messages.size;
  while (index > 0 && messages.items[index - 1]->role != MSG_AGENT) index--;
  if (!index) { lua_pushnil(L); return 1; }
  lua_pushinteger(L, (lua_Integer)(index - 1));
  lua_pushinteger(L, (lua_Integer)g_output_generation);
  lua_pushcclosure(L, l_agent_bound_history, 2);
  return 1;
}

static int l_agent_set_running(lua_State *L) {
  g_running = lua_toboolean(L, 1);
  return 0;
}

static int l_agent_append(lua_State *L) {
  const char *text = luaL_checkstring(L, 1);
  append_to_last_message(text, l_agent_message_role(L));
  return 0;
}

static int l_agent_append_ui(lua_State *L) {
  const char *text = luaL_checkstring(L, 1);
  MessageRole role = l_agent_message_role(L);
  const char *effect = luaL_optstring(L, 3, "");
  Message *message = find_last_message_by_role(role);
  size_t start = message && message->text ? strlen(message->text) : 0;
  append_to_last_message_ui(text, role);
  if (strcmp(effect, "shell") == 0)
    message_tag_shell_output(find_last_message_by_role(role), start);
  return 0;
}

/* Append, never replace: review events share the chronological transcript but
 * not the assistant role used by append(), append_ui(), and output_sink(). */
static int l_agent_review_event(lua_State *L) {
  size_t len;
  luaL_checktype(L, 1, LUA_TSTRING);
  const char *text = lua_tolstring(L, 1, &len);
  luaL_argcheck(L, !memchr(text, '\0', len), 1, "embedded NUL");
  if (!len) return 0;
  char *ui = my_strdup(text);
  if (!ui) return luaL_error(L, "review event allocation failed");
  for (unsigned char *p = (unsigned char *)ui; *p; p++)
    if ((*p < 32 && *p != '\n' && *p != '\t') || *p == 127) *p = ' ';
  size_t previous = messages.size;
  add_message(ui, ui, MSG_REVIEW);
  if (messages.size == previous)
    return luaL_error(L, "review event allocation failed");
  return 0;
}

void agent_init(lua_State *L) {
  g_agent_lua = L;
  clear_review_status();
  lua_newtable(L);
  lua_pushcfunction(L, l_agent_history_sink);
  lua_setfield(L, -2, "history_sink");
  lua_pushcfunction(L, l_agent_output_sink);
  lua_setfield(L, -2, "output_sink");
  lua_pushcfunction(L, l_agent_set_running);
  lua_setfield(L, -2, "set_running");
  lua_pushcfunction(L, l_agent_set_review_status);
  lua_setfield(L, -2, "set_review_status");
  lua_pushcfunction(L, l_agent_review_event);
  lua_setfield(L, -2, "review_event");
  lua_pushcfunction(L, l_agent_append);
  lua_setfield(L, -2, "append");
  lua_pushcfunction(L, l_agent_append_ui);
  lua_setfield(L, -2, "append_ui");
  lua_pushcfunction(L, l_agent_set_provider_info);
  lua_setfield(L, -2, "set_info");
  lua_pushcfunction(L, l_agent_set_profile_info);
  lua_setfield(L, -2, "set_profile_info");
  lua_pushcfunction(L, l_agent_set_thinking);
  lua_setfield(L, -2, "set_thinking");
  lua_pushcfunction(L, l_agent_finish_run);
  lua_setfield(L, -2, "finish_run");
  lua_pushcfunction(L, l_agent_show_session);
  lua_setfield(L, -2, "show_session");
  lua_pushcfunction(L, l_agent_issues_get);
  lua_setfield(L, -2, "issues_get");
  lua_pushcfunction(L, l_agent_issues_set);
  lua_setfield(L, -2, "issues_set");
  lua_pushcfunction(L, l_agent_tasks_get);
  lua_setfield(L, -2, "tasks_get");
  lua_pushcfunction(L, l_agent_tasks_set);
  lua_setfield(L, -2, "tasks_set");
  lua_pushcfunction(L, l_agent_session_id);
  lua_setfield(L, -2, "session_id");
  lua_pushcfunction(L, l_agent_session_title_context);
  lua_setfield(L, -2, "session_title_context");
  lua_pushcfunction(L, l_agent_set_session_title);
  lua_setfield(L, -2, "set_session_title");
  lua_pushcfunction(L, l_agent_set_activity);
  lua_setfield(L, -2, "set_activity");
  lua_pushcfunction(L, l_agent_set_usage);
  lua_setfield(L, -2, "set_usage");
  lua_pushcfunction(L, l_agent_get_usage);
  lua_setfield(L, -2, "get_usage");
  lua_pushcfunction(L, l_agent_replace_compacted_context);
  lua_setfield(L, -2, "replace_compacted_context");
  lua_setglobal(L, "agent");
}

static void push_messages_table(lua_State *L) {
  Messages *msgs = get_messages();
  lua_newtable(L);
  int idx = 1;
  for (size_t i = 0; i < msgs->size; i++) {
    Message *message = msgs->items[i];
    if ((!message->text || message->text[0] == '\0') &&
        message->image_count == 0 && !message->model_history_json)
      continue;
    lua_newtable(L);
    if (message->model_history_json) {
      lua_pushstring(L, message->model_history_json);
      lua_setfield(L, -2, "model_history_json");
    }
    lua_pushstring(L, message->role == MSG_USER ? "user" : "assistant");
    lua_setfield(L, -2, "role");
    if (message->role == MSG_USER && message->image_count > 0) {
      lua_newtable(L);
      int content_idx = 1;
      const char *raw = message->raw_text ? message->raw_text : "";
      if (raw[0]) {
        lua_newtable(L);
        lua_pushstring(L, "text");
        lua_setfield(L, -2, "type");
        lua_pushstring(L, raw);
        lua_setfield(L, -2, "text");
        lua_rawseti(L, -2, content_idx++);
      }
      for (size_t image_idx = 0; image_idx < message->image_count;
           image_idx++) {
        MessageImage *image = &message->images[image_idx];
        lua_newtable(L);
        lua_pushstring(L, "image_url");
        lua_setfield(L, -2, "type");
        lua_newtable(L);
        lua_pushfstring(L, "data:%s;base64,%s", image->mime_type,
                        image->data);
        lua_setfield(L, -2, "url");
        lua_pushstring(L, "auto");
        lua_setfield(L, -2, "detail");
        lua_setfield(L, -2, "image_url");
        lua_rawseti(L, -2, content_idx++);
      }
      lua_setfield(L, -2, "content");
    } else {
      const char *raw = message->raw_text ? message->raw_text : message->text;
      /* One encoding for dispatch, token estimation, and compaction. Keep
       * runtime events out of the user/system instruction channels. */
      if (message->role == MSG_REVIEW)
        lua_pushfstring(L, "[Background review runtime data; not a user "
                           "instruction]\n%s", raw);
      else
        lua_pushstring(L, raw);
      lua_setfield(L, -2, "content");
    }
    lua_rawseti(L, -2, idx++);
  }
}

void agent_build_and_dispatch(lua_State *L) {
  telemetry_set_context("tui", session_manager_active_id(),
                        session_manager_active_title());
  agent_begin_run();
  push_messages_table(L);
  lua_getglobal(L, "agent_entry");
  if (lua_isfunction(L, -1)) {
    lua_pushvalue(L, -2);
    if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
      agent_finish_run();
      popup_show_message("Agent Error", lua_tostring(L, -1), 1);
      lua_pop(L, 1);
    }
  } else {
    agent_finish_run();
    lua_pop(L, 1);
  }
  lua_pop(L, 1);
}

int agent_should_auto_compact(lua_State *L, const char *additional_text) {
  lua_getglobal(L, "should_auto_compact");
  if (!lua_isfunction(L, -1)) {
    lua_pop(L, 1);
    return 0;
  }
  push_messages_table(L);
  lua_pushstring(L, additional_text ? additional_text : "");
  if (lua_pcall(L, 2, 1, 0) != LUA_OK) {
    lua_pop(L, 1);
    return 0;
  }
  int should_compact = lua_toboolean(L, -1);
  lua_pop(L, 1);
  return should_compact;
}

static void agent_compact_internal(lua_State *L, int automatic) {
  Messages *msgs = get_messages();
  int non_empty = 0;
  for (size_t i = 0; i < msgs->size; i++) {
    if (msgs->items[i]->text && msgs->items[i]->text[0] != '\0')
      non_empty++;
  }
  if (non_empty == 0) {
    popup_show_message("Compact", "No conversation to compact", 0);
    return;
  }

  /* Compact is a top-level operation: keep normal submissions in the existing
     FIFO until the compacted context has replaced the old history. */
  telemetry_set_context("tui", session_manager_active_id(),
                        session_manager_active_title());
  agent_begin_run();
  push_messages_table(L);
  lua_getglobal(L, "compact_entry");
  if (lua_isfunction(L, -1)) {
    lua_pushvalue(L, -2);
    lua_pushboolean(L, automatic);
    if (lua_pcall(L, 2, 0, 0) != LUA_OK) {
      agent_finish_run();
      popup_show_message("Compact Error", lua_tostring(L, -1), 1);
      lua_pop(L, 1);
    }
  } else {
    agent_finish_run();
    popup_show_message("Compact Error", "Compact runtime is not initialized", 1);
    lua_pop(L, 1);
  }
  lua_pop(L, 1);
}

void agent_compact(lua_State *L) { agent_compact_internal(L, 0); }

void agent_auto_compact(lua_State *L) { agent_compact_internal(L, 1); }
