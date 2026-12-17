#!/usr/bin/env bash
# malformed messages don't kill the server: each case sends them between initialize and shutdown, and
# shutdown must still be answered. Unhandleable requests get a JSON-RPC error with the right code.

set -u

cd "$(dirname "$0")/../.."

BIN="${BIN:-./build/gem}"
if [ ! -x "$BIN" ]; then
  echo "smoke_malformed: $BIN not found; run 'make build' first" >&2
  exit 1
fi

make_frame() {
  local body="$1"
  printf 'Content-Length: %d\r\n\r\n%s' "${#body}" "$body"
}

INIT='{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"processId":null,"rootUri":null,"capabilities":{}}}'
INITED='{"jsonrpc":"2.0","method":"initialized","params":{}}'
OPEN='{"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///tmp/m.gem","languageId":"gem","version":1,"text":"let x = 1\nx."}}}'
SHUT='{"jsonrpc":"2.0","id":9,"method":"shutdown","params":null}'

fails=0
# check <name> <expected substring in output or ""> <bad message>...
check() {
  local name=$1 want=$2
  shift 2
  local out
  out=$(
    {
      make_frame "$INIT"
      make_frame "$INITED"
      for m in "$@"; do make_frame "$m"; done
      make_frame "$SHUT"
    } | "$BIN" lsp 2>/dev/null
  )
  if [[ "$out" != *'"id":9,"result":null'* ]]; then
    echo "FAIL: $name: the server didn't answer the shutdown"
    fails=$((fails + 1))
  elif [ -n "$want" ] && [[ "$out" != *"$want"* ]]; then
    echo "FAIL: $name: no $want in the output"
    fails=$((fails + 1))
  fi
}

check "invalid JSON" '"code":-32700' 'null}'
check "a body that isn't an object" '"code":-32600' '42'
check "an id without a method" '"id":3,"error":{"code":-32600' '{"jsonrpc":"2.0","id":3}'
check "definition with params null" '"id":4,"error":{"code":-32603' '{"jsonrpc":"2.0","id":4,"method":"textDocument/definition","params":null}'
check "completion without a character" '"id":5,"error":{"code":-32603' "$OPEN" '{"jsonrpc":"2.0","id":5,"method":"textDocument/completion","params":{"textDocument":{"uri":"file:///tmp/m.gem"},"position":{"line":0}}}'
check "didClose without a document" "" '{"jsonrpc":"2.0","method":"textDocument/didClose","params":{}}'
check "didChange without changes" "" "$OPEN" '{"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":"file:///tmp/m.gem","version":2}}}'
check "a document ending in x." '"method":"textDocument/publishDiagnostics"' "$OPEN"

# check_raw <name> <expected substring> <bytes>: a broken frame is answered, and the frame after it is read
check_raw() {
  local name=$1 want=$2 raw=$3
  local out
  out=$({ make_frame "$INIT"; printf '%s' "$raw"; make_frame "$SHUT"; } | "$BIN" lsp 2>/dev/null)
  if [[ "$out" != *"$want"* ]]; then
    echo "FAIL: $name: no $want in the output"
    fails=$((fails + 1))
  elif [[ "$out" != *'"id":9,"result":null'* ]]; then
    echo "FAIL: $name: the server didn't answer the shutdown"
    fails=$((fails + 1))
  fi
}

FOO='{"jsonrpc":"2.0","id":7,"method":"foo","params":{}}'
CRLF=$'\r\n'
check_raw "a lowercase header name" '"id":7,"error":{"code":-32601' "content-length: ${#FOO}$CRLF$CRLF$FOO"
check_raw "no Content-Length" '"code":-32700' "Content-Type: x$CRLF$CRLF$FOO"
check_raw "a Content-Length that isn't a number" '"code":-32700' "Content-Length: abc$CRLF$CRLF$FOO"
check_raw "a Content-Length over the string limit" '"code":-32700' "Content-Length: 99999999999$CRLF$CRLF$FOO"
check_raw "a Content-Length short of the body" '"code":-32700' "Content-Length: 10$CRLF$CRLF$FOO"

# after shutdown every request but exit errors, initialize included
out=$(
  {
    make_frame "$INIT"
    make_frame "$INITED"
    make_frame "$SHUT"
    make_frame '{"jsonrpc":"2.0","id":10,"method":"initialize","params":{"processId":null,"rootUri":null,"capabilities":{}}}'
  } | "$BIN" lsp 2>/dev/null
)
if [[ "$out" != *'"id":10,"error":{"code":-32600'* ]]; then
  echo "FAIL: initialize after shutdown: no -32600 error"
  fails=$((fails + 1))
fi

if [ "$fails" -ne 0 ]; then
  exit 1
fi
echo "ok: lsp malformed-message smoke test"
