/*
 * Copyright 2009 David B. Ring. All rights reserved.
 * Use of this source code is governed by a BSD-style
 * license that can be found in the LICENSE file.
 *
 * Burst distribution sort.
 *
 * Keys are inserted into a burst trie: a tree of nodes, each an array of 256
 * slots indexed by the next byte of the key.  A slot holds one of
 *
 *   - NULL,
 *   - another node,
 *   - a variable-size bin ("vbin"): a malloc'd buffer holding the rest of
 *     each key that reached the slot, as NUL-terminated strings, or
 *   - a sink bin ("sbin"): a bin that outgrew the largest vbin size and now
 *     keeps a list of full fixed-size blocks ("sinks") plus one active block.
 *     When memory runs short, the sink bins holding the most blocks are
 *     spilled to temporary files and become file bins ("fbins").
 *
 * A vbin that fills up either grows (its capacity doubles), or "bursts": it
 * is replaced by a new node and its strings are redistributed into bins
 * under that node by their next byte.  While reading input, only bins of the
 * largest size burst, and only while the trie fits in the cache budget and
 * the bin holds more than 1/max_temp_files of the data.  Past that point the
 * trie stops growing and acts as a distribution network: large bins become
 * buckets that accumulate in memory or on disk, like the buckets of an
 * external distribution sort.
 *
 * Output walks the trie in byte order.  Keys ending at a node are written
 * first, then each slot in turn: small vbins are sorted with multikey
 * quicksort and written out, while sink bins, file bins, and vbins with too
 * many strings for the cache are reloaded into a fresh sub-trie, which is
 * then walked the same way.
 *
 * Memory is accounted for explicitly (see mem_alloc) so that the soft
 * memory limit can be enforced and leaks detected.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "bdsort.h"
#include "mkqsort.h"

typedef unsigned char uchar;

#define NSLOTS 256
#define MAX_LEVELS 40
/* Memory to have available before inserting another chunk of keys. */
#define RESERVE (1u << 20)

/* ---------------------------------------------------------------------- */
/* Data structures                                                        */
/* ---------------------------------------------------------------------- */

typedef struct node {
	void *slot[NSLOTS];
	struct node *parent; /* set while walking the trie for output */
	uint64_t nulls;      /* number of keys that end at this node */
} node;

/*
 * A vbin's slot points at the byte after its last string (its "tail"), and
 * this header is stored at the tail, in the slack space every bin buffer
 * has past its capacity.  It may be unaligned, so it is accessed with memcpy.
 */
typedef struct {
	uchar *base;    /* start of the buffer */
	uint32_t count; /* number of strings */
	uint32_t level; /* capacity is level_size[level], plus slack */
} vbin_hdr;

typedef struct sink {
	uchar *buf; /* a full block: exactly block_size bytes of strings */
	struct sink *next;
} sink;

/* Sink bins and file bins. */
typedef struct bin {
	uchar *buf;          /* active block (sink_size bytes allocated) */
	uchar *ap;           /* append position in buf */
	uint64_t count;      /* number of strings in the bin */
	size_t nblocks;      /* full blocks held; orders the spill heap */
	size_t heap_index;   /* position in the spill heap, if in memory */
	sink *head, *tail;   /* full blocks in memory, oldest first */
	int fd;              /* temporary file, or -1 while in memory */
} bin;

enum phase {
	PH_NONE, PH_READ, PH_INSERT, PH_SORT, PH_WRITE, PH_TEMP_WRITE, PH_TEMP_READ,
	PH_COUNT
};

struct bds_sorter {
	/* Configuration */
	int delim;
	size_t max_key;
	size_t pad;          /* slack after every buffer; > max_key */
	size_t block;        /* block size (largest vbin capacity) */
	size_t sink_size;    /* block + pad */
	size_t level_size[MAX_LEVELS];
	uint32_t max_level;  /* level_size[max_level] == block */
	uint32_t burst_level;
	size_t max_count;    /* largest bin sorted directly by mkqsort */
	size_t file_limit;   /* bucket limit (TFLIM in the original) */
	size_t mem_limit;
	char *temp_dir;

	/* Node pool.  Slots are classified by address, so nodes and bins
	 * come from contiguous pools. */
	node *nodes;
	node **free_nodes;   /* stack of unused nodes */
	size_t node_count;   /* nodes in use */
	size_t node_limit;   /* bursting stops at this many nodes */
	size_t node_capacity;

	/* Bin pool and the max-heap of sink bins ordered by nblocks. */
	bin *bins;
	bin **free_bins;
	size_t bin_count;
	size_t bin_capacity;
	bin **heap;
	size_t heap_len;

	size_t vbins, sbins, fbins, sinks;
	size_t mem;
	uint64_t trie_bytes; /* bytes inserted into the current (sub-)trie */

	node *root;          /* trie being loaded */
	node *walk_root;     /* trie being written */
	node *pending;       /* sub-trie being built from a bin */
	size_t fixed_mem;    /* memory in buffers that live as long as the sorter */
	uchar *ibuf;         /* input: pad bytes of carry space + a block */
	size_t carry;        /* bytes of an incomplete key before ibuf + pad */
	uchar *prefix;       /* output: bytes leading to the current node */
	uchar **ptrs;        /* output: strings of the bin being sorted */
	uchar *carry_buf;    /* output: string split between two blocks */
	uchar *obuf;         /* output buffer: block + pad bytes */
	size_t olen;
	FILE *out;
	int written;

