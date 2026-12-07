/*
 * Copyright 2009 David B. Ring. All rights reserved.
 * Use of this source code is governed by a BSD-style
 * license that can be found in the LICENSE file.
 *
 * Command line interface: sort lines of text files in byte order.
 */

#define _POSIX_C_SOURCE 200809L
/* macOS hides _SC_NPROCESSORS_ONLN (an extension) without this. */
#define _DARWIN_C_SOURCE

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#include "bdsort.h"

static const char *program = "bdsort";

/* Like sort(1): one thread per processor, up to 8. */
static int default_threads(void) {
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	return n < 1 ? 1 : n > 8 ? 8 : (int)n;
}

static void usage(FILE *f) {
	bds_options d;
	bds_options_init(&d);
	fprintf(f,
	    "Usage: %s [OPTION]... [FILE]...\n"
	    "Sort the lines of the FILEs (standard input if none, or for -) in byte\n"
	    "order, like LC_ALL=C sort, using burst distribution sort.\n"
	    "\n"
	    "  -o, --output=FILE      write to FILE instead of standard output; FILE\n"
	    "                         may be one of the inputs\n"
	    "  -S, --memory=SIZE      approximate memory limit (default %zuM)\n"
	    "  -k, --max-key=N        longest line accepted, in bytes (default %zu,\n"
	    "                         at most 4095)\n"
	    "  -T, --temp-dir=DIR     directory for temporary files (default $TMPDIR\n"
	    "                         or /tmp)\n"
	    "  -j, --threads=N        threads for loading, sorting, and writing\n"
	    "                         (default %d: one per processor, up to 8)\n"
	    "  -v, --verbose          print statistics and timings to standard error\n"
	    "      --cache=SIZE       CPU cache size to tune for (default %zuK)\n"
	    "      --block=SIZE       I/O block and bucket buffer size (default %zuK)\n"
	    "      --buckets=N        most buckets to distribute into (default %d)\n"
	    "      --burst-level=N    bin growth level at which bins burst while\n"
	    "                         writing (default %d)\n"
	    "  -h, --help             show this help\n"
	    "  -V, --version          show the version\n"
	    "\n"
	    "SIZE may end in K, M, or G (powers of 1024).  Lines may contain any\n"
	    "byte except NUL.  A missing newline at the end of a file is added.\n",
	    program, d.memory_limit >> 20, d.max_key_length, default_threads(),
	    d.cache_size >> 10,
	    d.block_size >> 10, d.max_temp_files, d.burst_level);
}

static int parse_size(const char *arg, size_t *out) {
	char *end;
	errno = 0;
	unsigned long long v = strtoull(arg, &end, 10);
	if (errno != 0 || end == arg || arg[0] == '-') {
		return -1;
	}
	int shift = 0;
	switch (*end) {
	case 'k': case 'K': shift = 10; end++; break;
	case 'm': case 'M': shift = 20; end++; break;
	case 'g': case 'G': shift = 30; end++; break;
	case 'b': case 'B': end++; break;
	default: break;
	}
	if (*end != '\0' || v > (SIZE_MAX >> shift)) {
		return -1;
	}
	*out = (size_t)(v << shift);
	return 0;
}

static int parse_int(const char *arg, int *out) {
	char *end;
	errno = 0;
	long v = strtol(arg, &end, 10);
	if (errno != 0 || end == arg || *end != '\0' || v < 0 || v > INT_MAX) {
		return -1;
	}
	*out = (int)v;
	return 0;
}

/* Allow enough open files for the temporary bucket files. */
static void raise_file_limit(void) {
	struct rlimit rl;
	if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
		rlim_t want = 4096;
		if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < want) {
			want = rl.rlim_max;
		}
		if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur >= want) {
			return;
		}
		rl.rlim_cur = want;
		setrlimit(RLIMIT_NOFILE, &rl);
	}
}

static void print_stats(const bds_stats *st) {
	double mb = (double)st->bytes_in / (1 << 20);
	fprintf(stderr,
	    "keys            %llu\n"
	    "bytes in        %llu\n"
	    "bytes out       %llu\n"
	    "temp bytes      %llu\n"
	    "peak memory     %zu\n"
	    "block size      %zu\n"
	    "bucket limit    %d\n"
	    "nodes           %zu (limit %zu)\n"
	    "vbins           %zu\n"
	    "sink bins       %zu\n"
	    "sinks           %zu\n"
	    "file bins       %zu\n"
	    "threads         %d\n"
	    "time read       %.3f s\n"
	    "time insert     %.3f s\n"
	    "time sort       %.3f s\n"
	    "time write      %.3f s\n"
	    "time temp write %.3f s\n"
	    "time temp read  %.3f s\n"
	    "time total      %.3f s\n"
	    "throughput      %.1f MiB/s\n",
	    (unsigned long long)st->keys, (unsigned long long)st->bytes_in,
	    (unsigned long long)st->bytes_out, (unsigned long long)st->temp_bytes,
	    st->peak_memory, st->block_size, st->temp_file_limit, st->max_nodes,
	    st->node_limit, st->max_vbins, st->max_sbins, st->max_sinks,
	    st->max_fbins, st->threads, st->read_time, st->insert_time, st->sort_time,
	    st->write_time, st->temp_write_time, st->temp_read_time,
	    st->total_time, st->total_time > 0 ? mb / st->total_time : 0.0);
	if (st->leaked_memory != 0) {
		fprintf(stderr, "LEAKED MEMORY   %zu\n", st->leaked_memory);
	}
}

