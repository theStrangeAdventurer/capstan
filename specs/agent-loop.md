# Agent Loop

This spec defines the agent cycle contract: how user input becomes LLM requests,
how model tool calls are executed, and where responsibility is split between C
and Lua.

## Layer Ownership

Capstan intentionally keeps mechanics in C and agent policy in Lua.

C owns runtime mechanics:

- terminal lifecycle, ncurses rendering, input, popups, and message storage;
- command dispatch and pending slash-command results;
- libcurl multi integration exposed as Lua `http` helpers;
- embedded asset loading and Lua module preload;
- persisted permission rule loading/saving and permit popup rendering;
- filesystem-heavy features such as recursive finder scans.

Lua owns agent policy:

- provider config merge, model selection, request body construction, and model
  listing;
- OpenAI-compatible SSE semantics and provider-specific chunk parsing;
- model tool schema collection, tool-call orchestration, and tool result
  messages;
- runtime logging decisions and approximate token accounting;
- plugin behavior and future hook filters around the agent pipeline.

The bridge globals are deliberately small: `agent`, `http`, `permit`, `popup`,
and `capstan`. C should not grow provider-specific branches unless the behavior
is pure mechanics. Lua should not take over terminal state, message ownership,
curl handle lifecycle, or persisted permission storage.

## Agent Runtime Modules

| Module | Responsibility |
|--------|----------------|
| `agent/runtime.lua` | Top-level `_G.agent_entry`, request loop, recursive continuation. |
| `agent/provider_config.lua` | Built-in providers plus `capstan.config` and environment overrides. |
| `agent/models.lua` | `capstan.models`, provider `/models` fetch, model normalization, context limit lookup. |
| `agent/state.lua` | Small persisted runtime preferences such as selected models. |
| `agent/stream.lua` | SSE buffering, chunk parsing, text/reasoning/tool-call accumulation. |
| `agent/tools.lua` | Tool schema collection, permission bridge, plugin tool execution, tool result messages. |
| `agent/tokens.lua` | Approximate token accounting for UI usage display. |
| `agent/logging.lua` | Compact runtime logging helpers. |
| `agent/ui.lua` | Canonical adapter for UI-only agent-message appends. |
| `agent/hooks.lua` | Pipeline hook registry and config/plugin hook installation. |

## Streaming token display

`agent/stream.lua` owns a provider-first, request-local display policy shared by
all providers and custom SSE parsers. Request start and text/reasoning/tool deltas
do not overwrite the last displayed usage. The UI waits for actual provider
counters, even when they arrive only at the end (e.g. Responses `response.completed`).
The existing native/session usage remains visible across requests and restarts;
there is no separate Lua calibration cache or extrapolation from older requests.
Before the first result, no token count is shown if none has been restored.

Any valid input, output or total counter selects measured mode for that request,
including measured zero. Partial snapshots merge valid fields. Missing components
can be derived from provider totals, or remain zero if unavailable; they are never
filled with local token estimates. A new input/output counter without a new total
invalidates the earlier total. Invalid counters do not erase valid measurements.
The displayed total uses the provider total when available, otherwise the sum of
provider components. Missing cached/reasoning details remain absent in telemetry.

Only successful nonempty responses that finish without any valid usage counters
fall back to local estimates. Text, reasoning and tool names/arguments are counted
once at completion, independently of SSE chunk boundaries. Estimates never appear
as measured telemetry. Empty retries, failed transfers, suppressed child streams
and background reviews do not overwrite the foreground count with estimates.
A provider that omits usage for one request can therefore use the fallback on
that request; capability is not guessed from the absence of early stream usage.

The indicator is the latest request's context footprint, not accumulated billing.
Input already contains retained earlier answers; do not add prior request inputs
again. The display may remain still throughout generation and update at the end.
Compaction or changed request contents can legitimately reduce measured usage.
Provider completion usage may include internal reasoning, so even reported usage
is not a precise count of the history retained for the next turn. Input estimation
for automatic compaction and request diagnostics remains a separate planning use;
it does not overwrite the usage indicator.