	bds_stats st;
	enum phase phase;
	struct timespec mark;
	char err[256];
};

/* ---------------------------------------------------------------------- */
/* Utilities                                                              */
/* ---------------------------------------------------------------------- */

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static int fail(bds_sorter *s, const char *fmt, ...) {
	if (s->err[0] == '\0') {
		va_list ap;
		va_start(ap, fmt);
		vsnprintf(s->err, sizeof s->err, fmt, ap);
		va_end(ap);
	}
	return -1;
}

static double elapsed(const struct timespec *a, const struct timespec *b) {
	return (double)(b->tv_sec - a->tv_sec) + (double)(b->tv_nsec - a->tv_nsec) / 1e9;
}

/* Charge the time since the last switch to the current phase, then switch. */
static enum phase phase(bds_sorter *s, enum phase next) {
	enum phase prev = s->phase;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	double t = elapsed(&s->mark, &now);
	switch (prev) {
	case PH_READ: s->st.read_time += t; break;
	case PH_INSERT: s->st.insert_time += t; break;
	case PH_SORT: s->st.sort_time += t; break;
	case PH_WRITE: s->st.write_time += t; break;
	case PH_TEMP_WRITE: s->st.temp_write_time += t; break;
	case PH_TEMP_READ: s->st.temp_read_time += t; break;
	default: break;
	}
	if (prev != PH_NONE) {
		s->st.total_time += t;
	}
	s->mark = now;
	s->phase = next;
	return prev;
}

static void *mem_alloc(bds_sorter *s, size_t n) {
	void *p = malloc(n);
	if (p == NULL) {
		fail(s, "out of memory");
		return NULL;
	}
	s->mem += n;
	if (s->mem > s->st.peak_memory) {
		s->st.peak_memory = s->mem;
	}
	return p;
}

static void mem_free(bds_sorter *s, void *p, size_t n) {
	if (p != NULL) {
		free(p);
		s->mem -= n;
	}
}

#define MAX(a, b) ((a) > (b) ? (a) : (b))

static void note_counts(bds_sorter *s) {
	s->st.max_nodes = MAX(s->st.max_nodes, s->node_count);
	s->st.max_vbins = MAX(s->st.max_vbins, s->vbins);
	s->st.max_sbins = MAX(s->st.max_sbins, s->sbins);
	s->st.max_sinks = MAX(s->st.max_sinks, s->sinks);
	s->st.max_fbins = MAX(s->st.max_fbins, s->fbins);
}

