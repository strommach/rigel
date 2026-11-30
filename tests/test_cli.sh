#!/bin/sh
# End-to-end CLI integration tests for rig

set -eu

RIG="${1:-./rig}"
TMPDIR_TEST="$(mktemp -d)"
trap 'rm -rf "$TMPDIR_TEST"' EXIT

PASSED=0
FAILED=0

assert_eq() {
    name="$1"
    expected="$2"
    actual="$3"
    if [ "$expected" = "$actual" ]; then
        PASSED=$((PASSED + 1))
    else
        FAILED=$((FAILED + 1))
        printf 'FAIL [%s]\n  expected: [%s]\n  actual:   [%s]\n' "$name" "$expected" "$actual" >&2
    fi
}

# Create test fixture tree
mkdir -p "$TMPDIR_TEST/sub" "$TMPDIR_TEST/.hidden_dir"

cat > "$TMPDIR_TEST/alpha.txt" <<'EOF'
Hello World
foo bar baz
foobar only
error 404: not found
error 500: internal
EOF

cat > "$TMPDIR_TEST/sub/beta.c" <<'EOF'
int main(void) {
    // TODO: optimize
    return 0;
}
EOF

printf 'secret hidden_token\n' > "$TMPDIR_TEST/.hidden_dir/dot.txt"
printf 'abc\0def match_in_bin\n' > "$TMPDIR_TEST/bin.dat"

# 1. Basic stdin search
out="$(printf 'one\ntwo\nthree\n' | "$RIG" 'two')"
assert_eq "stdin basic" "two" "$out"

# 2. Exit code 1 on no match
set +e
printf 'one\ntwo\n' | "$RIG" 'nope' >/dev/null
rc=$?
set -e
assert_eq "exit 1 no match" "1" "$rc"

# 3. Exit code 2 on bad regex
set +e
"$RIG" '[unclosed' "$TMPDIR_TEST/alpha.txt" >/dev/null 2>&1
rc=$?
set -e
assert_eq "exit 2 syntax error" "2" "$rc"

# 4. Line numbers & case-insensitive
out="$("$RIG" -in 'hello' "$TMPDIR_TEST/alpha.txt")"
assert_eq "icase + line num" "1:Hello World" "$out"

# 5. Smart case
out="$("$RIG" -S 'hello' "$TMPDIR_TEST/alpha.txt")"
assert_eq "smart-case lower" "Hello World" "$out"
set +e
"$RIG" -S 'HELLO' "$TMPDIR_TEST/alpha.txt" >/dev/null
rc=$?
set -e
assert_eq "smart-case upper miss" "1" "$rc"

# 6. Word match (-w)
out="$("$RIG" -w 'foo' "$TMPDIR_TEST/alpha.txt")"
assert_eq "word match" "foo bar baz" "$out"

# 7. Whole line match (-x)
out="$("$RIG" -x 'foobar only' "$TMPDIR_TEST/alpha.txt")"
assert_eq "line match" "foobar only" "$out"

# 8. Only matching (-o) with regex
out="$("$RIG" -o '[0-9]{3}' "$TMPDIR_TEST/alpha.txt")"
expected="$(printf '404\n500')"
assert_eq "only-matching regex" "$expected" "$out"

# 9. Count (-c) and invert (-v)
out="$("$RIG" -cv 'error' "$TMPDIR_TEST/alpha.txt")"
assert_eq "count invert" "3" "$out"

# 10. Context (-C 1) and max-count (-m 1)
out="$("$RIG" -n -C 1 -m 1 'error' "$TMPDIR_TEST/alpha.txt")"
expected="$(printf '3-foobar only\n4:error 404: not found\n5-error 500: internal')"
assert_eq "context + max-count" "$expected" "$out"

# 11. Multiple patterns (-e)
out="$("$RIG" -e '^Hello' -e '500' "$TMPDIR_TEST/alpha.txt")"
expected="$(printf 'Hello World\nerror 500: internal')"
assert_eq "multi -e" "$expected" "$out"

# 12. Quiet (-q)
set +e
"$RIG" -q '404' "$TMPDIR_TEST/alpha.txt"
rc=$?
set -e
assert_eq "quiet match exit 0" "0" "$rc"

# 13. Recursive directory search + glob filtering (-g)
out="$("$RIG" -rl 'TODO' "$TMPDIR_TEST")"
assert_eq "recursive -l" "$TMPDIR_TEST/sub/beta.c" "$out"

out="$("$RIG" -rl -g '*.txt' 'error' "$TMPDIR_TEST")"
assert_eq "glob include *.txt" "$TMPDIR_TEST/alpha.txt" "$out"

set +e
"$RIG" -rl -g '!*.txt' 'error' "$TMPDIR_TEST" >/dev/null
rc=$?
set -e
assert_eq "glob exclude !*.txt" "1" "$rc"

# 14. Hidden files skipped by default, found with --hidden
set +e
"$RIG" -r 'hidden_token' "$TMPDIR_TEST" >/dev/null
rc=$?
set -e
assert_eq "hidden skipped default" "1" "$rc"

out="$("$RIG" -rl --hidden 'hidden_token' "$TMPDIR_TEST")"
assert_eq "hidden found with --hidden" "$TMPDIR_TEST/.hidden_dir/dot.txt" "$out"

# 15. Binary file modes (default, -I, -a)
out="$("$RIG" 'match_in_bin' "$TMPDIR_TEST/bin.dat")"
assert_eq "binary default notice" "Binary file $TMPDIR_TEST/bin.dat matches" "$out"

set +e
"$RIG" -I 'match_in_bin' "$TMPDIR_TEST/bin.dat" >/dev/null
rc=$?
set -e
assert_eq "binary -I skip" "1" "$rc"

out="$("$RIG" -a -c 'match_in_bin' "$TMPDIR_TEST/bin.dat")"
assert_eq "binary -a text" "1" "$out"

# 16. Files without match (-L)
out="$("$RIG" -L 'TODO' "$TMPDIR_TEST/alpha.txt" "$TMPDIR_TEST/sub/beta.c")"
assert_eq "files without match -L" "$TMPDIR_TEST/alpha.txt" "$out"

printf 'test_cli: %d passed, %d failed\n' "$PASSED" "$FAILED"
[ "$FAILED" -eq 0 ]
