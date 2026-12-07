#!/bin/sh
#
# End-to-end tests of the bdsort command against LC_ALL=C sort.
#
# usage: sh tests/cli_test.sh BUILD_DIR
#

BUILD=${1:-build}
BDSORT=$BUILD/bdsort
GENDATA=$BUILD/gendata
LC_ALL=C
export LC_ALL

WORK=$(mktemp -d "${TMPDIR:-/tmp}/bdsort-test.XXXXXX") || exit 1
trap 'rm -rf "$WORK"' EXIT INT TERM

failures=0
count=0

pass() { count=$((count + 1)); echo "ok   $1"; }
fail() { count=$((count + 1)); failures=$((failures + 1)); echo "FAIL $1"; }

# same NAME FILE1 FILE2: pass if the files are identical
same() {
	if cmp -s "$2" "$3"; then pass "$1"; else fail "$1"; fi
}

# Every data set, with default settings on one and four threads, and with
# tiny memory and blocks so that buckets spill to temporary files.
for type in random genome words unique url records; do
	"$GENDATA" $type 3M 7 > "$WORK/$type.txt"
	sort "$WORK/$type.txt" > "$WORK/$type.want"
	"$BDSORT" -j 1 "$WORK/$type.txt" > "$WORK/$type.got"
	same "$type" "$WORK/$type.want" "$WORK/$type.got"
	"$BDSORT" -j 4 "$WORK/$type.txt" > "$WORK/$type.got"
	same "$type with 4 threads" "$WORK/$type.want" "$WORK/$type.got"
	mkdir "$WORK/tmp-$type"
	"$BDSORT" -j 3 -S 1M --block 64K -k 255 -T "$WORK/tmp-$type" -o "$WORK/$type.got2" \
		"$WORK/$type.txt"
	same "$type with temporary files" "$WORK/$type.want" "$WORK/$type.got2"
	if [ -z "$(ls -A "$WORK/tmp-$type")" ]; then
		pass "$type leaves no temporary files"
	else
		fail "$type leaves no temporary files"
	fi
done

# Few open files allowed: threads share them, and buckets that cannot have
# one stay in memory.  (Skipped where the shell cannot lower the limit.)
if (ulimit -n 96) 2>/dev/null; then
	(ulimit -n 96; "$BDSORT" -j 3 -S 1M --block 64K -k 255 -T "$WORK/tmp-random" \
		"$WORK/random.txt" > "$WORK/files.got")
	same "few open files" "$WORK/random.want" "$WORK/files.got"
fi

# Standard input, and several inputs including "-".
"$BDSORT" < "$WORK/words.txt" > "$WORK/stdin.got"
same "standard input" "$WORK/words.want" "$WORK/stdin.got"

printf 'm\nz\nx' > "$WORK/a.txt"
printf 'y\na\n' > "$WORK/b.txt"
printf 'a\nm\nx\ny\nz\n' > "$WORK/ab.want"
printf 'y\na\n' | "$BDSORT" "$WORK/a.txt" - > "$WORK/ab.got"
same "several inputs" "$WORK/ab.want" "$WORK/ab.got"

# Output over an input.
cp "$WORK/random.txt" "$WORK/inplace.txt"
"$BDSORT" -o "$WORK/inplace.txt" "$WORK/inplace.txt"
same "output file may be an input" "$WORK/random.want" "$WORK/inplace.txt"

# Statistics go to standard error and leave the output alone.
"$BDSORT" -v -o "$WORK/verbose.got" "$WORK/url.txt" 2> "$WORK/verbose.err"
same "verbose output" "$WORK/url.want" "$WORK/verbose.got"
if grep -q '^keys' "$WORK/verbose.err" && ! grep -q LEAKED "$WORK/verbose.err"; then
	pass "verbose statistics"
else
	fail "verbose statistics"
fi

# Errors.
# expect_status NAME STATUS COMMAND...: pass if COMMAND exits with STATUS
expect_status() {
	name=$1
	want=$2
	shift 2
	"$@" > /dev/null 2> "$WORK/err.txt"
	got=$?
	if [ "$got" -eq "$want" ]; then pass "$name"; else fail "$name (status $got)"; fi
}
expect_status "missing input file" 2 "$BDSORT" "$WORK/does-not-exist"
expect_status "unknown option" 2 "$BDSORT" --no-such-option
expect_status "invalid size" 2 "$BDSORT" -S lots
expect_status "invalid threads" 2 "$BDSORT" -j 0
printf 'ok\n%0300d\n' 0 > "$WORK/long.txt"
expect_status "line too long" 2 "$BDSORT" -k 100 "$WORK/long.txt"
if grep -q "line 2 is longer" "$WORK/err.txt"; then
	pass "line too long message"
else
	fail "line too long message"
fi
expect_status "help" 0 "$BDSORT" --help
expect_status "version" 0 "$BDSORT" --version

echo "$count tests, $failures failures"
[ "$failures" -eq 0 ]
