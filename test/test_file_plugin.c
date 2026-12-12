#include "munit.h"
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int l_ctx_replace(lua_State *L) {
  const char *ui_val = luaL_checkstring(L, 2);
  int llm_index = lua_isnoneornil(L, 3) ? 2 : 3;
  lua_pushstring(L, ui_val);
  lua_pushvalue(L, llm_index);
  return 2;
}

static lua_State *new_state(void) {
  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  return L;
}

static int l_capstan_realpath(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);
  char resolved[4096];
  if (!realpath(path, resolved)) {
    lua_pushnil(L);
    return 1;
  }
  lua_pushstring(L, resolved);
  return 1;
}

static int l_capstan_embedded_asset(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);
  if (strcmp(path, "skills/wiki-onboarding/SKILL.md") == 0) {
    lua_pushstring(L, "---\nname: wiki-onboarding\n---\n\nGuide wiki setup.\n");
    return 1;
  }
  lua_pushnil(L);
  lua_pushfstring(L, "missing embedded asset: %s", path);
  return 2;
}

static void load_file_plugin(lua_State *L) {
  int rc = luaL_dofile(L, "plugins/file.lua");
  munit_assert_int(rc, ==, LUA_OK);
  munit_assert_true(lua_istable(L, -1));
}

static void set_capstan_workdir(lua_State *L, const char *path) {
  lua_newtable(L);
  lua_pushstring(L, path);
  lua_setfield(L, -2, "workdir");
  lua_pushcfunction(L, l_capstan_realpath);
  lua_setfield(L, -2, "realpath");
  lua_setglobal(L, "capstan");
}

static void set_capstan_workdir_and_skill_root(lua_State *L, const char *workdir,
                                               const char *skill_root) {
  lua_newtable(L);
  lua_pushstring(L, workdir);
  lua_setfield(L, -2, "workdir");
  lua_pushcfunction(L, l_capstan_realpath);
  lua_setfield(L, -2, "realpath");
  lua_newtable(L);
  lua_pushstring(L, skill_root);
  lua_rawseti(L, -2, 1);
  lua_setfield(L, -2, "skill_roots");
  lua_setglobal(L, "capstan");
}

static void set_capstan_embedded_assets(lua_State *L) {
  lua_newtable(L);
  lua_pushcfunction(L, l_capstan_embedded_asset);
  lua_setfield(L, -2, "embedded_asset");
  lua_setglobal(L, "capstan");
}

static int path_exists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0;
}

static void call_handler(lua_State *L, const char *path) {
  lua_getfield(L, -1, "handler");

  lua_newtable(L);
  lua_newtable(L);
  lua_pushstring(L, path);
  lua_rawseti(L, -2, 1);
  lua_setfield(L, -2, "args");
  lua_pushcfunction(L, l_ctx_replace);
  lua_setfield(L, -2, "replace");

  int rc = lua_pcall(L, 1, 2, 0);
  munit_assert_int(rc, ==, LUA_OK);
}

static void call_handler_tool(lua_State *L, const char *path) {
  lua_getfield(L, -1, "handler");

  lua_newtable(L);
  lua_newtable(L);
  lua_setfield(L, -2, "args");
  lua_newtable(L);
  lua_pushstring(L, path);
  lua_setfield(L, -2, "path");
  lua_setfield(L, -2, "tool_args");
  lua_pushcfunction(L, l_ctx_replace);
  lua_setfield(L, -2, "replace");

  int rc = lua_pcall(L, 1, 2, 0);
  munit_assert_int(rc, ==, LUA_OK);
}

