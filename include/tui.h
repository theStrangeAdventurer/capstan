#ifndef TUI_H
#define TUI_H

#include <stddef.h>
#include "cli_args.h"
#include <signal.h>
struct MessageImage;

/* Set only by the TUI signal handler; main and modal loops share shutdown. */
extern volatile sig_atomic_t g_tui_exit_signal;

#define TUI_KEY_PASTE_BEGIN 0x2000
#define TUI_KEY_TASKS_COLLAPSE 0x2001
#define TUI_KEY_TASKS_EXPAND   0x2002
#define TUI_KEY_TASKS_PREV     0x2003
#define TUI_KEY_TASKS_NEXT     0x2004
#define TUI_KEY_SHIFT_ENTER    0x2005
#define TUI_KEY_CTRL_U     0x15
#define TUI_KEY_CTRL_V     0x16
#define TUI_KEY_CTRL_W     0x17
#define INPUT_WIN_HEIGHT   4
#define INPUT_CONTENT_LINES 2
#define MARGIN              1
#define MSG_PAD_H           1
#define MAX_BADGE_LABEL     64

typedef struct {
  char label[MAX_BADGE_LABEL];
  char *ui_result;
  char *raw_result;
  size_t shell_output_start;
  struct MessageImage *images;
  size_t image_count;
} BufferedPluginResult;

typedef struct {
  BufferedPluginResult *items;
  int size;
  int capacity;
} BufferedPluginResults;

extern BufferedPluginResults g_buffered_results;

void init_tui(void);
void tui_set_resume_options(const CliOptions *options);
void render_all(void);
int tui_tasks_height(void);
int tui_session_height(void);
int tui_handle_session_mouse(int y, int x, unsigned long buttons);
int tui_handle_tasks_key(int ch);
int tui_handle_tasks_mouse(int y, int x, unsigned long buttons);
int tui_handle_shell_mouse(int y, int x, int activate);
/* Copies the clicked image band; 1 when the click belonged to an image. */
int tui_handle_image_mouse(int y, int x, int activate);
/* Opens the clicked link span; 1 when the click belonged to a link. */
int tui_handle_link_mouse(int y, int x, int modifier);
void tui_paste_clipboard_image(void);
int tui_handle_input_shortcut(int ch);
int tui_handle_reasoning_shortcut(int ch);
int tui_focus_input_at_point(int rows, int cols, int y, int x);
void tui_pump_blocking(void);
/* Registered by main so a key read inside the pump can still stop the run. */
void tui_set_interrupt_handler(void (*handler)(void));
int tui_handle_process_input(int ch);
int tui_submit_process_command(void);
int tui_handle_paste(int ch);
void buffer_plugin_result(const char *label, char *ui_result, char *raw_result,
                          size_t shell_output_start, struct MessageImage *images,
                          size_t image_count);
void buffered_results_clear(void);

/* ncurses re-enables only terminfo XM (mode 1000) after any endwin cycle;
   drag tracking (1002) must be re-asserted by the application. */
void tui_enable_mouse_drag(void);

/* Caller owns returned key and must wipe it before freeing. NULL on cancel/failure. */
char *tui_secret_prompt(const char *title, const char *message);

const char *tui_permit_prompt(const char *tool, const char *target);
const char *tui_choice_prompt(const char *title, const char *message,
                              const char *const *choices, int count);

#endif
