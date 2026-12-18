#!/usr/bin/env bash
# didOpen, didChange and didClose sequences: what a completion after them sees, and which uri errors go to

set -u

cd "$(dirname "$0")/../.."

BIN="${BIN:-./build/gem}"
if [ ! -x "$BIN" ]; then
  echo "smoke_sync: $BIN not found; run 'make build' first" >&2
  exit 1
fi

make_frame() {
  local body="$1"
  printf 'Content-Length: %d\r\n\r\n%s' "${#body}" "$body"
}

note() { printf '{"jsonrpc":"2.0","method":"textDocument/%s","params":%s}' "$1" "$2"; }
did_open() { note didOpen '{"textDocument":{"uri":"'"$1"'","languageId":"gem","version":1,"text":"'"$2"'"}}'; }
did_close() { note didClose '{"textDocument":{"uri":"'"$1"'"}}'; }
did_change() { note didChange '{"textDocument":{"uri":"'"$1"'","version":2},"contentChanges":['"$2"']}'; }
complete() {
  printf '{"jsonrpc":"2.0","id":5,"method":"textDocument/completion","params":{"textDocument":{"uri":"%s"},"position":{"line":0,"character":0}}}' "$1"
}

INIT='{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"processId":null,"rootUri":null,"capabilities":{}}}'
INITED='{"jsonrpc":"2.0","method":"initialized","params":{}}'
SHUT='{"jsonrpc":"2.0","id":9,"method":"shutdown","params":null}'

fails=0
# check <name> <wanted substring> <unwanted substring or ""> <message>...
check() {
  local name=$1 want=$2 unwanted=$3
  shift 3
  local out
  out=$(for m in "$INIT" "$INITED" "$@" "$SHUT"; do make_frame "$m"; done | "$BIN" lsp 2>/dev/null)
  if [[ "$out" != *"$want"* ]]; then
    echo "FAIL: $name: no $want in the output"
    fails=$((fails + 1))
  elif [ -n "$unwanted" ] && [[ "$out" == *"$unwanted"* ]]; then
    echo "FAIL: $name: $unwanted in the output"
    fails=$((fails + 1))
  fi
}

F=file:///tmp/sync.gem
U=untitled:Untitled-1

check "reopen right after a close" '"label":"second"' '"label":"first"' \
  "$(did_open $F 'let first = 1')" "$(did_close $F)" "$(did_open $F 'let second = 2')" "$(complete $F)"
check "completion in a closed document" '"id":5,"result":{"isIncomplete":false,"items":[]}' "" \
  "$(did_open $F 'let first = 1')" "$(did_close $F)" "$(complete $F)"
check "the last of several changes" '"label":"third"' '"label":"second"' \
  "$(did_open $F 'let first = 1')" "$(did_change $F '{"text":"let second = 2"},{"text":"let third = 3"}')" "$(complete $F)"
check "errors of an unsaved buffer" '"uri":"'$U'","diagnostics":[{' "file://untitled" \
  "$(did_open $U 'let y = ')"
check "definition in an unsaved buffer" '"id":6,"result":{"uri":"'$U'"' "" \
  "$(did_open $U 'let y = 1\nprint(y)')" \
  '{"jsonrpc":"2.0","id":6,"method":"textDocument/definition","params":{"textDocument":{"uri":"'$U'"},"position":{"line":1,"character":6}}}'

if [ "$fails" -ne 0 ]; then
  exit 1
fi
echo "ok: lsp sync smoke test"