enum { OPT_CACHE = 256, OPT_BLOCK, OPT_BUCKETS, OPT_BURST };

int main(int argc, char *argv[]) {
	static const struct option longopts[] = {
		{"output", required_argument, NULL, 'o'},
		{"memory", required_argument, NULL, 'S'},
		{"max-key", required_argument, NULL, 'k'},
		{"temp-dir", required_argument, NULL, 'T'},
		{"threads", required_argument, NULL, 'j'},
		{"verbose", no_argument, NULL, 'v'},
		{"cache", required_argument, NULL, OPT_CACHE},
		{"block", required_argument, NULL, OPT_BLOCK},
		{"buckets", required_argument, NULL, OPT_BUCKETS},
		{"burst-level", required_argument, NULL, OPT_BURST},
		{"help", no_argument, NULL, 'h'},
		{"version", no_argument, NULL, 'V'},
		{NULL, 0, NULL, 0},
	};
	bds_options opt;
	const char *output = NULL;
	int verbose = 0;
	int ch;

	bds_options_init(&opt);
	opt.threads = default_threads();
	while ((ch = getopt_long(argc, argv, "o:S:k:T:j:vhV", longopts, NULL)) != -1) {
		size_t size;
		int n;
		switch (ch) {
		case 'o':
			output = optarg;
			break;
		case 'S':
			if (parse_size(optarg, &opt.memory_limit) < 0) {
				fprintf(stderr, "%s: invalid memory size: %s\n", program, optarg);
				return 2;
			}
			break;
		case 'k':
			if (parse_size(optarg, &size) < 0) {
				fprintf(stderr, "%s: invalid key length: %s\n", program, optarg);
				return 2;
			}
			opt.max_key_length = size;
			break;
		case 'T':
			opt.temp_dir = optarg;
			break;
		case 'j':
			if (parse_int(optarg, &opt.threads) < 0 || opt.threads < 1) {
				fprintf(stderr, "%s: invalid number of threads: %s\n", program, optarg);
				return 2;
			}
			break;
		case 'v':
			verbose = 1;
			break;
		case OPT_CACHE:
			if (parse_size(optarg, &opt.cache_size) < 0) {
				fprintf(stderr, "%s: invalid cache size: %s\n", program, optarg);
				return 2;
			}
			break;
		case OPT_BLOCK:
			if (parse_size(optarg, &opt.block_size) < 0) {
				fprintf(stderr, "%s: invalid block size: %s\n", program, optarg);
				return 2;
			}
			break;
		case OPT_BUCKETS:
		case OPT_BURST:
			if (parse_int(optarg, &n) < 0) {
				fprintf(stderr, "%s: invalid number: %s\n", program, optarg);
				return 2;
			}
			if (ch == OPT_BUCKETS) {
				opt.max_temp_files = n;
			} else {
				opt.burst_level = n;
			}
			break;
		case 'h':
			usage(stdout);
			return 0;
		case 'V':
			printf("%s %s\n", program, BDSORT_VERSION);
			return 0;
		default:
			usage(stderr);
			return 2;
		}
	}

	raise_file_limit();
	char err[256];
	bds_sorter *sorter = bds_new(&opt, err, sizeof err);
	if (sorter == NULL) {
		fprintf(stderr, "%s: %s\n", program, err);
		return 2;
	}

	int status = 0;
	int ninputs = argc - optind;
	for (int i = 0; i < (ninputs > 0 ? ninputs : 1) && status == 0; i++) {
		const char *name = ninputs > 0 ? argv[optind + i] : "-";
		FILE *in = stdin;
		if (strcmp(name, "-") != 0) {
			in = fopen(name, "rb");
			if (in == NULL) {
				fprintf(stderr, "%s: %s: %s\n", program, name, strerror(errno));
				status = 2;
				break;
			}
		}
		if (bds_add(sorter, in) < 0) {
			fprintf(stderr, "%s: %s: %s\n", program, name, bds_error(sorter));
			status = 2;
		}
		if (in != stdin) {
			fclose(in);
		}
	}

	/* Open the output only now, so that it may also be an input. */
	if (status == 0) {
		FILE *out = stdout;
		if (output != NULL) {
			out = fopen(output, "wb");
			if (out == NULL) {
				fprintf(stderr, "%s: %s: %s\n", program, output, strerror(errno));
				status = 2;
			}
		}
		if (status == 0) {
			if (bds_write(sorter, out) < 0) {
				fprintf(stderr, "%s: %s\n", program, bds_error(sorter));
				status = 2;
			}
			if (out != stdout && fclose(out) != 0 && status == 0) {
				fprintf(stderr, "%s: %s: %s\n", program, output, strerror(errno));
				status = 2;
			}
		}
	}

	if (verbose) {
		bds_stats st;
		bds_get_stats(sorter, &st);
		print_stats(&st);
	}
	bds_free(sorter);
	return status;
}
