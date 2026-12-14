/* libFuzzer entry for tests/fuzz/parser_fuzz.gem (make fuzz-parser). The program's main process calls
 * gem_fuzz_main({run: fuzz_one}), which hands its own argv to LLVMFuzzerRunDriver; libFuzzer calls
 * back with each input, passed to that fn as a string. It all runs on main's coroutine stack, like
 * any extern fn. Link with libclang_rt.fuzzer_no_main (the Gem program has its own main). */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "gem.h"

int LLVMFuzzerRunDriver(int *argc, char ***argv, int (*cb)(const uint8_t *data, size_t size));

/* The fn each input goes to: a top-level Gem fn, so its env is NULL and
   nothing in it lives in the arena. */
static GemVal gem_fuzz_target;

/* A mark taken once, before the first input. After each input it gets the
   reset a loop's back-edge would (gem_arena_reset_region, which runs once
   the reset is due), with no roots: what the inputs allocated, their
   strings included, is freed, and what they left in module slots is kept.
   The C frames between inputs hold no Gem value newer than the mark. */
static GemArenaMark gem_fuzz_mark;

static const uint8_t *gem_fuzz_data;
static size_t gem_fuzz_size;

static int gem_fuzz_input(const uint8_t *data, size_t size) {
    gem_fuzz_data = data;
    gem_fuzz_size = size;
    GemVal src = gem_string_with_len((const char *)data, (int64_t)size);
    gem_fuzz_target.fn(gem_fuzz_target.env, &src, 1);
    gem_arena_reset_region(&gem_fuzz_mark, NULL, 0, NULL, 0);
    return 0;
}

/* An internal error: save the input under -artifact_prefix as internal-<hash> and exit 1. libFuzzer's
   own crash handler can't be relied on to save it from main's coroutine stack. */
static int64_t gem_fuzz_abort(void) {
    const char *prefix = "";
    for (int i = 1; i < gem_stored_argc; i++)
        if (strncmp(gem_stored_argv[i], "-artifact_prefix=", 17) == 0) prefix = gem_stored_argv[i] + 17;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < gem_fuzz_size; i++) h = (h ^ gem_fuzz_data[i]) * 1099511628211ULL;
    char path[4096];
    snprintf(path, sizeof(path), "%sinternal-%016llx", prefix, (unsigned long long)h);
    FILE *f = fopen(path, "wb");
    if (f && fwrite(gem_fuzz_data, 1, gem_fuzz_size, f) == gem_fuzz_size && fclose(f) == 0)
        fprintf(stderr, "parser_fuzz: input saved to %s\n", path);
    else
        fprintf(stderr, "parser_fuzz: could not save the input to %s\n", path);
    fflush(stderr);
    _exit(1);
}

static int64_t gem_fuzz_main(GemVal target) {
    gem_fuzz_target = gem_table_get(target, GEM_STR_LIT("run", 3));
    if (gem_fuzz_target.type != VAL_FN) gem_error("gem_fuzz_main: target.run must be a fn");
    gem_arena_mark(&gem_fuzz_mark);
    int argc = gem_stored_argc;
    char **argv = gem_stored_argv;
    return LLVMFuzzerRunDriver(&argc, &argv, gem_fuzz_input);
}
