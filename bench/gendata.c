/*
 * Copyright 2011 Nathan Fiedler. All rights reserved.
 * Use of this source code is governed by a BSD-style
 * license that can be found in the LICENSE file.
 *
 * gendata: write synthetic newline-separated keys for benchmarking.
 *
 *   gendata TYPE SIZE [SEED]
 *
 * TYPE is one of the data sets below, SIZE is the approximate number of
 * bytes to write (suffixes K, M, G), and SEED makes runs repeatable.  The
 * data sets are modeled on those used in the burstsort literature (Sinha
 * and Zobel), plus the ASCII records of the Sort Benchmark's gensort.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

static uint64_t rng_state;

static uint64_t rng(void) {
	uint64_t z = (rng_state += 0x9E3779B97F4A7C15ull);
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
	return z ^ (z >> 31);
}

static size_t below(size_t n) {
	return (size_t)(rng() % n);
}

/* ---------------------------------------------------------------------- */
/* Synthetic vocabulary with a Zipf frequency distribution                */
/* ---------------------------------------------------------------------- */

static const char *syllables[] = {
	"a", "an", "ar", "ba", "be", "bi", "bo", "ca", "ce", "chi", "co", "da",
	"de", "di", "do", "e", "el", "en", "er", "es", "fa", "fe", "fi", "fo",
	"ga", "ge", "go", "ha", "he", "hi", "ho", "i", "in", "is", "it", "ja",
	"ka", "ke", "ki", "ko", "la", "le", "li", "lo", "lu", "ma", "me", "mi",
	"mo", "mu", "na", "ne", "ni", "no", "nu", "o", "on", "or", "ou", "pa",
	"pe", "pi", "po", "qua", "ra", "re", "ri", "ro", "ru", "sa", "se", "sh",
	"si", "so", "st", "su", "ta", "te", "th", "ti", "to", "tr", "tu", "u",
	"un", "ur", "va", "ve", "vi", "vo", "wa", "we", "wi", "xe", "ya", "yo",
	"za", "ze", "zi", "zo",
};
#define NSYLLABLES (sizeof syllables / sizeof syllables[0])

typedef struct {
	char **words;
	double *cdf;
	size_t n;
} vocabulary;

static void make_word(char *buf, size_t cap) {
	size_t n = 1 + below(4);
	buf[0] = '\0';
	for (size_t i = 0; i < n; i++) {
		const char *s = syllables[below(NSYLLABLES)];
		if (strlen(buf) + strlen(s) + 1 < cap) {
			strcat(buf, s);
		}
	}
}

static void vocab_init(vocabulary *v, size_t n) {
	char buf[64];
	double sum = 0;
	v->n = n;
	v->words = malloc(n * sizeof *v->words);
	v->cdf = malloc(n * sizeof *v->cdf);
	if (v->words == NULL || v->cdf == NULL) {
		fprintf(stderr, "gendata: out of memory\n");
		exit(1);
	}
	for (size_t i = 0; i < n; i++) {
		make_word(buf, sizeof buf);
		v->words[i] = strdup(buf);
		sum += 1.0 / (double)(i + 1);
		v->cdf[i] = sum;
	}
	for (size_t i = 0; i < n; i++) {
		v->cdf[i] /= sum;
	}
}

static const char *vocab_pick(const vocabulary *v) {
	double r = (double)(rng() >> 11) / 9007199254740992.0;
	size_t lo = 0, hi = v->n - 1;
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (v->cdf[mid] < r) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	return v->words[lo];
}

/* ---------------------------------------------------------------------- */
/* Data sets                                                              */
/* ---------------------------------------------------------------------- */

typedef size_t (*generator)(char *out);

/* Random printable ASCII strings of 1 to 20 bytes. */
static size_t gen_random(char *out) {
	size_t n = 1 + below(20);
	for (size_t i = 0; i < n; i++) {
		out[i] = (char)('!' + below(94));
	}
	return n;
}

/* Nine-base DNA fragments: few distinct keys, many duplicates. */
static size_t gen_genome(char *out) {
	static const char bases[] = "ACGT";
	for (int i = 0; i < 9; i++) {
		out[i] = bases[below(4)];
	}
	return 9;
}

static vocabulary words_vocab;

/* Words with a Zipf distribution, like text: many duplicates. */
static size_t gen_words(char *out) {
	const char *w = vocab_pick(&words_vocab);
	size_t n = strlen(w);
	memcpy(out, w, n);
	return n;
}

