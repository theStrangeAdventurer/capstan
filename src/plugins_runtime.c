#include "mcp.h"
#include "plugins.h"
#include "process_manager.h"
#include "background_work.h"
#include "plugins_internal.h"
#include "agent.h"
#include "app_config.h"
#include "oauth_native.h"
#include "oauth_store.h"
#include "embedded_assets.h"
#include "http.h"
#include "telemetry.h"
#include "log.h"
#include "permit.h"
#include "popup.h"
#include "tui.h"
#include "project_instructions.h"
#include "skills.h"
#include "wiki.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <lauxlib.h>
#include <limits.h>
#include <lua.h>
#include <lualib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

lua_State *L = NULL;

/* Saved at startup; context refreshes re-render the prompt with the same
 * feature gating (isolation, disabled wiki) instead of duplicating policy. */
static PluginsInitOptions g_plugins_init_options = {0};

/* Stat-gated wiki render cache: per-run refreshes skip full re-reads while
 * the wiki file set is unchanged. */
static WikiCache *g_wiki_cache;

static int lua_doasset_or_file(lua_State *l, const char *asset_path,
                               const char *override_path) {
  if (override_path && plugins_file_exists(override_path))
    return luaL_dofile(l, override_path);

  const EmbeddedAsset *asset = embedded_asset_find(asset_path);
  if (!asset) {
    lua_pushfstring(l, "missing embedded asset: %s", asset_path);
    return LUA_ERRFILE;
  }

  return plugins_lua_dobuffer_named(l, asset_path, asset->data, asset->size);
}

static int l_require_embedded_json(lua_State *l) {
  const EmbeddedAsset *asset = embedded_asset_find("vendor/rxi/json.lua");
  if (!asset)
    return luaL_error(l, "missing embedded asset: vendor/rxi/json.lua");

  lua_settop(l, 0);
  if (plugins_lua_dobuffer_named(l, "vendor/rxi/json.lua", asset->data,
                                 asset->size) != LUA_OK) {
    const char *err = lua_tostring(l, -1);
    return luaL_error(l, "%s", err ? err : "failed to load vendor.rxi.json");
  }

  return lua_gettop(l);
}

static int l_require_embedded_asset(lua_State *l) {
  const char *asset_path = (const char *)lua_touserdata(l, lua_upvalueindex(1));
  const EmbeddedAsset *asset = embedded_asset_find(asset_path);
  if (!asset)
    return luaL_error(l, "missing embedded asset: %s", asset_path);

  lua_settop(l, 0);
  if (plugins_lua_dobuffer_named(l, asset_path, asset->data, asset->size) !=
      LUA_OK) {
    const char *err = lua_tostring(l, -1);
    return luaL_error(l, "%s", err ? err : "failed to load embedded asset");
  }
  return lua_gettop(l);
}

static void preload_embedded_asset(lua_State *l, const char *module,
                                   const char *asset_path) {
  lua_pushlightuserdata(l, (void *)asset_path);
  lua_pushcclosure(l, l_require_embedded_asset, 1);
  lua_setfield(l, -2, module);
}

