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
make tsan                    # same tests with ThreadSanitizer (build/tsan)
make bench                   # bdsort vs sort(1); env: SIZE, TYPES, MEMORY, THREADS, DATA_DIR, BDSORT_OPTS, SORT_OPTS
build/unit_tests NAME...     # run only the named unit tests (names as in RUN(...) in tests/unit_tests.c)
make CC=gcc BUILD=build/gcc test   # alternate compiler / build dir
```

Warnings are strict (`-Wall -Wextra -Wpedantic -Wshadow ...`); keep the build warning-free with both GCC and Clang.

### Linux testing

`.devcontainer/` has a Debian image with gcc, clang (+ `libclang-rt-dev` for sanitizers), gdb, valgrind. Two Docker contexts are available on this machine:

- `colima` (current default): local linux/arm64 VM; bind mounts of the project work.
- `yubaba`: remote linux/x86_64 host on the LAN; bind mounts are empty there, so stream the tree with tar. Use it for x86_64 coverage (`char` is signed on x86_64 but unsigned on arm64 Linux).

The image must be built per context (`docker [--context yubaba] build -t bdsort-dev .devcontainer`). One command for both, ThreadSanitizer included (`seccomp=unconfined` lets TSan disable ASLR; GCC 14's TSan also needs `setarch -R` on recent kernels):

```sh
tar --no-xattrs --exclude=./build --exclude=./.git -cf - . | docker [--context yubaba] run --rm -i \
  --security-opt seccomp=unconfined bdsort-dev bash -c 'mkdir /tmp/w && cd /tmp/w && tar -xf - &&
  for cc in gcc clang; do setarch $(uname -m) -R make CC=$cc BUILD=build/$cc test sanitize tsan; done'