/* Distinct words: a bijective mix of a counter, written in base 26. */
static size_t gen_unique(char *out) {
	static uint64_t counter;
	/* Each step is a bijection on 40 bit values, so no value repeats
	 * within 2^40 keys; 26^9 > 2^40, so at most 9 letters. */
	const uint64_t mask = (1ull << 40) - 1;
	uint64_t x = counter++;
	x = (x * 0x5DEECE66Dull + 11) & mask;
	x ^= x >> 20;
	x = (x * 0x9E3779B97Full) & mask;
	x ^= x >> 17;
	x++;
	size_t n = 0;
	char tmp[16];
	while (x > 0) {
		x--;
		tmp[n++] = (char)('a' + x % 26);
		x /= 26;
	}
	for (size_t i = 0; i < n; i++) {
		out[i] = tmp[n - 1 - i];
	}
	return n;
}

static vocabulary url_hosts;
static vocabulary url_paths;

/* URLs: long shared prefixes and a skewed choice of hosts. */
static size_t gen_url(char *out) {
	static const char *tlds[] = {"com", "org", "net", "edu", "gov", "io", "de", "uk"};
	int len = sprintf(out, "http://%s%s.%s/", below(10) < 7 ? "www." : "",
	                  vocab_pick(&url_hosts), tlds[below(8)]);
	size_t segs = below(5);
	for (size_t i = 0; i < segs; i++) {
		len += sprintf(out + len, "%s%s", vocab_pick(&url_paths),
		               i + 1 < segs ? "/" : (below(2) ? ".html" : ""));
	}
	return (size_t)len;
}

/* gensort -a style records: a 10 byte random key, a 32 digit hex row
 * number, and filler; 100 bytes with the CR LF ending. */
static size_t gen_records(char *out) {
	static uint64_t row;
	for (int i = 0; i < 10; i++) {
		out[i] = (char)(' ' + below(95));
	}
	int n = sprintf(out + 10, "  %016llX%016llX  ", 0ull, (unsigned long long)row);
	char fill = (char)('A' + row % 26);
	memset(out + 10 + n, fill, 52);
	out[10 + n + 52] = '\r';
	row++;
	return (size_t)(10 + n + 52 + 1);
}

static const struct {
	const char *name;
	generator gen;
	const char *about;
} datasets[] = {
	{"random", gen_random, "random printable strings, 1-20 bytes"},
	{"genome", gen_genome, "9-base DNA fragments, many duplicates"},
	{"words", gen_words, "words with a Zipf distribution, many duplicates"},
	{"unique", gen_unique, "distinct words, up to 9 letters"},
	{"url", gen_url, "URLs with long shared prefixes"},
	{"records", gen_records, "gensort-style 100 byte records"},
};
#define NDATASETS (sizeof datasets / sizeof datasets[0])

static int parse_size(const char *arg, unsigned long long *out) {
	char *end;
	errno = 0;
	unsigned long long v = strtoull(arg, &end, 10);
	if (errno != 0 || end == arg) {
		return -1;
	}
	switch (*end) {
	case 'k': case 'K': v <<= 10; end++; break;
	case 'm': case 'M': v <<= 20; end++; break;
	case 'g': case 'G': v <<= 30; end++; break;
	default: break;
	}
	if (*end != '\0') {
		return -1;
	}
	*out = v;
	return 0;
}

static void usage(void) {
	fprintf(stderr, "usage: gendata TYPE SIZE [SEED]\n\nTYPE is one of:\n");
	for (size_t i = 0; i < NDATASETS; i++) {
		fprintf(stderr, "  %-8s %s\n", datasets[i].name, datasets[i].about);
	}
	fprintf(stderr, "\nSIZE is a byte count with an optional K, M, or G suffix.\n");
}

int main(int argc, char *argv[]) {
	unsigned long long size, seed = 1;
	if (argc < 3 || argc > 4 || parse_size(argv[2], &size) < 0 ||
	    (argc == 4 && parse_size(argv[3], &seed) < 0)) {
		usage();
		return 2;
	}
	generator gen = NULL;
	for (size_t i = 0; i < NDATASETS; i++) {
		if (strcmp(argv[1], datasets[i].name) == 0) {
			gen = datasets[i].gen;
		}
	}
	if (gen == NULL) {
		usage();
		return 2;
	}
	rng_state = seed;
#ifdef _WIN32
	_setmode(_fileno(stdout), _O_BINARY); /* "\n", not "\r\n" */
#endif
	if (gen == gen_words) {
		vocab_init(&words_vocab, 200000);
	} else if (gen == gen_url) {
		vocab_init(&url_hosts, 50000);
		vocab_init(&url_paths, 20000);
	}

	static char buf[1 << 20];
	size_t len = 0;
	unsigned long long written = 0;
	while (written + len < size) {
		len += gen(buf + len);
		buf[len++] = '\n';
		if (len > sizeof buf - 512) {
			if (fwrite(buf, 1, len, stdout) != len) {
				perror("gendata");
				return 1;
			}
			written += len;
			len = 0;
		}
	}
	if (fwrite(buf, 1, len, stdout) != len || fflush(stdout) != 0) {
		perror("gendata");
		return 1;
	}
	return 0;
}