static void register_embedded_modules(void) {
  lua_getglobal(L, "package");
  lua_getfield(L, -1, "preload");
  lua_pushcfunction(L, l_require_embedded_json);
  lua_setfield(L, -2, "vendor.rxi.json");
  preload_embedded_asset(L, "agent.runtime", "agent/runtime.lua");
  preload_embedded_asset(L, "agent.subagents", "agent/subagents.lua");
  preload_embedded_asset(L, "agent.process_watch", "agent/process_watch.lua");
  preload_embedded_asset(L, "agent.telemetry", "agent/telemetry.lua");
  preload_embedded_asset(L, "agent.provider_config",
                         "agent/provider_config.lua");
  preload_embedded_asset(L, "agent.models", "agent/models.lua");
  preload_embedded_asset(L, "agent.history", "agent/history.lua");
  preload_embedded_asset(L, "agent.stream", "agent/stream.lua");
  preload_embedded_asset(L, "agent.tools", "agent/tools.lua");
  preload_embedded_asset(L, "agent.tasks", "agent/tasks.lua");
  preload_embedded_asset(L, "agent.issues", "agent/issues.lua");
  preload_embedded_asset(L, "agent.review_verdict", "agent/review_verdict.lua");
  preload_embedded_asset(L, "agent.review_config", "agent/review_config.lua");
  preload_embedded_asset(L, "agent.review_snapshot", "agent/review_snapshot.lua");
  preload_embedded_asset(L, "agent.completion_review", "agent/completion_review.lua");
  preload_embedded_asset(L, "plugins.completion_review", "plugins/completion_review.lua");
  preload_embedded_asset(L, "agent.tool_output", "agent/tool_output.lua");
  preload_embedded_asset(L, "agent.tool_arguments", "agent/tool_arguments.lua");
  preload_embedded_asset(L, "agent.workspace", "agent/workspace.lua");
  preload_embedded_asset(L, "agent.redact", "agent/redact.lua");
  preload_embedded_asset(L, "agent.tokens", "agent/tokens.lua");
  preload_embedded_asset(L, "agent.images", "agent/images.lua");
  preload_embedded_asset(L, "agent.logging", "agent/logging.lua");
  preload_embedded_asset(L, "agent.ui", "agent/ui.lua");
  preload_embedded_asset(L, "agent.utf8", "agent/utf8.lua");
  preload_embedded_asset(L, "agent.hooks", "agent/hooks.lua");
  preload_embedded_asset(L, "agent.state", "agent/state.lua");
  preload_embedded_asset(L, "agent.vcs", "agent/vcs.lua");
  preload_embedded_asset(L, "agent.auth", "agent/auth.lua");
  preload_embedded_asset(L, "agent.credentials", "agent/credentials.lua");
  preload_embedded_asset(L, "agent.oidc", "agent/oidc.lua");
  preload_embedded_asset(L, "agent.siwc_history", "agent/siwc_history.lua");
  preload_embedded_asset(L, "agent.openai_siwc_auth", "agent/openai_siwc_auth.lua");
  preload_embedded_asset(L, "agent.openai_siwc_responses", "agent/openai_siwc_responses.lua");
  preload_embedded_asset(L, "agent.lua_serialize", "agent/lua_serialize.lua");
  preload_embedded_asset(L, "agent.shell_safe", "agent/shell_safe.lua");
  preload_embedded_asset(L, "agent.mcp", "agent/mcp.lua");
  preload_embedded_asset(L, "agent.profiles", "agent/profiles.lua");
  preload_embedded_asset(L, "profiles.implement", "profiles/implement.lua");
  preload_embedded_asset(L, "profiles.plan", "profiles/plan.lua");
  lua_pop(L, 2);
}

static int capstan_config_bool(const char *section, const char *field) {
  int result = 0;
  lua_getglobal(L, "capstan");
  if (!lua_istable(L, -1)) {
    lua_pop(L, 1);
    return 0;
  }
  lua_getfield(L, -1, "config");
  if (!lua_istable(L, -1)) {
    lua_pop(L, 2);
    return 0;
  }
  lua_getfield(L, -1, section);
  if (lua_istable(L, -1)) {
    lua_getfield(L, -1, field);
    result = lua_isboolean(L, -1) && lua_toboolean(L, -1);
    lua_pop(L, 1);
  }
  lua_pop(L, 3);
  return result;
}

static int self_improvement_allowed(void) {
  return capstan_config_bool("capabilities", "self_improvement");
}

static void cleanup_materialized_builtin_skills(void) {
  char skill_path[512];
  if (app_state_path(skill_path, sizeof(skill_path),
                     "builtin-skills/self-improvement/SKILL.md") != 0)
    return;

  unlink(skill_path);

  char self_improvement_dir[512];
  if (app_state_path(self_improvement_dir, sizeof(self_improvement_dir),
                     "builtin-skills/self-improvement") == 0)
    rmdir(self_improvement_dir);

  char builtin_skills_dir[512];
  if (app_state_path(builtin_skills_dir, sizeof(builtin_skills_dir),
                     "builtin-skills") == 0)
    rmdir(builtin_skills_dir);
}

