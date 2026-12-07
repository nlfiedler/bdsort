#!/usr/bin/env bash
#
# Benchmark bdsort against sort(1) on generated data sets.
#
# usage: bash bench/bench.sh [BUILD_DIR]
#
# Settings, from the environment:
#   SIZE      bytes of data per data set (default 256M; K, M, G suffixes)
#   TYPES     data sets to run (default: all of gendata's)
#   MEMORY    memory limit for both programs (default 1G)
#   THREADS   threads for both programs (default 1): bdsort -j, and
#             --parallel for GNU sort
#   DATA_DIR  where generated data is kept between runs (default
#             BUILD_DIR/bench-data); files are reused if present
#   BDSORT_OPTS  extra options for bdsort
#   SORT_OPTS    extra options for sort; with GNU sort the default is
#             --parallel=THREADS
#   KEEP      set to 1 to keep the output files
#
set -euo pipefail

BUILD=${1:-build}
BDSORT=$BUILD/bdsort
GENDATA=$BUILD/gendata
SIZE=${SIZE:-256M}
TYPES=${TYPES:-random genome words unique url records}
MEMORY=${MEMORY:-1G}
THREADS=${THREADS:-1}
DATA_DIR=${DATA_DIR:-$BUILD/bench-data}
BDSORT_OPTS=${BDSORT_OPTS:-}
if [ -z "${SORT_OPTS+set}" ]; then
	SORT_OPTS=""
	if sort --version 2>/dev/null | grep -q GNU; then
		SORT_OPTS="--parallel=$THREADS"
	fi
fi
export LC_ALL=C

mkdir -p "$DATA_DIR"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/bdsort-bench.XXXXXX")
cleanup() { if [ "${KEEP:-0}" != 1 ]; then rm -rf "$WORK"; fi; }
trap cleanup EXIT

# seconds COMMAND...: run COMMAND, print its wall clock time in seconds
seconds() {
	local TIMEFORMAT=%R
	{ time "$@" > /dev/null 2>> "$WORK/stderr.txt"; } 2>&1
}

mib_per_s() {
	awk -v b="$1" -v s="$2" 'BEGIN { if (s > 0) printf "%.1f", b / 1048576 / s; else print "-" }'
}

echo "bdsort $("$BDSORT" --version | awk '{print $2}'), $(uname -sm)"
echo "size $SIZE per data set, memory limit $MEMORY"
echo "bdsort options: -S $MEMORY -j $THREADS $BDSORT_OPTS"
echo "sort options:   -S $MEMORY $SORT_OPTS"
echo
printf '%-8s %12s %10s %10s %10s %10s %10s %7s\n' \
	dataset bytes keys bdsort_s bdsort_MBs sort_s sort_MBs speedup

for type in $TYPES; do
	input=$DATA_DIR/$type-$SIZE.txt
	if [ ! -s "$input" ]; then
		"$GENDATA" "$type" "$SIZE" > "$input"
	fi
	bytes=$(wc -c < "$input" | tr -d ' ')
	keys=$(wc -l < "$input" | tr -d ' ')

	# Read the input once so that both programs start with it cached.
	cat "$input" > /dev/null

	# shellcheck disable=SC2086
	t_bds=$(seconds "$BDSORT" -S "$MEMORY" -j "$THREADS" -T "$WORK" $BDSORT_OPTS -o "$WORK/$type.bdsort" "$input")
	# shellcheck disable=SC2086
	t_sort=$(seconds sort -S "$MEMORY" -T "$WORK" $SORT_OPTS -o "$WORK/$type.sort" "$input")

	if ! cmp -s "$WORK/$type.bdsort" "$WORK/$type.sort"; then
		echo "$type: bdsort and sort outputs differ!" >&2
		exit 1
	fi
	rm -f "$WORK/$type.bdsort" "$WORK/$type.sort"

	speedup=$(awk -v a="$t_bds" -v b="$t_sort" 'BEGIN { if (a > 0) printf "%.2fx", b / a; else print "-" }')
	printf '%-8s %12s %10s %10s %10s %10s %10s %7s\n' "$type" "$bytes" "$keys" \
		"$t_bds" "$(mib_per_s "$bytes" "$t_bds")" \
		"$t_sort" "$(mib_per_s "$bytes" "$t_sort")" "$speedup"
done
