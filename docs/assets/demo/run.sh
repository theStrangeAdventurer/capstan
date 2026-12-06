#!/bin/sh
# Launches Capstan in an isolated HOME for demo recordings.
# No provider key: replies come from a scripted fixture plugin, so the recording
# is offline and deterministic. Env: CAPSTAN_DEMO_REPO (the demo project),
# optional CAPSTAN_DEMO_SCENARIO (transcript | links), CAPSTAN_DEMO_CONFIG.
# Nothing personal is read; the home lives under ignored tmp/ for diagnostics.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
: "${CAPSTAN_DEMO_REPO:?set CAPSTAN_DEMO_REPO to the demo project}"
scenario="${CAPSTAN_DEMO_SCENARIO:-transcript}"

mkdir -p "$root/tmp"
home=$(mktemp -d "$root/tmp/demo.XXXXXX")
mkdir -p "$home/.config/capstan/plugins" "$home/.local/state"
if [ -n "${CAPSTAN_DEMO_CONFIG:-}" ]; then
  cp "$CAPSTAN_DEMO_CONFIG" "$home/.config/capstan/config.lua"
fi

cat > "$home/.config/capstan/config.lua" <<'CFG'
return { provider = "fixture", providers = { fixture = { model = "fixture", context_limit = 8192, models = {{ id = "fixture", context_limit = 8192 }} } } }
CFG
cat > "$home/.config/capstan/plugins/demo_fixture.lua" <<LUA
-- Scripted replies for the demo recording; the transcript, the image path and the
-- links are the texts the video shows. No network, no provider key.
local repo = "${CAPSTAN_DEMO_REPO}"
_G.should_auto_compact = function() return false end
_G.agent_entry = function(messages)
  local input = messages[#messages].content
  if input:find("chart", 1, true) then
    agent.append("Here is the chart from the last run:\n", 'agent')
    agent.append(repo .. "/chart-640.png\n", 'agent')
  elseif input:find("spec", 1, true) or input:find("link", 1, true) then
    agent.append("The rule lives in docs/links.md, the docs page is https://github.com/theStrangeAdventurer/capstan\\n", 'agent')
  else
    agent.append("DEMO: unknown prompt", 'agent')
  end
  agent.finish_run()
end
return { id = "demo_fixture", name = "Demo fixture" }
LUA

cd "$CAPSTAN_DEMO_REPO"
exec env -i HOME="$home" PATH="/usr/bin:/bin" TERM="${TERM:-xterm-256color}" \
  CAPSTAN_WORKDIR="$CAPSTAN_DEMO_REPO" \
  LANG=en_US.UTF-8 XDG_CONFIG_HOME="$home/.config" XDG_STATE_HOME="$home/.local/state" \
  CAPSTAN_TERMINAL_IMAGES="${CAPSTAN_TERMINAL_IMAGES:-on}" \
  "$root/build/capstan"