static void call_handler_tool_paths(lua_State *L, const char *first,
                                    const char *second) {
  lua_getfield(L, -1, "handler");

  lua_newtable(L);
  lua_newtable(L);
  lua_setfield(L, -2, "args");
  lua_newtable(L);
  lua_newtable(L);
  lua_pushstring(L, first);
  lua_rawseti(L, -2, 1);
  lua_pushstring(L, second);
  lua_rawseti(L, -2, 2);
  lua_pushstring(L, first);
  lua_rawseti(L, -2, 3);
  lua_setfield(L, -2, "paths");
  lua_setfield(L, -2, "tool_args");
  lua_pushcfunction(L, l_ctx_replace);
  lua_setfield(L, -2, "replace");

  int rc = lua_pcall(L, 1, 2, 0);
  munit_assert_int(rc, ==, LUA_OK);
}

static void call_handler_tool_with_outside_permission(lua_State *L,
                                                      const char *path) {
  lua_getfield(L, -1, "handler");

  lua_newtable(L);
  lua_newtable(L);
  lua_setfield(L, -2, "args");
  lua_newtable(L);
  lua_pushstring(L, path);
  lua_setfield(L, -2, "path");
  lua_setfield(L, -2, "tool_args");
  lua_newtable(L);
  lua_pushboolean(L, 1);
  lua_setfield(L, -2, "allow_outside_workspace");
  lua_setfield(L, -2, "permission");
  lua_pushcfunction(L, l_ctx_replace);
  lua_setfield(L, -2, "replace");

  int rc = lua_pcall(L, 1, 2, 0);
  munit_assert_int(rc, ==, LUA_OK);
}

static void call_handler_tool_paged(lua_State *L, const char *path,
                                    lua_Integer offset, lua_Integer limit) {
  lua_getfield(L, -1, "handler");

  lua_newtable(L);
  lua_newtable(L);
  lua_setfield(L, -2, "args");
  lua_newtable(L);
  lua_pushstring(L, path);
  lua_setfield(L, -2, "path");
  if (offset != 0) {
    lua_pushinteger(L, offset);
    lua_setfield(L, -2, "offset");
  }
  if (limit != 0) {
    lua_pushinteger(L, limit);
    lua_setfield(L, -2, "limit");
  }
  lua_setfield(L, -2, "tool_args");
  lua_pushcfunction(L, l_ctx_replace);
  lua_setfield(L, -2, "replace");

  int rc = lua_pcall(L, 1, 2, 0);
  munit_assert_int(rc, ==, LUA_OK);
}

static MunitResult test_tool_read_pages_lines(const MunitParameter params[],
                                              void *data) {
  (void)params;
  (void)data;

  char workdir[4096];
  snprintf(workdir, sizeof(workdir), "/tmp/capstan-file-page-%ld",
           (long)getpid());
  rmdir(workdir);
  munit_assert_int(mkdir(workdir, 0700), ==, 0);

  char path[4096];
  snprintf(path, sizeof(path), "%s/lines.txt", workdir);
  FILE *f = fopen(path, "w");
  munit_assert_not_null(f);
  fputs("one\ntwo\nthree\nfour\nfive\n", f);
  fclose(f);

  lua_State *L = new_state();
  set_capstan_workdir(L, workdir);
  load_file_plugin(L);
  call_handler_tool_paged(L, "lines.txt", 2, 2);

  const char *ui = lua_tostring(L, -2);
  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(ui);
  munit_assert_not_null(llm);
  munit_assert_not_null(strstr(ui, "(lines 2-3 of 5)"));
  munit_assert_not_null(strstr(llm, "two\nthree"));
  munit_assert_null(strstr(llm, "one"));
  munit_assert_null(strstr(llm, "four"));
  lua_close(L);

  /* An offset past the end returns an empty page that names the real length. */
  L = new_state();
  set_capstan_workdir(L, workdir);
  load_file_plugin(L);
  call_handler_tool_paged(L, "lines.txt", 99, 5);
  llm = lua_tostring(L, -1);
  munit_assert_not_null(strstr(llm, "offset 99 is past 5 lines"));
  lua_close(L);

  /* Invalid paging arguments fail closed before the file is read. */
  L = new_state();
  set_capstan_workdir(L, workdir);
  load_file_plugin(L);
  call_handler_tool_paged(L, "lines.txt", -1, 0);
  llm = lua_tostring(L, -1);
  munit_assert_not_null(strstr(llm, "offset must be a positive integer"));
  lua_close(L);

  unlink(path);
  rmdir(workdir);
  return MUNIT_OK;
}

