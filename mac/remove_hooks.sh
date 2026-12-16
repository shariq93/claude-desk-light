#!/bin/bash
# Removes only the Claude desk light hooks from ~/.claude/settings.json (keeps everything else).
set -e
S=~/.claude/settings.json
cp "$S" "$S.bak-$(date +%Y%m%d-%H%M%S)"
jq '
  if .hooks then
    .hooks |= (with_entries(.value |= map(select(([.hooks[]?.command] | any(test("desk_light_hook"))) | not)))
               | with_entries(select(.value | length > 0)))
    | if (.hooks | length) == 0 then del(.hooks) else . end
  else . end' "$S" > "$S.tmp" && mv "$S.tmp" "$S"
echo "Desk light hooks removed (backup saved next to settings.json)."
