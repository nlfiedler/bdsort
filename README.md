# bdsort

`bdsort` sorts large files of text lines quickly by making good use of the CPU cache. It uses
*burst distribution sort*, an algorithm by David B. Ring. Its output is byte-for-byte the same
as `LC_ALL=C sort`, and it handles inputs much larger than memory by spilling buckets to
temporary files.

On generated data sets of 256 MiB it runs 2.8 to 8.8 times faster than GNU `sort` when both
use one thread, and 7 to 22 times faster when both use eight (see
[Performance](#performance)).

## How it works

Burst distribution sort combines two ideas from string sorting research:

- **Burst tries** (Sinha and Zobel, *Cache-Conscious Sorting of Large Sets of Strings with
  Dynamic Tries*, 2004). Keys are inserted into a trie whose nodes have one slot per byte
  value. A slot leads to a child node or to a *bin*, a buffer holding the rest of each key that
  reached it. When a bin fills up it either doubles in size or *bursts*: a new node replaces it,
  and its keys move into smaller bins one byte further down. Each bin holds keys that share a
  prefix, so it can be sorted in cache.
- **Multikey quicksort** (Bentley and Sedgewick, *Fast Algorithms for Sorting and Searching
  Strings*, 1997) sorts the small bins.

David's addition is the *distribution* step, which makes the burst trie work as an external
sort:

1. The trie may only grow while its nodes fit in the cache budget (`--cache`) and while the
   number of bins stays under the bucket limit (`--buckets`). After that it stops bursting and
   just routes keys, like the bucket stage of a distribution sort.
2. Bins that reach the largest size become *sink bins*, which collect fixed-size blocks
   (`--block`). When memory runs short (`-S`), the sink bins holding the most blocks are
   written to temporary files and become *file bins*.
3. Output walks the trie in byte order. Small bins are sorted with multikey quicksort and
   written out. Sink bins, file bins, and bins with too many keys for the cache are loaded
   into a fresh sub-trie, which is walked the same way.

This means the input is read once, written to temporary files at most once (when it doesn't
fit in memory), and read back once. No merge passes are needed.

With several threads (`-j`), every step runs in parallel. Each thread works in its own *arena*
of trie nodes, bins, and buffers, so threads share nothing but a count of memory in use:

- **Loading.** The calling thread reads the input and cuts it into blocks that end at a line
  break. Loader threads take blocks in turn, check them, and insert their lines into a trie of
  their own. Blocks are numbered, so an error reports the same line number as with one thread.
- **Merging.** The loaders' tries are walked together in byte order. Where all of them have a
  node, the walk goes down into it. Where they differ, everything below that point becomes one
  piece of work, to be rebuilt as a single sub-trie.
- **Output.** The work is cut into tasks in output order, each holding at least a block of
  keys. Worker threads take tasks in turn and sort them independently, and the calling thread
  writes their output in order as it becomes ready. A worker waits before starting a task when
  the memory it needs would go over the limit. The task currently being written never waits,
  so work always moves forward.

The source is in `src/bds.c`, and the comment at the top of that file explains the details.

## Usage

```
bdsort [OPTION]... [FILE]...
```

Sorts the lines of the files (standard input if none are given, or for `-`) and writes them to
standard output.

| Option | Meaning |
| --- | --- |
| `-o`, `--output=FILE` | Write to `FILE` instead of standard output. `FILE` may also be an input. |
| `-S`, `--memory=SIZE` | Approximate memory limit (default 1G). |
| `-k`, `--max-key=N` | Longest line accepted, in bytes, not counting the newline (default 511, at most 4095). |
| `-T`, `--temp-dir=DIR` | Directory for temporary files (default `$TMPDIR` or `/tmp`; `%TEMP%` on Windows). |
| `-j`, `--threads=N` | Threads for sorting and writing (default: the number of processors, up to 8). |
| `-v`, `--verbose` | Print statistics and per-phase timings to standard error. |
| `--cache=SIZE` | CPU cache size to tune for (default 1M). |
| `--block=SIZE` | I/O block and bucket buffer size (default 512K). |
| `--buckets=N` | Most buckets to distribute into (default 256). |
| `--burst-level=N` | Bin growth level at which bins burst during output (default 3). |

`SIZE` may end in `K`, `M`, or `G` (powers of 1024). The exit status is 0 on success and 2 on
error, as with `sort`.

Examples:

```sh
bdsort words.txt > sorted.txt
bdsort -S 4G -T /scratch -o urls.sorted urls.txt
cat a.txt b.txt | bdsort -v > /dev/null      # just show the statistics
```

Things to know:

- Lines are compared as unsigned bytes, the same as `LC_ALL=C sort`. There are no key fields,
  locales, numeric order, or reverse order.
- Lines may contain any byte except NUL. Each line must be no longer than `--max-key`; a
  longer line stops the sort with an error giving its line number.
- If the last line of a file has no newline, one is added.
- The memory limit is a target, not a guarantee. Usage can briefly overshoot it, by about 15%
  in the tests so far, with any number of threads.
- Temporary files are deleted as soon as they are created, so they never outlive the
  process, even if it is killed.
- The output, and any error message, is the same for any number of threads. Threads help
  most when the data fits in memory. When it doesn't, the memory limit leaves room for only a
  few output tasks at a time, so more than about 4 threads gain little.

## Requirements

- macOS or Linux: a C11 compiler (GCC or Clang) and `make`.
- Windows: Visual Studio 2022 or its Build Tools (MSVC 17.5 or later, for C11 atomics),
  which include CMake.
- For the tests: `sh`, `sort`, and `cmp`; on Windows, Git for Windows provides them. For the
  benchmark: `bash` and `awk`.

## Building and testing

```sh
make                 # builds build/bdsort
make test            # unit tests and command line tests
make sanitize        # the same tests built with AddressSanitizer and UBSan
make tsan            # the same tests built with ThreadSanitizer
make bench           # performance comparison with sort(1); see below
make clean
```

To use a different compiler or build directory: `make CC=gcc BUILD=build/gcc test`.

### Windows

The Makefile is for macOS and Linux; on Windows, build with CMake and Microsoft's C
compiler (MSVC). You need:

- [Visual Studio 2022](https://visualstudio.microsoft.com/downloads/) (any edition) or the
  free Build Tools for Visual Studio 2022, with the **Desktop development with C++**
  workload. It includes CMake. Version 17.5 or later is needed for C11 atomics.
- [Git for Windows](https://git-scm.com/download/win), whose `sh`, `sort`, `cmp`, and
  `mktemp` run the command line tests.

The commands work from PowerShell, cmd, or Git Bash, without a developer command prompt:
CMake finds Visual Studio itself. If `cmake` is not on your `PATH`, use the "Developer
PowerShell for VS 2022" from the Start menu, which adds it.

```sh
cmake -B build/msvc                                         # configure, once
cmake --build build/msvc --config Release                   # build/msvc/bin/Release/bdsort.exe
ctest --test-dir build/msvc -C Release --output-on-failure  # unit and command line tests
```

`ctest` runs the command line tests only if CMake found Git's `sh` when configuring; it
looks next to `git.exe`, and says "sh not found" otherwise. If you install Git afterwards,
run `cmake -B build/msvc` again.

To build and test with AddressSanitizer, use a separate directory and the `Debug`
configuration:

```sh
cmake -B build/msvc-asan -DBDSORT_SANITIZE=ON
cmake --build build/msvc-asan --config Debug
ctest --test-dir build/msvc-asan -C Debug --output-on-failure
```

Windows has no ThreadSanitizer, so check for data races on macOS or Linux (`make tsan`).

On Windows, `bdsort` puts temporary files in `%TEMP%` unless `-T` says otherwise. It reads
and writes in binary mode, so line endings pass through unchanged, as on other systems:
input with `\r\n` endings keeps them, and the output never gains a `\r`.

### Tests

The tests are in two parts:

- `tests/unit_tests.c` covers multikey quicksort and the sorter library. It compares the
  sorter's output with a reference sort (`qsort` over the lines) on many kinds of input:
  empty, duplicate-heavy, long shared prefixes, all byte values, CRLF line endings, missing
  final newlines, and others. It also uses option settings that force each internal code
  path (bursting, sink bins, spilling to files, reloading oversized bins), and finishes with
  randomized runs. The thread tests check that 2, 3, and 8 threads produce the same output and
  the same error messages (with the same line numbers) as one, and that a write error stops
  all the threads cleanly. Each test also checks that all
  memory was released. To run only some tests, name them:
  `build/unit_tests tiny_cache spill_to_temp_files`.
- `tests/cli_test.sh` runs the `bdsort` command against `LC_ALL=C sort` on every generated data
  set, with one thread and with several. It covers tiny memory limits, standard input, multiple inputs, writing the output over
  an input, and error cases.

## Performance

`make bench` generates data sets with `build/gendata`, sorts each one with both `bdsort` and
`sort`, checks that the outputs are identical, and reports times. The data sets are modeled on
those in the burstsort papers, plus the records of the Sort Benchmark's `gensort`:

| Data set | Contents |
| --- | --- |
| `random` | random printable strings, 1–20 bytes |
| `genome` | 9-base DNA fragments (few distinct keys) |
| `words` | words with a Zipf distribution (many duplicates) |
| `unique` | distinct words of up to 9 letters |
| `url` | URLs with long shared prefixes |
| `records` | `gensort -a` style 100-byte records |

Settings come from environment variables: `SIZE` (default 256M), `TYPES`, `MEMORY` (default 1G,
used for both programs), `THREADS` (default 1, used for both programs: `-j` for `bdsort` and
`--parallel` for GNU `sort`), `DATA_DIR` (generated files are kept and reused), `BDSORT_OPTS`,
and `SORT_OPTS`. For example, to sort 4 GiB with a 512 MiB limit so the temporary-file path is
used:

```sh
SIZE=4G MEMORY=512M TYPES="random url" make bench
```

Sample results: Apple M6 (macOS), GNU sort 9.12, 256 MiB per data set, 1 GiB memory limit,
input files cached. Times are in seconds.

| Data set | bdsort, 1 thread | sort, 1 thread | Speedup | bdsort, 8 threads | sort, 8 threads | Speedup |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| random | 1.45 | 7.64 | 5.3× | 0.24 | 3.93 | 16.3× |
| genome | 0.76 | 6.48 | 8.6× | 0.14 | 3.07 | 21.6× |
| words | 1.17 | 10.29 | 8.8× | 0.21 | 4.24 | 20.2× |
| unique | 1.37 | 7.23 | 5.3× | 0.21 | 3.61 | 17.2× |
| url | 0.74 | 2.54 | 3.4× | 0.13 | 1.53 | 11.6× |
| records | 0.34 | 0.93 | 2.8× | 0.07 | 0.50 | 6.9× |

Eight threads make `bdsort` 4.5 to 6 times faster than one. Sorted input works as well as
random input.

With 2 GiB inputs and a 256 MiB memory limit on one thread, `bdsort` was 4.6 to 8.7 times
faster (random: 13.7 s against 67.8 s). With 1 GiB of `random` and a 128 MiB limit, four
threads cut the time from 6.3 s to 2.8 s, using about the same peak memory as one thread
(146 to 174 MB, against 148 MB).

## Development container

`.devcontainer/` defines a Debian environment with GCC, Clang (with its sanitizer runtime),
`gdb`, and `valgrind`, so the build and tests can be checked on Linux. Open the folder in an
editor that supports dev containers, or use the Dev Containers CLI:

```sh
devcontainer up --workspace-folder .
devcontainer exec --workspace-folder . make CC=clang test
```

Inside the container, builds go to `build/linux` so they don't mix with builds from the host.
Plain Docker also works:

```sh
docker build -t bdsort-dev .devcontainer
docker run --rm -v "$PWD":/workspace -w /workspace bdsort-dev \
    sh -c 'make CC=gcc BUILD=build/gcc test sanitize && make CC=clang BUILD=build/clang test sanitize'
```

ThreadSanitizer needs two workarounds in a container:

- Add `--security-opt seccomp=unconfined` to `docker run`. This lets the sanitizer turn off
  address randomization.
- With GCC, run the build under `setarch $(uname -m) -R make CC=gcc ... tsan`. GCC 14's
  ThreadSanitizer otherwise rejects the memory layout of recent Linux kernels.

## Using the library

The sorter in `src/bds.c` can be used without the command line program. It reads keys from
streams or memory and writes them sorted:

```c
#include "bdsort.h"

bds_options opt;
bds_options_init(&opt);
opt.memory_limit = 256 << 20;
opt.threads = 4;               /* the library defaults to 1 */

char err[256];
bds_sorter *s = bds_new(&opt, err, sizeof err);
if (s == NULL || bds_add(s, stdin) < 0 || bds_write(s, stdout) < 0) {
    /* the message is in err, or bds_error(s) */
}
bds_free(s);
```

See `src/bdsort.h` for the options and the statistics available from `bds_get_stats`. On
Windows, give the sorter streams in binary mode (`"rb"`/`"wb"`, or `_setmode` for `stdin` and
`stdout`), or the C runtime will translate line endings.

## History

David B. Ring wrote burst distribution sort around 2009 and gave the code to Nathan Fiedler in
2011. The original was a research benchmark harness, not a general-purpose tool:

- It read fixed data set names from a directory.
- It made large inputs by reading a small file over and over.
- It timed several algorithms against each other. These were burst distribution sort, a
  burst-merge sort (an in-memory burst trie that formed runs for a k-way merge), and the
  system `sort`.

That code is in the repository history, starting at commit `a33cad9`.

In 2026 the code was rewritten for readability and portability. The algorithm, its data
structures, and its tuning heuristics are unchanged. The rewrite:

- Replaced the benchmark harness with a `sort`-like command, a library API, unit tests, and
  a separate benchmark.
- Fixed bugs that corrupted or lost keys:
  - Wrong segment boundaries split lines in two.
  - Data was dropped when reading wrapped around the input.
  - A line longer than a read block silently ended reading, and the rest of the input was lost.
- Fixed crashes:
  - Running past the memory limit before any bucket could be spilled crashed the program.
  - Keys containing bytes of 128 or more indexed memory out of bounds wherever `char` is
    signed.
  - The quicksort stack was fixed-size and could overflow.
  - Memory counters were 32-bit and overflowed above 2 GB.
  - The trie could run out of nodes during output.
- Removed undefined behavior:
  - Bin headers were written to unaligned addresses.
  - Temporary files were read into their own stdio buffers.
  - Global variables were defined in a header, which newer compilers reject at link time.
- Removed the burst-merge sort and the `sort` wrapper.

## Related Work

* [Cache-efficient string sorting using copying](https://dl.acm.org/doi/10.1145/1187436.1187439) of which David Ring is a co-author.

## License

BSD-style. See [LICENSE](LICENSE).