/* A whole-file read must page itself: bounded output, real length, next offset. */
static MunitResult test_tool_read_self_pages_large_file(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  char workdir[4096];
  snprintf(workdir, sizeof(workdir), "/tmp/capstan-file-big-%ld", (long)getpid());
  rmdir(workdir);
  munit_assert_int(mkdir(workdir, 0700), ==, 0);

  char path[4096];
  snprintf(path, sizeof(path), "%s/big.txt", workdir);
  FILE *f = fopen(path, "w");
  munit_assert_not_null(f);
  for (int i = 1; i <= 4000; i++)
    fprintf(f, "line %d of the fixture\n", i);
  fclose(f);

  lua_State *L = new_state();
  set_capstan_workdir(L, workdir);
  load_file_plugin(L);
  call_handler_tool(L, "big.txt");

  const char *ui = lua_tostring(L, -2);
  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(ui);
  munit_assert_not_null(llm);
  munit_assert_not_null(strstr(ui, "(lines 1-2000 of 4000)"));
  munit_assert_not_null(strstr(llm, "line 1 of the fixture"));
  munit_assert_not_null(strstr(llm, "line 2000 of the fixture"));
  munit_assert_null(strstr(llm, "line 2001 of the fixture"));
  munit_assert_not_null(strstr(llm, "Continue with file_read offset=2001"));
  munit_assert_true(strlen(llm) < 50 * 1024);
  lua_close(L);

  /* The advertised continuation must return the next page. */
  L = new_state();
  set_capstan_workdir(L, workdir);
  load_file_plugin(L);
  call_handler_tool_paged(L, "big.txt", 2001, 2000);
  llm = lua_tostring(L, -1);
  munit_assert_not_null(strstr(llm, "line 2001 of the fixture"));
  munit_assert_not_null(strstr(llm, "line 4000 of the fixture"));
  munit_assert_null(strstr(llm, "Continue with file_read offset="));
  lua_close(L);

  unlink(path);
  rmdir(workdir);
  return MUNIT_OK;
}

static MunitResult test_readme_fallback_reads_readme_md(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  lua_State *L = new_state();
  load_file_plugin(L);

  call_handler(L, "README");

  const char *ui = lua_tostring(L, -2);
  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(ui);
  munit_assert_not_null(llm);
  munit_assert_true(strstr(ui, "README.md") != NULL);
  munit_assert_true(strstr(llm, "README.md") != NULL);
  munit_assert_true(strstr(llm, "# Capstan") != NULL);

  lua_close(L);
  return MUNIT_OK;
}

static MunitResult test_relative_path_uses_capstan_workdir(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  char dir[4096];
  snprintf(dir, sizeof(dir), "/tmp/capstan-file-read-%ld", (long)getpid());
  rmdir(dir);
  munit_assert_int(mkdir(dir, 0700), ==, 0);

  char path[4096];
  snprintf(path, sizeof(path), "%s/NOTE.md", dir);
  FILE *f = fopen(path, "w");
  munit_assert_not_null(f);
  fputs("workspace note", f);
  fclose(f);

  lua_State *L = new_state();
  set_capstan_workdir(L, dir);
  load_file_plugin(L);

  call_handler(L, "NOTE.md");

  const char *ui = lua_tostring(L, -2);
  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(ui);
  munit_assert_not_null(llm);
  munit_assert_true(strstr(ui, path) != NULL);
  munit_assert_true(strstr(llm, path) != NULL);
  munit_assert_true(strstr(llm, "workspace note") != NULL);

  lua_close(L);
  unlink(path);
  rmdir(dir);
  return MUNIT_OK;
}

