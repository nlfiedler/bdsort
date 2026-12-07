# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Overview

bdsort is a C99 benchmark harness around David B. Ring's **burst distribution sort** (bdsQ) for sorting large files of delimiter-terminated string keys. It also contains a burst-merge sort (bmsQ) and a wrapper that times the system `sort` command (gnu) for comparison. The original algorithm code is Ring's (2009); later commits are cleanup (removing hard-coded paths, fixing warnings).

## Build

```sh
make          # builds src/bdsort (top-level Makefile recurses into src/)
make clean
```

Flags are `-std=c99 -Wall -Wextra`. The build currently emits `-Wempty-body` warnings in `bms.c`; these are pre-existing. Every object depends on `bdsort.h`, so header edits rebuild everything. There is no test suite; correctness is checked at runtime (see "Output" below).

## Running

```sh
src/bdsort id=<input_dir> [od=<output_dir>] [opt=value[,value...] ...]
```

- `id` is required. `od` defaults to `<id>.out` and is created if missing.
- Input files are looked up by fixed names in `main.c` (`dst[]` × `ift[]`): `<id>/<dataset>.<dat|srt|rev>`, where datasets are `set1_dictcalls`, then (after an empty-string sentinel that stops the loop) `ran7`, `gen15`, etc. In practice only `set1_dictcalls` runs unless the `""` entry in `dst[]` is removed. `oi=0|1|2` picks the `dat`/`srt`/`rev` suffix.
- `main()` hard-codes the algorithm: only `runSort(set, 2, i)` (bds) is active; gnu (0) and bms (1) calls are commented out.
- Other options are registered with `setArg()` in `main()` and range-clamped by `loadArg()`: e.g. `lo`/`hi`/`sc`/`ls` (input-size series in MB: min, max, count, log-spaced), `nr` (repetitions; median time is reported), `wf=1` (keep the sorted output file), `cs` (cache size), `lk` (max key length / PAD), `xs` (I/O block size), `m0` (memory limit), `ns0`/`ns1` (segments).
- `br()` in `say.c` blocks on `getchar()` after error messages, so a failing run may appear to hang waiting for input.

## Architecture

- **`bdsort.h`** defines *all* globals (not `extern` — they are defined in the header and shared via common symbols), constants, structs, and the timing/memory-accounting macros. Most state (sizes, limits, tallies, file paths) lives in these uppercase globals and is set up in `main()` before sorting.
- **Instrumentation macros** are pervasive: `TADD`/`TGRO`/`TSRT`/`TREA`/... switch the current timing phase (`TMR`); `SMALLOC`/`SCALLOC`/`FREE` track bytes in `MEM`; counters like `NODES`, `VBINS`, `SBINS`, `SINKS`, `FBINS` track trie/bin objects. When allocating or freeing in the sort code, use these macros with matching sizes, otherwise `outlist()` reports false leaks.
- **`bds.c`** — burst distribution sort. Keys are inserted into a byte-indexed trie (`ndp` nodes of `NCHARS` pointers). Leaf "bins" grow through size levels `Z[]` (PAD doubling up to IOSIZE); full bins either *burst* into a new trie node or spill to sinks / temporary files (`bdsNuSBin`, `bdsAddTFile`). Pointer-range checks (`FNODE..LNODE`, `FBIN..LBIN`) distinguish node, bin, and variable-bin pointers stored in the same slot. `bdsSrt` walks the trie and sorts bins with `mkqSort`.
- **`bms.c`** — burst-merge variant: builds sorted runs per segment then merges them (`bmsMergeRuns`).
- **`hsort.c`** — multikey quicksort (`mkqSort`) with insertion sort below `MKQCUT`, plus `gnuDo` (shells out to `sort`).
- **`bfile.c`** — buffered file abstraction (`bfile`) with slack (`sl`) before/after the buffer so partial keys can be carried between reads; `nubfin` detects the key delimiter (`DELIM`) from the end of the input file; `bfsegs` splits input into segments.
- **`say.c`** — tiny stdout printing helpers used for the tabular report.

## Output

`titles()` prints a column header and `outlist()` prints one row per run: key/byte counts, trie stats, median per-phase times in ms, and MB/s. It also prints `... leak` lines if any memory/object tally is nonzero, and `NBYTES-OBYTES`/`OBYTES-NBYTES` if input and output byte counts differ — these are the main correctness signals.
