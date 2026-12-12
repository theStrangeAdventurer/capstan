#include "munit.h"
#include "process_manager.h"
#include "shell_process.h"
#include <sys/time.h>

static long long now_ms(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (long long)tv.tv_sec * 1000LL + (long long)tv.tv_usec / 1000LL;
}

static MunitResult test_timeout_kills_pipeline_process_group(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  ShellProcessResult result;
  long long started = now_ms();
  munit_assert_true(shell_process_run("sleep 30 | cat", "/tmp", 1, 1024,
                                      1024, NULL, &result));
  long long elapsed = now_ms() - started;
  munit_assert_true(result.timed_out);
  munit_assert_int((int)elapsed, <, 4000);
  shell_process_result_free(&result);
  return MUNIT_OK;
}

static void request_stop_after_pumps(void) {
  static int pumps;
  if (++pumps == 3) process_manager_request_stop();
}

/* Esc must end a stuck child instead of waiting for the timeout. */
static MunitResult test_stop_request_cancels_running_command(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  process_manager_clear_stop_request();
  ShellProcessResult result;
  long long started = now_ms();
  munit_assert_true(shell_process_run("sleep 30 | cat", "/tmp", 30, 1024, 1024,
                                      request_stop_after_pumps, &result));
  long long elapsed = now_ms() - started;
  munit_assert_true(result.cancelled);
  munit_assert_false(result.timed_out);
  munit_assert_int((int)elapsed, <, 5000);
  shell_process_result_free(&result);
  process_manager_clear_stop_request();
  return MUNIT_OK;
}

static MunitResult test_foreground_stop_spares_detached_command(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  ShellProcessResult result;
  process_manager_set_task("detached-test");
  process_manager_request_stop();
  int ok = shell_process_run("printf 'a\\000b'", "/tmp", 2, 1024, 1024,
                             NULL, &result);
  process_manager_clear_stop_request();
  process_manager_set_task(NULL);
  munit_assert_true(ok);
  munit_assert_false(result.cancelled);
  munit_assert_int(result.exit_code, ==, 0);
  munit_assert_size(result.stdout_size, ==, 3);
  munit_assert_memory_equal(3, result.stdout_text, "a\0b");
  shell_process_result_free(&result);
  return MUNIT_OK;
}

static MunitResult test_argv_does_not_invoke_shell(
    const MunitParameter params[], void *data) {
  (void)params;
  (void)data;
  char *argv[] = {"printf", "%s", "$(echo injected)", NULL};
  ShellProcessResult result;
  munit_assert_true(shell_process_run_argv(argv, "/tmp", 2, 1024, 1024,
                                           NULL, &result));
  munit_assert_int(result.exit_code, ==, 0);
  munit_assert_string_equal(result.stdout_text, "$(echo injected)");
  shell_process_result_free(&result);
  return MUNIT_OK;
}

static MunitResult test_capture_truncation(const MunitParameter params[], void *data) {
  (void)params; (void)data;
  ShellProcessResult result;
  munit_assert_true(shell_process_run("printf 12345678901234567890", "/tmp", 2,
                                      8, 8, NULL, &result));
  munit_assert_true(result.truncated);
  munit_assert_int(result.exit_code, ==, 0);
  shell_process_result_free(&result);
  return MUNIT_OK;
}

static MunitTest tests[] = {
    {"/capture_truncation", test_capture_truncation, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/timeout_kills_pipeline_process_group",
     test_timeout_kills_pipeline_process_group, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/argv_does_not_invoke_shell", test_argv_does_not_invoke_shell, NULL,
     NULL, MUNIT_TEST_OPTION_NONE, NULL},
    {"/foreground_stop_spares_detached_command",
     test_foreground_stop_spares_detached_command, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {"/stop_request_cancels_running_command",
     test_stop_request_cancels_running_command, NULL, NULL,
     MUNIT_TEST_OPTION_NONE, NULL},
    {NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL}};

MunitSuite shell_process_suite = {"/shell_process", tests, NULL, 1,
                                  MUNIT_SUITE_OPTION_NONE};
