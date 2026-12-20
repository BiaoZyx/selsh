#!/bin/sh
# Run yash's POSIX test suite against selsh.
#
# Usage: tests/yash-posix.sh [yash-tests-dir] [file-pattern]
#
# The yash tests live in an external checkout by default. They are GPLv2+ and
# are not copied into this repository.

set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TESTEE=$ROOT/build/selsh
TESTS=${1:-${YASH_TESTS:-/home/xue/Project/other_git/yash/tests}}
PATTERN=${2:-*-p.tst}
TIMEOUT=${TIMEOUT:-120}

if [ ! -x "$TESTEE" ]; then
    echo "yash-posix: $TESTEE not found; run make first" >&2
    exit 2
fi
if [ ! -f "$TESTS/run-test.sh" ]; then
    echo "yash-posix: $TESTS does not look like yash/tests" >&2
    exit 2
fi

total_pass=0
total_fail=0
total_skip=0
failed_files=0

for test_file in "$TESTS"/$PATTERN; do
    [ -f "$test_file" ] || continue
    name=$(basename "$test_file")
    if command -v timeout >/dev/null 2>&1; then
        ( cd "$TESTS" && timeout "$TIMEOUT" sh ./run-test.sh "$TESTEE" "$name" >/dev/null 2>&1 )
    else
        ( cd "$TESTS" && sh ./run-test.sh "$TESTEE" "$name" >/dev/null 2>&1 )
    fi
    result="${test_file%.*}.trs"
    if [ ! -f "$result" ]; then
        printf '%-30s RUN-FAILED\n' "$name"
        failed_files=$((failed_files + 1))
        continue
    fi
    pass=0
    fail=0
    skip=0
    pass=$(grep -c '^%%% OK\[PASSED\]' "$result" 2>/dev/null) || pass=0
    fail=$(grep -c '^%%% NG' "$result" 2>/dev/null) || fail=0
    skip=$(grep -c '^%%% SKIP' "$result" 2>/dev/null) || skip=0
    total_pass=$((total_pass + pass))
    total_fail=$((total_fail + fail))
    total_skip=$((total_skip + skip))
    printf '%-30s pass=%-4d fail=%-4d skip=%-4d\n' "$name" "$pass" "$fail" "$skip"
    if [ "$fail" -gt 0 ]; then
        failed_files=$((failed_files + 1))
        grep '^%%% NG' "$result" | sed 's/^/    /' | head -20
    fi
done

printf '\nTOTAL pass=%d fail=%d skip=%d files-with-failures=%d\n' \
    "$total_pass" "$total_fail" "$total_skip" "$failed_files"
[ "$total_fail" -eq 0 ]
