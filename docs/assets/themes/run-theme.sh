#!/bin/sh
# Isolated HOME + explicit OpenRouter model: recordings never depend on the
# recorder's personal session state or a loaded local profile model.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
mkdir -p "$root/tmp"
home=$(mktemp -d "$root/tmp/themes.XXXXXX")
mkdir -p "$home/.config" "$home/.local/state"
cd "$home"
exec env -i HOME="$home" PATH="/usr/bin:/bin" TERM="${TERM:-xterm-256color}" \
  LANG=en_US.UTF-8 OPENROUTER_API_KEY="${OPENROUTER_API_KEY:?OPENROUTER_API_KEY required}" \
  XDG_CONFIG_HOME="$home/.config" XDG_STATE_HOME="$home/.local/state" \
  "$root/build/capstan" --provider openrouter --model deepseek/deepseek-v4-pro \
  --session-id "$1"