`agent.set_usage` saturates finite oversized UI/session counters at `INT_MAX` and
maps negative/non-finite values to zero before conversion. Provider telemetry is
unchanged. Percent arithmetic and formatting stay 64-bit. Legacy saved records
without a total fall back to their input/output sum. Counts in thousands retain
one decimal place. Without a capacity the UI shows input and output separately.

Regression coverage: `test/test_runtime_timeline.lua` (late usage, resumed display,
partial/zero/invalid counters, failures, no-usage fallback and consecutive turns),
`test/test_usage.c`, and `test/test_agent.c`.

## Sequence

```mermaid
sequenceDiagram
    participant User
    participant C as C mechanics
    participant Lua as Lua agent runtime
    participant API as LLM API

    User->>C: Enter text or slash command
    C->>C: dispatch_submit()
    alt slash command with history
        C->>Lua: plugin handler(ctx)
        Lua-->>C: ui_result, llm_result
        C->>C: pending_add(llm_result)
    else control slash command
        C->>Lua: plugin handler(ctx)
        Lua-->>C: ui_result
        C->>C: show transient feedback
    else plain text or flushed pending context
        C->>C: add_message(USER, text)
        C->>C: add_message(AGENT, "")
        C->>Lua: agent_emit() -> _G.agent_entry(messages)
        Lua->>Lua: build messages and collect tools
        Lua->>API: http.post_stream(request, callback)
        API-->>Lua: SSE chunks
        Lua->>C: agent.append(text, "agent")
        API-->>Lua: done with optional tool_calls
        alt tool calls
            Lua->>Lua: decode args and permit.check()
            Lua->>Lua: plugin tool handler(ctx)
            Lua->>Lua: append tool result message
            Lua->>API: next http.post_stream()
        else final answer
            Lua->>Lua: stop recursion
        end
    end
```

## Message Flow Contract

After ordinary text submission, C always creates the agent placeholder before
calling Lua. While that top-level run remains active, later ordinary
submissions are held in the bounded FIFO described in
[Queued input](queued-input.md); they do not create another placeholder or call
Lua concurrently. When the run's `on_done` callback clears the active state,
the main loop adds the queued items as separate consecutive user messages,
creates one placeholder, and dispatches one batch run. Completion review is an
exception: TUI yields the foreground slot while the immutable reviewer runs, so
new input can dispatch immediately. The old review cannot resume repairs or clear
the foreground state after newer input; see [completion review](completion-review.md).

```text
add_message(text, MSG_USER)
add_message("", MSG_AGENT)
agent_emit(L)
```

`agent_emit()` filters empty messages before passing history to Lua, so the empty
agent placeholder is not sent to the model. The placeholder still exists in C
message storage, which lets `agent.append(chunk, "agent")` fill the visible
assistant response during streaming. The TUI adapter reports top-level run
completion through `agent.finish_run()`; queued dispatch happens later from the
main event loop to avoid re-entering Lua from an HTTP callback.

Slash commands are direct user intent. By default a command handler returns UI
text and LLM text; the LLM text is stored as pending context and flushed into
the next user message. Commands may set `plugin.history = false` to become
control commands: their UI result is shown to the user, but nothing is added to
pending context and the agent is not emitted. Manual slash commands do not pass
through model-tool permission checks.

## Lua Agent Cycle

`agent_emit()` calls `_G.agent_entry(messages)`, installed by
`agent/runtime.lua` during startup. `_G.agent_entry` is now the TUI adapter over
the reusable `capstan.agent.run(opts, callbacks)` runtime entry point used by
both TUI and headless CLI mode.

The runtime:

1. Resolves the active provider and status-line model.
2. Builds `messages` from `system_prompt` plus C-provided history.
3. Collects model tools from loaded plugins via `agent/tools.lua`.
4. Builds an OpenAI-compatible request body.
5. Sends `http.post_stream()` with a Lua stream callback.
6. Appends text chunks to the current agent placeholder.
7. If the final stream result contains tool calls, executes tools and recurses
   with appended `{role="tool"}` messages.