```

GCC's UBSan and LeakSanitizer catch things Apple's toolchain does not.

### Windows

`CMakeLists.txt` builds with MSVC (`/W4 /WX`, C11 atomics); the Makefile stays the POSIX build. Keep MSVC warning-free too. CMake's Visual Studio generator works from Git Bash without a developer prompt:

```sh
cmake -B build/msvc && cmake --build build/msvc --config Release
ctest --test-dir build/msvc -C Release --output-on-failure    # runs cli_test.sh with Git's sh
cmake -B build/msvc-asan -DBDSORT_SANITIZE=ON && cmake --build build/msvc-asan --config Debug   # ASan only; no TSan on Windows
```

## Architecture

- `src/bdsort.h` — public API: `bds_options`, `bds_stats`, `bds_new` / `bds_add` / `bds_add_buffer` / `bds_write` / `bds_free`. Each `bds_add*` call is one complete input (a missing final delimiter is supplied). `bds_write` may be called once.
- `src/bds.c` — the algorithm; no globals. State is split three ways, in preparation for multithreading:
  - `config`: settings derived from `bds_options`, immutable after `bds_new`; each arena holds a copy (`a->cfg.pad`).
  - `arena`: everything one thread needs to load or write a trie (node/bin pools, spill heap, memory account and share of the limit, buffers, stats, error). Arenas share nothing, so they need no locking. All algorithm functions take an `arena *a`.
  - `bds_sorter`: owns the config, the `shared` memory counter, the `main` arena, and (with threads) the `loadq`; implements the public API. `threads == 1` keeps the original single-arena paths (`arena_add`, `arena_write`); with more, the `main` arena only holds the calling thread's stats and the output bookkeeping.
  - Section "Parallel input" (`par_add`): the calling thread cuts input into numbered `chunk`s ending at a delimiter; `loader_main` threads validate and insert them into one trie per loader arena. Errors are kept for the lowest chunk number, and line numbers are rebuilt from per-chunk key counts (`load_error`), so messages match one thread exactly. Loaders always count chunks before the error.
  - Section "Parallel output" (`parallel_write`): `collect` walks all loader tries in lockstep and produces items in output order: node nulls, a single leaf, or `ITEM_MULTI` (several arenas' leaves, plus everything `flatten`ed from nodes where the tries differ, as `source`s with relative paths). Leaves are detached from their arenas' accounts; loader nodes are freed, so workers never see another arena's nodes. Consecutive items form tasks of ≥ 1 block. Workers (own arena, `ibuf` as scratch) `adopt` leaves into a holding node and run the ordinary `emit`; multi items are rebuilt into one sub-trie (`write_multi`) or, if a few small vbins, sorted together. Output goes into `oblock`s queued per task; the calling thread writes tasks in order.
- `src/mkqsort.c` — Bentley–Sedgewick multikey quicksort over NUL-terminated strings, unsigned byte order.
- `src/platform.h` — every OS service the code uses beyond standard C (threads, mutexes, condition variables, monotonic clock, CPU count, temporary files, open-file limit, binary stdio). `platform_posix.c` implements it with pthreads and file descriptors, `platform_win32.c` with SRW locks, `_beginthreadex`, and Win32 handles (`FILE_FLAG_DELETE_ON_CLOSE`, no C runtime descriptor cap). `bds.c` and `main.c` call only these; don't add direct POSIX or Win32 calls there.
- `src/main.c` — getopt_long CLI (`src/getopt_long.c` stands in on Windows: no argument permutation, like BSD); opens the output only after all input is loaded so `-o` may name an input. Sets stdin/stdout to binary mode, or Windows would translate newlines.
- `bench/gendata.c` — synthetic data sets (random, genome, words, unique, url, records); `bench/bench.sh` compares with `sort` and verifies identical output.

Key invariants in `bds.c` that span several functions:

- **Slot classification by address.** A trie slot holds NULL, a `node*` (from the contiguous node pool), a `bin*` (sink/file bin, from the contiguous bin pool), or otherwise a vbin *tail* pointer. `is_node`/`is_bin` decide by pool address range, so nodes and bins must only come from `node_new`/`bin_new`.
- **Vbin header at the tail.** A vbin's slot points just past its last string, where a `vbin_hdr` (base, count, level) is stored with `memcpy` (unaligned). Every bin buffer has `pad` bytes of slack beyond its capacity for the overflowing string plus this header; `pad > max_key` and `pad >= 64`.
- **Block ≥ pad².** Guarantees a child produced by bursting a largest-size bin never needs a level above `max_level`. `bds_new` enforces it.
- **Two insertion modes** in `insert_keys`: loading (keys end in the delimiter, bins burst only at `max_level`, bucket limit `file_limit`) and reloading during output (strings end in NUL, burst at `burst_level`, limit `2*file_limit`). These mirror `bdsAddKeysD` / `bdsAddKeys`.
- **Node pool headroom.** Bursting stops at `node_limit` (cache budget), but the pool has `pad + 1` extra nodes for sub-trie roots created while writing (depth is bounded by key length). Bins are bounded by `node_capacity * 255`.
- **Bin buffers.** A sink bin's active block is `block + pad` bytes; a file bin's is `fbuf + pad` (64 KiB), since it only stages writes. `bin->lim` is where the active block is full; `bin_buf_size` gives the allocation size. `spill` switches the buffer; `vbin_spill` turns a large vbin (level ≥ `spill_level`) straight into a file bin when it should grow but memory stays over the limit after `reserve`. That bounds the unspillable vbins that otherwise multiply with the number of loaders.
- **Memory accounting.** All variable allocations go through `mem_alloc`/`mem_free` with matching sizes, which update the arena's own `mem` (for leak checks) and the atomic `shared` total (for the limit and `peak_memory`). `reserve()` spills the arena's own sink bin with the most blocks (max-heap) while the shared total is over `mem_limit` (soft limit). After `bds_write`, `stats.leaked_memory` must be 0; the unit tests assert this. Moving a leaf between arenas moves its `item.mem` between their `mem` counts without touching the shared total. Output blocks are charged to the shared total only, because the writer frees blocks that workers allocated.
- **Open temporary files.** `file_limit` only bounds bursting, not how many bins later become file bins (one burst fans out to ~95 buckets, per loader). So every temporary file is opened with `temp_file` and closed with `temp_close`, which keep `shared.files` within `cfg.max_files` (open-file limit − 64). When none are left, `spill`/`vbin_spill` decline and the bucket stays in memory, over the soft memory limit, rather than failing. CLI test "few open files" covers it.
- **Parallel progress.** Before a task, a worker waits in `await_memory` until shared memory + `reserved` + the task's `need` fits the limit, unless its task is `par->head` (the one being written). The head never waits and `queue_output` never blocks, so there is no deadlock; keep it that way when changing the locking. The comment on `struct par` says which fields `par->mu` guards.
- **Cleanup after errors.** The output walk clears a slot once its contents are written, and sets slots to sub-trie roots as they are built, so `free_subtree` from `walk_root`/`pending` releases exactly what is live. Appending to a vbin overwrites its header at the old tail, so `insert_keys` must not return an error before the header is stored again: `vbin_add_failed` puts it after the new key (in the slack). Test `temp_file_error` covers this.

## Tests

`tests/unit_tests.c` compares sorter output with a qsort reference and checks stats; tests force specific paths via small options (`small_options()`: 63-byte keys, 4 KiB blocks, tiny memory). `threads`, `threads_input_errors`, and `write_error` cover the parallel paths; `randomized` varies the thread count too. When changing `bds.c`, run `make test sanitize tsan` locally and the Linux matrix above. `tests/cli_test.sh` (POSIX sh) checks the binary against `LC_ALL=C sort`.
