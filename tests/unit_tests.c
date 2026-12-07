/*
 * Unit tests for multikey quicksort and the burst distribution sorter.  The
 * sorter's output is compared against a simple reference sort (qsort over
 * the lines) on a variety of inputs, and under option settings chosen to
 * force each internal code path: bursting, sink bins, spilling to temporary
 * files, reloading oversized bins, and so on.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bdsort.h"
#include "mkqsort.h"
#include "test.h"

typedef unsigned char uchar;

/* ---------------------------------------------------------------------- */
/* Helpers                                                                */
/* ---------------------------------------------------------------------- */

/* splitmix64: small, fast, and good enough for test data. */
static uint64_t rng_next(uint64_t *state) {
	uint64_t z = (*state += 0x9E3779B97F4A7C15ull);
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
	return z ^ (z >> 31);
}

static size_t rng_range(uint64_t *state, size_t lo, size_t hi) {
	return lo + (size_t)(rng_next(state) % (hi - lo + 1));
}

typedef struct {
	uchar *data;
	size_t len, cap;
} buffer;

static void buf_put(buffer *b, const void *p, size_t n) {
	if (n == 0) {
		return;
	}
	if (b->len + n > b->cap) {
		b->cap = (b->len + n) * 2 + 64;
		b->data = realloc(b->data, b->cap);
		if (b->data == NULL) {
			fprintf(stderr, "out of memory\n");
			exit(2);
		}
	}
	memcpy(b->data + b->len, p, n);
	b->len += n;
}

static void buf_byte(buffer *b, int c) {
	uchar ch = (uchar)c;
	buf_put(b, &ch, 1);
}

typedef struct {
	const uchar *p;
	size_t n;
} line;

static int line_cmp(const void *a, const void *b) {
	const line *x = a, *y = b;
	size_t n = x->n < y->n ? x->n : y->n;
	int c = memcmp(x->p, y->p, n);
	if (c != 0) {
		return c;
	}
	return (x->n > y->n) - (x->n < y->n);
}

/* Sort the lines of all inputs with qsort, the way sort(1) would. */
static buffer reference_sort(const buffer *inputs, int ninputs, int delim) {
	size_t count = 0, cap = 1024;
	line *lines = malloc(cap * sizeof *lines);
	for (int i = 0; i < ninputs; i++) {
		if (inputs[i].len == 0) {
			continue;
		}
		const uchar *p = inputs[i].data, *end = p + inputs[i].len;
		while (p < end) {
			const uchar *d = memchr(p, delim, (size_t)(end - p));
			const uchar *e = d != NULL ? d : end;
			if (count == cap) {
				cap *= 2;
				lines = realloc(lines, cap * sizeof *lines);
			}
			lines[count].p = p;
			lines[count].n = (size_t)(e - p);
			count++;
			p = d != NULL ? d + 1 : end;
		}
	}
	qsort(lines, count, sizeof *lines, line_cmp);
	buffer out = {0};
	for (size_t i = 0; i < count; i++) {
		buf_put(&out, lines[i].p, lines[i].n);
		buf_byte(&out, delim);
	}
	free(lines);
	return out;
}

static uchar *read_all(FILE *f, size_t *len) {
	buffer b = {0};
	uchar tmp[65536];
	size_t n;
	rewind(f);
	while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) {
		buf_put(&b, tmp, n);
	}
	*len = b.len;
	return b.data;
}

/*
 * Sort the inputs with the given options and compare the result with the
 * reference sort.  Returns 1 if they match and nothing leaked.
 */
