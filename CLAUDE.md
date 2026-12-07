# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Overview

bdsort is a C11 implementation of David B. Ring's **burst distribution sort**: a cache-conscious external sort for large files of text lines whose output matches `LC_ALL=C sort` exactly. The user is not fluent in C; explain C-specific reasoning in plain terms when reporting changes.

The current code is a 2026 rewrite of David's 2009 research harness (original at commit `a33cad9`). The rewrite deliberately keeps his algorithm, data structures, and tuning heuristics; comments in `src/bds.c` name the original function each part corresponds to (e.g. `bdsBurst`, `bdsNuSBin`). Preserve that correspondence when refactoring.

## Commands

```sh
make                         # build/bdsort (gendata is built by test/bench)
make test                    # unit tests + CLI tests
make sanitize                # same tests with ASan + UBSan (build/sanitize)
make bench                   # bdsort vs sort(1); env: SIZE, TYPES, MEMORY, DATA_DIR, BDSORT_OPTS, SORT_OPTS
build/unit_tests NAME...     # run only the named unit tests (names as in RUN(...) in tests/unit_tests.c)
make CC=gcc BUILD=build/gcc test   # alternate compiler / build dir
```

Warnings are strict (`-Wall -Wextra -Wpedantic -Wshadow ...`); keep the build warning-free with both GCC and Clang.

### Linux testing

`.devcontainer/` has a Debian image with gcc, clang (+ `libclang-rt-dev` for sanitizers), gdb, valgrind. On this machine the Docker context points at a **remote** daemon (linux/x86_64), so `-v` bind mounts are empty. Stream the tree in instead:

```sh
docker build -t bdsort-dev .devcontainer
tar --exclude=./build --exclude=./.git -cf - . | docker run --rm -i bdsort-dev \
  bash -c 'mkdir /tmp/w && cd /tmp/w && tar -xf - && make CC=gcc BUILD=build/gcc test sanitize && make CC=clang BUILD=build/clang test sanitize'
```

Linux x86_64 matters: `char` is signed there, and GCC's UBSan and LeakSanitizer catch things Apple's toolchain does not.

## Architecture

- `src/bdsort.h` — public API: `bds_options`, `bds_stats`, `bds_new` / `bds_add` / `bds_add_buffer` / `bds_write` / `bds_free`. Each `bds_add*` call is one complete input (a missing final delimiter is supplied). `bds_write` may be called once.
- `src/bds.c` — the algorithm; no globals. State is split three ways, in preparation for multithreading:
  - `config`: settings derived from `bds_options`, immutable after `bds_new`; each arena holds a copy (`a->cfg.pad`).
  - `arena`: everything one thread needs to load or write a trie (node/bin pools, spill heap, memory account and share of the limit, buffers, stats, error). Arenas share nothing, so they need no locking. All algorithm functions take an `arena *a`.
  - `bds_sorter`: owns the config and arenas (currently one, `main`) and implements the public API.
- `src/mkqsort.c` — Bentley–Sedgewick multikey quicksort over NUL-terminated strings, unsigned byte order.
- `src/main.c` — getopt_long CLI; opens the output only after all input is loaded so `-o` may name an input.
- `bench/gendata.c` — synthetic data sets (random, genome, words, unique, url, records); `bench/bench.sh` compares with `sort` and verifies identical output.

Key invariants in `bds.c` that span several functions:

- **Slot classification by address.** A trie slot holds NULL, a `node*` (from the contiguous node pool), a `bin*` (sink/file bin, from the contiguous bin pool), or otherwise a vbin *tail* pointer. `is_node`/`is_bin` decide by pool address range, so nodes and bins must only come from `node_new`/`bin_new`.
- **Vbin header at the tail.** A vbin's slot points just past its last string, where a `vbin_hdr` (base, count, level) is stored with `memcpy` (unaligned). Every bin buffer has `pad` bytes of slack beyond its capacity for the overflowing string plus this header; `pad > max_key` and `pad >= 64`.
- **Block ≥ pad².** Guarantees a child produced by bursting a largest-size bin never needs a level above `max_level`. `bds_new` enforces it.
- **Two insertion modes** in `insert_keys`: loading (keys end in the delimiter, bins burst only at `max_level`, bucket limit `file_limit`) and reloading during output (strings end in NUL, burst at `burst_level`, limit `2*file_limit`). These mirror `bdsAddKeysD` / `bdsAddKeys`.
- **Node pool headroom.** Bursting stops at `node_limit` (cache budget), but the pool has `pad + 1` extra nodes for sub-trie roots created while writing (depth is bounded by key length). Bins are bounded by `node_capacity * 255`.
- **Memory accounting.** All variable allocations go through `mem_alloc`/`mem_free` with matching sizes; `reserve()` spills the sink bin with the most blocks (max-heap) when over `mem_limit` (soft limit). After `bds_write`, `stats.leaked_memory` must be 0; the unit tests assert this.
- **Cleanup after errors.** The output walk clears a slot once its contents are written, and sets slots to sub-trie roots as they are built, so `free_subtree` from `walk_root`/`pending` releases exactly what is live.

## Tests

`tests/unit_tests.c` compares sorter output with a qsort reference and checks stats; tests force specific paths via small options (`small_options()`: 63-byte keys, 4 KiB blocks, tiny memory). When changing `bds.c`, run `make test sanitize` locally and the Linux matrix above. `tests/cli_test.sh` (POSIX sh) checks the binary against `LC_ALL=C sort`.
