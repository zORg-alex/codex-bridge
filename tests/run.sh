#!/usr/bin/env bash
# Usage: bash tests/run.sh path/to/codex-chats[.exe]   (works in Git Bash on Windows)
# Runs the tool against synthetic fixtures and compares with tests/expected/*.txt.
# Set UPDATE=1 to regenerate expected output. Uses one temp file (deleted on exit).
set -u
BIN=${1:?path to codex-chats binary}
cd "$(dirname "$0")"
H=fixtures/codex
H2=fixtures/codex2
A=11111111-1111-4111-8111-111111111111
fail=0
TMPERR=$(mktemp)
trap 'rm -f "$TMPERR"' EXIT
check() { # name, args...   (runs with --home fixtures/codex)
  local name=$1; shift
  checkraw "$name" --home "$H" "$@"
}
checkraw() { # name, args...   (no implicit --home)
  local name=$1; shift
  # stdout and stderr are captured separately: their interleaving differs between Linux and Windows.
  local out err got
  out=$("$BIN" "$@" 2>"$TMPERR")
  err=$(cat "$TMPERR")
  got=$(printf '%s\n--- stderr ---\n%s' "$out" "$err" | tr -d '\r' | sed -E 's#[\\/]#/#g')
  if [ "${UPDATE:-}" = 1 ]; then mkdir -p expected; printf '%s\n' "$got" > "expected/$name.txt"; return; fi
  if [ "$got" != "$(cat "expected/$name.txt")" ]; then
    echo "FAIL $name"; diff <(printf '%s\n' "$got") "expected/$name.txt" | head -20; fail=1
  else echo "ok   $name"; fi
}
check list        list
check list_all    list --all
check list_proj   list --project shop
check stats       stats $A
check read        read $A
check read_users  read $A --users
check read_comm   read $A --commentary --turns 1
check read_page   read $A --max 60
check read_off    read $A --offset 60 --max 60
check grep        grep "25 active"
check grep_proj   grep draft --project blog
check files       files $A
check handoff_dry handoff $A "Fix the retry bug." --from Tester --callback "cat" --wake link --codex codex-test --dry-run
check handoff_exec handoff $A "Review only." --via exec --read-only --codex codex-test --dry-run
# Several Codex folders: first --home wins duplicate session files, segments from all are joined.
checkraw multi_list    --home "$H" --home "$H2" list
checkraw multi_files   --home "$H" --home "$H2" files $A
checkraw multi_stats   --home "$H" --home "$H2" stats $A
checkraw multi_read    --home "$H" --home "$H2" read $A --users
checkraw multi_grep    --home "$H" --home "$H2" grep shell
checkraw multi_missing --home "$H" --home fixtures/no-such-folder list
CODEX_CHATS_HOMES="$H;$H2" checkraw multi_env list
exit $fail
