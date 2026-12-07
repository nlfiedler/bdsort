/*
 * Copyright 2009 David B. Ring. All rights reserved.
 * Use of this source code is governed by a BSD-style
 * license that can be found in the LICENSE file.
 */

#ifndef BDSORT_H
#define BDSORT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define BDSORT_VERSION "1.0.0"

/*
 * Tuning knobs.  Initialize with bds_options_init() and change what you need.
 */
typedef struct bds_options {
	/* Approximate memory budget for keys and bins.  When exceeded, the
	 * largest in-memory buckets are spilled to temporary files. */
	size_t memory_limit;
	/* Size of the CPU cache the trie should fit in; bounds the number of
	 * trie nodes and the size of the bins handed to multikey quicksort. */
	size_t cache_size;
	/* Longest key accepted, in bytes, not counting the delimiter. */
	size_t max_key_length;
	/* Size of I/O blocks and of the largest in-memory bins ("sinks").
	 * Raised automatically to at least the square of the key slack. */
	size_t block_size;
	/* During the output phase, bins that reach this growth level may burst
	 * into a new trie node. */
	int burst_level;
	/* Upper bound on the number of buckets the input is distributed into
	 * (and so on the temporary files open at once). */
	int max_temp_files;
	/* Directory for temporary files; NULL means $TMPDIR, or else /tmp
	 * (on Windows, the system's temporary directory). */
	const char *temp_dir;
	/* Byte that ends each key; '\n' by default.  Must not be 0. */
	int delimiter;
	/* Threads used to load the input and to sort and write the output
	 * (1 to 256); 1 by default.  The output is the same for any number of
	 * threads.  With more than one, a calling thread that reads the input
	 * runs alongside them. */
	int threads;
} bds_options;

/* Counters and timings collected while sorting. */
typedef struct bds_stats {
	uint64_t keys;          /* keys read */
	uint64_t bytes_in;      /* bytes read, delimiters included */
	uint64_t bytes_out;     /* bytes written */
	uint64_t temp_bytes;    /* bytes written to temporary files */
	size_t peak_memory;     /* most memory in use at once */
	size_t leaked_memory;   /* memory still accounted for after sorting; 0 */
	size_t max_nodes;       /* most trie nodes in use at once */
	size_t node_limit;      /* trie nodes allowed while bursting */
	size_t max_vbins;       /* most variable-size bins at once */
	size_t max_sbins;       /* most in-memory sink bins at once */
	size_t max_sinks;       /* most full blocks held in memory at once */
	size_t max_fbins;       /* most bins spilled to files at once */
	size_t block_size;      /* block size actually used */
	int temp_file_limit;    /* bucket limit actually used */
	int threads;            /* threads that wrote the output */
	/* Seconds spent in each phase (wall clock).  With several threads, the
	 * times are added up over the threads, so they may exceed total_time,
	 * which is always wall clock. */
	double read_time;       /* reading input */
	double insert_time;     /* inserting keys into the trie and bins */
	double sort_time;       /* traversing the trie and sorting bins */
	double write_time;      /* formatting and writing output */
	double temp_write_time; /* spilling bins to temporary files */
	double temp_read_time;  /* reading temporary files back */
	double total_time;
} bds_stats;

typedef struct bds_sorter bds_sorter;

void bds_options_init(bds_options *opt);

/*
 * Create a sorter.  Returns NULL (with a message in err, if given) when the
 * options are invalid or memory runs out.
 */
bds_sorter *bds_new(const bds_options *opt, char *err, size_t errlen);

/*
 * Read keys from `in` until end of file.  May be called several times to
 * sort the contents of several inputs together.  A final key without a
 * delimiter is accepted.  Returns 0, or -1 on error (see bds_error).
 * On Windows, open streams in binary mode ("rb", "wb", or _setmode), here
 * and for bds_write, or line endings will be translated.
 */
int bds_add(bds_sorter *s, FILE *in);

/* Add keys from memory, as if read from a stream. */
int bds_add_buffer(bds_sorter *s, const void *data, size_t len);

/*
 * Write all keys added so far, in unsigned byte order, each followed by the
 * delimiter.  May be called once.  Returns 0, or -1 on error.
 */
int bds_write(bds_sorter *s, FILE *out);

/* The last error, or "" if none. */
const char *bds_error(const bds_sorter *s);

void bds_get_stats(const bds_sorter *s, bds_stats *stats);

void bds_free(bds_sorter *s);

#endif