static int sort_matches(const bds_options *opt, const buffer *inputs, int ninputs,
                        bds_stats *stats_out) {
	char err[256];
	bds_sorter *s = bds_new(opt, err, sizeof err);
	if (s == NULL) {
		fprintf(stderr, "bds_new: %s\n", err);
		return 0;
	}
	int ok = 1;
	for (int i = 0; i < ninputs && ok; i++) {
		if (bds_add_buffer(s, inputs[i].data, inputs[i].len) < 0) {
			fprintf(stderr, "bds_add_buffer: %s\n", bds_error(s));
			ok = 0;
		}
	}
	FILE *out = tmpfile();
	if (ok && bds_write(s, out) < 0) {
		fprintf(stderr, "bds_write: %s\n", bds_error(s));
		ok = 0;
	}
	bds_stats st;
	bds_get_stats(s, &st);
	if (stats_out != NULL) {
		*stats_out = st;
	}
	bds_free(s);
	if (ok) {
		size_t len;
		uchar *got = read_all(out, &len);
		buffer want = reference_sort(inputs, ninputs, opt->delimiter);
		if (len != want.len || (len > 0 && memcmp(got, want.data, len) != 0)) {
			size_t i = 0;
			while (i < len && i < want.len && got[i] == want.data[i]) {
				i++;
			}
			fprintf(stderr, "output differs from reference at byte %zu "
			        "(got %zu bytes, want %zu)\n", i, len, want.len);
			ok = 0;
		}
		uint64_t keys = 0;
		for (size_t j = 0; j < want.len; j++) {
			keys += want.data[j] == (uchar)opt->delimiter;
		}
		if (st.keys != keys || st.bytes_out != want.len) {
			fprintf(stderr, "stats: %llu keys and %llu bytes out, want %llu and %zu\n",
			        (unsigned long long)st.keys, (unsigned long long)st.bytes_out,
			        (unsigned long long)keys, want.len);
			ok = 0;
		}
		if (st.leaked_memory != 0) {
			fprintf(stderr, "%zu bytes still accounted for after sorting\n",
			        st.leaked_memory);
			ok = 0;
		}
		free(got);
		free(want.data);
	}
	fclose(out);
	return ok;
}

static int sort_one(const bds_options *opt, const buffer *input, bds_stats *st) {
	return sort_matches(opt, input, 1, st);
}

static buffer from_string(const char *s) {
	buffer b = {0};
	buf_put(&b, s, strlen(s));
	return b;
}

/* Random keys with bytes in [lo, hi] (never 0 or the delimiter). */
static buffer gen_random(uint64_t seed, size_t nkeys, int lo, int hi,
                         size_t minlen, size_t maxlen, int delim) {
	uint64_t rng = seed;
	buffer b = {0};
	for (size_t i = 0; i < nkeys; i++) {
		size_t len = rng_range(&rng, minlen, maxlen);
		for (size_t j = 0; j < len; j++) {
			int c;
			do {
				c = (int)rng_range(&rng, (size_t)lo, (size_t)hi);
			} while (c == delim || c == 0);
			buf_byte(&b, c);
		}
		buf_byte(&b, delim);
	}
	return b;
}

/* Keys drawn from a small set, so there are many duplicates. */
static buffer gen_duplicates(uint64_t seed, size_t nkeys, size_t distinct,
                             size_t maxlen) {
	buffer vocab = gen_random(seed, distinct, 'a', 'z', 0, maxlen, '\n');
	line *words = malloc(distinct * sizeof *words);
	const uchar *p = vocab.data;
	for (size_t i = 0; i < distinct; i++) {
		const uchar *d = memchr(p, '\n', (size_t)(vocab.data + vocab.len - p));
		words[i].p = p;
		words[i].n = (size_t)(d - p) + 1;
		p = d + 1;
	}
	uint64_t rng = seed ^ 0x5555;
	buffer b = {0};
	for (size_t i = 0; i < nkeys; i++) {
		/* Squaring skews the choice towards the first words. */
		uint64_t r = rng_next(&rng) % distinct;
		size_t w = (size_t)((r * r) / distinct);
		buf_put(&b, words[w].p, words[w].n);
	}
	free(words);
	free(vocab.data);
	return b;
}

/* Keys sharing a long common prefix, like URLs. */
static buffer gen_prefixed(uint64_t seed, size_t nkeys, const char *prefix,
                           size_t maxtail) {
	uint64_t rng = seed;
	buffer b = {0};
	for (size_t i = 0; i < nkeys; i++) {
		buf_put(&b, prefix, strlen(prefix));
		size_t len = rng_range(&rng, 0, maxtail);
		for (size_t j = 0; j < len; j++) {
			buf_byte(&b, (int)rng_range(&rng, 'a', 'd'));
		}
		buf_byte(&b, '\n');
	}
	return b;
}

static void small_options(bds_options *opt) {
	bds_options_init(opt);
	opt->max_key_length = 63;
	opt->block_size = 4096;
	opt->cache_size = 16384;
	opt->memory_limit = 256 * 1024;
	opt->max_temp_files = 16;
}