static MunitResult test_tool_paths_reads_multiple_files_once(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  char dir[4096];
  snprintf(dir, sizeof(dir), "/tmp/capstan-file-batch-%ld", (long)getpid());
  rmdir(dir);
  munit_assert_int(mkdir(dir, 0700), ==, 0);

  char first[4096];
  char second[4096];
  snprintf(first, sizeof(first), "%s/tokens.lua", dir);
  snprintf(second, sizeof(second), "%s/test_tokens.c", dir);
  FILE *first_file = fopen(first, "w");
  FILE *second_file = fopen(second, "w");
  munit_assert_not_null(first_file);
  munit_assert_not_null(second_file);
  fputs("first batch value", first_file);
  fputs("second batch value", second_file);
  fclose(first_file);
  fclose(second_file);

  lua_State *L = new_state();
  set_capstan_workdir(L, dir);
  load_file_plugin(L);

  call_handler_tool_paths(L, "tokens.lua", "test_tokens.c");
  const char *ui = lua_tostring(L, -2);
  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(ui);
  munit_assert_not_null(llm);
  munit_assert_true(strstr(ui, "tokens.lua") != NULL);
  munit_assert_true(strstr(ui, "test_tokens.c") != NULL);
  munit_assert_true(strstr(llm, "first batch value") != NULL);
  munit_assert_true(strstr(llm, "second batch value") != NULL);

  char protected_path[4096];
  snprintf(protected_path, sizeof(protected_path), "%s/tokens.json", dir);
  munit_assert_int(rename(second, protected_path), ==, 0);
  lua_pop(L, 2); /* Previous UI/model results; keep the plugin table. */
  call_handler_tool_paths(L, "tokens.lua", "tokens.json");
  llm = lua_tostring(L, -1);
  munit_assert_not_null(llm);
  munit_assert_not_null(strstr(llm, "first batch value"));
  munit_assert_null(strstr(llm, "second batch value"));
  munit_assert_not_null(strstr(llm, "batch reads cannot include sensitive paths"));
  unlink(protected_path);

  lua_close(L);
  unlink(first);
  unlink(second);
  rmdir(dir);
  return MUNIT_OK;
}

static MunitResult test_directory_listing_shell_quotes_path(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  char dir[4096];
  snprintf(dir, sizeof(dir), "/tmp/capstan-file-injection-%ld",
           (long)getpid());
  rmdir(dir);
  munit_assert_int(mkdir(dir, 0700), ==, 0);

  char marker[4096];
  snprintf(marker, sizeof(marker), "%s/marker", dir);
  unlink(marker);

  char malicious[8192];
  snprintf(malicious, sizeof(malicious), "%s\"; touch %s; echo \"", dir,
           marker);

  lua_State *L = new_state();
  load_file_plugin(L);
  call_handler(L, malicious);

  munit_assert_false(path_exists(marker));

  lua_close(L);
  unlink(marker);
  rmdir(dir);
  return MUNIT_OK;
}

static MunitResult test_directory_path_returns_listing(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  char dir[4096];
  snprintf(dir, sizeof(dir), "/tmp/capstan-file-dir-%ld", (long)getpid());
  rmdir(dir);
  munit_assert_int(mkdir(dir, 0700), ==, 0);

  char child[4096];
  snprintf(child, sizeof(child), "%s/child.txt", dir);
  FILE *f = fopen(child, "w");
  munit_assert_not_null(f);
  fputs("child", f);
  fclose(f);

  lua_State *L = new_state();
  load_file_plugin(L);
  call_handler(L, dir);

  const char *ui = lua_tostring(L, -2);
  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(ui);
  munit_assert_not_null(llm);
  munit_assert_true(strstr(ui, "📁") != NULL);
  munit_assert_true(strstr(llm, "child.txt") != NULL);
  munit_assert_true(strstr(llm, "nil") == NULL);

  lua_close(L);
  unlink(child);
  rmdir(dir);
  return MUNIT_OK;
}