static size_t collect_builtin_skills(BuiltinSkill *builtin_skills,
                                     size_t builtin_skill_capacity,
                                     int disable_wiki) {
  size_t count = 0;
  if (self_improvement_allowed() && count < builtin_skill_capacity) {
    const EmbeddedAsset *asset =
        embedded_asset_find("skills/self-improvement/SKILL.md");
    if (asset) {
      builtin_skills[count++] = (BuiltinSkill){
          .name = "self-improvement",
          .path = "embedded:skills/self-improvement/SKILL.md",
          .content = asset->data,
          .content_size = asset->size,
      };
    }
  }

  if (!disable_wiki && count < builtin_skill_capacity) {
    const EmbeddedAsset *asset =
        embedded_asset_find("skills/wiki-onboarding/SKILL.md");
    if (asset) {
      builtin_skills[count++] = (BuiltinSkill){
          .name = "wiki-onboarding",
          .path = "embedded:skills/wiki-onboarding/SKILL.md",
          .content = asset->data,
          .content_size = asset->size,
      };
    }
  }

  return count;
}

static void load_system_prompt(const PluginsInitOptions *options) {
  const EmbeddedAsset *asset = embedded_asset_find("ai/system_prompt.txt");
  const char *data = asset ? asset->data : "";
  size_t size = asset ? asset->size : 0;
  char *override = NULL;

  char path[512];
  int isolated = options && options->isolated;
  if (!isolated && app_config_path(path, sizeof(path), "system_prompt.txt") == 0) {
    override = plugins_read_file(path, &size);
    if (override)
      data = override;
  }

  char project_skills[512];
  char user_skills[512];
  char common_skills[512];
  BuiltinSkill builtin_skills[2];
  int disable_wiki = options && options->disable_wiki;
  cleanup_materialized_builtin_skills();
  size_t builtin_skill_count = isolated ? 0 :
      collect_builtin_skills(builtin_skills,
                             sizeof(builtin_skills) / sizeof(builtin_skills[0]),
                             disable_wiki);
  int n = snprintf(project_skills, sizeof(project_skills), "%s/.agents/skills",
                   app_workspace_root());
  const char *project_skills_dir = !isolated &&
      n > 0 && (size_t)n < sizeof(project_skills) ? project_skills : NULL;
  const char *user_skills_dir = !isolated &&
      app_config_path(user_skills, sizeof(user_skills), "skills") == 0
          ? user_skills
          : NULL;
  const char *home = getenv("HOME");
  const char *common_skills_dir = NULL;
  if (!isolated && home) {
    int common_n = snprintf(common_skills, sizeof(common_skills),
                            "%s/.agents/skills", home);
    if (common_n > 0 && (size_t)common_n < sizeof(common_skills))
      common_skills_dir = common_skills;
  }
  char *skills_prompt =
      skills_build_prompt(builtin_skills, builtin_skill_count, project_skills_dir,
                          user_skills_dir, common_skills_dir);
  char *skills_summary =
      skills_build_summary(builtin_skills, builtin_skill_count,
                           project_skills_dir, user_skills_dir,
                           common_skills_dir);

  const char *wiki_path = NULL;
  char default_wiki_path[512];
  default_wiki_path[0] = '\0';
  if (!disable_wiki) {
    lua_getglobal(L, "capstan");
    if (lua_istable(L, -1)) {
      lua_getfield(L, -1, "config");
      if (lua_istable(L, -1)) {
        lua_getfield(L, -1, "wiki");
        if (lua_istable(L, -1)) {
          lua_getfield(L, -1, "path");
          if (lua_isstring(L, -1))
            wiki_path = lua_tostring(L, -1);
          lua_pop(L, 1);
        }
        lua_pop(L, 1);
      }
      lua_pop(L, 1);
    }
    lua_pop(L, 1);
    if (!wiki_path &&
        app_state_path(default_wiki_path, sizeof(default_wiki_path), "wiki") ==
            0) {
      if (app_state_ensure_dir() == 0)
        mkdir(default_wiki_path, 0755);
      wiki_path = default_wiki_path;
    }
  }
  if (!disable_wiki && !g_wiki_cache)
    g_wiki_cache = wiki_cache_create();
  char *wiki_prompt =
      disable_wiki ? NULL : wiki_build_prompt_cached(wiki_path, g_wiki_cache);
  char *wiki_summary =
      disable_wiki ? NULL : wiki_build_summary_cached(wiki_path, g_wiki_cache);

  char config_dir[512];
  const char *instruction_config_dir =
      app_config_dir(config_dir, sizeof(config_dir)) == 0 ? config_dir : NULL;
  char *instructions_prompt = isolated
      ? NULL
      : project_instructions_build_prompt(app_workspace_root(),
                                          instruction_config_dir, home);
  size_t instructions_size =
      instructions_prompt ? strlen(instructions_prompt) : 0;

  size_t skills_size = skills_prompt ? strlen(skills_prompt) : 0;
  size_t wiki_size = wiki_prompt ? strlen(wiki_prompt) : 0;
  char *combined =
      malloc(size + instructions_size + skills_size + wiki_size + 1);
  if (combined) {
    size_t pos = 0;
    memcpy(combined + pos, data, size);
    pos += size;
    if (instructions_size) {
      memcpy(combined + pos, instructions_prompt, instructions_size);
      pos += instructions_size;
    }
    if (skills_size) {
      memcpy(combined + pos, skills_prompt, skills_size);
      pos += skills_size;
    }
    if (wiki_size) {
      memcpy(combined + pos, wiki_prompt, wiki_size);
      pos += wiki_size;
    }
    combined[pos] = '\0';
    lua_pushlstring(L, combined, pos);
  } else {
    lua_pushlstring(L, data, size);
  }
  lua_setglobal(L, "system_prompt");

  lua_getglobal(L, "capstan");
  if (lua_istable(L, -1)) {
    lua_pushstring(L, skills_summary ? skills_summary : "No skills loaded.");
    lua_setfield(L, -2, "skills_summary");

    if (!disable_wiki && wiki_summary) {
      lua_pushstring(L, wiki_summary);
      lua_setfield(L, -2, "wiki_summary");
    }

    if (!disable_wiki && wiki_path) {
      lua_pushstring(L, wiki_path);
      lua_setfield(L, -2, "wiki_path");
    }

    lua_newtable(L);
    int skill_root_index = 1;
    if (project_skills_dir) {
      lua_pushstring(L, project_skills_dir);
      lua_rawseti(L, -2, skill_root_index++);
    }
    if (user_skills_dir) {
      lua_pushstring(L, user_skills_dir);
      lua_rawseti(L, -2, skill_root_index++);
    }
    if (common_skills_dir) {
      lua_pushstring(L, common_skills_dir);
      lua_rawseti(L, -2, skill_root_index++);
    }
    lua_setfield(L, -2, "skill_roots");
  }
  lua_pop(L, 1);

  free(combined);
  free(instructions_prompt);
  free(wiki_summary);
  free(wiki_prompt);
  free(skills_summary);
  free(skills_prompt);
  free(override);
}

