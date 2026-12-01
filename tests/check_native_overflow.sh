#!/usr/bin/env bash
# C code that overflows a process's stack inside a library (here malloc) stops the program with a message
# instead of hanging on the lock the library held.

set -u
cd "$(dirname "$0")/.."

GEM=${GEM:-build/gem}
if [ ! -x "$GEM" ]; then
  echo "FAIL: $GEM not built, run 'make build' first" >&2
  exit 2
fi

dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT

cat > "$dir/dive.h" <<'C'
#include <stdint.h>
#include <stdlib.h>
#include "gem.h"

static void *volatile dive_sink;

/* recurse until the frame is `slack` bytes above the stack floor, then malloc */
__attribute__((noinline)) static int64_t dive(int64_t slack) {
    volatile char pad[32];
    pad[0] = 1;
    char *lo = gem_proc_table[gem_current_pid].stack_lo;
    if ((char *)__builtin_frame_address(0) - lo > slack) return dive(slack) + pad[0];
    dive_sink = malloc(100000);
    return pad[0];
}
C
cat > "$dir/dive.gem" <<'GEM'
extern include "dive.h"
extern fn dive(slack: Int) -> Int

let slack = 4000
while slack > 0
  let p = spawn do
    dive(slack)
  end
  monitor(p)
  receive
  when {tag: "DOWN"} then nil
  end
  slack = slack - 8
end
print("no overflow landed in malloc")
GEM
"$GEM" "$dir/dive.gem" -o "$dir/dive" > /dev/null || { echo "FAIL: dive.gem didn't compile"; exit 1; }

fails=0
out=$(cd "$dir" && perl -e 'alarm 60; exec @ARGV' ./dive 2>&1)
code=$?
if [ "$code" -ne 1 ]; then
  echo "FAIL: exit status $code, expected 1 (142 is the 60 s timeout: a hang)"
  fails=1
fi
if ! printf '%s\n' "$out" | grep -q '^gem: stack overflow in a library called from anonymous fn (process [0-9]*); it may hold a lock the program needs, so the program stops$'; then
  echo "FAIL: no library overflow message; the output ends with:"
  printf '%s\n' "$out" | tail -5
  fails=1
fi

if [ "$fails" -eq 0 ]; then
  echo "native overflow: ok"
else
  exit 1
fi