static MunitResult test_embedded_skill_read(const MunitParameter params[],
                                            void *data) {
  (void)params;
  (void)data;

  lua_State *L = new_state();
  set_capstan_embedded_assets(L);
  load_file_plugin(L);
  call_handler_tool(L, "embedded:skills/wiki-onboarding/SKILL.md");

  const char *ui = lua_tostring(L, -2);
  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(ui);
  munit_assert_not_null(llm);
  munit_assert_not_null(strstr(ui, "embedded:skills/wiki-onboarding/SKILL.md"));
  munit_assert_not_null(strstr(llm, "name: wiki-onboarding"));
  munit_assert_not_null(strstr(llm, "Guide wiki setup."));

  lua_close(L);
  return MUNIT_OK;
}

static MunitResult test_missing_embedded_skill_read_returns_error(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  lua_State *L = new_state();
  set_capstan_embedded_assets(L);
  load_file_plugin(L);
  call_handler_tool(L, "embedded:skills/missing/SKILL.md");

  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(llm);
  munit_assert_not_null(strstr(llm, "missing embedded asset: skills/missing/SKILL.md"));

  lua_close(L);
  return MUNIT_OK;
}

static MunitResult test_tool_read_rejects_symlink_escape(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  char workdir[4096];
  char outside[4096];
  snprintf(workdir, sizeof(workdir), "/tmp/capstan-file-link-work-%ld",
           (long)getpid());
  snprintf(outside, sizeof(outside), "/tmp/capstan-file-link-out-%ld",
           (long)getpid());
  rmdir(workdir);
  rmdir(outside);
  munit_assert_int(mkdir(workdir, 0700), ==, 0);
  munit_assert_int(mkdir(outside, 0700), ==, 0);

  char secret[4096];
  snprintf(secret, sizeof(secret), "%s/secret.txt", outside);
  FILE *f = fopen(secret, "w");
  munit_assert_not_null(f);
  fputs("outside secret", f);
  fclose(f);

  char link_path[4096];
  snprintf(link_path, sizeof(link_path), "%s/link.txt", workdir);
  munit_assert_int(symlink(secret, link_path), ==, 0);

  lua_State *L = new_state();
  set_capstan_workdir(L, workdir);
  load_file_plugin(L);
  call_handler_tool(L, "link.txt");

  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(llm);
  munit_assert_null(strstr(llm, "outside secret"));
  munit_assert_not_null(strstr(llm, "escapes workspace"));

  lua_close(L);
  unlink(link_path);
  unlink(secret);
  rmdir(outside);
  rmdir(workdir);
  return MUNIT_OK;
}

static MunitResult test_tool_read_allows_skill_root_outside_workdir(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  char workdir[4096];
  char skills_root[4096];
  snprintf(workdir, sizeof(workdir), "/tmp/capstan-file-skill-work-%ld",
           (long)getpid());
  snprintf(skills_root, sizeof(skills_root), "/tmp/capstan-file-skill-root-%ld",
           (long)getpid());
  rmdir(workdir);
  rmdir(skills_root);
  munit_assert_int(mkdir(workdir, 0700), ==, 0);
  munit_assert_int(mkdir(skills_root, 0700), ==, 0);

  char skill_dir[4096];
  snprintf(skill_dir, sizeof(skill_dir), "%s/web-search", skills_root);
  munit_assert_int(mkdir(skill_dir, 0700), ==, 0);

  char skill_file[4096];
  snprintf(skill_file, sizeof(skill_file), "%s/SKILL.md", skill_dir);
  FILE *f = fopen(skill_file, "w");
  munit_assert_not_null(f);
  fputs("Use curl for web research", f);
  fclose(f);

  lua_State *L = new_state();
  set_capstan_workdir_and_skill_root(L, workdir, skills_root);
  load_file_plugin(L);
  call_handler_tool(L, skill_file);

  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(llm);
  munit_assert_not_null(strstr(llm, "Use curl for web research"));
  munit_assert_null(strstr(llm, "escapes workspace"));

  lua_close(L);
  unlink(skill_file);
  rmdir(skill_dir);
  rmdir(skills_root);
  rmdir(workdir);
  return MUNIT_OK;
}