static int l_popup_info(lua_State *l) {
  popup_show_message(luaL_checkstring(l, 1), luaL_checkstring(l, 2), 0);
  return 0;
}

static int l_popup_error(lua_State *l) {
  popup_show_message(luaL_checkstring(l, 1), luaL_checkstring(l, 2), 1);
  return 0;
}

static int l_popup_secret(lua_State *l) {
  const char *title = luaL_checkstring(l, 1);
  const char *message = luaL_checkstring(l, 2);
  char *value = tui_secret_prompt(title, message);
  if (!value) { lua_pushnil(l); return 1; }
  size_t length = strlen(value);
  lua_pushlstring(l, value, length);
  volatile char *wipe = value;
  for (size_t i = 0; i < length; i++) wipe[i] = 0;
  free(value);
  return 1;
}

static int l_popup_choice(lua_State *l) {
  const char *title = luaL_checkstring(l, 1);
  const char *message = luaL_checkstring(l, 2);
  luaL_checktype(l, 3, LUA_TTABLE);
  int count = (int)luaL_len(l, 3);
  if (count <= 0) {
    lua_pushnil(l);
    return 1;
  }
  const char **choices = calloc((size_t)count, sizeof(char *));
  if (!choices) {
    lua_pushnil(l);
    return 1;
  }
  for (int i = 0; i < count; i++) {
    lua_rawgeti(l, 3, i + 1);
    choices[i] = lua_tostring(l, -1);
    lua_pop(l, 1);
  }
  const char *result = tui_choice_prompt(title, message, choices, count);
  if (result)
    lua_pushstring(l, result);
  else
    lua_pushnil(l);
  free(choices);
  return 1;
}

