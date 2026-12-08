# Compact Command

## Behavior

`/compact` summarizes the current conversation into a compact operational
handoff and replaces the visible message history with that summary.

- The command is built into the dispatcher, not loaded as a Lua plugin, because
  it must replace the C-owned message history.
- Empty agent placeholders are not sent to the compact model.
- The compacted result is stored as a synthetic user message whose raw content
  tells the next model to continue from the compacted state.
- The command does not add the literal `/compact` input to history and does not
  run the normal agent turn.
- Compacting counts as an active top-level operation. Ordinary submissions use
  the existing bounded FIFO and are dispatched after successful replacement;
  slash commands remain unavailable until compacting finishes.
- If no conversation exists, Capstan shows a popup and does not call the model.
- Provider errors and empty or whitespace-only summaries preserve the original
  history. Compacting does not invoke `after_agent_turn` hooks.

## Model Selection

Manual and automatic compaction use the effective active model, including
profile selections and interactive launch `--provider`/`--model` and reasoning
overrides. Model selection uses the same runtime resolver as ordinary requests.
Legacy `weak_model` config/state fields are ignored.

Compact requests pass `update_status = false` and `update_usage = false`, so
the summarizer does not overwrite the visible model or usage. A successful
manual/pre-submission compact clears counters belonging to the discarded history;
an in-run compact shows the new estimate until fresh provider usage arrives. The compact run
disables model tools with `tools = {}` and uses `max_turns = 1`.

## Automatic Compaction

Before an ordinary interactive submission, Capstan estimates the next complete
model request using the effective active model's context limit, including
interactive launch overrides (not the underlying global model). The estimate
includes system and profile instructions, existing
history, the pending user text, and the currently available model-tool schemas.
Text uses a script-aware UTF-8 estimate: ASCII keeps the common four-byte
approximation, two-byte code points are charged more heavily, and CJK/emoji
code points count approximately one token each. The configured threshold still
leaves provider-tokenizer and hook expansion headroom; it is not presented as
an exact provider token count.
The estimate is floored by the active session/model's last measured provider
usage, including counters restored from disk. A low local estimate therefore
cannot hide an already full context.

The shared runtime also checks before each root model request, including tool
continuations, CLI and ACP. It uses the previous provider usage plus estimated
new history growth. At the threshold it pauses the parent and makes a tool-free
summary request using the same provider/model. When full history would crowd
the context window, the summarizer receives bounded recent text excerpts with
an explicit omission notice and room for the response. The original history
stays intact until a summary succeeds. On success the runtime retains system
instructions, the summary and the exact latest user request, then resumes with
the original tools and remaining turn budget. Cancellation cancels the summary;
failed/empty summaries stop the run and preserve the original history rather
than sending an oversized continuation. `auto_compact_percent = 0` disables
both gates. Summaries cannot recursively trigger compaction.

In-run compaction preserves the visible transcript. Its structured-history
checkpoint has a local `context_reset` marker so subsequent turns, including
after session reload, discard the pre-summary model history. This marker is
never sent to the provider. Manual `/compact` retains its existing transcript
replacement behavior.

If it reaches `agent.auto_compact_percent` (80 by default), the dispatcher:

1. moves buffered plugin context into the existing history;
2. keeps the new user text in the normal bounded FIFO;
3. compacts the existing history;
4. dispatches the queued text against the compacted handoff.

The queued text is deliberately excluded from the summary so the primary model
still answers the user's exact submission. A failed or canceled compact keeps
the original history and dispatches the queued text against it. The automatic
path runs at most once for a submission; the post-compact dispatch does not
perform another threshold check. Set `agent.auto_compact_percent = 0` to
disable the feature. If the active model's context limit is unknown, Capstan
fails open and sends the normal request without automatic compaction.

## Architecture

C owns the message array, so `src/agent.c` exposes:

- `agent_compact(lua_State *L)` and `agent_auto_compact(lua_State *L)`: build a
  Lua copy of current non-empty messages and call
  `_G.compact_entry(messages, automatic)`.
- `agent.replace_compacted_context(summary)`: Lua callback that clears C
  history and inserts the compacted handoff message.

Lua owns provider policy, so `agent/runtime.lua` builds the compact prompt,
selects the effective active model, runs the normal `capstan.agent.run` path, and calls the
C replacement callback on completion.

## Tests

`make test-http-lua` covers history replacement, busy-state release, provider
errors, whitespace summaries, hook suppression, automatic threshold decisions,
non-ASCII estimates, and effective model selection for profile and interactive
launch overrides (including unknown context limits). `make test-build`
verifies embedded runtime assets still load in the standalone binary.