8. When [completion review](completion-review.md) is enabled (default false),
   `request_completion` with `review` starts a background snapshot reviewer.
   The model uses `review` only when the user explicitly asks to review a
   result or changes; `ready` finishes the turn without review. Plain terminal
   prose is conversation and never starts review, even after tools. During
   repairs it stops with blocked/unconfirmed acceptance instead of bypassing
   re-review. Explicit `question` and `blocked` finish without review; blocked
   is not success. Successful validation does not bypass the gate. Findings
   resume the parent for bounded repairs and re-review; incomplete review
   fails closed.

Headless `capstan run` builds the same message shape and calls
`capstan.agent.run` directly, with callbacks that buffer final stdout instead of
appending to the TUI message list.

The embedded system prompt treats coding runs as implementation-first,
contract-first work. Before editing, the agent derives a private acceptance
checklist from explicit requirements, project instructions, and affected
interfaces. The checklist includes preservation and negative constraints,
exact semantics, user-visible behavior, and meaningful API success/error
values. The agent inspects neighboring patterns, declared dependencies, and
actual project test commands before introducing a library or validation
harness, then makes the smallest correct edit within scope.

Validation should use the highest-signal available check;
overlapping searches or generated-output inspections must not be used to
re-prove a property already covered by a successful check. Additional checks
must cover a distinct requirement, follow a new edit, or investigate a concrete
failure. After a successful primary build or test, at most one static generated-
output inspection may cover remaining facts; an inconclusive inspection must
lead to source inspection, direct behavioral validation, or an explicit
unverified report rather than command variants against the same artifact.
Build, typecheck, and lint results count only as evidence for the properties
they directly cover, not as proof of runtime behavior, accessibility, exact
configuration semantics, or negative constraints. Dependencies and manifests
must not be changed solely to construct an ad-hoc validation harness.

For user-visible progress, the model gives one short intent line before a
non-trivial tool batch or phase change. Text accompanying tool calls is shown
immediately, including after workspace mutations; a no-tool draft streams like
ordinary assistant text. Explicit review scope is never streamed as a draft —
the verdict arrives separately. Tool status blocks also use
deterministic phase labels such as `Reading`, `Editing`, and `Validating` when
the model emits no annotation. Their muted gray italic styling remains lighter
than fully dimmed secondary UI text and continues across internal
blank lines in multiline commands and results, ending only at the generated
`— done`, `— error`, `— denied`, or `— skipped` status. Diff additions and
removals use muted green-gray and red-gray text on the terminal's default
background instead of saturated full-line backgrounds. Every visible tool block
starts after one blank line so it remains visually separate from the preceding
agent commentary.

A successful provider response with neither text nor tool calls is not a valid
terminal result. The runtime adds one synthetic continuation asking the model
to either take the next necessary action or finalize concisely. A second empty
terminal response fails the run visibly instead of leaving an empty assistant
placeholder. The retry policy is owned by the common agent loop and therefore
applies consistently across providers and TUI/headless entry points.

The base prompt favors a fast operational loop: batch-read the target
implementation and nearest relevant test or caller, decide privately, edit,
run the narrowest meaningful check, and stop after it succeeds. A pre-change
check is reserved for reproducing a reported failure or establishing a
necessary baseline. The implement profile rejects separate planning responses,
rereading unchanged files, overlapping checks, and temporary harnesses unless
a distinct requested behavior remains uncovered. Independent calls belong in
one model response and use batch-capable tools when available; a scoped
discovery phase should normally consume one model round. Benchmark mode keeps
this embedded policy but excludes machine- and project-specific prompt additions
so evals do not inherit unrelated skills, `AGENTS.md`, prompt overrides, or
config/plugin hooks.