static int l_capstan_state_path(lua_State *l) {
  const char *relative = luaL_optstring(l, 1, "state.lua");
  char path[512];
  if (app_state_path(path, sizeof(path), relative) != 0) {
    lua_pushnil(l);
    return 1;
  }
  lua_pushstring(l, path);
  return 1;
}

static int l_capstan_state_dir(lua_State *l) {
  char path[512];
  if (app_state_dir(path, sizeof(path)) != 0) {
    lua_pushnil(l);
    return 1;
  }
  lua_pushstring(l, path);
  return 1;
}

static int l_capstan_config_path(lua_State *l) {
  const char *relative = luaL_optstring(l, 1, "config.lua");
  char path[512];
  if (app_config_path(path, sizeof(path), relative) != 0) {
    lua_pushnil(l);
    return 1;
  }
  lua_pushstring(l, path);
  return 1;
}

static int compare_paths(const void *left, const void *right) {
  const char *const *a = left;
  const char *const *b = right;
  return strcmp(*a, *b);
}

static int l_capstan_profile_files(lua_State *l) {
  char dir_path[512];
  lua_newtable(l);
  if (app_config_path(dir_path, sizeof(dir_path), "profiles") != 0)
    return 1;
  DIR *dir = opendir(dir_path);
  if (!dir)
    return 1;

  char **paths = NULL;
  size_t count = 0;
  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    size_t name_len = strlen(entry->d_name);
    if (name_len <= 4 || strcmp(entry->d_name + name_len - 4, ".lua") != 0)
      continue;
    size_t path_len = strlen(dir_path) + name_len + 2;
    char *path = malloc(path_len);
    if (!path)
      continue;
    char **grown = realloc(paths, (count + 1) * sizeof(*paths));
    if (!grown) {
      free(path);
      continue;
    }
    paths = grown;
    snprintf(path, path_len, "%s/%s", dir_path, entry->d_name);
    paths[count++] = path;
  }
  closedir(dir);
  if (count > 1)
    qsort(paths, count, sizeof(*paths), compare_paths);
  for (size_t i = 0; i < count; i++) {
    lua_pushstring(l, paths[i]);
    lua_rawseti(l, -2, (lua_Integer)i + 1);
    free(paths[i]);
  }
  free(paths);
  return 1;
}

static int l_capstan_config_dir(lua_State *l) {
  char path[512];
  if (app_config_dir(path, sizeof(path)) != 0) {
    lua_pushnil(l);
    return 1;
  }
  lua_pushstring(l, path);
  return 1;
}

static int l_capstan_state_ensure_dir(lua_State *l) {
  lua_pushboolean(l, app_state_ensure_dir() == 0);
  return 1;
}

static int l_capstan_now_ms(lua_State *l) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    return luaL_error(l, "monotonic clock is unavailable");
  lua_pushnumber(l, (lua_Number)now.tv_sec * 1000.0 +
                        (lua_Number)now.tv_nsec / 1000000.0);
  return 1;
}

