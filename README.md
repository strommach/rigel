# Rigel (`rig`)

A zero-dependency, blazingly fast, portable **C99** grep library and lightweight CLI utility designed to be effortless to embed, wrap, bind via FFI, or hack around.

## Highlights

- **Zero dependencies, strict ISO C99**: Core engine (`rigel.h` + 3 small `.c` files) uses only the C99 standard library — drop it directly into any C/C++ project or compile as a shared library for Python, Rust, Go, Zig, Node, or LuaJIT.
- **SIMD-accelerated literal & prefiltered regex search**:
  - Case-sensitive and non-alphabetic case-insensitive literals scan via rare-byte `memchr()` (leveraging hardware NEON/AVX2 SIMD in libc) + Boyer-Moore-Horspool fallback.
  - Linear-time **Thompson/PikeVM NFA** regex engine (`O(N * M)`, immune to catastrophic backtracking) with automatic pure-literal downgrade and required-substring prefiltering.
  - Whole-buffer `mmap` fast-path with automatic 64 KiB streaming fallback for pipes, stdin, and virtual files.
- **Tiny footprint & hackable architecture**: ~69 KB standalone `rig` binary, ~37 KB static library (`librigel.a`), clean separation between core engine, OS filesystem layer, and thin CLI wrapper.
- **Thread-safe matchers**: Compiled `rigel_matcher_t` objects are immutable and safe to share across threads with zero heap allocations in the hot loop.

## Quick Start

### Build

```sh
make            # builds ./rig and librigel.a
make shared     # builds librigel.dylib (macOS) or librigel.so (Linux)
make test       # runs unit tests (700+ checks) and CLI integration tests
make debug      # builds & runs tests under AddressSanitizer + UBSan
make bench      # runs 32 MiB throughput microbenchmark
```

### CLI Usage (`rig`)

```sh
# Search recursively with line numbers and smart-case
rig -nS "rigel_compile" src/ include/

# Filter by glob (prefix '!' to exclude)
rig -g '*.c' -g '!*test*' "mmap" .

# Regex with only-matching spans (-o) and context (-C)
rig -nC 2 "error_code=[0-9]{3}" app.log
rig -o "\b[a-z_]+_init\b" src/

# Multiple patterns, fixed strings, pipe from stdin
git log --oneline | rig -i -e "feat" -e "fix"
rig -Fw "TODO" src/

# Performance stats
rig --stats "pattern" path/
```

Common flags supported: `-e`, `-F`, `-i`, `-S`, `-w`, `-x`, `-v`, `-n`, `-b`, `-c`, `-l`, `-L`, `-o`, `-q`, `-H`, `-h`, `-m`, `-A`, `-B`, `-C`, `-r`, `-R`, `-g`, `-a`, `-I`, `-s`, `--hidden`, `--max-depth`, `--color`, `--stats`, `-V`, `--help`.

## Regex Syntax

| Feature | Syntax |
| --- | --- |
| Wildcard & escapes | `.`, `\n`, `\r`, `\t`, `\f`, `\v`, `\xHH`, `\\`, `\.`, ... |
| Character classes | `[abc]`, `[a-z0-9_]`, `[^abc]`, `[]a]`, `[-a]` |
| Shorthands | `\d`, `\D`, `\w`, `\W`, `\s`, `\S` (inside and outside `[...]`) |
| Anchors | `^`, `$`, `\b`, `\B` |
| Quantifiers | `*`, `+`, `?`, `{m}`, `{m,}`, `{m,n}` and lazy `*?`, `+?`, `??`, `{m,n}?` |
| Grouping & alt | `(...)`, `(?:...)`, `a\|b\|c` |

## Embedding in C / C++ / FFI

### Drop-in C / C++ (Core Only — Zero OS Dependencies)

Copy `include/rigel.h`, `src/rigel_internal.h`, `src/rigel_literal.c`, `src/rigel_regex.c`, and `src/rigel_core.c` into your project:

```c
#include "rigel.h"
#include <stdio.h>
#include <string.h>

int main(void) {
    rigel_status_t err = RIGEL_OK;
    rigel_matcher_t *m = rigel_compile_cstr("status=[0-9]{3}", RIGEL_FLAG_NONE, &err);

    const char *line = "GET /api status=200 ok";
    rigel_span_t span;
    if (rigel_find_first(m, line, strlen(line), &span)) {
        printf("match: %.*s\n", (int)(span.end - span.start), line + span.start);
    }

    rigel_matcher_free(m);
    return 0;
}
```

See [examples/embed_c.c](examples/embed_c.c) for buffer search, context lines, and `rigel_find_all()`, and [examples/embed_python.py](examples/embed_python.py) for calling `librigel` directly from Python via `ctypes`.

```sh
make examples
python3 examples/embed_python.py
```

## Architecture (Easy to Hack On)

```
include/
  rigel.h            Pure C99 public API (C++ extern "C" & FFI ABI)
  rigel_fs.h         Optional portable filesystem / mmap / glob / walker API
src/
  rigel_internal.h   Internal structs & branch-light ASCII helpers
  rigel_literal.c    Rare-byte memchr SIMD scan + case-folded BMH
  rigel_regex.c      Linear-time PikeVM NFA compiler/VM + prefilter analyzer
  rigel_core.c       Matcher orchestration, whole-buffer fast scan, streaming API
  rigel_fs.c         POSIX & Win32 mmap reader, binary detection, glob, dir walker
  main.c             Thin `rig` CLI wrapper
tests/
  test_core.c        Unit test suite
  test_cli.sh        End-to-end CLI integration tests
  bench.c            32 MiB throughput microbenchmark
examples/
  embed_c.c          Minimal C embedding example
  embed_python.py    Minimal Python ctypes FFI example
```

## Benchmark Snapshot

Measured on Apple Silicon (`make bench`, 32 MiB source-code corpus, 435k lines):

| Workload | Throughput |
| --- | ---: |
| Literal search (no line numbers) | ~14.9 GB/s |
| Literal search (with line numbers) | ~3.5 GB/s |
| Literal case-insensitive (non-alpha rare byte) | ~54.6 GB/s |
| Literal case-insensitive (pure alpha BMH) | ~18.5 GB/s |
| Regex with literal prefilter (`error_code=[0-9]{3} status=OK`) | ~55.4 GB/s |
| Regex alternation + inner prefilter (`(404\|500) status=[A-Z]{2}`) | ~55.3 GB/s |
| Pure NFA regex without prefilter (`[0-9]{3}\|[A-Z]{5}`) | ~143 MB/s |