Reasoning effort is an explicit run/config policy. `agent.reasoning_effort` and
`capstan run --reasoning-effort` accept the common provider vocabulary
`none|minimal|low|medium|high|xhigh|max`. This is a model/request control, not
an agent workflow mode. The runtime uses the provider's configured wire field:
OpenRouter keeps `reasoning.effort`, while direct DeepSeek uses top-level
`reasoning_effort`. It does not add extra system prompt text for the setting.
Provider configs can also define `reasoning`, `reasoning_effort_field`,
`reasoning_max_tokens`, and `reasoning_exclude` for gateway-specific controls.

Tool progress and runtime status lines are appended through the canonical
`agent/ui.lua` adapter to the visible message only; they are excluded from
`raw_text` and therefore from later model history. The
assistant's streamed prose remains in both representations, while tool calls and
results continue through the structured request messages.

Reasoning continuity is enabled by default for tool continuations. The stream
adapter preserves `reasoning_details` in provider order, merges streaming
fragments that share a reasoning-block `index`, and attaches the completed
sequence to the assistant tool-call message. Fragment text/data is concatenated
and later metadata such as an Anthropic signature completes the same block;
plaintext `reasoning` is used only when structured details are absent. Direct
DeepSeek chat requests adapt that
fallback to `reasoning_content`; Responses-style providers own their native
reasoning-item continuation in their provider adapter. These fields remain
model-only history and are not rendered as assistant text.
`agent.preserve_reasoning = false` or `--no-preserve-reasoning` disables the
behavior.

Responses adapters running with `store=false` must request encrypted reasoning
content, preserve completed reasoning items as structured `reasoning_details`,
and replay those items before the associated function calls. Provider terminal
events such as `response.failed`, `response.incomplete`, and `error` are hard
stream failures, not empty model responses. An adapter reports them as
`provider_error` chunks so the agent loop surfaces the provider message without
running the empty-terminal finalization retry.

For non-2xx streaming responses, the transport error body is never copied
wholesale into model-visible history. The stream layer extracts a structured
error code/message, or a bounded plain-text fallback, and applies normal
redaction and truncation. Streaming response headers are retained long enough
to surface safe request identifiers such as `x-request-id` or `cf-ray`. If the
provider sends an empty error body, the user-facing error states that fact and
includes the available request identifier instead of displaying only
`HTTP 400`.

Before JSON encoding, the runtime replaces malformed UTF-8 bytes in all request
string values with U+FFFD and logs the replacement count. This is a final
provider-boundary safeguard for old persisted sessions and plugin/tool output;
invalid local bytes must not turn into an opaque provider validation error.

Profiles are workflow policy. `agent.profile`, `capstan run --profile`, and the
TUI slash commands `/implement` and `/plan` select the built-in profiles.
Profiles can append system prompt guidance, choose a default reasoning effort,
and filter model tools. `plan` is read-only for model-initiated tools: it keeps
inspection tools such as `file_read`, `fetch`, and `logs`, and removes write,
shell, and subagent tools.

The loop is recursive through a continuation function: every tool round produces
a new HTTP request with the expanded message history. Esc cancellation can stop
active curl streams, but it cannot interrupt synchronous Lua work inside tool
processing until control returns to the main loop.

Tool results sent back to the model are bounded by the canonical tool layer.
The defaults are 50 KiB and 2,000 lines per result, matching the practical
limits used by the reference OpenCode workflow. A truncated result contains its
original byte count and tells the model to use a narrower query or paged read.
The limits apply across providers and can be changed with top-level
`tool_output.max_bytes` and `tool_output.max_lines`.

Agent runs also carry an automatic guard to catch runaway loops before the next
tool executes. In interactive runs the guard stops after 80 turns or 2700
seconds by default; headless `capstan run` and ACP sessions use a 200-turn
budget instead (see [CLI run mode](cli-run.md)). Total
tool-call and repeated-call limits are disabled by default because legitimate
coding workflows often need many or repeated reads, edits, and validations.
They can be enabled with `agent.max_tool_calls`, `agent.max_same_tool_call`, and
`agent.max_same_shell_command`. When the guard trips, the runtime
appends a visible `[stopped: ...]` marker, logs `tool_guard`, calls the run error
callback, and finishes the run with `ok = false`. The guard runs before
permission checks and before tool execution.

