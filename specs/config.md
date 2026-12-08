# Config

Capstan loads an optional unified Lua config from:

```text
~/.config/capstan/config.lua
```

The file must return a table. Missing config is normal and startup continues
with built-in defaults.

A commented, copyable starter configuration is maintained at
[`examples/config.lua`](../examples/config.lua). It uses environment variables
for credentials, leaves optional MCP integration disabled, and includes explicit
`.env` deny rules that remain effective with `--yolo`. Users should replace its
example workspace path before enabling unattended access.

## Shape

```lua
return {
  provider = "openrouter",
  providers = {
    openrouter = {
      model = "minimax/minimax-m3",
      default_reasoning_efforts = { "low", "medium", "high" },
    },
  },
  workspace = {
    markers = { ".git" },
  },
  tasks = {
    expanded_by_default = true,
  },
  vcs = {
    default = "git",
    adapters = {},
  },
  permissions = {
    { tool = "file_read", pattern = "/repo *", allow = true },
  },
  capabilities = {
    self_improvement = false,
  },
  agent = {
    profile = "implement",
    profile_models = {
      plan = { provider = "openrouter", model = "strong/planner" },
      implement = { provider = "openrouter", model = "strong/coder" },
    },
    reasoning_effort = "medium",
    max_turns = 80,
    max_duration_sec = 2700,
    stream_timeout_sec = 300,
    max_stream_retries = 1,
    max_tokens = 32000,
    max_tool_calls = 0,
    max_same_tool_call = 0,
    max_same_shell_command = 0,
    completion_review = false,
    auto_compact_percent = 80,
  },
  subagents = {
    max_concurrent = 3,
    max_concurrent_cap = 8,
    max_tasks = 8,
    max_attempts = 3,
    max_turns = 6,
    max_turns_cap = 200,
    max_result_bytes = 16384,
  },
  tool_output = {
    max_bytes = 50 * 1024,
    max_lines = 2000,
  },
  finder = {
    ignore_files = { ".gitignore", ".ignore" },
    ignore_patterns = { "vendor/**", "build/**", "*.o" },
  },
  redaction = {
    names = { "tenant-id" },
    name_patterns = { "^x%-internal%-" },
    value_patterns = { "org_[%w%-]+" },
  },
  hooks = {
    before_request = function(ctx)
      ctx.request.temperature = 0.2
      return ctx
    end,
  },
}
```

## Behavior

- `provider` and `providers` configure the `agent/` Lua runtime.
- `providers.<name>.routing` is copied into the chat-completions request's
  `provider` object before request hooks. The built-in OpenRouter provider defaults
  to `{ sort = "throughput" }`, prioritizing token generation speed over price.
  This can select a more expensive upstream; it is not a guarantee of latency
  or quality. Set `routing = false` to restore OpenRouter's automatic routing,
  or replace the whole table, for example
  `routing = { only = {"provider-slug"}, allow_fallbacks = false }` to pin an
  upstream. No implicit throughput preference is merged into explicit tables.
  Other providers omit this object unless configured. Root agents, children,
  retries and isolated benchmark runs share the same request policy. Invalid
  non-table values omit routing; upstream routing failures surface as API errors,
  without silently relaxing constraints. See [OpenRouter performance](openrouter-performance.md).
- Context capacity is resolved centrally in `agent/models.lua`: a positive
  `providers.<name>.models[].context_limit` for the selected model wins over
  provider-level `context_limit`, then API catalog metadata is a fallback only.
  Configured model entries also accept `context_length` (including the legacy
  `top_provider.context_length`); explicit `context_limit` wins over both.
  Explicit provider limits are retained separately from resolved capacity so
  model/profile switches and per-run model copies do not lose configuration.
  Unknown capacity remains zero. This policy serves usage display and automatic
  compaction in the shared runtime. Regression tests: `test/test_context_limits.lua`.
- `CAPSTAN_PROVIDER`, `CAPSTAN_MODEL`, and `CAPSTAN_CONTEXT_LIMIT` override the
  active provider selection, its model, and context limit. Provider-native API
  key variables such as `DEEPSEEK_API_KEY` and `OPENROUTER_API_KEY` override
  configured credentials.
- `workspace.markers` replaces the default `{ ".git" }` marker list used to
  infer the nearest workspace root.
- `vcs.default` selects the default adapter; `vcs.adapters` declares additional
  read-only argv-based adapters. See [VCS tool](vcs-tool.md).
- `tasks.expanded_by_default` defaults to `true`; set `false` to initially show
  only the task summary. Manual expand/collapse choices persist per session and
  override this default, without changing model context. See [Tasks](tasks.md).
- `permissions` entries define editable permission defaults. Runtime prompt
  choices are persisted separately in state and load after config permissions.