static int write_all(bds_sorter *s, int fd, const uchar *p, size_t n) {
	while (n > 0) {
		ssize_t w = write(fd, p, n);
		if (w < 0) {
			if (errno == EINTR) {
				continue;
			}
			return fail(s, "writing temporary file: %s", strerror(errno));
		}
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

static int temp_file(bds_sorter *s) {
	size_t len = strlen(s->temp_dir) + 32;
	char *path = malloc(len);
	if (path == NULL) {
		return fail(s, "out of memory");
	}
	snprintf(path, len, "%s/bdsort.XXXXXX", s->temp_dir);
	int fd = mkstemp(path);
	if (fd < 0) {
		fail(s, "creating temporary file in %s: %s", s->temp_dir, strerror(errno));
	} else {
		unlink(path); /* removed automatically when closed */
	}
	free(path);
	return fd;
}

/* ---------------------------------------------------------------------- */
/* Node and bin pools                                                     */
/* ---------------------------------------------------------------------- */

static inline int is_node(const bds_sorter *s, const void *p) {
	uintptr_t a = (uintptr_t)p;
	return a >= (uintptr_t)s->nodes && a < (uintptr_t)(s->nodes + s->node_capacity);
}

static inline int is_bin(const bds_sorter *s, const void *p) {
	uintptr_t a = (uintptr_t)p;
	return a >= (uintptr_t)s->bins && a < (uintptr_t)(s->bins + s->bin_capacity);
}

static node *node_new(bds_sorter *s) {
	if (s->node_count == s->node_capacity) {
		fail(s, "out of trie nodes");
		return NULL;
	}
	node *nd = s->free_nodes[s->node_count++];
	memset(nd, 0, sizeof *nd);
	note_counts(s);
	return nd;
}

static void node_free(bds_sorter *s, node *nd) {
	s->free_nodes[--s->node_count] = nd;
}

static bin *bin_new(bds_sorter *s) {
	if (s->bin_count == s->bin_capacity) {
		fail(s, "out of bins");
		return NULL;
	}
	bin *b = s->free_bins[s->bin_count++];
	memset(b, 0, sizeof *b);
	b->fd = -1;
	return b;
}

static void bin_free(bds_sorter *s, bin *b) {
	s->free_bins[--s->bin_count] = b;
}

/* Max-heap of in-memory sink bins keyed on nblocks. */

static void heap_set(bds_sorter *s, size_t i, bin *b) {
	s->heap[i] = b;
	b->heap_index = i;
}

static void heap_up(bds_sorter *s, size_t i) {
	bin *b = s->heap[i];
	while (i > 0) {
		size_t parent = (i - 1) / 2;
		if (s->heap[parent]->nblocks >= b->nblocks) {
			break;
		}
		heap_set(s, i, s->heap[parent]);
		i = parent;
	}
	heap_set(s, i, b);
}

static void heap_down(bds_sorter *s, size_t i) {
	bin *b = s->heap[i];
	for (;;) {
		size_t c = 2 * i + 1;
		if (c >= s->heap_len) {
			break;
		}
		if (c + 1 < s->heap_len && s->heap[c + 1]->nblocks > s->heap[c]->nblocks) {
			c++;
		}
		if (b->nblocks >= s->heap[c]->nblocks) {
			break;
		}
		heap_set(s, i, s->heap[c]);
		i = c;
	}
	heap_set(s, i, b);
}

static void heap_push(bds_sorter *s, bin *b) {
	heap_set(s, s->heap_len++, b);
	heap_up(s, s->heap_len - 1);
}

static void heap_remove(bds_sorter *s, bin *b) {
	size_t i = b->heap_index;
	bin *last = s->heap[--s->heap_len];
	if (last != b) {
		heap_set(s, i, last);
		heap_up(s, i);
		heap_down(s, last->heap_index);
	}
}

/* ---------------------------------------------------------------------- */
/* Sink bins and file bins                                                */
/* ---------------------------------------------------------------------- */

/* Move a sink bin's full blocks to a new temporary file (bdsNuFBin). */
static int spill(bds_sorter *s, bin *b) {
	enum phase prev = phase(s, PH_TEMP_WRITE);
	int fd = temp_file(s);
	if (fd < 0) {
		return -1;
	}
	heap_remove(s, b);
	b->fd = fd;
	s->sbins--;
	s->fbins++;
	note_counts(s);
	for (sink *k = b->head, *next; k != NULL; k = next) {
		next = k->next;
		if (write_all(s, fd, k->buf, s->block) < 0) {
			return -1;
		}
		s->st.temp_bytes += s->block;
		mem_free(s, k->buf, s->sink_size);
		mem_free(s, k, sizeof *k);
		s->sinks--;
		b->head = next;
	}
	b->tail = NULL;
	phase(s, prev);
	return 0;
}

/* Spill the largest sink bins until `need` more bytes fit (bdsGetMem).
 * The limit is soft: if nothing is left to spill, carry on regardless. */
static int reserve(bds_sorter *s, size_t need) {
	while (s->mem + need > s->mem_limit && s->heap_len > 0) {
		if (spill(s, s->heap[0]) < 0) {
			return -1;
		}
	}
	return 0;
}

/*
 * A vbin of the largest size overflowed: its buffer, filled to exactly
 * `limit`, becomes the first sink of a new sink bin, and the overflow moves
 * to a fresh active block (bdsNuSBin).
 */
static bin *make_sink_bin(bds_sorter *s, uchar *base, uchar *limit, uchar *end,
                          uint64_t count) {
	bin *b = bin_new(s);
	sink *k = mem_alloc(s, sizeof *k);
	uchar *buf = mem_alloc(s, s->sink_size);
	if (b == NULL || k == NULL || buf == NULL) {
		return NULL;
	}
	k->buf = base;
	k->next = NULL;
	b->head = b->tail = k;
	b->nblocks = 1;
	size_t over = (size_t)(end - limit);
	memcpy(buf, limit, over);
	b->buf = buf;
	b->ap = buf + over;
	b->count = count;
	s->vbins--;
	s->sbins++;
	s->sinks++;
	note_counts(s);
	heap_push(s, b);
	return b;
}

/* A sink or file bin's active block overflowed at `end` (bdsGroBin). */
static int bin_overflow(bds_sorter *s, bin *b, uchar *end) {
	uchar *limit = b->buf + s->block;
	size_t over = (size_t)(end - limit);
	b->nblocks++;
	if (b->fd < 0) {
		sink *k = mem_alloc(s, sizeof *k);
		uchar *buf = mem_alloc(s, s->sink_size);
		if (k == NULL || buf == NULL) {
			return -1;
		}
		k->buf = b->buf;
		k->next = NULL;
		b->tail->next = k;
		b->tail = k;
		s->sinks++;
		note_counts(s);
		memcpy(buf, limit, over);
		b->buf = buf;
		b->ap = buf + over;
		heap_up(s, b->heap_index);
	} else {
		enum phase prev = phase(s, PH_TEMP_WRITE);
		if (write_all(s, b->fd, b->buf, s->block) < 0) {
			return -1;
		}
		s->st.temp_bytes += s->block;
		memmove(b->buf, limit, over);
		b->ap = b->buf + over;
		phase(s, prev);
	}
	return 0;
}

/* ---------------------------------------------------------------------- */
/* Insertion                                                              */
/* ---------------------------------------------------------------------- */

static uchar *vbin_new(bds_sorter *s, vbin_hdr *h) {
	h->base = mem_alloc(s, s->level_size[0] + s->pad);
	h->count = 0;
	h->level = 0;
	if (h->base != NULL) {
		s->vbins++;
		note_counts(s);
	}
	return h->base;
}

static void vbin_free(bds_sorter *s, uchar *base, uint32_t level) {
	mem_free(s, base, s->level_size[level] + s->pad);
	s->vbins--;
}

/* Double a vbin's capacity; `end` is the end of its strings.
 * Returns the new end, or NULL. */
static uchar *vbin_grow(bds_sorter *s, vbin_hdr *h, uchar *end) {
	if (h->level == s->max_level) {
		fail(s, "internal error: bin overflow");
		return NULL;
	}
	size_t used = (size_t)(end - h->base);
	uchar *buf = mem_alloc(s, s->level_size[h->level + 1] + s->pad);
	if (buf == NULL) {
		return NULL;
	}
	memcpy(buf, h->base, used);
	mem_free(s, h->base, s->level_size[h->level] + s->pad);
	h->base = buf;
	h->level++;
	return buf + used;
}

/*
 * Replace the full vbin at parent->slot[ch], whose strings are [base, end),
 * by a new node, distributing the strings into bins below it (bdsBurst).
 */
static int burst(bds_sorter *s, node *parent, int ch, uchar *base, uchar *end,
                 uint32_t level) {
	for (;;) {
		node *nu = node_new(s);
		if (nu == NULL) {
			return -1;
		}
		parent->slot[ch] = nu;
		const uchar *b = base;
		size_t new_bins = 0;
		int again = 0;
		while (b < end) {
			int c = *b++;
			if (c == 0) {
				nu->nulls++;
				continue;
			}
			vbin_hdr h;
			uchar *t = nu->slot[c];
			if (t == NULL) {
				if ((t = vbin_new(s, &h)) == NULL) {
					return -1;
				}
				new_bins++;
			} else {
				memcpy(&h, t, sizeof h);
			}
			while ((*t++ = *b++) != 0) {
			}
			h.count++;
			if (t > h.base + s->level_size[h.level]) {
				if (b == end && new_bins == 1 && s->node_count < s->node_limit) {
					/* Every string went to this one bin, which is now
					 * full too: burst it right away instead of growing. */
					vbin_free(s, base, level);
					parent = nu;
					ch = c;
					base = h.base;
					end = t;
					level = h.level;
					again = 1;
					break;
				}
				if ((t = vbin_grow(s, &h, t)) == NULL) {
					return -1;
				}
			}
			memcpy(t, &h, sizeof h);
			nu->slot[c] = t;
		}
		if (!again) {
			vbin_free(s, base, level);
			return 0;
		}
	}
}

/*
 * Insert the keys in [b, end) into the trie below root.  Each key ends with
 * `term`: the delimiter when loading input (bdsAddKeysD), or NUL when
 * reloading a bin's strings during output (bdsAddKeys), which also uses a
 * different burst policy.
 */
static inline int insert_keys(bds_sorter *s, node *root, const uchar *b,
                              const uchar *end, const int term, const int loading) {
	const uint32_t burst_level = loading ? s->max_level : s->burst_level;
	const size_t bin_limit = loading ? s->file_limit : 2 * s->file_limit;

	if (reserve(s, RESERVE) < 0) {
		return -1;
	}
	while (b < end) {
		const uchar *key = b;
		node *nd = root;
		void *v;
		int c;
		for (;;) {
			c = *b++;
			v = nd->slot[c];
			if (!is_node(s, v)) {
				break;
			}
			nd = v;
		}
		if (c == term) {
			nd->nulls++;
		} else if (v == NULL) {
			vbin_hdr h;
			int slot = c;
			uchar *t = vbin_new(s, &h);
			if (t == NULL) {
				return -1;
			}
			while ((c = *b++) != term) {
				*t++ = (uchar)c;
			}
			*t++ = 0;
			h.count = 1;
			memcpy(t, &h, sizeof h);
			nd->slot[slot] = t;
		} else if (is_bin(s, v)) {
			bin *bn = v;
			uchar *t = bn->ap;
			while ((c = *b++) != term) {
				*t++ = (uchar)c;
			}
			*t++ = 0;
			bn->count++;
			if (t > bn->buf + s->block) {
				if (bin_overflow(s, bn, t) < 0) {
					return -1;
				}
			} else {
				bn->ap = t;
			}
		} else {
			vbin_hdr h;
			uchar *t = v;
			memcpy(&h, t, sizeof h);
			int slot = c;
			while ((c = *b++) != term) {
				*t++ = (uchar)c;
			}
			*t++ = 0;
			h.count++;
			uchar *limit = h.base + s->level_size[h.level];
			if (t > limit) {
				size_t used = (size_t)(t - h.base);
				if (h.level == burst_level &&
				    used * s->file_limit > s->trie_bytes &&
				    s->node_count < s->node_limit &&
				    s->vbins + s->sbins + s->fbins < bin_limit) {
					if (burst(s, nd, slot, h.base, t, h.level) < 0) {
						return -1;
					}
					s->trie_bytes += (uint64_t)(b - key);
					continue;
				}
				if (h.level == s->max_level) {
					bin *bn = make_sink_bin(s, h.base, limit, t, h.count);
					if (bn == NULL) {
						return -1;
					}
					nd->slot[slot] = bn;
					s->trie_bytes += (uint64_t)(b - key);
					continue;
				}
				if ((t = vbin_grow(s, &h, t)) == NULL) {
					return -1;
				}
			}
			memcpy(t, &h, sizeof h);
			nd->slot[slot] = t;
		}
		s->trie_bytes += (uint64_t)(b - key);
	}
	return 0;
}

/* ---------------------------------------------------------------------- */
/* Reloading bins into sub-tries during output                            */
/* ---------------------------------------------------------------------- */

/*
 * Insert the NUL-terminated strings in [p, q) into the trie below rt.  A
 * string may be split between consecutive chunks; its first part is kept in
 * s->carry_buf between calls.
 */
static int reload_chunk(bds_sorter *s, node *rt, size_t *clen,
                        const uchar *p, const uchar *q) {
	uchar *carry = s->carry_buf;
	if (*clen > 0) {
		const uchar *z = memchr(p, 0, (size_t)(q - p));
		size_t n = z == NULL ? (size_t)(q - p) : (size_t)(z - p) + 1;
		if (*clen + n > s->pad) {
			return fail(s, "internal error: string split across blocks too long");
		}
		memcpy(carry + *clen, p, n);
		*clen += n;
		if (z == NULL) {
			return 0;
		}
		if (insert_keys(s, rt, carry, carry + *clen, 0, 0) < 0) {
			return -1;
		}
		*clen = 0;
		p = z + 1;
	}
	const uchar *last = q;
	while (last > p && last[-1] != 0) {
		last--;
	}
	if (last > p && insert_keys(s, rt, p, last, 0, 0) < 0) {
		return -1;
	}
	size_t tail = (size_t)(q - last);
	if (tail > s->pad) {
		return fail(s, "internal error: string split across blocks too long");
	}
	memcpy(carry, last, tail);
	*clen = tail;
	return 0;
}

static ssize_t read_full(int fd, uchar *buf, size_t n) {
	size_t got = 0;
	while (got < n) {
		ssize_t r = read(fd, buf + got, n - got);
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			return -1;
		}
		if (r == 0) {
			break;
		}
		got += (size_t)r;
	}
	return (ssize_t)got;
}

/* Build a sub-trie from the strings of a sink or file bin, then release the
 * bin (bdsAddSink and bdsAddTFile). */
static node *reload_bin(bds_sorter *s, bin *b) {
	node *rt = node_new(s);
	if (rt == NULL) {
		return NULL;
	}
	s->pending = rt;
	s->trie_bytes = 0;
	size_t clen = 0;
	if (b->fd < 0) {
		phase(s, PH_INSERT);
		heap_remove(s, b);
		s->sbins--;
		for (sink *k = b->head, *next; k != NULL; k = next) {
			next = k->next;
			if (reload_chunk(s, rt, &clen, k->buf, k->buf + s->block) < 0) {
				return NULL;
			}
			mem_free(s, k->buf, s->sink_size);
			mem_free(s, k, sizeof *k);
			s->sinks--;
			b->head = next;
		}
		b->tail = NULL;
		if (reload_chunk(s, rt, &clen, b->buf, b->ap) < 0) {
			return NULL;
		}
	} else {
		phase(s, PH_TEMP_WRITE);
		if (write_all(s, b->fd, b->buf, (size_t)(b->ap - b->buf)) < 0) {
			return NULL;
		}
		s->st.temp_bytes += (uint64_t)(b->ap - b->buf);
		if (lseek(b->fd, 0, SEEK_SET) < 0) {
			fail(s, "rewinding temporary file: %s", strerror(errno));
			return NULL;
		}
		for (;;) {
			phase(s, PH_TEMP_READ);
			ssize_t n = read_full(b->fd, b->buf, s->block);
			if (n < 0) {
				fail(s, "reading temporary file: %s", strerror(errno));
				return NULL;
			}
			if (n == 0) {
				break;
			}
			phase(s, PH_INSERT);
			if (reload_chunk(s, rt, &clen, b->buf, b->buf + n) < 0) {
				return NULL;
			}
		}
		close(b->fd);
		b->fd = -1;
		s->fbins--;
	}
	if (clen != 0) {
		fail(s, "internal error: bin ends inside a string");
		return NULL;
	}
	mem_free(s, b->buf, s->sink_size);
	bin_free(s, b);
	s->pending = NULL;
	return rt;
}

/* Build a sub-trie from a vbin with too many strings to sort in cache. */
static node *reload_vbin(bds_sorter *s, uchar *tail) {
	vbin_hdr h;
	memcpy(&h, tail, sizeof h);
	node *rt = node_new(s);
	if (rt == NULL) {
		return NULL;
	}
	s->pending = rt;
	s->trie_bytes = 0;
	phase(s, PH_INSERT);
	if (insert_keys(s, rt, h.base, tail, 0, 0) < 0) {
		return NULL;
	}
	vbin_free(s, h.base, h.level);
	s->pending = NULL;
	return rt;
}

/* ---------------------------------------------------------------------- */
/* Output                                                                 */
/* ---------------------------------------------------------------------- */

static int flush_output(bds_sorter *s) {
	if (s->olen > 0) {
		if (fwrite(s->obuf, 1, s->olen, s->out) != s->olen) {
			return fail(s, "writing output: %s", strerror(errno));
		}
		s->st.bytes_out += s->olen;
		s->olen = 0;
	}
	return 0;
}

/* Write prefix[0..depth), then byte c (if not negative), then the
 * NUL-terminated string str (if not NULL), then the delimiter.  The whole
 * key is at most max_key bytes, so it fits in the buffer's slack. */
static inline int put_key(bds_sorter *s, size_t depth, int c, const uchar *str) {
	uchar *o = s->obuf + s->olen;
	memcpy(o, s->prefix, depth);
	o += depth;
	if (c >= 0) {
		*o++ = (uchar)c;
	}
	if (str != NULL) {
		while (*str != 0) {
			*o++ = *str++;
		}
	}
	*o++ = (uchar)s->delim;
	s->olen = (size_t)(o - s->obuf);
	return s->olen >= s->block ? flush_output(s) : 0;
}

/* Sort a vbin's strings and write them out, then free it. */
static int write_vbin(bds_sorter *s, uchar *tail, size_t depth, int c) {
	vbin_hdr h;
	memcpy(&h, tail, sizeof h);
	phase(s, PH_SORT);
	uchar *p = h.base;
	for (uint32_t i = 0; i < h.count; i++) {
		s->ptrs[i] = p;
		p += strlen((char *)p) + 1;
	}
	if (mkqsort(s->ptrs, h.count, 0) < 0) {
		return fail(s, "out of memory");
	}
	phase(s, PH_WRITE);
	for (uint32_t i = 0; i < h.count; i++) {
		if (put_key(s, depth, c, s->ptrs[i]) < 0) {
			return -1;
		}
	}
	vbin_free(s, h.base, h.level);
	return 0;
}

/*
 * Walk the trie depth first in byte order, writing every key (bdsSrt).
 * Nodes are released as they are finished.  Each node's parent pointer and
 * the prefix array stand in for a recursion stack.
 */
static int emit(bds_sorter *s, node *root) {
	node *nd = root;
	size_t depth = 0;
	int c = -1; /* -1: this node's own keys have not been written yet */

	root->parent = NULL;
	for (;;) {
		if (c < 0) {
			if (nd->nulls > 0) {
				phase(s, PH_WRITE);
				for (; nd->nulls > 0; nd->nulls--) {
					if (put_key(s, depth, -1, NULL) < 0) {
						return -1;
					}
				}
			}
			c = 1;
		}
		node *child = NULL;
		for (; c < NSLOTS; c++) {
			void *v = nd->slot[c];
			if (v == NULL) {
				continue;
			}
			phase(s, PH_SORT);
			if (is_node(s, v)) {
				child = v;
			} else if (is_bin(s, v)) {
				child = reload_bin(s, v);
			} else {
				vbin_hdr h;
				memcpy(&h, v, sizeof h);
				if (h.count <= s->max_count) {
					if (write_vbin(s, v, depth, c) < 0) {
						return -1;
					}
					nd->slot[c] = NULL;
					continue;
				}
				child = reload_vbin(s, v);
			}
			if (child == NULL) {
				return -1;
			}
			nd->slot[c] = child;
			break;
		}
		if (child != NULL) {
			child->parent = nd;
			s->prefix[depth++] = (uchar)c;
			nd = child;
			c = -1;
			continue;
		}
		node *parent = nd->parent;
		node_free(s, nd);
		if (parent == NULL) {
			return 0;
		}
		nd = parent;
		c = s->prefix[--depth];
		nd->slot[c] = NULL;
		c++;
	}
}

/* ---------------------------------------------------------------------- */
/* Input                                                                  */
/* ---------------------------------------------------------------------- */

/* Check that [p, q), which ends with a delimiter, holds valid keys. */
static int check_keys(bds_sorter *s, const uchar *p, const uchar *q) {
	if (memchr(p, 0, (size_t)(q - p)) != NULL) {
		return fail(s, "input contains a NUL byte, which is not supported");
	}
	while (p < q) {
		const uchar *d = memchr(p, s->delim, (size_t)(q - p));
		if ((size_t)(d - p) > s->max_key) {
			return fail(s, "line %llu is longer than the maximum key length (%zu bytes)",
			            (unsigned long long)s->st.keys + 1, s->max_key);
		}
		s->st.keys++;
		p = d + 1;
	}
	return 0;
}

/*
 * Process n new bytes at ibuf + pad.  Complete keys, including one that
 * began in the previous chunk, go into the trie; an incomplete key at the
 * end is moved in front of ibuf + pad to be completed by the next chunk.
 */
static int feed(bds_sorter *s, size_t n) {
	uchar *start = s->ibuf + s->pad - s->carry;
	uchar *end = s->ibuf + s->pad + n;
	uchar *last = end;
	while (last > start && last[-1] != s->delim) {
		last--;
	}
	if (last > start && check_keys(s, start, last) < 0) {
		return -1;
	}
	size_t tail = (size_t)(end - last);
	if (tail > s->max_key) {
		return fail(s, "line %llu is longer than the maximum key length (%zu bytes)",
		            (unsigned long long)s->st.keys + 1, s->max_key);
	}
	if (last > start) {
		phase(s, PH_INSERT);
		if (insert_keys(s, s->root, start, last, s->delim, 1) < 0) {
			return -1;
		}
	}
	memmove(s->ibuf + s->pad - tail, last, tail);
	s->carry = tail;
	return 0;
}

/* End of an input: terminate a final key that lacks a delimiter. */
static int finish_input(bds_sorter *s) {
	if (s->carry > 0) {
		s->ibuf[s->pad] = (uchar)s->delim;
		if (feed(s, 1) < 0) {
			return -1;
		}
	}
	phase(s, PH_NONE);
	return 0;
}

static int check_usable(bds_sorter *s) {
	if (s->err[0] != '\0') {
		return -1;
	}
	if (s->written) {
		return fail(s, "keys have already been written");
	}
	return 0;
}

int bds_add(bds_sorter *s, FILE *in) {
	if (check_usable(s) < 0) {
		return -1;
	}
	for (;;) {
		phase(s, PH_READ);
		size_t n = fread(s->ibuf + s->pad, 1, s->block, in);
		if (n == 0) {
			break;
		}
		s->st.bytes_in += n;
		if (feed(s, n) < 0) {
			return -1;
		}
	}
	if (ferror(in)) {
		return fail(s, "reading input: %s", strerror(errno));
	}
	return finish_input(s);
}

int bds_add_buffer(bds_sorter *s, const void *data, size_t len) {
	const uchar *p = data;
	if (check_usable(s) < 0) {
		return -1;
	}
	while (len > 0) {
		size_t n = len < s->block ? len : s->block;
		phase(s, PH_READ);
		memcpy(s->ibuf + s->pad, p, n);
		s->st.bytes_in += n;
		if (feed(s, n) < 0) {
			return -1;
		}
		p += n;
		len -= n;
	}
	return finish_input(s);
}

int bds_write(bds_sorter *s, FILE *out) {
	if (check_usable(s) < 0) {
		return -1;
	}
	s->written = 1;
	s->out = out;
	node *root = s->root;
	s->root = NULL;
	s->walk_root = root;
	if (emit(s, root) < 0) {
		return -1;
	}
	s->walk_root = NULL;
	phase(s, PH_WRITE);
	if (flush_output(s) < 0) {
		return -1;
	}
	if (fflush(out) != 0) {
		return fail(s, "writing output: %s", strerror(errno));
	}
	phase(s, PH_NONE);
	s->st.leaked_memory = s->mem - s->fixed_mem;
	return 0;
}

/* ---------------------------------------------------------------------- */
/* Setup and teardown                                                     */
/* ---------------------------------------------------------------------- */

void bds_options_init(bds_options *opt) {
	memset(opt, 0, sizeof *opt);
	opt->memory_limit = (size_t)1 << 30;
	opt->cache_size = (size_t)1 << 20;
	opt->max_key_length = 511;
	opt->block_size = (size_t)1 << 19;
	opt->burst_level = 3;
	opt->max_temp_files = 256;
	opt->temp_dir = NULL;
	opt->delimiter = '\n';
}

static size_t next_pow2(size_t n) {
	size_t p = 1;
	while (p < n) {
		p <<= 1;
	}
	return p;
}

const char *bds_error(const bds_sorter *s) {
	return s->err;
}

void bds_get_stats(const bds_sorter *s, bds_stats *stats) {
	*stats = s->st;
}

bds_sorter *bds_new(const bds_options *opt, char *err, size_t errlen) {
	const char *problem = NULL;
	if (opt->delimiter <= 0 || opt->delimiter > 255) {
		problem = "the delimiter must be a byte value from 1 to 255";
	} else if (opt->max_key_length < 1 || opt->max_key_length > 4095) {
		problem = "the maximum key length must be from 1 to 4095 bytes";
	} else if (opt->cache_size < 4096) {
		problem = "the cache size must be at least 4 KiB";
	} else if (opt->block_size > ((size_t)1 << 30)) {
		problem = "the block size must be at most 1 GiB";
	} else if (opt->burst_level < 0) {
		problem = "the burst level must not be negative";
	} else if (opt->max_temp_files < 1) {
		problem = "the bucket limit must be at least 1";
	}
	if (problem != NULL) {
		if (err != NULL && errlen > 0) {
			snprintf(err, errlen, "%s", problem);
		}
		return NULL;
	}

	bds_sorter *s = calloc(1, sizeof *s);
	if (s == NULL) {
		if (err != NULL && errlen > 0) {
			snprintf(err, errlen, "out of memory");
		}
		return NULL;
	}

	s->delim = opt->delimiter;
	s->max_key = opt->max_key_length;
	/* The slack must hold the longest string plus a vbin header. */
	s->pad = next_pow2(s->max_key + 1);
	if (s->pad < 64) {
		s->pad = 64;
	}
	/*
	 * When a bin of the largest size bursts, one child may receive nearly
	 * all of its bytes; with blocks of at least pad^2 bytes the child
	 * always fits without needing a size larger than a block.
	 */
	s->block = next_pow2(opt->block_size);
	if (s->block < 4096) {
		s->block = 4096;
	}
	if (s->block < s->pad * s->pad) {
		s->block = s->pad * s->pad;
	}
	s->sink_size = s->block + s->pad;
	uint32_t lv = 0;
	for (size_t sz = s->pad; sz < s->block; sz <<= 1) {
		s->level_size[lv++] = sz;
	}
	s->level_size[lv] = s->block;
	s->max_level = lv;
	s->burst_level = (uint32_t)opt->burst_level;
	if (s->burst_level >= s->max_level) {
		s->burst_level = s->max_level - 1;
	}
	s->mem_limit = opt->memory_limit;
	s->max_count = opt->cache_size / 2 / sizeof(uchar *);

	size_t file_limit = (size_t)opt->max_temp_files;
	struct rlimit rl;
	if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
		size_t avail = rl.rlim_cur > 64 ? (size_t)rl.rlim_cur - 64 : 8;
		if (file_limit > avail) {
			file_limit = avail;
		}
	}
	s->file_limit = file_limit;

	/*
	 * The trie nodes and the bin records should fit in the cache.  The
	 * bins are budgeted for one block each within the memory limit.
	 */
	size_t bin_budget = s->mem_limit / (s->sink_size + sizeof(bin) + sizeof(sink));
	size_t bin_bytes = bin_budget * sizeof(bin);
	if (bin_bytes > opt->cache_size / 2) {
		bin_bytes = opt->cache_size / 2;
	}
	s->node_limit = (opt->cache_size - bin_bytes) / sizeof(node);
	if (s->node_limit < 8) {
		s->node_limit = 8;
	}
	/* Room beyond the limit for the root of every sub-trie on the path
	 * being written, which is never longer than a key. */
	s->node_capacity = s->node_limit + s->pad + 1;
	/* Every bin occupies a slot of some node. */
	s->bin_capacity = s->node_capacity * (NSLOTS - 1);

	const char *dir = opt->temp_dir;
	if (dir == NULL || dir[0] == '\0') {
		dir = getenv("TMPDIR");
	}
	if (dir == NULL || dir[0] == '\0') {
		dir = "/tmp";
	}
	s->temp_dir = strdup(dir);

	/* The pools are reserved address space, mostly untouched, so they are
	 * not charged against the memory limit. */
	s->nodes = malloc(s->node_capacity * sizeof(node));
	s->free_nodes = malloc(s->node_capacity * sizeof(node *));
	s->bins = malloc(s->bin_capacity * sizeof(bin));
	s->free_bins = malloc(s->bin_capacity * sizeof(bin *));
	s->heap = malloc(s->bin_capacity * sizeof(bin *));
	if (s->nodes != NULL && s->free_nodes != NULL) {
		for (size_t i = 0; i < s->node_capacity; i++) {
			s->free_nodes[i] = &s->nodes[i];
		}
	}
	if (s->bins != NULL && s->free_bins != NULL) {
		for (size_t i = 0; i < s->bin_capacity; i++) {
			s->free_bins[i] = &s->bins[i];
		}
	}

	s->ibuf = mem_alloc(s, s->pad + s->block + 1);
	s->obuf = mem_alloc(s, s->block + s->pad);
	s->prefix = mem_alloc(s, s->pad);
	s->carry_buf = mem_alloc(s, s->pad);
	s->ptrs = mem_alloc(s, (s->max_count + 1) * sizeof(uchar *));
	s->fixed_mem = s->mem;
	s->st.node_limit = s->node_limit;
	s->st.block_size = s->block;
	s->st.temp_file_limit = (int)s->file_limit;
	s->phase = PH_NONE;

	if (s->temp_dir == NULL || s->nodes == NULL || s->free_nodes == NULL ||
	    s->bins == NULL || s->free_bins == NULL || s->heap == NULL ||
	    s->ibuf == NULL || s->obuf == NULL || s->prefix == NULL ||
	    s->carry_buf == NULL || s->ptrs == NULL ||
	    (s->root = node_new(s)) == NULL) {
		if (err != NULL && errlen > 0) {
			snprintf(err, errlen, "out of memory");
		}
		bds_free(s);
		return NULL;
	}
	return s;
}