Each streaming model request is separately bounded to 300 seconds by default.
If a transient transport or server failure occurs before producing text, the
runtime retries it once; a stream that has already produced visible text is
never retried automatically. This transport policy is independent of benchmark
mode and prevents provider heartbeats or stalled streams from bypassing the
agent-loop guard indefinitely. Retries are immediate; the `retry` operation
span measures retry dispatch bookkeeping, not a wait or backoff. No artificial
delay is added for telemetry. Cancellation prevents the next attempt.

Immediate policy denials and user prompt denials mark the owning tool span
failed with `error.category = permission`. Allowed calls remain unclassified;
prompt exceptions retain `exception` rather than becoming permission denials.
The standalone runtime timeline tests cover these categories, immediate retry
timing, and parallel subagent ownership/cancellation.

The overall `max_duration_sec` guard counts active agent time. It pauses only
while the blocking permission prompt is waiting for a user decision and resumes
immediately after allow or deny. Provider waits, tool execution, ordinary
popups, and all other agent work continue to count toward the limit. The guard
is owned by `agent/runtime.lua`; the tool permission path only signals pause and
resume around `permit.prompt`, including when the prompt raises an error.

When the paths of several independent files are already known, the base system
prompt directs the model to batch them through `file_read.paths`. Sequential
reads remain appropriate when one result determines which file to inspect next.

Shell inspection of build artifacts and coverage reports follows the ordinary
permission checks and general run limits. There is no separate inspection
quota or command-text heuristic that skips these calls. Tests cover successive
artifact inspections with default config and an ignored legacy inspection limit.

Synchronous tool work runs on the UI thread. Any blocking C helper used by a
tool must periodically yield through the TUI pump so the screen can repaint and
safe navigation keys can be handled. It must not recursively call `http_poll()`
from inside stream callback/tool execution paths.

The canonical tool dispatcher owns the bottom-line activity indicator. It sets
a phase immediately before every top-level tool handler and clears it after the
handler returns, including contained plugin failures. Built-ins use specific
labels such as `Reading`, `Editing`, `Fetching`, `Validating`, `Running command`,
and `Delegating`; extension and MCP tools use `Using <tool name>`. Nested runs
created with `update_status=false` must not replace the orchestrator's activity.
The TUI renders its existing animated indicator while either HTTP is active or
a tool activity is set, and appends elapsed time to explicit activities. A
blocking tool still has to pump the TUI for the animation and elapsed time to
advance.

## Tool Contract

Plugins may expose a model tool by returning `plugin.tool`:

```lua
plugin.tool = {
  name = "fetch",
  description = "Fetch an HTTP or HTTPS URL and return the response body.",
  parameters = { type = "object", properties = { url = { type = "string" } } },
  permission = "fetch",
}
```

`agent/tools.lua` converts these tables to OpenAI function-tool schemas. When
the model calls a permissioned tool, Lua decodes JSON arguments, derives a
permission target, checks `permit`, calls the matching plugin handler with
`ctx.tool_args`, and adds a tool result message back into the recursive
conversation.

Plugin model tools may return an expected failure through `ctx:error(ui, llm?)`.
The runtime sends the supplied model result as the tool message but records and
renders the call as failed. Existing `ctx:replace(ui, llm?)` handlers remain
successful by default.

Tool handler errors are contained inside the Lua runtime. A failing handler must
produce a `{role="tool"}` diagnostic result with plugin id, source, arguments,
and traceback; log the failure; and mark the visible tool row with a compact
error reason instead of throwing through the stream callback.

Tool arguments must be a JSON object encoded as a string. Malformed arguments
fail before hooks, permission checks or execution. The paired tool result
instructs the model to retry. The assistant call keeps its ID and uses
`{}` as a replay-only placeholder for malformed arguments. Restored
Chat Completions history and outbound requests apply the same check, so a
malformed historical argument string cannot poison the next request. If a
saved Chat Completions call is missing a result, replay inserts an explicit
interruption notice with the matching call ID. The notice leaves completion
unknown and asks the model to verify state before repeating a mutation.
This also applies when replaying history for compaction.