static int l_capstan_realpath(lua_State *l) {
  const char *path = luaL_checkstring(l, 1);
  char resolved[PATH_MAX];
  if (!realpath(path, resolved)) {
    lua_pushnil(l);
    lua_pushstring(l, strerror(errno));
    return 2;
  }
  lua_pushstring(l, resolved);
  return 1;
}

static int l_capstan_embedded_asset(lua_State *l) {
  const char *path = luaL_checkstring(l, 1);
  if (strncmp(path, "embedded:", 9) == 0)
    path += 9;
  if (!path[0]) {
    lua_pushnil(l);
    lua_pushstring(l, "missing embedded asset path");
    return 2;
  }
  const EmbeddedAsset *asset = embedded_asset_find(path);
  if (!asset) {
    lua_pushnil(l);
    lua_pushfstring(l, "missing embedded asset: %s", path);
    return 2;
  }
  lua_pushlstring(l, asset->data, asset->size);
  return 1;
}

static int write_all_fd(int fd, const char *data, size_t size) {
  size_t written = 0;
  while (written < size) {
    ssize_t n = write(fd, data + written, size - written);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (n == 0)
      return -1;
    written += (size_t)n;
  }
  return 0;
}

static int l_capstan_secure_write_file(lua_State *l) {
  const char *path = luaL_checkstring(l, 1);
  size_t content_size = 0;
  const char *content = luaL_checklstring(l, 2, &content_size);
  char tmp_path[PATH_MAX];
  int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld", path, (long)getpid());
  if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
    lua_pushboolean(l, 0);
    lua_pushstring(l, "temporary path is too long");
    return 2;
  }

  unlink(tmp_path);
  int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0) {
    lua_pushboolean(l, 0);
    lua_pushstring(l, strerror(errno));
    return 2;
  }
  if (fchmod(fd, 0600) != 0) {
    char err[256];
    snprintf(err, sizeof(err), "%s", strerror(errno));
    close(fd);
    unlink(tmp_path);
    lua_pushboolean(l, 0);
    lua_pushstring(l, err);
    return 2;
  }

  if (write_all_fd(fd, content, content_size) != 0) {
    char err[256];
    snprintf(err, sizeof(err), "%s", strerror(errno));
    close(fd);
    unlink(tmp_path);
    lua_pushboolean(l, 0);
    lua_pushstring(l, err);
    return 2;
  }
  if (close(fd) != 0) {
    char err[256];
    snprintf(err, sizeof(err), "%s", strerror(errno));
    unlink(tmp_path);
    lua_pushboolean(l, 0);
    lua_pushstring(l, err);
    return 2;
  }
  if (rename(tmp_path, path) != 0) {
    char err[256];
    snprintf(err, sizeof(err), "%s", strerror(errno));
    unlink(tmp_path);
    lua_pushboolean(l, 0);
    lua_pushstring(l, err);
    return 2;
  }

  lua_pushboolean(l, 1);
  return 1;
}

/* One canonical re-render of live context metadata: skills, wiki index and
 * project instructions are re-scanned and the Lua prompt globals replaced,
 * so shared roots stay current for concurrent instances without restarts. */
static int l_capstan_refresh_context(lua_State *l) {
  (void)l;
  load_system_prompt(&g_plugins_init_options);
  lua_pushboolean(l, 1);
  return 1;
}