/* Release everything reachable from nd (used after errors). */
static void free_subtree(bds_sorter *s, node *nd) {
	for (int c = 0; c < NSLOTS; c++) {
		void *v = nd->slot[c];
		if (v == NULL) {
			continue;
		}
		if (is_node(s, v)) {
			free_subtree(s, v);
		} else if (is_bin(s, v)) {
			bin *b = v;
			for (sink *k = b->head, *next; k != NULL; k = next) {
				next = k->next;
				mem_free(s, k->buf, s->sink_size);
				mem_free(s, k, sizeof *k);
			}
			if (b->fd >= 0) {
				close(b->fd);
			}
			mem_free(s, b->buf, s->sink_size);
		} else {
			vbin_hdr h;
			memcpy(&h, v, sizeof h);
			mem_free(s, h.base, s->level_size[h.level] + s->pad);
		}
	}
}

void bds_free(bds_sorter *s) {
	if (s == NULL) {
		return;
	}
	if (s->root != NULL) {
		free_subtree(s, s->root);
	}
	if (s->walk_root != NULL) {
		free_subtree(s, s->walk_root);
	}
	if (s->pending != NULL) {
		free_subtree(s, s->pending);
	}
	mem_free(s, s->ibuf, s->pad + s->block + 1);
	mem_free(s, s->obuf, s->block + s->pad);
	mem_free(s, s->prefix, s->pad);
	mem_free(s, s->carry_buf, s->pad);
	mem_free(s, s->ptrs, (s->max_count + 1) * sizeof(uchar *));
	free(s->nodes);
	free(s->free_nodes);
	free(s->bins);
	free(s->free_bins);
	free(s->heap);
	free(s->temp_dir);
	free(s);
}