- `capabilities` contains explicit feature gates. Missing `subagents` is treated
  as enabled; high-risk capabilities such as `self_improvement` remain disabled
  when missing.
- `finder.ignore_files` lists workspace-root ignore files to read in addition
  to the default `.gitignore`.
- `finder.ignore_patterns` adds gitignore-like patterns directly.
- `redaction` extends secret masking in Lua-visible shell output, tool results,
  and runtime logs. Built-in masking for common credentials remains enabled;
  config entries only add project-specific rules.
- `tool_output.max_bytes` and `tool_output.max_lines` also bound redacted shell
  output in conversation history and runtime logs. They bound each tool result
  inserted into provider continuation history. Defaults are 50 KiB and 2,000
  lines. The visible truncation marker includes the original byte count and
  directs the model toward a narrower query or paged read.
- `hooks` registers [agent hook](hooks.md) functions during runtime startup.
- `capabilities.self_improvement = true` explicitly enables the built-in
  [self-improvement skill](self-improvement.md). It is disabled by default.
- `capabilities.subagents = false` hides the model tool described in
  [Subagents](subagents.md). It is enabled by default when the field is omitted.
- `agent.max_turns`, `max_duration_sec`, `stream_timeout_sec`,
  `max_stream_retries`, `max_tool_calls`,
  `max_same_tool_call`, and `max_same_shell_command` limit runaway agent/tool
  loops. Missing values fall back to the built-in defaults.
  `agent.max_turns` (built-in default `80`) governs interactive runs; headless
  `capstan run` and ACP sessions override it with a 200-turn budget unless
  `--max-turns` is passed.
  Zero disables `max_tool_calls` and both repeated-call guards; all three
  default to zero.
  `stream_timeout_sec` bounds one streaming model request (zero disables this
  per-request limit); `max_stream_retries` retries a transient transport or
  server failure only before it has emitted text, so a stalled transport cannot
  leave an agent run waiting indefinitely or duplicate a visible answer. Their
  defaults are 300 seconds and one retry.
- `agent.max_tokens` sets the `max_tokens` field in every chat-completions
  request body. The default is `32000`; `0` omits the field entirely, deferring
  to the provider's default (often unlimited). Unlike OpenAI's `max_completion_tokens`,
  this applies to all tokens including reasoning. Values above the active model's
  context limit are clamped silently by the provider.
  Resolution order (first match wins): `providers.<name>.max_tokens_by_model["model/id"]` →
  `providers.<name>.max_tokens` → `agent.max_tokens` → `32000`.
  `0` at any level skips the field for that request, overriding all lower
  priorities. The resolved integer is sent raw; neither the runtime nor provider
  configuration mutate each other.
- `agent.completion_review` enables the independent [completion gate](completion-review.md),
  triggered only by an explicit `request_completion` `review` status, never by
  ordinary `ready` completion. It defaults to `false`; `true` enables defaults.
  A table enables review unless `enabled = false`: `{ enabled = true,
  max_fix_cycles = 2, max_duration_sec = 900 }`. Omitted `reviewer.max_turns`
  inherits the effective orchestrator `max_turns` (including run overrides), not
  public subagent limits. Omitted `max_requests` is
  `reviewer.max_turns * (max_fix_cycles + 1) + parent.max_turns`.
  Explicit request and reviewer turn limits retain priority.
  Run options override agent config, then profile settings; values are selected,
  not merged. Fix cycles must be integers in 0–30 (zero still reviews, but does
  not repair); duration must be positive and finite, and request/turn limits
  positive integers. Unknown fields and invalid values fail explicitly.
  Subagents do not recursively review. Enabled review with
  `capabilities.subagents = false` is a configuration error. Successful tests
  never suppress review. The deadline includes queueing, review and repairs;
  the request budget includes reviewer/repair requests and retries.
- `agent.auto_compact_percent` controls automatic conversation compaction in
  TUI, CLI and ACP. Before each root model request, including tool continuations,
  Capstan compares the estimate and the latest measured usage with the threshold.
  The interactive submission gate also estimates the
  complete next prompt, including the system/profile instructions, current
  history, new user text, and available tool schemas. At or above the threshold
  it compacts the existing history first and keeps the new submission in the
  normal FIFO. The default is `80`; `0` disables automatic compacting. Values
  above `100` are treated as `100`. Auto-compact is skipped when the active
  model's context limit is unknown.
- `agent.profile` sets the default workflow profile. Built-ins are `implement`
  and `plan`; user profiles from `~/.config/capstan/profiles/*.lua`
  are also accepted. Profiles may append system instructions, set a default
  reasoning effort, and restrict model tools. Shift-Tab cycles every configured
  profile; `/implement` and `/plan` remain built-in aliases.
  `capstan run --profile ...` selects any profile for one headless run. Unknown names
  fail before a provider request. When omitted, the profile marked `default`
  is used (`implement` in the built-in set).