static MunitResult test_tool_read_allows_skill_root_symlink(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  char workdir[4096];
  char skills_root[4096];
  char outside[4096];
  snprintf(workdir, sizeof(workdir), "/tmp/capstan-file-skill-link-work-%ld",
           (long)getpid());
  snprintf(skills_root, sizeof(skills_root),
           "/tmp/capstan-file-skill-link-root-%ld", (long)getpid());
  snprintf(outside, sizeof(outside), "/tmp/capstan-file-skill-link-out-%ld",
           (long)getpid());
  rmdir(workdir);
  rmdir(skills_root);
  rmdir(outside);
  munit_assert_int(mkdir(workdir, 0700), ==, 0);
  munit_assert_int(mkdir(skills_root, 0700), ==, 0);
  munit_assert_int(mkdir(outside, 0700), ==, 0);

  char skill_dir[4096];
  snprintf(skill_dir, sizeof(skill_dir), "%s/web-search", skills_root);
  munit_assert_int(mkdir(skill_dir, 0700), ==, 0);

  char real_skill_file[4096];
  snprintf(real_skill_file, sizeof(real_skill_file), "%s/SKILL.md", outside);
  FILE *f = fopen(real_skill_file, "w");
  munit_assert_not_null(f);
  fputs("Symlinked skill instructions", f);
  fclose(f);

  char skill_link[4096];
  snprintf(skill_link, sizeof(skill_link), "%s/SKILL.md", skill_dir);
  munit_assert_int(symlink(real_skill_file, skill_link), ==, 0);

  lua_State *L = new_state();
  set_capstan_workdir_and_skill_root(L, workdir, skills_root);
  load_file_plugin(L);
  call_handler_tool(L, skill_link);

  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(llm);
  munit_assert_not_null(strstr(llm, "Symlinked skill instructions"));
  munit_assert_null(strstr(llm, "escapes workspace"));

  lua_close(L);
  unlink(skill_link);
  unlink(real_skill_file);
  rmdir(skill_dir);
  rmdir(outside);
  rmdir(skills_root);
  rmdir(workdir);
  return MUNIT_OK;
}

static MunitResult test_tool_read_allows_permitted_absolute_outside_path(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  char workdir[4096];
  char outside[4096];
  snprintf(workdir, sizeof(workdir), "/tmp/capstan-file-permit-work-%ld",
           (long)getpid());
  snprintf(outside, sizeof(outside), "/tmp/capstan-file-permit-out-%ld",
           (long)getpid());
  rmdir(workdir);
  rmdir(outside);
  munit_assert_int(mkdir(workdir, 0700), ==, 0);
  munit_assert_int(mkdir(outside, 0700), ==, 0);

  char note[4096];
  snprintf(note, sizeof(note), "%s/note.md", outside);
  FILE *f = fopen(note, "w");
  munit_assert_not_null(f);
  fputs("explicitly permitted outside note", f);
  fclose(f);

  lua_State *L = new_state();
  set_capstan_workdir(L, workdir);
  load_file_plugin(L);
  call_handler_tool_with_outside_permission(L, note);

  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(llm);
  munit_assert_not_null(strstr(llm, "explicitly permitted outside note"));
  munit_assert_null(strstr(llm, "escapes workspace"));

  lua_close(L);
  unlink(note);
  rmdir(outside);
  rmdir(workdir);
  return MUNIT_OK;
}