static void register_capstan_runtime(const PluginsInitOptions *options) {
  lua_getglobal(L, "capstan");
  if (!lua_istable(L, -1)) {
    lua_pop(L, 1);
    lua_newtable(L);
  }

  lua_pushstring(L, app_workdir());
  lua_setfield(L, -2, "workdir");

  lua_pushstring(L, app_workspace_root());
  lua_setfield(L, -2, "workspace_root");

  lua_pushstring(L, APP_VERSION);
  lua_setfield(L, -2, "version");

  lua_pushcfunction(L, l_capstan_state_path);
  lua_setfield(L, -2, "state_path");

  lua_pushcfunction(L, l_capstan_state_dir);
  lua_setfield(L, -2, "state_dir");

  lua_pushcfunction(L, l_capstan_config_path);
  lua_setfield(L, -2, "config_path");

  lua_pushcfunction(L, l_capstan_config_dir);
  lua_setfield(L, -2, "config_dir");

  lua_pushcfunction(L, l_capstan_profile_files);
  lua_setfield(L, -2, "profile_files");

  lua_pushcfunction(L, l_capstan_state_ensure_dir);
  lua_setfield(L, -2, "state_ensure_dir");

  lua_pushcfunction(L, l_capstan_now_ms);
  lua_setfield(L, -2, "now_ms");

  lua_pushcfunction(L, l_capstan_realpath);
  lua_setfield(L, -2, "realpath");

  lua_pushcfunction(L, l_capstan_embedded_asset);
  lua_setfield(L, -2, "embedded_asset");

  lua_pushcfunction(L, l_capstan_secure_write_file);
  lua_setfield(L, -2, "secure_write_file");

  lua_pushcfunction(L, l_capstan_refresh_context);
  lua_setfield(L, -2, "refresh_context");

  lua_newtable(L);
  lua_pushboolean(L, options && options->disable_mcp);
  lua_setfield(L, -2, "disable_mcp");
  lua_pushboolean(L, options && options->disable_wiki);
  lua_setfield(L, -2, "disable_wiki");
  lua_pushboolean(L, options && options->isolated);
  lua_setfield(L, -2, "isolated");
  lua_setfield(L, -2, "runtime_options");

  lua_setglobal(L, "capstan");
  oauth_native_init(L);
  oauth_store_init(L);
}