Before decoding tool arguments, the runtime strips known provider-leaked tool
markup such as Minimax/OpenRouter sentinel fragments from the raw JSON argument
string and from decoded string values. This normalization is intentionally scoped
to tool-call arguments so ordinary assistant text is not rewritten.

If a Minimax-family model emits a tool call as ordinary assistant text instead
of structured `tool_calls`, the runtime treats it as a provider/model protocol
error. It does not try to infer or execute the textual call. Minimax text chunks
are buffered until stream completion so leaked pseudo-tool payloads such as
`old_text`/`new_text` file edits are not appended to the visible conversation
before the final protocol decision. On violation, the runtime appends a compact
provider error, logs `minimax_text_tool_call_protocol_error`, and finishes the
run with `ok = false`.

Long-running built-in tools should log start/finish timing in the runtime log.
The shell tool is the reference case: it waits for subprocess output with a
short poll interval, pumps the TUI between waits, and uses non-blocking
`waitpid()` so post-permission execution does not freeze the interface.

Permission policy is shared: Lua chooses the tool name and target for the check;
C owns rule storage, matching, saving, and the prompt UI.

The built-in `subagents` tool is not a plugin file. It is collected by
`agent/tools.lua` unless `capabilities.subagents = false`. It starts multiple
internal `capstan.agent.run` executions, hides `subagents` from nested tool
lists, and returns one structured JSON tool result to the orchestrator.
`subagents` itself does not use a permission target; its availability and scale
are controlled by `capabilities.subagents` and the `subagents.max_*` limits.
The orchestrator can pass shared `instructions` into a subagent call; the
runtime prepends those instructions to every child prompt. This is intended for
any delegated workflow where the parent has already selected the policy or tool
family: the parent passes concrete instructions down and narrows each child
`tools` list instead of letting children inherit every available tool.

## Extension Points

The primary extension model is Lua plugins:

- slash commands through `plugin.command` and `plugin.handler(ctx)`;
- autocomplete through `plugin.autocomplete`;
- model tools through `plugin.tool`.

User plugins are live files under `~/.config/capstan/plugins/*.lua`; the running
process polls this directory and hot-reloads new, changed, and deleted plugin
files.

Future hook support must extend the pipeline without replacing the whole agent
loop. The intended hook points are message preparation, tool list preparation,
request construction, stream chunks, tool-call preparation, and tool results.
Full `_G.agent_entry` replacement is not the default extension mechanism.

Hooks are agent policy and belong in Lua. Per-stream-chunk hooks are hot-path and
must be opt-in with a cheap no-hook fast path.

## Performance Constraints

- SSE parsing stays in Lua because provider semantics are policy, not mechanics.
- Raw SSE logging remains opt-in via `CAPSTAN_LOG_LEVEL=trace` because stream payloads
  can be large and sensitive.
- Per-chunk work must stay bounded. Token accounting should avoid rescanning the
  full accumulated answer on every chunk.
- Hook dispatch must skip allocation-heavy work when no hooks are registered for
  a stage.
- Recursive tool continuation is acceptable for the current agent loop, but long
  synchronous plugin work still blocks UI cancellation until it returns.

## Test Notes

- C-only behavior such as dispatch decisions, popup logic, finder, and permission
  matching belongs in `make test`.
- Lua runtime behavior that touches providers, tools, hooks, or HTTP helpers
  belongs in `make test-http-lua` with mocked Lua globals where possible.
- Embedded runtime loading is verified by `make test-build` because it exercises
  generated assets and `package.preload`.

Structured tool history is retained across user turns through `agent.history`,
independently of transcript presentation (see [Sessions](sessions.md)). Provider
usage therefore describes a request that still contains prior tool evidence.
VCS results are paged as valid JSON (see [VCS tool](vcs-tool.md)); an incomplete
page must not be treated as the full scope of a code review.
