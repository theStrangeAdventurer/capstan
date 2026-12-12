# Agent Control

Capstan supports lightweight controls for interrupting the current agent output
and clearing conversational context.

## Behavior

- Pressing Esc while the agent is working cancels the turn, whether a response is
  streaming or a tool is executing.
- Cancellation stops future chunks and kills a running tool subprocess immediately:
  the child process group gets SIGTERM and then SIGKILL, so a stuck command ends in
  well under a second instead of at its timeout.
- A cancelled tool reports `[cancelled by user]`; the turn then ends at the next
  runtime boundary instead of continuing to further tool calls.
- Space always keeps its normal input behavior.
- `/new` saves the current conversation and creates a new empty session.
- `/new` clears pending context badges and resets token usage and thinking state.
- `/sessions` lists and restores conversations saved for the active workspace.

## Architecture

`http_cancel_streams()` removes active curl multi handles, unreferences Lua
callbacks, and frees stream resources.

While the agent runs, the main input loop is blocked inside the run, so keys are
read by `tui_pump_blocking()`. Esc there calls `process_manager_request_stop()`,
which any nested wait can observe:

- `shell_process_run()` stops its child with `process_manager_stop()` and marks the
  result cancelled;
- foreground HTTP streams abort from the libcurl progress hook, and synchronous
  foreground HTTP waits remove the active request;
- `agent.runtime.is_cancelled()` reads the same request, so the turn finalizes as
  cancelled at the next boundary rather than reentrantly inside a tool call.
  Detached work keeps its own cancellation state and does not consume Esc.

The request is cleared twice, and both are required:

- `dispatch_submit()` clears it before handling a new prompt, because manual
  plugin commands (`/shell`, `/edit`, ...) never start an agent run;
- `agent_build_and_dispatch()` clears it when a run starts, because queued input
  is launched from `dispatch_tick()` and can bypass the submit path entirely.
  A stop request belongs to the turn that saw Esc, never to the turn starting now.

`/new` and `/sessions` are built-in dispatch commands because they need
direct access to persisted sessions, message storage, pending context storage,
usage state, and active stream cancellation.

## Constraints

- Esc during a blocking MCP call sets the request but does not abort the stdio
  read; that call finishes and the turn ends at the next boundary.
- `Esc` followed by `Backspace` (delete word) is handled by the main loop, so while
  a turn is active Esc stops the turn instead of editing the prompt.
- The queue-after-Esc path is covered by clearing at run start, not by a dedicated
  test: exercising it needs a live model turn, so the PTY test
  `test/test_tui_esc_stop.py` covers the neighbouring invariant instead — the next
  submission after Esc still runs.
- Session switching follows the queued-input policy and is unavailable until the
  active top-level run completes.

## Test Notes

Existing build and smoke tests cover compilation and command registration. The
stream cancel path is primarily verified by the curl-backed build because it
depends on libcurl multi state.