static MunitResult test_tool_read_permission_does_not_allow_symlink_escape(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;

  char workdir[4096];
  char outside[4096];
  snprintf(workdir, sizeof(workdir), "/tmp/capstan-file-permit-link-work-%ld",
           (long)getpid());
  snprintf(outside, sizeof(outside), "/tmp/capstan-file-permit-link-out-%ld",
           (long)getpid());
  rmdir(workdir);
  rmdir(outside);
  munit_assert_int(mkdir(workdir, 0700), ==, 0);
  munit_assert_int(mkdir(outside, 0700), ==, 0);

  char secret[4096];
  snprintf(secret, sizeof(secret), "%s/secret.txt", outside);
  FILE *f = fopen(secret, "w");
  munit_assert_not_null(f);
  fputs("hidden symlink secret", f);
  fclose(f);

  char link_path[4096];
  snprintf(link_path, sizeof(link_path), "%s/link.txt", workdir);
  munit_assert_int(symlink(secret, link_path), ==, 0);

  lua_State *L = new_state();
  set_capstan_workdir(L, workdir);
  load_file_plugin(L);
  call_handler_tool_with_outside_permission(L, "link.txt");

  const char *llm = lua_tostring(L, -1);
  munit_assert_not_null(llm);
  munit_assert_null(strstr(llm, "hidden symlink secret"));
  munit_assert_not_null(strstr(llm, "escapes workspace"));

  lua_close(L);
  unlink(link_path);
  unlink(secret);
  rmdir(outside);
  rmdir(workdir);
  return MUNIT_OK;
}

static MunitResult test_manual_image_retains_pixels(
    const MunitParameter params[], void *data) {
  (void)params; (void)data;
  lua_State *L = new_state();
  load_file_plugin(L);
  call_handler(L, "test/fixtures/vision-shapes.png");
  munit_assert_not_null(strstr(lua_tostring(L, -2), "image/png"));
  munit_assert_true(lua_istable(L, -1));
  lua_getfield(L, -1, "text");
  munit_assert_not_null(strstr(lua_tostring(L, -1), "attached for visual inspection"));
  munit_assert_null(strstr(lua_tostring(L, -1), "iVBOR"));
  lua_pop(L, 1);
  lua_getfield(L, -1, "images");
  munit_assert_size(lua_rawlen(L, -1), ==, 1);
  lua_rawgeti(L, -1, 1);
  lua_getfield(L, -1, "mime_type");
  munit_assert_string_equal(lua_tostring(L, -1), "image/png");
  lua_pop(L, 1);
  lua_getfield(L, -1, "data");
  munit_assert_true(strncmp(lua_tostring(L, -1), "iVBOR", 5) == 0);
  lua_close(L);
  return MUNIT_OK;
}

static MunitTest tests[] = {
    {"/manual_image_retains_pixels", test_manual_image_retains_pixels,
     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/readme_fallback_reads_readme_md", test_readme_fallback_reads_readme_md,
     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/relative_path_uses_capstan_workdir",
     test_relative_path_uses_capstan_workdir, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/tool_paths_reads_multiple_files_once",
     test_tool_paths_reads_multiple_files_once, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/directory_listing_shell_quotes_path",
     test_directory_listing_shell_quotes_path, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/directory_path_returns_listing", test_directory_path_returns_listing,
     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/embedded_skill_read", test_embedded_skill_read, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/missing_embedded_skill_read_returns_error",
     test_missing_embedded_skill_read_returns_error, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/tool_read_rejects_symlink_escape",
     test_tool_read_rejects_symlink_escape, NULL, NULL, MUNIT_TEST_OPTION_NONE,
     NULL},
    {"/tool_read_allows_skill_root_outside_workdir",
     test_tool_read_allows_skill_root_outside_workdir, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/tool_read_allows_skill_root_symlink",
     test_tool_read_allows_skill_root_symlink, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/tool_read_allows_permitted_absolute_outside_path",
     test_tool_read_allows_permitted_absolute_outside_path, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/tool_read_permission_does_not_allow_symlink_escape",
     test_tool_read_permission_does_not_allow_symlink_escape, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/tool_read_pages_lines", test_tool_read_pages_lines, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/tool_read_self_pages_large_file",
     test_tool_read_self_pages_large_file, NULL, NULL, MUNIT_TEST_OPTION_NONE,
     NULL},
    {NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL}};

MunitSuite file_plugin_suite = {"/file_plugin", tests, NULL, 1,
                                MUNIT_SUITE_OPTION_NONE};