static void load_capstan_config(void) {
  char path[512];
  if (app_config_path(path, sizeof(path), "config.lua") != 0)
    return;
  if (!plugins_file_exists(path))
    return;

  lua_getglobal(L, "capstan");
  if (!lua_istable(L, -1)) {
    lua_pop(L, 1);
    lua_newtable(L);
  }

  if (luaL_dofile(L, path) != LUA_OK) {
    fprintf(stderr, "Error loading config.lua: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
    lua_pushvalue(L, -1);
    lua_setglobal(L, "capstan");
    lua_pop(L, 1);
    return;
  }

  if (lua_istable(L, -1)) {
    lua_setfield(L, -2, "config");
  } else {
    lua_pop(L, 1);
  }
  lua_pushvalue(L, -1);
  lua_setglobal(L, "capstan");
  lua_pop(L, 1);
}

static void apply_workspace_config(void) {
  const char *markers[32];
  size_t count = 0;
  lua_getglobal(L, "capstan");
  lua_getfield(L, -1, "config");
  if (lua_istable(L, -1)) {
    lua_getfield(L, -1, "workspace");
    if (lua_istable(L, -1)) {
      lua_getfield(L, -1, "markers");
      if (!lua_isnil(L, -1)) {
        int valid = lua_istable(L, -1);
        size_t len = valid ? lua_rawlen(L, -1) : 0;
        valid = valid && len > 0 && len <= 32;
        if (valid) {
          size_t entries = 0;
          lua_pushnil(L);
          while (lua_next(L, -2) != 0) {
            entries++;
            if (!lua_isinteger(L, -2)) {
              valid = 0;
            } else {
              lua_Integer key = lua_tointeger(L, -2);
              if (key < 1 || (size_t)key > len)
                valid = 0;
            }
            lua_pop(L, 1);
          }
          if (entries != len)
            valid = 0;
        }
        if (valid) {
          for (size_t i = 1; i <= len; i++) {
            lua_rawgeti(L, -1, (lua_Integer)i);
            if (lua_type(L, -1) == LUA_TSTRING)
              markers[count++] = lua_tostring(L, -1);
            else
              valid = 0;
            lua_pop(L, 1);
          }
        }
        if (!valid || !app_workspace_markers_set(markers, count))
          fprintf(stderr, "Invalid workspace.markers in config.lua\n");
      }
      lua_pop(L, 1);
    }
    lua_pop(L, 1);
  }
  lua_pop(L, 1);
  lua_pushstring(L, app_workspace_root());
  lua_setfield(L, -2, "workspace_root");
  lua_setglobal(L, "capstan");
}

static void load_capstan_state(void) {
  char path[512];
  lua_getglobal(L, "capstan");
  if (!lua_istable(L, -1)) {
    lua_pop(L, 1);
    lua_newtable(L);
  }

  if (app_state_path(path, sizeof(path), "state.lua") == 0 &&
      plugins_file_exists(path)) {
    if (luaL_dofile(L, path) != LUA_OK) {
      fprintf(stderr, "Error loading state.lua: %s\n", lua_tostring(L, -1));
      lua_pop(L, 1);
      lua_newtable(L);
    } else if (!lua_istable(L, -1)) {
      lua_pop(L, 1);
      lua_newtable(L);
    }
  } else {
    lua_newtable(L);
  }

  lua_setfield(L, -2, "state");
  lua_pushvalue(L, -1);
  lua_setglobal(L, "capstan");
  lua_pop(L, 1);
}

void plugins_init_with_options(const PluginsInitOptions *options) {
  g_plugins_init_options = options ? *options : (PluginsInitOptions){0};
  telemetry_startup();
  L = luaL_newstate();
  luaL_openlibs(L);

  const char *home = getenv("HOME");
  if (home) {
    char alter_path[2048];
    snprintf(alter_path, sizeof(alter_path), "%s/.config/%s/?.lua", home,
             APP_CONFIG_DIR_NAME);
    lua_getglobal(L, "package");
    lua_getfield(L, -1, "path");
    const char *cur = lua_tostring(L, -1);
    char new_path[4096];
    snprintf(new_path, sizeof(new_path), "%s;%s;./?.lua;plugins/?.lua", cur,
             alter_path);
    lua_pushstring(L, new_path);
    lua_setfield(L, -3, "path");
    lua_pop(L, 2);
  }

  register_embedded_modules();

  http_init(L);
  agent_init(L);
  tools_init(L);
  mcp_init(L);
  register_capstan_runtime(options);
  load_capstan_config();
  apply_workspace_config();
  load_capstan_state();
  permit_init(L);
  log_init(L);
  telemetry_init(L, options && options->isolated);

  lua_newtable(L);
  lua_pushcfunction(L, l_popup_info);
  lua_setfield(L, -2, "info");
  lua_pushcfunction(L, l_popup_error);
  lua_setfield(L, -2, "error");
  lua_pushcfunction(L, l_popup_choice);
  lua_setfield(L, -2, "choice");
  lua_pushcfunction(L, l_popup_secret);
  lua_setfield(L, -2, "secret");
  lua_setglobal(L, "popup");

  load_system_prompt(options);

  if (lua_doasset_or_file(L, "agent/runtime.lua", NULL) != LUA_OK) {
    popup_show_message("Startup Error", lua_tostring(L, -1), 1);
    lua_pop(L, 1);
  }
}

void plugins_init(void) { plugins_init_with_options(NULL); }

void plugins_cleanup(void) {
  background_work_cancel_all();
  if (L) {
    background_work_poll_lua(L);
    if (luaL_dostring(L, "local s=package.loaded['agent.subagents']; if s then s.shutdown() end") != LUA_OK) {
      log_event("background", lua_tostring(L, -1));
      lua_pop(L, 1);
    }
    /* Settle explicit run owners before Lua and foreground HTTP are destroyed. */
    const char *shutdown = "local t=package.loaded['agent.telemetry']; if t then t.shutdown() end";
    if (luaL_dostring(L, shutdown) != LUA_OK) lua_pop(L, 1);
  }
  telemetry_cleanup();
  if (L) {
    log_cleanup();
    lua_close(L);
    L = NULL;
  }
  mcp_cleanup();
  background_work_shutdown();
  http_cleanup();
  wiki_cache_free(g_wiki_cache);
  g_wiki_cache = NULL;
}
