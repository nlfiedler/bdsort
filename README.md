# bdsort

`bdsort` sorts large files of text lines quickly by making good use of the CPU cache. It uses
*burst distribution sort*, an algorithm by David B. Ring. Its output is byte-for-byte the same
as `LC_ALL=C sort`, and it handles inputs much larger than memory by spilling buckets to
temporary files.

On generated data sets of 256 MiB it runs 2.8 to 8.6 times faster than single-threaded GNU `sort`
(see [Performance](#performance)).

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
| `-T`, `--temp-dir=DIR` | Directory for temporary files (default `$TMPDIR` or `/tmp`). |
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
- The memory limit is a target, not a guarantee. Usage can briefly overshoot it, by about 10%
  in the tests so far.
- Temporary files are deleted as soon as they are created, so they never outlive the
  process, even if it is killed.
- `bdsort` uses a single thread.

## Requirements

- A C11 compiler (GCC or Clang) and `make`.
- A POSIX system. macOS and Linux are tested.
- For the tests: `sh`, `sort`, and `cmp`. For the benchmark: `bash` and `awk`.

## Building and testing

```sh
make                 # builds build/bdsort
make test            # unit tests and command line tests
make sanitize        # the same tests built with AddressSanitizer and UBSan
make bench           # performance comparison with sort(1); see below
make clean
```

To use a different compiler or build directory: `make CC=gcc BUILD=build/gcc test`.

The tests are in two parts:

- `tests/unit_tests.c` covers multikey quicksort and the sorter library. It compares the
  sorter's output with a reference sort (`qsort` over the lines) on many kinds of input:
  empty, duplicate-heavy, long shared prefixes, all byte values, CRLF line endings, missing
  final newlines, and others. It also uses option settings that force each internal code
  path (bursting, sink bins, spilling to files, reloading oversized bins), and finishes with
  randomized runs. Each test also checks that all memory was released. To run only some tests,
  name them: `build/unit_tests tiny_cache spill_to_temp_files`.
- `tests/cli_test.sh` runs the `bdsort` command against `LC_ALL=C sort` on every generated data
  set. It covers tiny memory limits, standard input, multiple inputs, writing the output over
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
used for both programs), `DATA_DIR` (generated files are kept and reused), `BDSORT_OPTS`, and
`SORT_OPTS`. With GNU `sort`, `--parallel=1` is passed by default so both programs use one
thread. For example, to sort 4 GiB with a 512 MiB limit so the temporary-file path is used:

```sh
SIZE=4G MEMORY=512M TYPES="random url" make bench
```

Sample results: Apple M6 (macOS), GNU sort 9.12 with `--parallel=1`, 256 MiB per data set,
1 GiB memory limit, input files cached:

| Data set | bdsort (s) | bdsort (MiB/s) | sort (s) | sort (MiB/s) | Speedup |
| --- | ---: | ---: | ---: | ---: | ---: |
| random | 1.44 | 178 | 7.60 | 34 | 5.3× |
| genome | 0.75 | 340 | 6.44 | 40 | 8.6× |
| words | 1.16 | 221 | 9.73 | 26 | 8.4× |
| unique | 1.35 | 190 | 7.13 | 36 | 5.3× |
| url | 0.73 | 350 | 2.53 | 101 | 3.5× |
| records | 0.33 | 783 | 0.92 | 280 | 2.8× |

With 2 GiB inputs and a 256 MiB memory limit, `bdsort` was 4.6 to 8.7 times faster (random:
13.7 s against 67.8 s).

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

## Using the library

The sorter in `src/bds.c` can be used without the command line program. It reads keys from
streams or memory and writes them sorted:

```c
#include "bdsort.h"

bds_options opt;
bds_options_init(&opt);
opt.memory_limit = 256 << 20;

char err[256];
bds_sorter *s = bds_new(&opt, err, sizeof err);
if (s == NULL || bds_add(s, stdin) < 0 || bds_write(s, stdout) < 0) {
    /* the message is in err, or bds_error(s) */
}
bds_free(s);
```

See `src/bdsort.h` for the options and the statistics available from `bds_get_stats`.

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

## License

BSD-style. See [LICENSE](LICENSE).