- `agent.system_prompt_append` accepts a string or ordered array of strings and
  appends them after the base/project/skill prompt and before profile-specific
  instructions. Existing `system_prompt.txt` still replaces the base prompt.
- `agent.profiles` contains inline patches keyed by profile name. It is useful
  for small prompt additions; separate profile files are preferred for complete
  definitions. For example, a full read-only review profile belongs in
  `~/.config/capstan/profiles/review.lua`; see the copyable example in
  [Agent Profiles](agent-profiles.md#user-profiles).
- `agent.profile_models` can set default provider/model pairs per workflow
  profile. A profile model is used for normal agent runs when that profile is
  active, without changing the global primary model. Compaction and session
  titles use the same effective active model, including interactive launch
  overrides. Legacy `weak_model` fields are ignored.
- `agent.reasoning_effort` sets the default effort policy for agent runs.
  Accepted values are `none`, `minimal`, `low`, `medium`, `high`, `xhigh`, and
  `max`. Run options such as `capstan run --reasoning-effort low` override this
  for one process. Explicit reasoning effort takes precedence over profile
  defaults.
- `agent.preserve_reasoning` defaults to `true`. When enabled, Capstan returns
  provider-native `reasoning_details` with assistant tool calls, falling back
  to plaintext `reasoning` only when structured details are absent. Set it to
  `false`, or use `capstan run --no-preserve-reasoning`, to omit that context.
  Disabling it is diagnostic: providers that require signed, encrypted, or
  plaintext reasoning continuity may reject the next request or repeat work.
- Provider entries may set `reasoning = { ... }`, `reasoning_effort`,
  `reasoning_max_tokens`, or `reasoning_exclude`; these normally form the
  OpenAI-compatible `reasoning` request object. `reasoning_effort_field` moves
  the effort to a provider-specific top-level field such as direct DeepSeek's
  `reasoning_effort`. The run-level effort override takes precedence over
  provider defaults.
- `reasoning_efforts[model_id]` declares the ordered effort choices for a known
  model. For model APIs that expose
  `supported_parameters`, the provider's
  `default_reasoning_efforts` supplies the ordered choices after reasoning
  support is detected. These fields drive the mandatory second `/models`
  selection step; they are capability metadata, not prompt instructions.
- A direct chat-completions provider that requires plaintext history under
  `reasoning_content` may set `reasoning_history_field = "reasoning_content"`;
  other providers default to `reasoning` when no structured details are
  returned.
- `subagents.max_concurrent`, `max_concurrent_cap`, `max_tasks`,
  `max_attempts`, `max_turns`, `max_turns_cap`, and `max_result_bytes` limit
  delegated internal runs. `max_turns` is the default per-task turn budget when
  a subagent task omits its own value; explicit task budgets are respected only
  up to `max_turns_cap`. Likewise, an explicit batch concurrency is limited by
  `max_concurrent_cap`. `max_attempts` limits retry attempts for transient child
  transport failures, including the initial attempt. `max_result_bytes` bounds each successful child result
  before it is inserted into the parent model context; failed child output is
  discarded and only a short single-line error is retained.
- `redaction.names` is a case-insensitive list of field or header names whose
  values should be masked.
- `redaction.name_patterns` is a list of Lua patterns matched against the
  lowercased field or header name.
- `redaction.value_patterns` is a list of Lua patterns replaced anywhere in
  text with `[REDACTED]`.

## Native OpenTelemetry

`observability` configures the optional native OTLP/HTTP protobuf exporter for
traces and span lifecycle logs, shared by CLI, TUI and ACP. It does not export
metrics or existing free-form runtime logs. See [Observability](observability.md)
for lifecycle, privacy, fixed queue/retry limits and explicit diagnostics pulls.

```lua
observability = {
  enabled = false, -- OTLP only; OTEL environment settings alone do not enable it
  file_exporter = true, -- Independent local lifecycle JSONL; boolean, default true
  endpoint = "http://localhost:4318", -- Base URL; use HTTPS for remote collectors
  protocol = "http/protobuf",       -- Only supported protocol
  traces_exporter = "otlp",         -- "otlp" or "none"
  logs_exporter = "otlp",           -- "otlp" or "none"; lifecycle logs only
  service_name = "capstan",
  include_session_name = false,    -- Explicit opt-in for redacted session titles
  include_tool_details = false,    -- Explicit opt-in for bounded command/target attributes
  -- service_version defaults to the compiled app version ("local" fallback).
  headers = {},                    -- String map, not an array of HTTP lines
  resource_attributes = {},        -- Explicit export data; avoid sensitive values
}
```

Configuration is read once after config/redaction initialization. Only boolean
`enabled = true` enables OTLP. The independent boolean `file_exporter` defaults
to `true` and writes canonical lifecycle records through the existing local log
configuration; it is not a path or a replacement for `--trace-file`.
`OTEL_SDK_DISABLED=true` (case-insensitive) suppresses both sinks, but retains
native identity. `false`, empty or other values do not enable OTLP. Both OTLP
signal exporters set to `none` also leave network export disabled. Invalid active
transport settings disable network export and increment `configuration_errors`,
without affecting agent exit status, local lifecycle output or native identity,
or printing values to stderr. Unsupported gRPC/JSON protocols and exporter lists
are not accepted. Disabled signals skip their transport settings.

Normal runtime states receive trace/span/run context even offline or with both
sinks disabled. Strict isolated-state denial remains the default: isolated states
receive no contexts, exports or diagnostics. Local and OTLP sinks consume the
same bounded, filtered/redacted encoded records, not separate content policies.

### Environment precedence

Empty environment variables are treated as unset. For each signal (`TRACES` or
`LOGS`), endpoint, protocol and headers use this order, selecting one value,
not merging maps:

1. `OTEL_EXPORTER_OTLP_TRACES_ENDPOINT`, `_PROTOCOL`, `_HEADERS` (or `LOGS`).
2. `OTEL_EXPORTER_OTLP_ENDPOINT`, `_PROTOCOL`, `_HEADERS`.
3. Config `traces_endpoint`, `traces_protocol`, `traces_headers` (or `logs_*`).
4. Config `endpoint`, `protocol`, `headers`.
5. Defaults above (empty headers).

In particular, generic environment settings outrank signal-specific config.
Generic endpoints are base URLs: `/v1/traces` or `/v1/logs` is appended after
removing trailing slashes and before any query. Signal-specific endpoints are
full URLs used unchanged. URLs must be HTTP(S), with no userinfo, fragments,
whitespace or non-ASCII bytes, and fit in 2,047 bytes including the signal path.
HTTP is supported for a local Collector; HTTPS is strongly recommended remotely.
TLS peer/host verification is always enabled; redirects are disabled.

`OTEL_TRACES_EXPORTER` / `OTEL_LOGS_EXPORTER` override config
`traces_exporter` / `logs_exporter` respectively. `OTEL_RESOURCE_ATTRIBUTES`
replaces config `resource_attributes`. Within the selected resource map,
`service.name` overrides config `service_name`, but `OTEL_SERVICE_NAME` wins
above both; `service.version` overrides config `service_version`. Defaults are
`capstan` and the compiled version. No other SDK environment controls (for
example sampling, metric export or configurable batch limits) are implemented.

Headers and resource attributes accept Lua string-to-string maps or
comma-separated percent-encoded `key=value` lists; environment values use the
latter. For example, `headers = { ["x-tenant"] = "example" }` is a map.
A signal-specific map replaces the generic map even when empty. Lists decode
`%XX` (use `%2C` for a comma); `+` is literal. Duplicate list keys use the last
value; header names are case-insensitive. Keep credentials outside committed
config, e.g. in `OTEL_EXPORTER_OTLP_HEADERS`; transport headers are not exported
attributes or diagnostics.

Each selected map/list allows at most 64 distinct pairs and 16 KiB of key/value
bytes; keys are at most 128 bytes. Header values are printable ASCII up to
2,048 bytes; invalid header names/control bytes and transport-owned headers
(`content-type`, `content-length`, `transfer-encoding`, `host`, `connection`,
`expect`, `trailer`, `te`) are rejected. The exporter supplies
`Content-Type: application/x-protobuf`. Resource keys are printable non-space
ASCII and resource values are strings up to 128 bytes; the same pair budget
also includes the mandatory service name/version. Resource strings pass through
the canonical redactor before export. Arbitrary resource keys are allowed only
as explicit operator configuration; runtime span attributes use a fixed allowlist.

See [`examples/otel-collector.yaml`](../examples/otel-collector.yaml) for a
loopback-only receiver with batch processing and debug output, plus an optional
HTTPS backend. Set `observability.enabled = true` and use
`endpoint = "http://127.0.0.1:4318"` with that example.

## Compatibility

Existing `system_prompt.txt` remains supported.
`~/.config/capstan/providers.lua` is not loaded; provider settings belong in
the `provider` and `providers` sections of this unified config. `config.lua` is
the shared configuration entry point for editable defaults, not a replacement
for persisted [runtime state](runtime-state.md).