/* ---------------------------------------------------------------------- */
/* Multikey quicksort                                                     */
/* ---------------------------------------------------------------------- */

static int str_cmp(const void *a, const void *b) {
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static int is_sorted(uchar **p, size_t n, size_t depth) {
	for (size_t i = 1; i < n; i++) {
		if (strcmp((char *)p[i - 1] + depth, (char *)p[i] + depth) > 0) {
			return 0;
		}
	}
	return 1;
}

/* Sort the keys of `data` (newline separated) with mkqsort and qsort. */
static int mkqsort_matches(buffer *data, size_t depth) {
	size_t n = 0;
	for (size_t i = 0; i < data->len; i++) {
		if (data->data[i] == '\n') {
			data->data[i] = 0;
			n++;
		}
	}
	uchar **a = malloc((n + 1) * sizeof *a);
	uchar **b = malloc((n + 1) * sizeof *b);
	uchar *p = data->data;
	for (size_t i = 0; i < n; i++) {
		a[i] = b[i] = p;
		p += strlen((char *)p) + 1;
	}
	int ok = mkqsort(a, n, depth) == 0 && is_sorted(a, n, depth);
	if (depth == 0) {
		qsort(b, n, sizeof *b, str_cmp);
		for (size_t i = 0; i < n && ok; i++) {
			ok = strcmp((char *)a[i], (char *)b[i]) == 0;
		}
	}
	free(a);
	free(b);
	return ok;
}

TEST(mkqsort_empty_and_tiny) {
	uchar *none[1] = {NULL};
	CHECK(mkqsort(none, 0, 0) == 0);
	uchar one[] = "x";
	uchar *single[] = {one};
	CHECK(mkqsort(single, 1, 0) == 0);
	CHECK(single[0] == one);
}

TEST(mkqsort_small_insertion_sort) {
	const char *words[] = {"pear", "apple", "", "fig", "apple", "app", "zebra", "a"};
	uchar *p[8];
	for (int i = 0; i < 8; i++) {
		p[i] = (uchar *)(uintptr_t)words[i];
	}
	insertion_sort(p, 8, 0);
	CHECK(is_sorted(p, 8, 0));
	CHECK(strcmp((char *)p[0], "") == 0);
	CHECK(strcmp((char *)p[7], "zebra") == 0);
}

TEST(mkqsort_random) {
	for (uint64_t seed = 1; seed <= 20; seed++) {
		buffer b = gen_random(seed, (size_t)(seed * 997), 'a', 'z', 0, 12, '\n');
		CHECK(mkqsort_matches(&b, 0));
		free(b.data);
	}
}

TEST(mkqsort_high_bytes) {
	/* Bytes >= 128 must sort after ASCII (unsigned comparison). */
	buffer b = gen_random(42, 20000, 1, 255, 0, 8, '\n');
	CHECK(mkqsort_matches(&b, 0));
	free(b.data);
}

TEST(mkqsort_duplicates) {
	buffer b = gen_duplicates(7, 100000, 50, 6);
	CHECK(mkqsort_matches(&b, 0));
	free(b.data);
	buffer same = {0};
	for (int i = 0; i < 5000; i++) {
		buf_put(&same, "same\n", 5);
	}
	CHECK(mkqsort_matches(&same, 0));
	free(same.data);
}

TEST(mkqsort_with_depth) {
	/* All keys share a 4 byte prefix; sorting may start past it. */
	buffer b = gen_prefixed(3, 5000, "abcd", 10);
	CHECK(mkqsort_matches(&b, 4));
	free(b.data);
}

TEST(mkqsort_large_uses_heap_stack) {
	/* Large enough that the run stack outgrows its local array. */
	buffer b = gen_random(11, 200000, 'a', 'c', 0, 30, '\n');
	CHECK(mkqsort_matches(&b, 0));
	free(b.data);
}

/* ---------------------------------------------------------------------- */
/* Sorter: basic behavior                                                 */
/* ---------------------------------------------------------------------- */

TEST(options_validation) {
	bds_options opt;
	char err[256];
	bds_options_init(&opt);
	opt.delimiter = 0;
	CHECK(bds_new(&opt, err, sizeof err) == NULL);
	CHECK(strstr(err, "delimiter") != NULL);
	bds_options_init(&opt);
	opt.max_key_length = 0;
	CHECK(bds_new(&opt, err, sizeof err) == NULL);
	bds_options_init(&opt);
	opt.max_key_length = 5000;
	CHECK(bds_new(&opt, err, sizeof err) == NULL);
	bds_options_init(&opt);
	opt.cache_size = 100;
	CHECK(bds_new(&opt, err, sizeof err) == NULL);
	bds_options_init(&opt);
	opt.max_temp_files = 0;
	CHECK(bds_new(&opt, err, sizeof err) == NULL);
	bds_options_init(&opt);
	opt.threads = 0;
	CHECK(bds_new(&opt, err, sizeof err) == NULL);
	CHECK(strstr(err, "threads") != NULL);
	opt.threads = 257;
	CHECK(bds_new(&opt, err, sizeof err) == NULL);
}

TEST(empty_input) {
	bds_options opt;
	bds_options_init(&opt);
	buffer b = {0};
	CHECK(sort_one(&opt, &b, NULL));
}

TEST(simple_words) {
	bds_options opt;
	bds_options_init(&opt);
	buffer b = from_string("pear\napple\nfig\nbanana\napple\nApple\n\nzoo\n");
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
}

TEST(empty_lines) {
	bds_options opt;
	bds_options_init(&opt);
	buffer b = from_string("\n\n\nb\n\na\n");
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
}

TEST(missing_final_newline) {
	bds_options opt;
	bds_options_init(&opt);
	buffer b = from_string("b\nc\na");
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
	b = from_string("only");
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
}

TEST(multiple_inputs) {
	bds_options opt;
	bds_options_init(&opt);
	/* The first input lacks a final newline; its last line must not run
	 * into the first line of the second input. */
	buffer in[3] = {from_string("m\nz\nx"), from_string("y\na\n"), from_string("")};
	CHECK(sort_matches(&opt, in, 3, NULL));
	opt.threads = 4;
	CHECK(sort_matches(&opt, in, 3, NULL));
	for (int i = 0; i < 3; i++) {
		free(in[i].data);
	}
}

TEST(crlf_lines) {
	bds_options opt;
	bds_options_init(&opt);
	buffer b = from_string("b\r\na\r\na\n\r\n");
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
}

TEST(other_delimiter) {
	bds_options opt;
	bds_options_init(&opt);
	opt.delimiter = ',';
	buffer b = from_string("pear,apple,fig\nnewline inside,apple,");
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
}

TEST(all_byte_values) {
	bds_options opt;
	bds_options_init(&opt);
	buffer b = gen_random(5, 100000, 1, 255, 0, 40, '\n');
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
}

TEST(read_from_stream) {
	bds_options opt;
	bds_options_init(&opt);
	opt.block_size = 4096;
	opt.max_key_length = 63;
	buffer b = gen_random(9, 20000, 'a', 'z', 0, 30, '\n');
	FILE *in = tmpfile();
	fwrite(b.data, 1, b.len, in);
	rewind(in);
	bds_sorter *s = bds_new(&opt, NULL, 0);
	CHECK(s != NULL);
	CHECK(bds_add(s, in) == 0);
	FILE *out = tmpfile();
	CHECK(bds_write(s, out) == 0);
	bds_free(s);
	size_t len;
	uchar *got = read_all(out, &len);
	buffer want = reference_sort(&b, 1, '\n');
	CHECK(len == want.len && memcmp(got, want.data, len) == 0);
	free(got);
	free(want.data);
	free(b.data);
	fclose(in);
	fclose(out);
}

TEST(key_length_limit) {
	bds_options opt;
	bds_options_init(&opt);
	opt.max_key_length = 20;
	/* Exactly at the limit is fine, including as the final unterminated key. */
	buffer ok = from_string("aaaaaaaaaaaaaaaaaaaa\nbbbbbbbbbbbbbbbbbbbb");
	CHECK(sort_one(&opt, &ok, NULL));
	free(ok.data);

	const char *bad[] = {
		"short\naaaaaaaaaaaaaaaaaaaaa\nshort\n", /* in the middle */
		"short\naaaaaaaaaaaaaaaaaaaaa",          /* at the end */
	};
	for (int i = 0; i < 2; i++) {
		bds_sorter *s = bds_new(&opt, NULL, 0);
		CHECK(bds_add_buffer(s, bad[i], strlen(bad[i])) < 0);
		CHECK(strstr(bds_error(s), "line 2 is longer") != NULL);
		/* Once failed, the sorter refuses further work. */
		CHECK(bds_write(s, stdout) < 0);
		bds_free(s);
	}
}

TEST(long_line_split_across_reads) {
	/* A line longer than a whole read block must be reported, not lost. */
	bds_options opt;
	small_options(&opt);
	buffer b = {0};
	for (int i = 0; i < 10000; i++) {
		buf_byte(&b, 'x');
	}
	buf_byte(&b, '\n');
	bds_sorter *s = bds_new(&opt, NULL, 0);
	CHECK(bds_add_buffer(s, b.data, b.len) < 0);
	CHECK(strstr(bds_error(s), "longer") != NULL);
	bds_free(s);
	free(b.data);
}

TEST(nul_byte_rejected) {
	bds_options opt;
	bds_options_init(&opt);
	bds_sorter *s = bds_new(&opt, NULL, 0);
	CHECK(bds_add_buffer(s, "ab\nc\0d\n", 7) < 0);
	CHECK(strstr(bds_error(s), "NUL") != NULL);
	bds_free(s);
}

TEST(write_only_once) {
	bds_options opt;
	bds_options_init(&opt);
	bds_sorter *s = bds_new(&opt, NULL, 0);
	FILE *out = tmpfile();
	CHECK(bds_add_buffer(s, "b\na\n", 4) == 0);
	CHECK(bds_write(s, out) == 0);
	CHECK(bds_write(s, out) < 0);
	CHECK(bds_add_buffer(s, "c\n", 2) < 0);
	bds_free(s);
	fclose(out);
}

TEST(free_without_writing) {
	/* Freeing a loaded sorter must release its bins and files (checked by
	 * the sanitizer build). */
	bds_options opt;
	small_options(&opt);
	buffer b = gen_random(21, 50000, 'a', 'z', 0, 30, '\n');
	bds_sorter *s = bds_new(&opt, NULL, 0);
	CHECK(bds_add_buffer(s, b.data, b.len) == 0);
	bds_stats st;
	bds_get_stats(s, &st);
	CHECK(st.max_fbins > 0);
	bds_free(s);
	free(b.data);
}

/* ---------------------------------------------------------------------- */
/* Sorter: internal code paths                                            */
/* ---------------------------------------------------------------------- */

TEST(bursting_in_memory) {
	/* Enough data that the largest bins burst into new trie nodes. */
	bds_options opt;
	bds_options_init(&opt);
	opt.max_key_length = 63;
	opt.block_size = 16384;
	buffer b = gen_random(1, 300000, 'a', 'z', 1, 20, '\n');
	bds_stats st;
	CHECK(sort_one(&opt, &b, &st));
	CHECK(st.max_nodes > 1);
	CHECK_EQ_SIZE(st.max_fbins, 0);
	free(b.data);
}

TEST(sink_bins) {
	/* Once the trie stops growing, full bins become sink bins. */
	bds_options opt;
	small_options(&opt);
	opt.memory_limit = 64 << 20;
	buffer b = gen_random(2, 100000, 'a', 'z', 1, 20, '\n');
	bds_stats st;
	CHECK(sort_one(&opt, &b, &st));
	CHECK(st.max_sbins > 0);
	CHECK(st.max_sinks > 1);
	CHECK_EQ_SIZE(st.max_fbins, 0);
	free(b.data);
}

TEST(spill_to_temp_files) {
	/* A memory limit far below the data size forces file bins. */
	bds_options opt;
	small_options(&opt);
	buffer b = gen_random(3, 100000, 'a', 'z', 0, 30, '\n');
	bds_stats st;
	CHECK(sort_one(&opt, &b, &st));
	CHECK(st.max_fbins > 0);
	CHECK(st.temp_bytes > 0);
	free(b.data);
}

TEST(tiny_cache) {
	/* With a tiny cache there are few nodes and bins over max_count
	 * strings are rebuilt as sub-tries while writing. */
	bds_options opt;
	bds_options_init(&opt);
	opt.cache_size = 4096;
	buffer b = gen_random(4, 200000, 'a', 'z', 0, 12, '\n');
	bds_stats st;
	CHECK(sort_one(&opt, &b, &st));
	CHECK_EQ_SIZE(st.node_limit, 8);
	free(b.data);
}

TEST(identical_keys) {
	/* A single key repeated: one huge bin of empty strings. */
	bds_options opt;
	bds_options_init(&opt);
	opt.cache_size = 4096;
	buffer b = {0};
	for (int i = 0; i < 300000; i++) {
		buf_put(&b, "same\n", 5);
	}
	CHECK(sort_one(&opt, &b, NULL));
	small_options(&opt);
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
}

TEST(long_common_prefix) {
	/* Repeated bursting along a long shared prefix. */
	bds_options opt;
	bds_options_init(&opt);
	buffer b = gen_prefixed(5, 100000, "http://www.example.com/some/long/path/", 12);
	bds_stats st;
	CHECK(sort_one(&opt, &b, &st));
	CHECK(st.max_nodes > 30);
	free(b.data);
	small_options(&opt);
	b = gen_prefixed(6, 50000, "http://www.example.com/", 30);
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
}

TEST(nested_prefix_lengths) {
	/* Keys that are prefixes of one another: a, aa, aaa, ... */
	bds_options opt;
	small_options(&opt);
	uint64_t rng = 99;
	buffer b = {0};
	for (int i = 0; i < 50000; i++) {
		size_t n = rng_range(&rng, 0, 63);
		for (size_t j = 0; j < n; j++) {
			buf_byte(&b, 'a');
		}
		buf_byte(&b, '\n');
	}
	CHECK(sort_one(&opt, &b, NULL));
	bds_options_init(&opt);
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
}

TEST(sorted_and_reversed_input) {
	bds_options opt;
	small_options(&opt);
	buffer b = gen_random(8, 50000, 'a', 'z', 0, 20, '\n');
	buffer sorted = reference_sort(&b, 1, '\n');
	CHECK(sort_one(&opt, &sorted, NULL));
	/* Reverse the order of the lines. */
	buffer rev = {0};
	const uchar *end = sorted.data + sorted.len;
	while (end > sorted.data) {
		const uchar *start = end - 1;
		while (start > sorted.data && start[-1] != '\n') {
			start--;
		}
		buf_put(&rev, start, (size_t)(end - start));
		end = start;
	}
	CHECK(sort_one(&opt, &rev, NULL));
	free(b.data);
	free(sorted.data);
	free(rev.data);
}

TEST(many_duplicates) {
	bds_options opt;
	small_options(&opt);
	buffer b = gen_duplicates(12, 200000, 300, 15);
	CHECK(sort_one(&opt, &b, NULL));
	bds_options_init(&opt);
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
}

TEST(max_length_keys_with_small_blocks) {
	bds_options opt;
	small_options(&opt);
	buffer b = gen_random(13, 20000, 'a', 'b', 60, 63, '\n');
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
}

TEST(single_bucket) {
	bds_options opt;
	small_options(&opt);
	opt.max_temp_files = 1;
	buffer b = gen_random(14, 50000, 'a', 'z', 0, 20, '\n');
	CHECK(sort_one(&opt, &b, NULL));
	free(b.data);
}

TEST(threads) {
	/* Every number of threads writes the same output as one. */
	static const int counts[] = {2, 3, 8};
	bds_options opt;
	buffer data[6];
	data[0] = gen_random(21, 100000, 'a', 'z', 0, 30, '\n');
	data[1] = gen_duplicates(22, 100000, 300, 15);
	data[2] = gen_prefixed(23, 50000, "http://www.example.com/", 30);
	data[3] = gen_random(24, 30000, 1, 255, 0, 63, '\n');
	data[4] = from_string("only\n");
	data[5] = (buffer){0};
	for (size_t i = 0; i < sizeof counts / sizeof counts[0]; i++) {
		for (size_t j = 0; j < 6; j++) {
			bds_stats st;
			/* Small blocks and memory: many tasks, spilling. */
			small_options(&opt);
			opt.threads = counts[i];
			CHECK(sort_one(&opt, &data[j], &st));
			CHECK(st.threads <= counts[i]);
			CHECK(j == 5 || st.threads >= 1);
			/* Defaults: few tasks, all in memory. */
			bds_options_init(&opt);
			opt.threads = counts[i];
			CHECK(sort_one(&opt, &data[j], NULL));
		}
	}
	small_options(&opt);
	opt.threads = 4;
	bds_stats st;
	CHECK(sort_one(&opt, &data[0], &st));
	CHECK_EQ_SIZE((size_t)st.threads, 4);
	CHECK(st.max_fbins > 0);
	for (size_t j = 0; j < 6; j++) {
		free(data[j].data);
	}
}

/* `n` numbered lines; line `bad` (from 1) is replaced by the `bad_len`
 * bytes at `bad_line`, which should end with a newline. */
static buffer numbered_lines(size_t n, size_t bad, const char *bad_line, size_t bad_len) {
	buffer b = {0};
	char text[64];
	for (size_t i = 1; i <= n; i++) {
		if (i == bad) {
			buf_put(&b, bad_line, bad_len);
		} else {
			snprintf(text, sizeof text, "key %zu\n", i * 7919 % 100003);
			buf_put(&b, text, strlen(text));
		}
	}
	return b;
}

/* Expect adding the inputs to fail with a message containing `want`. */
static int add_fails_with(const bds_options *opt, buffer *in, int n, const char *want) {
	bds_sorter *s = bds_new(opt, NULL, 0);
	int failed = 0;
	for (int i = 0; i < n && !failed; i++) {
		failed = bds_add_buffer(s, in[i].data, in[i].len) < 0;
	}
	int ok = failed && strstr(bds_error(s), want) != NULL;
	if (!ok) {
		fprintf(stderr, "threads %d: got \"%s\", want \"%s\"\n", opt->threads,
		        bds_error(s), want);
	}
	bds_free(s);
	return ok;
}

TEST(threads_input_errors) {
	/* Errors are reported as if the input were read in order, with the
	 * same line numbers for any number of threads. */
	char long_line[80];
	memset(long_line, 'x', 70);
	strcpy(long_line + 70, "\n");
	for (int threads = 1; threads <= 8; threads += 7) {
		bds_options opt;
		small_options(&opt);
		opt.threads = threads;
		size_t ll = strlen(long_line);
		buffer b = numbered_lines(20000, 15001, long_line, ll);
		CHECK(add_fails_with(&opt, &b, 1, "line 15001 is longer"));
		/* Two errors far apart: the first one wins. */
		buffer two_errors = numbered_lines(20000, 301, long_line, ll);
		buf_put(&two_errors, b.data, b.len);
		CHECK(add_fails_with(&opt, &two_errors, 1, "line 301 is longer"));
		free(two_errors.data);
		free(b.data);
		/* A NUL byte before a long line. */
		b = numbered_lines(20000, 19000, "x\0y\n", 4);
		buf_put(&b, long_line, ll);
		CHECK(add_fails_with(&opt, &b, 1, "NUL"));
		free(b.data);
		/* At the very end, without a newline. */
		b = numbered_lines(20000, 0, "", 0);
		buf_put(&b, long_line, 70);
		CHECK(add_fails_with(&opt, &b, 1, "line 20001 is longer"));
		free(b.data);
		/* Line numbers continue across inputs. */
		buffer two[2] = {numbered_lines(5000, 0, "", 0),
		                 numbered_lines(9000, 8000, long_line, ll)};
		CHECK(add_fails_with(&opt, two, 2, "line 13000 is longer"));
		free(two[0].data);
		free(two[1].data);
	}
}

TEST(write_error) {
	/* A stream that cannot be written: the error is reported and, with
	 * threads, the workers are stopped and everything is released. */
	buffer b = gen_random(25, 100000, 'a', 'z', 0, 30, '\n');
	for (int threads = 1; threads <= 4; threads += 3) {
		bds_options opt;
		small_options(&opt);
		opt.threads = threads;
		bds_sorter *s = bds_new(&opt, NULL, 0);
		CHECK(s != NULL);
		CHECK(bds_add_buffer(s, b.data, b.len) == 0);
#ifdef _WIN32
		FILE *ro = fopen("NUL", "r");
#else
		FILE *ro = fopen("/dev/null", "r");
#endif
		CHECK(ro != NULL);
		CHECK(bds_write(s, ro) < 0);
		CHECK(strstr(bds_error(s), "writing output") != NULL);
		fclose(ro);
		bds_free(s);
	}
	free(b.data);
}

TEST(temp_file_error) {
	/* Temporary files cannot be created, so spilling fails part way through
	 * inserting a key: the error is reported, and freeing the sorter must
	 * still find a valid trie. */
	buffer b = gen_random(3, 100000, 'a', 'z', 0, 30, '\n');
	for (int threads = 1; threads <= 4; threads += 3) {
		bds_options opt;
		small_options(&opt);
		opt.threads = threads;
		opt.temp_dir = "/nonexistent-bdsort-test-dir";
		bds_sorter *s = bds_new(&opt, NULL, 0);
		CHECK(s != NULL);
		if (bds_add_buffer(s, b.data, b.len) == 0) {
			FILE *out = tmpfile();
			CHECK(out != NULL);
			CHECK(bds_write(s, out) < 0);
			fclose(out);
		}
		CHECK(strstr(bds_error(s), "creating temporary file") != NULL);
		bds_free(s);
	}
	free(b.data);
}

/* Random options and data; each run is reproducible from its seed. */
TEST(randomized) {
	for (uint64_t seed = 1; seed <= 60; seed++) {
		uint64_t rng = seed * 7919;
		bds_options opt;
		bds_options_init(&opt);
		opt.max_key_length = rng_range(&rng, 1, 300);
		opt.block_size = (size_t)1 << rng_range(&rng, 12, 17);
		opt.cache_size = (size_t)1 << rng_range(&rng, 12, 18);
		opt.memory_limit = (size_t)1 << rng_range(&rng, 16, 24);
		opt.max_temp_files = (int)rng_range(&rng, 1, 64);
		opt.burst_level = (int)rng_range(&rng, 0, 6);
		size_t maxlen = rng_range(&rng, 0, opt.max_key_length);
		size_t nkeys = rng_range(&rng, 0, 40000);
		buffer b;
		switch (rng_range(&rng, 0, 3)) {
		case 0:
			b = gen_random(seed, nkeys, 'a', (int)rng_range(&rng, 'a', 'z'), 0, maxlen, '\n');
			break;
		case 1:
			b = gen_random(seed, nkeys, 1, 255, 0, maxlen, '\n');
			break;
		case 2:
			b = gen_duplicates(seed, nkeys, rng_range(&rng, 1, 1000),
			                   maxlen < 30 ? maxlen : 30);
			break;
		default:
			b = gen_prefixed(seed, nkeys, "pre", maxlen > 3 ? maxlen - 3 : 0);
			break;
		}
		opt.threads = 1 + (int)(seed % 8);
		if (!sort_one(&opt, &b, NULL)) {
			fprintf(stderr, "randomized: seed %llu failed\n", (unsigned long long)seed);
			CHECK(0);
		}
		free(b.data);
	}
}

int main(int argc, char *argv[]) {
	TEST_INIT(argc, argv);
	RUN(mkqsort_empty_and_tiny);
	RUN(mkqsort_small_insertion_sort);
	RUN(mkqsort_random);
	RUN(mkqsort_high_bytes);
	RUN(mkqsort_duplicates);
	RUN(mkqsort_with_depth);
	RUN(mkqsort_large_uses_heap_stack);
	RUN(options_validation);
	RUN(empty_input);
	RUN(simple_words);
	RUN(empty_lines);
	RUN(missing_final_newline);
	RUN(multiple_inputs);
	RUN(crlf_lines);
	RUN(other_delimiter);
	RUN(all_byte_values);
	RUN(read_from_stream);
	RUN(key_length_limit);
	RUN(long_line_split_across_reads);
	RUN(nul_byte_rejected);
	RUN(write_only_once);
	RUN(free_without_writing);
	RUN(bursting_in_memory);
	RUN(sink_bins);
	RUN(spill_to_temp_files);
	RUN(tiny_cache);
	RUN(identical_keys);
	RUN(long_common_prefix);
	RUN(nested_prefix_lengths);
	RUN(sorted_and_reversed_input);
	RUN(many_duplicates);
	RUN(max_length_keys_with_small_blocks);
	RUN(single_bucket);
	RUN(threads);
	RUN(threads_input_errors);
	RUN(write_error);
	RUN(temp_file_error);
	RUN(randomized);
	return TEST_SUMMARY();
}
