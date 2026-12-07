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
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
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

/*
 * Settings derived from bds_options when the sorter is created.  They never
 * change afterwards, so every arena keeps its own copy.
 */
typedef struct config {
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
	size_t mem_limit;    /* memory limit for the whole sorter */
	size_t node_limit;   /* bursting stops at this many nodes */
	size_t node_capacity;
	size_t bin_capacity;
	int threads;         /* threads for the output phase */
	char *temp_dir;
} config;

/* Memory in use by all of a sorter's arenas together, which is what the
 * memory limit applies to. */
typedef struct shared {
	atomic_size_t mem;
	atomic_size_t peak;
} shared;

typedef struct par par;
typedef struct oblock oblock;

/*
 * Everything one thread needs to load keys into a trie or to write a trie
 * out: its own node and bin pools, spill heap, memory account, buffers,
 * statistics, and error.  Arenas share nothing but their configuration, so
 * separate arenas can work in parallel without locking.
 */
typedef struct arena {
	config cfg;
	shared *sh;          /* the one thing all arenas update; atomically */

	/* Node pool.  Slots are classified by address, so nodes and bins
	 * come from contiguous pools. */
	node *nodes;
	node **free_nodes;   /* stack of unused nodes */
	size_t node_count;   /* nodes in use */

	/* Bin pool and the max-heap of sink bins ordered by nblocks. */
	bin *bins;
	bin **free_bins;
	size_t bin_count;
	bin **heap;
	size_t heap_len;

	size_t vbins, sbins, fbins, sinks;
	size_t mem;          /* this arena's part of sh->mem */
	size_t fixed_mem;    /* memory in buffers that live as long as the arena */
	uint64_t trie_bytes; /* bytes inserted into the current (sub-)trie */

	node *root;          /* trie being loaded */
	node *walk_root;     /* trie being written */
	node *pending;       /* sub-trie being built from a bin */
	uchar *ibuf;         /* input: pad bytes of carry space + a block */
	size_t carry;        /* bytes of an incomplete key before ibuf + pad */
	uchar *prefix;       /* output: bytes leading to the current node */
	uchar **ptrs;        /* output: strings of the bin being sorted */
	uchar *carry_buf;    /* output: string split between two blocks */
	uchar *obuf;         /* output buffer: block + pad bytes */
	size_t olen;
	FILE *out;           /* where flush_output writes; NULL in a worker */

	/* Output workers only (see "Parallel output"). */
	par *par;
	oblock *cur;         /* the output block obuf belongs to, or NULL */
	size_t task;         /* task being worked on */

	bds_stats st;
	enum phase phase;
	struct timespec mark;
	char err[256];
} arena;

struct bds_sorter {
	config cfg;
	shared *sh;          /* allocated separately so const sorters can read it */
	arena *main;         /* loads all input; writes output if single-threaded */
	int written;
	char err[256];       /* misuse of the API; arena errors are separate */
};

/* ---------------------------------------------------------------------- */
/* Utilities                                                              */
/* ---------------------------------------------------------------------- */

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static int fail(arena *a, const char *fmt, ...) {
	if (a->err[0] == '\0') {
		va_list ap;
		va_start(ap, fmt);
		vsnprintf(a->err, sizeof a->err, fmt, ap);
		va_end(ap);
	}
	return -1;
}

/* strerror is not thread safe; this is. */
static const char *errmsg(int e, char *buf, size_t n) {
	if (strerror_r(e, buf, n) != 0) {
		snprintf(buf, n, "error %d", e);
	}
	return buf;
}

static double elapsed(const struct timespec *a, const struct timespec *b) {
	return (double)(b->tv_sec - a->tv_sec) + (double)(b->tv_nsec - a->tv_nsec) / 1e9;
}

/* Charge the time since the last switch to the current phase, then switch. */
static enum phase phase(arena *a, enum phase next) {
	enum phase prev = a->phase;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	double t = elapsed(&a->mark, &now);
	switch (prev) {
	case PH_READ: a->st.read_time += t; break;
	case PH_INSERT: a->st.insert_time += t; break;
	case PH_SORT: a->st.sort_time += t; break;
	case PH_WRITE: a->st.write_time += t; break;
	case PH_TEMP_WRITE: a->st.temp_write_time += t; break;
	case PH_TEMP_READ: a->st.temp_read_time += t; break;
	default: break;
	}
	if (prev != PH_NONE) {
		a->st.total_time += t;
	}
	a->mark = now;
	a->phase = next;
	return prev;
}

static void sh_add(shared *sh, size_t n) {
	size_t total = atomic_fetch_add_explicit(&sh->mem, n, memory_order_relaxed) + n;
	size_t peak = atomic_load_explicit(&sh->peak, memory_order_relaxed);
	while (total > peak &&
	       !atomic_compare_exchange_weak_explicit(&sh->peak, &peak, total,
	                                              memory_order_relaxed,
	                                              memory_order_relaxed)) {
	}
}

static void sh_sub(shared *sh, size_t n) {
	atomic_fetch_sub_explicit(&sh->mem, n, memory_order_relaxed);
}

static void *mem_alloc(arena *a, size_t n) {
	void *p = malloc(n);
	if (p == NULL) {
		fail(a, "out of memory");
		return NULL;
	}
	a->mem += n;
	sh_add(a->sh, n);
	return p;
}

static void mem_free(arena *a, void *p, size_t n) {
	if (p != NULL) {
		free(p);
		a->mem -= n;
		sh_sub(a->sh, n);
	}
}

#define MAX(a, b) ((a) > (b) ? (a) : (b))

static void note_counts(arena *a) {
	a->st.max_nodes = MAX(a->st.max_nodes, a->node_count);
	a->st.max_vbins = MAX(a->st.max_vbins, a->vbins);
	a->st.max_sbins = MAX(a->st.max_sbins, a->sbins);
	a->st.max_sinks = MAX(a->st.max_sinks, a->sinks);
	a->st.max_fbins = MAX(a->st.max_fbins, a->fbins);
}

static int write_all(arena *a, int fd, const uchar *p, size_t n) {
	while (n > 0) {
		ssize_t w = write(fd, p, n);
		if (w < 0) {
			if (errno == EINTR) {
				continue;
			}
			char eb[128];
			return fail(a, "writing temporary file: %s", errmsg(errno, eb, sizeof eb));
		}
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

static int temp_file(arena *a) {
	size_t len = strlen(a->cfg.temp_dir) + 32;
	char *path = malloc(len);
	if (path == NULL) {
		return fail(a, "out of memory");
	}
	snprintf(path, len, "%s/bdsort.XXXXXX", a->cfg.temp_dir);
	int fd = mkstemp(path);
	if (fd < 0) {
		char eb[128];
		fail(a, "creating temporary file in %s: %s", a->cfg.temp_dir,
		     errmsg(errno, eb, sizeof eb));
	} else {
		unlink(path); /* removed automatically when closed */
	}
	free(path);
	return fd;
}

/* ---------------------------------------------------------------------- */
/* Node and bin pools                                                     */
/* ---------------------------------------------------------------------- */

static inline int is_node(const arena *a, const void *p) {
	uintptr_t addr = (uintptr_t)p;
	return addr >= (uintptr_t)a->nodes &&
	       addr < (uintptr_t)(a->nodes + a->cfg.node_capacity);
}

static inline int is_bin(const arena *a, const void *p) {
	uintptr_t addr = (uintptr_t)p;
	return addr >= (uintptr_t)a->bins &&
	       addr < (uintptr_t)(a->bins + a->cfg.bin_capacity);
}

static node *node_new(arena *a) {
	if (a->node_count == a->cfg.node_capacity) {
		fail(a, "out of trie nodes");
		return NULL;
	}
	node *nd = a->free_nodes[a->node_count++];
	memset(nd, 0, sizeof *nd);
	note_counts(a);
	return nd;
}

static void node_free(arena *a, node *nd) {
	a->free_nodes[--a->node_count] = nd;
}

static bin *bin_new(arena *a) {
	if (a->bin_count == a->cfg.bin_capacity) {
		fail(a, "out of bins");
		return NULL;
	}
	bin *b = a->free_bins[a->bin_count++];
	memset(b, 0, sizeof *b);
	b->fd = -1;
	return b;
}

static void bin_free(arena *a, bin *b) {
	a->free_bins[--a->bin_count] = b;
}

/* Max-heap of in-memory sink bins keyed on nblocks. */

static void heap_set(arena *a, size_t i, bin *b) {
	a->heap[i] = b;
	b->heap_index = i;
}

static void heap_up(arena *a, size_t i) {
	bin *b = a->heap[i];
	while (i > 0) {
		size_t parent = (i - 1) / 2;
		if (a->heap[parent]->nblocks >= b->nblocks) {
			break;
		}
		heap_set(a, i, a->heap[parent]);
		i = parent;
	}
	heap_set(a, i, b);
}

static void heap_down(arena *a, size_t i) {
	bin *b = a->heap[i];
	for (;;) {
		size_t c = 2 * i + 1;
		if (c >= a->heap_len) {
			break;
		}
		if (c + 1 < a->heap_len && a->heap[c + 1]->nblocks > a->heap[c]->nblocks) {
			c++;
		}
		if (b->nblocks >= a->heap[c]->nblocks) {
			break;
		}
		heap_set(a, i, a->heap[c]);
		i = c;
	}
	heap_set(a, i, b);
}

static void heap_push(arena *a, bin *b) {
	heap_set(a, a->heap_len++, b);
	heap_up(a, a->heap_len - 1);
}

static void heap_remove(arena *a, bin *b) {
	size_t i = b->heap_index;
	bin *last = a->heap[--a->heap_len];
	if (last != b) {
		heap_set(a, i, last);
		heap_up(a, i);
		heap_down(a, last->heap_index);
	}
}

/* ---------------------------------------------------------------------- */
/* Sink bins and file bins                                                */
/* ---------------------------------------------------------------------- */

/* Move a sink bin's full blocks to a new temporary file (bdsNuFBin). */
static int spill(arena *a, bin *b) {
	enum phase prev = phase(a, PH_TEMP_WRITE);
	int fd = temp_file(a);
	if (fd < 0) {
		return -1;
	}
	heap_remove(a, b);
	b->fd = fd;
	a->sbins--;
	a->fbins++;
	note_counts(a);
	for (sink *k = b->head, *next; k != NULL; k = next) {
		next = k->next;
		if (write_all(a, fd, k->buf, a->cfg.block) < 0) {
			return -1;
		}
		a->st.temp_bytes += a->cfg.block;
		mem_free(a, k->buf, a->cfg.sink_size);
		mem_free(a, k, sizeof *k);
		a->sinks--;
		b->head = next;
	}
	b->tail = NULL;
	phase(a, prev);
	return 0;
}

/*
 * Spill the largest sink bins until `need` more bytes fit (bdsGetMem).  The
 * limit is on the memory of all arenas, but an arena can only spill its own
 * bins.  The limit is soft: if nothing is left to spill, carry on regardless.
 */
static int reserve(arena *a, size_t need) {
	while (atomic_load_explicit(&a->sh->mem, memory_order_relaxed) + need >
	           a->cfg.mem_limit &&
	       a->heap_len > 0) {
		if (spill(a, a->heap[0]) < 0) {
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
static bin *make_sink_bin(arena *a, uchar *base, uchar *limit, uchar *end,
                          uint64_t count) {
	bin *b = bin_new(a);
	sink *k = mem_alloc(a, sizeof *k);
	uchar *buf = mem_alloc(a, a->cfg.sink_size);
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
	a->vbins--;
	a->sbins++;
	a->sinks++;
	note_counts(a);
	heap_push(a, b);
	return b;
}

/* A sink or file bin's active block overflowed at `end` (bdsGroBin). */
static int bin_overflow(arena *a, bin *b, uchar *end) {
	uchar *limit = b->buf + a->cfg.block;
	size_t over = (size_t)(end - limit);
	b->nblocks++;
	if (b->fd < 0) {
		sink *k = mem_alloc(a, sizeof *k);
		uchar *buf = mem_alloc(a, a->cfg.sink_size);
		if (k == NULL || buf == NULL) {
			return -1;
		}
		k->buf = b->buf;
		k->next = NULL;
		b->tail->next = k;
		b->tail = k;
		a->sinks++;
		note_counts(a);
		memcpy(buf, limit, over);
		b->buf = buf;
		b->ap = buf + over;
		heap_up(a, b->heap_index);
	} else {
		enum phase prev = phase(a, PH_TEMP_WRITE);
		if (write_all(a, b->fd, b->buf, a->cfg.block) < 0) {
			return -1;
		}
		a->st.temp_bytes += a->cfg.block;
		memmove(b->buf, limit, over);
		b->ap = b->buf + over;
		phase(a, prev);
	}
	return 0;
}

/* ---------------------------------------------------------------------- */
/* Insertion                                                              */
/* ---------------------------------------------------------------------- */

static uchar *vbin_new(arena *a, vbin_hdr *h) {
	h->base = mem_alloc(a, a->cfg.level_size[0] + a->cfg.pad);
	h->count = 0;
	h->level = 0;
	if (h->base != NULL) {
		a->vbins++;
		note_counts(a);
	}
	return h->base;
}

static void vbin_free(arena *a, uchar *base, uint32_t level) {
	mem_free(a, base, a->cfg.level_size[level] + a->cfg.pad);
	a->vbins--;
}

/* Double a vbin's capacity; `end` is the end of its strings.
 * Returns the new end, or NULL. */
static uchar *vbin_grow(arena *a, vbin_hdr *h, uchar *end) {
	if (h->level == a->cfg.max_level) {
		fail(a, "internal error: bin overflow");
		return NULL;
	}
	size_t used = (size_t)(end - h->base);
	uchar *buf = mem_alloc(a, a->cfg.level_size[h->level + 1] + a->cfg.pad);
	if (buf == NULL) {
		return NULL;
	}
	memcpy(buf, h->base, used);
	mem_free(a, h->base, a->cfg.level_size[h->level] + a->cfg.pad);
	h->base = buf;
	h->level++;
	return buf + used;
}

/*
 * Replace the full vbin at parent->slot[ch], whose strings are [base, end),
 * by a new node, distributing the strings into bins below it (bdsBurst).
 */
static int burst(arena *a, node *parent, int ch, uchar *base, uchar *end,
                 uint32_t level) {
	for (;;) {
		node *nu = node_new(a);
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
				if ((t = vbin_new(a, &h)) == NULL) {
					return -1;
				}
				new_bins++;
			} else {
				memcpy(&h, t, sizeof h);
			}
			while ((*t++ = *b++) != 0) {
			}
			h.count++;
			if (t > h.base + a->cfg.level_size[h.level]) {
				if (b == end && new_bins == 1 && a->node_count < a->cfg.node_limit) {
					/* Every string went to this one bin, which is now
					 * full too: burst it right away instead of growing. */
					vbin_free(a, base, level);
					parent = nu;
					ch = c;
					base = h.base;
					end = t;
					level = h.level;
					again = 1;
					break;
				}
				if ((t = vbin_grow(a, &h, t)) == NULL) {
					return -1;
				}
			}
			memcpy(t, &h, sizeof h);
			nu->slot[c] = t;
		}
		if (!again) {
			vbin_free(a, base, level);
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
static inline int insert_keys(arena *a, node *root, const uchar *b,
                              const uchar *end, const int term, const int loading) {
	const uint32_t burst_level = loading ? a->cfg.max_level : a->cfg.burst_level;
	const size_t bin_limit = loading ? a->cfg.file_limit : 2 * a->cfg.file_limit;

	if (reserve(a, RESERVE) < 0) {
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
			if (!is_node(a, v)) {
				break;
			}
			nd = v;
		}
		if (c == term) {
			nd->nulls++;
		} else if (v == NULL) {
			vbin_hdr h;
			int slot = c;
			uchar *t = vbin_new(a, &h);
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
		} else if (is_bin(a, v)) {
			bin *bn = v;
			uchar *t = bn->ap;
			while ((c = *b++) != term) {
				*t++ = (uchar)c;
			}
			*t++ = 0;
			bn->count++;
			if (t > bn->buf + a->cfg.block) {
				if (bin_overflow(a, bn, t) < 0) {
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
			uchar *limit = h.base + a->cfg.level_size[h.level];
			if (t > limit) {
				size_t used = (size_t)(t - h.base);
				if (h.level == burst_level &&
				    used * a->cfg.file_limit > a->trie_bytes &&
				    a->node_count < a->cfg.node_limit &&
				    a->vbins + a->sbins + a->fbins < bin_limit) {
					if (burst(a, nd, slot, h.base, t, h.level) < 0) {
						return -1;
					}
					a->trie_bytes += (uint64_t)(b - key);
					continue;
				}
				if (h.level == a->cfg.max_level) {
					bin *bn = make_sink_bin(a, h.base, limit, t, h.count);
					if (bn == NULL) {
						return -1;
					}
					nd->slot[slot] = bn;
					a->trie_bytes += (uint64_t)(b - key);
					continue;
				}
				if ((t = vbin_grow(a, &h, t)) == NULL) {
					return -1;
				}
			}
			memcpy(t, &h, sizeof h);
			nd->slot[slot] = t;
		}
		a->trie_bytes += (uint64_t)(b - key);
	}
	return 0;
}

/* ---------------------------------------------------------------------- */
/* Reloading bins into sub-tries during output                            */
/* ---------------------------------------------------------------------- */

/*
 * Insert the NUL-terminated strings in [p, q) into the trie below rt.  A
 * string may be split between consecutive chunks; its first part is kept in
 * a->carry_buf between calls.
 */
static int reload_chunk(arena *a, node *rt, size_t *clen,
                        const uchar *p, const uchar *q) {
	uchar *carry = a->carry_buf;
	if (*clen > 0) {
		const uchar *z = memchr(p, 0, (size_t)(q - p));
		size_t n = z == NULL ? (size_t)(q - p) : (size_t)(z - p) + 1;
		if (*clen + n > a->cfg.pad) {
			return fail(a, "internal error: string split across blocks too long");
		}
		memcpy(carry + *clen, p, n);
		*clen += n;
		if (z == NULL) {
			return 0;
		}
		if (insert_keys(a, rt, carry, carry + *clen, 0, 0) < 0) {
			return -1;
		}
		*clen = 0;
		p = z + 1;
	}
	const uchar *last = q;
	while (last > p && last[-1] != 0) {
		last--;
	}
	if (last > p && insert_keys(a, rt, p, last, 0, 0) < 0) {
		return -1;
	}
	size_t tail = (size_t)(q - last);
	if (tail > a->cfg.pad) {
		return fail(a, "internal error: string split across blocks too long");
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
static node *reload_bin(arena *a, bin *b) {
	node *rt = node_new(a);
	if (rt == NULL) {
		return NULL;
	}
	a->pending = rt;
	a->trie_bytes = 0;
	size_t clen = 0;
	if (b->fd < 0) {
		phase(a, PH_INSERT);
		heap_remove(a, b);
		a->sbins--;
		for (sink *k = b->head, *next; k != NULL; k = next) {
			next = k->next;
			if (reload_chunk(a, rt, &clen, k->buf, k->buf + a->cfg.block) < 0) {
				return NULL;
			}
			mem_free(a, k->buf, a->cfg.sink_size);
			mem_free(a, k, sizeof *k);
			a->sinks--;
			b->head = next;
		}
		b->tail = NULL;
		if (reload_chunk(a, rt, &clen, b->buf, b->ap) < 0) {
			return NULL;
		}
	} else {
		phase(a, PH_TEMP_WRITE);
		if (write_all(a, b->fd, b->buf, (size_t)(b->ap - b->buf)) < 0) {
			return NULL;
		}
		a->st.temp_bytes += (uint64_t)(b->ap - b->buf);
		if (lseek(b->fd, 0, SEEK_SET) < 0) {
			char eb[128];
			fail(a, "rewinding temporary file: %s", errmsg(errno, eb, sizeof eb));
			return NULL;
		}
		for (;;) {
			phase(a, PH_TEMP_READ);
			ssize_t n = read_full(b->fd, b->buf, a->cfg.block);
			if (n < 0) {
				char eb[128];
				fail(a, "reading temporary file: %s", errmsg(errno, eb, sizeof eb));
				return NULL;
			}
			if (n == 0) {
				break;
			}
			phase(a, PH_INSERT);
			if (reload_chunk(a, rt, &clen, b->buf, b->buf + n) < 0) {
				return NULL;
			}
		}
		close(b->fd);
		b->fd = -1;
		a->fbins--;
	}
	if (clen != 0) {
		fail(a, "internal error: bin ends inside a string");
		return NULL;
	}
	mem_free(a, b->buf, a->cfg.sink_size);
	bin_free(a, b);
	a->pending = NULL;
	return rt;
}

/* Build a sub-trie from a vbin with too many strings to sort in cache. */
static node *reload_vbin(arena *a, uchar *tail) {
	vbin_hdr h;
	memcpy(&h, tail, sizeof h);
	node *rt = node_new(a);
	if (rt == NULL) {
		return NULL;
	}
	a->pending = rt;
	a->trie_bytes = 0;
	phase(a, PH_INSERT);
	if (insert_keys(a, rt, h.base, tail, 0, 0) < 0) {
		return NULL;
	}
	vbin_free(a, h.base, h.level);
	a->pending = NULL;
	return rt;
}

/* ---------------------------------------------------------------------- */
/* Output                                                                 */
/* ---------------------------------------------------------------------- */

static int queue_output(arena *a, int refill);

/* Write out the output buffer, or in a worker, queue it for the writer. */
static int flush_output(arena *a) {
	if (a->olen > 0) {
		if (a->out == NULL) {
			return queue_output(a, 1);
		}
		if (fwrite(a->obuf, 1, a->olen, a->out) != a->olen) {
			char eb[128];
			return fail(a, "writing output: %s", errmsg(errno, eb, sizeof eb));
		}
		a->st.bytes_out += a->olen;
		a->olen = 0;
	}
	return 0;
}

/* Write prefix[0..depth), then byte c (if not negative), then the
 * NUL-terminated string str (if not NULL), then the delimiter.  The whole
 * key is at most max_key bytes, so it fits in the buffer's slack. */
static inline int put_key(arena *a, size_t depth, int c, const uchar *str) {
	uchar *o = a->obuf + a->olen;
	memcpy(o, a->prefix, depth);
	o += depth;
	if (c >= 0) {
		*o++ = (uchar)c;
	}
	if (str != NULL) {
		while (*str != 0) {
			*o++ = *str++;
		}
	}
	*o++ = (uchar)a->cfg.delim;
	a->olen = (size_t)(o - a->obuf);
	return a->olen >= a->cfg.block ? flush_output(a) : 0;
}

/* Sort a vbin's strings and write them out, then free it. */
static int write_vbin(arena *a, uchar *tail, size_t depth, int c) {
	vbin_hdr h;
	memcpy(&h, tail, sizeof h);
	phase(a, PH_SORT);
	uchar *p = h.base;
	for (uint32_t i = 0; i < h.count; i++) {
		a->ptrs[i] = p;
		p += strlen((char *)p) + 1;
	}
	if (mkqsort(a->ptrs, h.count, 0) < 0) {
		return fail(a, "out of memory");
	}
	phase(a, PH_WRITE);
	for (uint32_t i = 0; i < h.count; i++) {
		if (put_key(a, depth, c, a->ptrs[i]) < 0) {
			return -1;
		}
	}
	vbin_free(a, h.base, h.level);
	return 0;
}

/*
 * Walk the trie depth first in byte order, writing every key (bdsSrt).  The
 * keys below root all begin with a->prefix[0..depth).  Nodes are released
 * as they are finished.  Each node's parent pointer and the prefix array
 * stand in for a recursion stack.
 */
static int emit(arena *a, node *root, size_t depth) {
	node *nd = root;
	int c = -1; /* -1: this node's own keys have not been written yet */

	root->parent = NULL;
	for (;;) {
		if (c < 0) {
			if (nd->nulls > 0) {
				phase(a, PH_WRITE);
				for (; nd->nulls > 0; nd->nulls--) {
					if (put_key(a, depth, -1, NULL) < 0) {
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
			phase(a, PH_SORT);
			if (is_node(a, v)) {
				child = v;
			} else if (is_bin(a, v)) {
				child = reload_bin(a, v);
			} else {
				vbin_hdr h;
				memcpy(&h, v, sizeof h);
				if (h.count <= a->cfg.max_count) {
					if (write_vbin(a, v, depth, c) < 0) {
						return -1;
					}
					nd->slot[c] = NULL;
					continue;
				}
				child = reload_vbin(a, v);
			}
			if (child == NULL) {
				return -1;
			}
			nd->slot[c] = child;
			break;
		}
		if (child != NULL) {
			child->parent = nd;
			a->prefix[depth++] = (uchar)c;
			nd = child;
			c = -1;
			continue;
		}
		node *parent = nd->parent;
		node_free(a, nd);
		if (parent == NULL) {
			return 0;
		}
		nd = parent;
		c = a->prefix[--depth];
		nd->slot[c] = NULL;
		c++;
	}
}

/* ---------------------------------------------------------------------- */
/* Input                                                                  */
/* ---------------------------------------------------------------------- */

/* Check that [p, q), which ends with a delimiter, holds valid keys. */
static int check_keys(arena *a, const uchar *p, const uchar *q) {
	if (memchr(p, 0, (size_t)(q - p)) != NULL) {
		return fail(a, "input contains a NUL byte, which is not supported");
	}
	while (p < q) {
		const uchar *d = memchr(p, a->cfg.delim, (size_t)(q - p));
		if ((size_t)(d - p) > a->cfg.max_key) {
			return fail(a, "line %llu is longer than the maximum key length (%zu bytes)",
			            (unsigned long long)a->st.keys + 1, a->cfg.max_key);
		}
		a->st.keys++;
		p = d + 1;
	}
	return 0;
}

/*
 * Process n new bytes at ibuf + pad.  Complete keys, including one that
 * began in the previous chunk, go into the trie; an incomplete key at the
 * end is moved in front of ibuf + pad to be completed by the next chunk.
 */
static int feed(arena *a, size_t n) {
	uchar *start = a->ibuf + a->cfg.pad - a->carry;
	uchar *end = a->ibuf + a->cfg.pad + n;
	uchar *last = end;
	while (last > start && last[-1] != a->cfg.delim) {
		last--;
	}
	if (last > start && check_keys(a, start, last) < 0) {
		return -1;
	}
	size_t tail = (size_t)(end - last);
	if (tail > a->cfg.max_key) {
		return fail(a, "line %llu is longer than the maximum key length (%zu bytes)",
		            (unsigned long long)a->st.keys + 1, a->cfg.max_key);
	}
	if (last > start) {
		phase(a, PH_INSERT);
		if (insert_keys(a, a->root, start, last, a->cfg.delim, 1) < 0) {
			return -1;
		}
	}
	memmove(a->ibuf + a->cfg.pad - tail, last, tail);
	a->carry = tail;
	return 0;
}

/* End of an input: terminate a final key that lacks a delimiter. */
static int finish_input(arena *a) {
	if (a->carry > 0) {
		a->ibuf[a->cfg.pad] = (uchar)a->cfg.delim;
		if (feed(a, 1) < 0) {
			return -1;
		}
	}
	phase(a, PH_NONE);
	return 0;
}
/* Read keys from a stream until end of file. */
static int arena_add(arena *a, FILE *in) {
	for (;;) {
		phase(a, PH_READ);
		size_t n = fread(a->ibuf + a->cfg.pad, 1, a->cfg.block, in);
		if (n == 0) {
			break;
		}
		a->st.bytes_in += n;
		if (feed(a, n) < 0) {
			return -1;
		}
	}
	if (ferror(in)) {
		char eb[128];
		return fail(a, "reading input: %s", errmsg(errno, eb, sizeof eb));
	}
	return finish_input(a);
}

static int arena_add_buffer(arena *a, const uchar *p, size_t len) {
	while (len > 0) {
		size_t n = len < a->cfg.block ? len : a->cfg.block;
		phase(a, PH_READ);
		memcpy(a->ibuf + a->cfg.pad, p, n);
		a->st.bytes_in += n;
		if (feed(a, n) < 0) {
			return -1;
		}
		p += n;
		len -= n;
	}
	return finish_input(a);
}

/* Write out the arena's trie, consuming it. */
static int arena_write(arena *a, FILE *out) {
	a->out = out;
	node *root = a->root;
	a->root = NULL;
	a->walk_root = root;
	if (emit(a, root, 0) < 0) {
		return -1;
	}
	a->walk_root = NULL;
	phase(a, PH_WRITE);
	if (flush_output(a) < 0) {
		return -1;
	}
	if (fflush(out) != 0) {
		char eb[128];
		return fail(a, "writing output: %s", errmsg(errno, eb, sizeof eb));
	}
	phase(a, PH_NONE);
	a->st.leaked_memory = a->mem - a->fixed_mem;
	a->st.threads = 1;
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
	opt->threads = 1;
}

static size_t next_pow2(size_t n) {
	size_t p = 1;
	while (p < n) {
		p <<= 1;
	}
	return p;
}

/* Check the options and derive the configuration.  Returns an error
 * message, or NULL on success. */
static const char *config_init(config *c, const bds_options *opt) {
	if (opt->delimiter <= 0 || opt->delimiter > 255) {
		return "the delimiter must be a byte value from 1 to 255";
	} else if (opt->max_key_length < 1 || opt->max_key_length > 4095) {
		return "the maximum key length must be from 1 to 4095 bytes";
	} else if (opt->cache_size < 4096) {
		return "the cache size must be at least 4 KiB";
	} else if (opt->block_size > ((size_t)1 << 30)) {
		return "the block size must be at most 1 GiB";
	} else if (opt->burst_level < 0) {
		return "the burst level must not be negative";
	} else if (opt->max_temp_files < 1) {
		return "the bucket limit must be at least 1";
	} else if (opt->threads < 1 || opt->threads > 256) {
		return "the number of threads must be from 1 to 256";
	}

	memset(c, 0, sizeof *c);
	c->delim = opt->delimiter;
	c->max_key = opt->max_key_length;
	/* The slack must hold the longest string plus a vbin header. */
	c->pad = next_pow2(c->max_key + 1);
	if (c->pad < 64) {
		c->pad = 64;
	}
	/*
	 * When a bin of the largest size bursts, one child may receive nearly
	 * all of its bytes; with blocks of at least pad^2 bytes the child
	 * always fits without needing a size larger than a block.
	 */
	c->block = next_pow2(opt->block_size);
	if (c->block < 4096) {
		c->block = 4096;
	}
	if (c->block < c->pad * c->pad) {
		c->block = c->pad * c->pad;
	}
	c->sink_size = c->block + c->pad;
	uint32_t lv = 0;
	for (size_t sz = c->pad; sz < c->block; sz <<= 1) {
		c->level_size[lv++] = sz;
	}
	c->level_size[lv] = c->block;
	c->max_level = lv;
	c->burst_level = (uint32_t)opt->burst_level;
	if (c->burst_level >= c->max_level) {
		c->burst_level = c->max_level - 1;
	}
	c->mem_limit = opt->memory_limit;
	c->threads = opt->threads;
	c->max_count = opt->cache_size / 2 / sizeof(uchar *);

	size_t file_limit = (size_t)opt->max_temp_files;
	struct rlimit rl;
	if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
		size_t avail = rl.rlim_cur > 64 ? (size_t)rl.rlim_cur - 64 : 8;
		if (file_limit > avail) {
			file_limit = avail;
		}
	}
	c->file_limit = file_limit;

	/*
	 * The trie nodes and the bin records should fit in the cache.  The
	 * bins are budgeted for one block each within the memory limit.
	 */
	size_t bin_budget = c->mem_limit / (c->sink_size + sizeof(bin) + sizeof(sink));
	size_t bin_bytes = bin_budget * sizeof(bin);
	if (bin_bytes > opt->cache_size / 2) {
		bin_bytes = opt->cache_size / 2;
	}
	c->node_limit = (opt->cache_size - bin_bytes) / sizeof(node);
	if (c->node_limit < 8) {
		c->node_limit = 8;
	}
	/* Room beyond the limit for the root of every sub-trie on the path
	 * being written, which is never longer than a key. */
	c->node_capacity = c->node_limit + c->pad + 1;
	/* Every bin occupies a slot of some node. */
	c->bin_capacity = c->node_capacity * (NSLOTS - 1);

	const char *dir = opt->temp_dir;
	if (dir == NULL || dir[0] == '\0') {
		dir = getenv("TMPDIR");
	}
	if (dir == NULL || dir[0] == '\0') {
		dir = "/tmp";
	}
	c->temp_dir = strdup(dir);
	if (c->temp_dir == NULL) {
		return "out of memory";
	}
	return NULL;
}

/* Release everything reachable from nd (used after errors). */
static void free_subtree(arena *a, node *nd) {
	for (int c = 0; c < NSLOTS; c++) {
		void *v = nd->slot[c];
		if (v == NULL) {
			continue;
		}
		if (is_node(a, v)) {
			free_subtree(a, v);
		} else if (is_bin(a, v)) {
			bin *b = v;
			for (sink *k = b->head, *next; k != NULL; k = next) {
				next = k->next;
				mem_free(a, k->buf, a->cfg.sink_size);
				mem_free(a, k, sizeof *k);
			}
			if (b->fd >= 0) {
				close(b->fd);
			}
			mem_free(a, b->buf, a->cfg.sink_size);
		} else {
			vbin_hdr h;
			memcpy(&h, v, sizeof h);
			mem_free(a, h.base, a->cfg.level_size[h.level] + a->cfg.pad);
		}
	}
}

static void arena_free(arena *a) {
	if (a == NULL) {
		return;
	}
	if (a->root != NULL) {
		free_subtree(a, a->root);
	}
	if (a->walk_root != NULL) {
		free_subtree(a, a->walk_root);
	}
	if (a->pending != NULL) {
		free_subtree(a, a->pending);
	}
	mem_free(a, a->ibuf, a->cfg.pad + a->cfg.block + 1);
	mem_free(a, a->obuf, a->cfg.block + a->cfg.pad);
	mem_free(a, a->prefix, a->cfg.pad);
	mem_free(a, a->carry_buf, a->cfg.pad);
	mem_free(a, a->ptrs, (a->cfg.max_count + 1) * sizeof(uchar *));
	free(a->nodes);
	free(a->free_nodes);
	free(a->bins);
	free(a->free_bins);
	free(a->heap);
	free(a);
}

/* Create an arena with an empty trie; `input` if it will read input (and
 * write output with flush_output), as opposed to a worker. */
static arena *arena_new(const config *cfg, shared *sh, int input) {
	arena *a = calloc(1, sizeof *a);
	if (a == NULL) {
		return NULL;
	}
	a->cfg = *cfg;
	a->sh = sh;

	/* The pools are reserved address space, mostly untouched, so they are
	 * not charged against the memory limit. */
	a->nodes = malloc(cfg->node_capacity * sizeof(node));
	a->free_nodes = malloc(cfg->node_capacity * sizeof(node *));
	a->bins = malloc(cfg->bin_capacity * sizeof(bin));
	a->free_bins = malloc(cfg->bin_capacity * sizeof(bin *));
	a->heap = malloc(cfg->bin_capacity * sizeof(bin *));
	if (a->nodes != NULL && a->free_nodes != NULL) {
		for (size_t i = 0; i < cfg->node_capacity; i++) {
			a->free_nodes[i] = &a->nodes[i];
		}
	}
	if (a->bins != NULL && a->free_bins != NULL) {
		for (size_t i = 0; i < cfg->bin_capacity; i++) {
			a->free_bins[i] = &a->bins[i];
		}
	}

	/* Workers use output blocks, not obuf. */
	if (input && ((a->ibuf = mem_alloc(a, cfg->pad + cfg->block + 1)) == NULL ||
	              (a->obuf = mem_alloc(a, cfg->block + cfg->pad)) == NULL)) {
		arena_free(a);
		return NULL;
	}
	a->prefix = mem_alloc(a, cfg->pad);
	a->carry_buf = mem_alloc(a, cfg->pad);
	a->ptrs = mem_alloc(a, (cfg->max_count + 1) * sizeof(uchar *));
	a->fixed_mem = a->mem;
	a->st.node_limit = cfg->node_limit;
	a->st.block_size = cfg->block;
	a->st.temp_file_limit = (int)cfg->file_limit;
	a->phase = PH_NONE;

	if (a->nodes == NULL || a->free_nodes == NULL || a->bins == NULL ||
	    a->free_bins == NULL || a->heap == NULL || a->prefix == NULL || a->carry_buf == NULL ||
	    a->ptrs == NULL || (a->root = node_new(a)) == NULL) {
		arena_free(a);
		return NULL;
	}
	return a;
}

/* ---------------------------------------------------------------------- */
/* Parallel output                                                        */
/* ---------------------------------------------------------------------- */

/*
 * With several threads, bds_write splits the loaded trie into a sequence of
 * "items" in output order: the keys that end at a node, and the leaves (vbins
 * and bins) hanging from its slots.  Runs of consecutive items form "tasks"
 * of at least a block of keys each.  Worker threads take tasks in order, each
 * with its own arena: a worker adopts an item's leaf (moving it to its own
 * memory account and bin pool), then sorts and formats it exactly as emit
 * does in the single-threaded case.
 *
 * Formatted output goes into blocks queued on the task; the calling thread
 * writes the queues task by task, the "head" task first, and frees the
 * blocks.  Formatting a bin releases its memory as it fills output blocks,
 * so output waiting to be written takes about the memory its keys took
 * before.  What needs more memory is rebuilding a bin read back from a
 * file, so before starting a task a worker waits until the task's estimated
 * needs fit in the memory limit.  The head task never waits, so the tasks
 * always make progress and the memory limit stays as soft as it is with one
 * thread.
 */

enum { ITEM_NULLS, ITEM_VBIN, ITEM_BIN };

typedef struct item {
	void *leaf;          /* vbin tail, or bin in the main arena's pool */
	uint64_t nulls;      /* ITEM_NULLS: keys equal to the prefix */
	uint64_t cost;       /* bytes of keys, roughly */
	size_t mem;          /* memory the leaf holds */
	size_t prefix;       /* offset of the prefix in par->prefixes */
	size_t depth;        /* prefix length */
	int c;               /* the leaf's slot */
	int kind;
	int adopted;         /* taken over by a worker */
} item;

struct oblock {
	oblock *next;
	size_t len;
	uchar buf[];         /* block + pad bytes */
};

typedef struct task {
	size_t first, count; /* items */
	size_t need;         /* memory the task needs, roughly */
	oblock *head, *tail; /* output waiting to be written */
	int done;            /* all output queued */
} task;

struct par {
	/* mu guards next_task, head, reserved, the spare blocks, err, and each
	 * task's queue and done flag; cv signals a change to any of them, or
	 * that memory was released. */
	pthread_mutex_t mu;
	pthread_cond_t cv;
	task *tasks;         /* their items and needs are read-only */
	size_t ntasks;
	size_t next_task;    /* next task to hand out */
	size_t head;         /* task being written */
	size_t reserved;     /* needs of the tasks being worked on */
	oblock *spare;       /* written blocks kept for reuse */
	size_t nspare, max_spare;
	atomic_int failed;   /* also read without mu, to stop early */
	char err[256];       /* the first error; under mu */
	/* Read-only while the workers run. */
	item *items;
	size_t nitems;
	uchar *prefixes;
	size_t prefix_len;
	size_t block_bytes;  /* sizeof(oblock) + block + pad */
};

static void par_fail(par *p, const char *msg) {
	pthread_mutex_lock(&p->mu);
	if (!atomic_load(&p->failed)) {
		snprintf(p->err, sizeof p->err, "%s", msg);
		atomic_store(&p->failed, 1);
	}
	pthread_cond_broadcast(&p->cv);
	pthread_mutex_unlock(&p->mu);
}

/* Output blocks are charged to the shared memory count only, because the
 * writer frees blocks that workers allocated. */
static void oblock_free(shared *sh, par *p, oblock *b) {
	free(b);
	sh_sub(sh, p->block_bytes);
}

/*
 * Queue the worker's output block on its task, if it holds anything; then,
 * if `refill`, give the worker an empty block.
 */
static int queue_output(arena *a, int refill) {
	par *p = a->par;
	pthread_mutex_lock(&p->mu);
	if (a->olen > 0) {
		oblock *b = a->cur;
		task *t = &p->tasks[a->task];
		b->len = a->olen;
		b->next = NULL;
		if (t->tail != NULL) {
			t->tail->next = b;
		} else {
			t->head = b;
		}
		t->tail = b;
		a->cur = NULL;
		a->obuf = NULL;
		a->olen = 0;
		pthread_cond_broadcast(&p->cv);
	}
	if (refill && a->cur == NULL && p->spare != NULL) {
		a->cur = p->spare;
		p->spare = a->cur->next;
		p->nspare--;
	}
	pthread_mutex_unlock(&p->mu);
	if (refill && a->cur == NULL) {
		if ((a->cur = malloc(p->block_bytes)) == NULL) {
			return fail(a, "out of memory");
		}
		sh_add(a->sh, p->block_bytes);
	}
	if (a->cur != NULL) {
		a->obuf = a->cur->buf;
	}
	return 0;
}

/*
 * Before starting a task that needs `need` more bytes, wait until they fit
 * in the memory limit, unless this is the task being written: that one
 * never waits, so the others are sure to get their turn.  The needs of the
 * tasks under way are counted until they finish, so that workers woken
 * together do not all take the same free memory.
 */
static int await_memory(arena *a, size_t need) {
	par *p = a->par;
	pthread_mutex_lock(&p->mu);
	while (!atomic_load(&p->failed) && a->task != p->head &&
	       atomic_load_explicit(&a->sh->mem, memory_order_relaxed) + p->reserved +
	               need > a->cfg.mem_limit) {
		pthread_cond_wait(&p->cv, &p->mu);
	}
	p->reserved += need;
	pthread_mutex_unlock(&p->mu);
	return atomic_load(&p->failed) ? -1 : 0;
}

/* Count the items and prefix bytes of the trie below nd. */
static void measure(const arena *a, const node *nd, size_t depth, size_t *items,
                    size_t *bytes) {
	*items += 1;
	for (int c = 1; c < NSLOTS; c++) {
		const void *v = nd->slot[c];
		if (v == NULL) {
			continue;
		}
		if (is_node(a, v)) {
			*bytes += depth + 1;
			measure(a, v, depth + 1, items, bytes);
		} else {
			*items += 1;
		}
	}
}

/*
 * Turn the trie below nd, whose prefix is at par->prefixes + poff, into
 * items in output order.  Leaves are detached from the main arena's
 * accounts, to be adopted by workers; nodes are released.
 */
static void collect(arena *a, par *p, node *nd, size_t depth, size_t poff) {
	if (nd->nulls > 0) {
		item *it = &p->items[p->nitems++];
		memset(it, 0, sizeof *it);
		it->kind = ITEM_NULLS;
		it->nulls = nd->nulls;
		it->cost = nd->nulls * (depth + 1);
		it->prefix = poff;
		it->depth = depth;
		it->c = -1;
	}
	for (int c = 1; c < NSLOTS; c++) {
		void *v = nd->slot[c];
		if (v == NULL) {
			continue;
		}
		if (is_node(a, v)) {
			size_t off = p->prefix_len;
			memcpy(p->prefixes + off, p->prefixes + poff, depth);
			p->prefixes[off + depth] = (uchar)c;
			p->prefix_len += depth + 1;
			collect(a, p, v, depth + 1, off);
			continue;
		}
		item *it = &p->items[p->nitems++];
		memset(it, 0, sizeof *it);
		it->leaf = v;
		it->prefix = poff;
		it->depth = depth;
		it->c = c;
		if (is_bin(a, v)) {
			bin *b = v;
			it->kind = ITEM_BIN;
			it->cost = (uint64_t)b->nblocks * a->cfg.block + (uint64_t)(b->ap - b->buf);
			it->mem = a->cfg.sink_size;
			if (b->fd < 0) {
				it->mem += b->nblocks * (a->cfg.sink_size + sizeof(sink));
				heap_remove(a, b);
				a->sbins--;
				a->sinks -= b->nblocks;
			} else {
				a->fbins--;
			}
		} else {
			vbin_hdr h;
			memcpy(&h, v, sizeof h);
			it->kind = ITEM_VBIN;
			it->cost = (uint64_t)((uchar *)v - h.base);
			it->mem = a->cfg.level_size[h.level] + a->cfg.pad;
			a->vbins--;
		}
		a->mem -= it->mem;
	}
	node_free(a, nd);
}

/* Memory needed to write an item beyond what it holds, roughly: a sub-trie
 * takes about 1.1 times the size of its keys, and one rebuilt from memory
 * frees the old blocks as it goes. */
static size_t item_need(const item *it) {
	if (it->kind == ITEM_BIN && ((const bin *)it->leaf)->fd >= 0) {
		return (size_t)(it->cost + it->cost / 8);
	}
	return (size_t)(it->cost / 4);
}

/* Take over an item: put its leaf (or keys) under the holding node. */
static int adopt(arena *a, item *it, node *hold) {
	if (it->kind == ITEM_NULLS) {
		hold->nulls = it->nulls;
		return 0;
	}
	if (it->kind == ITEM_VBIN) {
		a->vbins++;
		hold->slot[it->c] = it->leaf;
	} else {
		const bin *src = it->leaf;
		bin *b = bin_new(a);
		if (b == NULL) {
			return -1;
		}
		b->buf = src->buf;
		b->ap = src->ap;
		b->count = src->count;
		b->nblocks = src->nblocks;
		b->head = src->head;
		b->tail = src->tail;
		b->fd = src->fd;
		if (b->fd < 0) {
			a->sbins++;
			a->sinks += b->nblocks;
			heap_push(a, b);
		} else {
			a->fbins++;
		}
		hold->slot[it->c] = b;
	}
	a->mem += it->mem;
	it->adopted = 1;
	note_counts(a);
	return 0;
}

static int run_task(arena *a, task *t) {
	par *p = a->par;
	if (await_memory(a, t->need) < 0 || queue_output(a, 1) < 0) {
		return -1;
	}
	for (size_t i = t->first; i < t->first + t->count; i++) {
		if (atomic_load_explicit(&p->failed, memory_order_relaxed)) {
			return -1;
		}
		item *it = &p->items[i];
		node *hold = node_new(a);
		if (hold == NULL) {
			return -1;
		}
		a->walk_root = hold;
		if (adopt(a, it, hold) < 0) {
			return -1;
		}
		memcpy(a->prefix, p->prefixes + it->prefix, it->depth);
		if (emit(a, hold, it->depth) < 0) {
			return -1;
		}
		a->walk_root = NULL;
	}
	if (queue_output(a, 0) < 0) {
		return -1;
	}
	pthread_mutex_lock(&p->mu);
	t->done = 1;
	p->reserved -= t->need;
	pthread_cond_broadcast(&p->cv);
	pthread_mutex_unlock(&p->mu);
	return 0;
}

static void *worker_main(void *arg) {
	arena *a = arg;
	par *p = a->par;
	for (;;) {
		pthread_mutex_lock(&p->mu);
		size_t t = p->next_task;
		int stop = t >= p->ntasks || atomic_load(&p->failed);
		if (!stop) {
			p->next_task++;
		}
		pthread_mutex_unlock(&p->mu);
		if (stop) {
			break;
		}
		a->task = t;
		if (run_task(a, &p->tasks[t]) < 0) {
			/* No message means another thread failed first. */
			par_fail(p, a->err[0] != '\0' ? a->err : "cancelled");
			break;
		}
	}
	phase(a, PH_NONE);
	return NULL;
}

/* Write the tasks' output in order, as the workers produce it. */
static void write_tasks(arena *a, par *p, FILE *out) {
	for (size_t t = 0; t < p->ntasks; t++) {
		task *tk = &p->tasks[t];
		pthread_mutex_lock(&p->mu);
		p->head = t;
		pthread_cond_broadcast(&p->cv);
		pthread_mutex_unlock(&p->mu);
		for (;;) {
			pthread_mutex_lock(&p->mu);
			while (tk->head == NULL && !tk->done && !atomic_load(&p->failed)) {
				pthread_cond_wait(&p->cv, &p->mu);
			}
			oblock *b = atomic_load(&p->failed) ? NULL : tk->head;
			if (b != NULL) {
				tk->head = b->next;
				if (tk->head == NULL) {
					tk->tail = NULL;
				}
			}
			pthread_mutex_unlock(&p->mu);
			if (b == NULL) {
				break;
			}
			phase(a, PH_WRITE);
			size_t w = fwrite(b->buf, 1, b->len, out);
			phase(a, PH_NONE);
			if (w != b->len) {
				char eb[128], msg[160];
				snprintf(msg, sizeof msg, "writing output: %s", errmsg(errno, eb, sizeof eb));
				oblock_free(a->sh, p, b);
				par_fail(p, msg);
				return;
			}
			a->st.bytes_out += b->len;
			pthread_mutex_lock(&p->mu);
			if (p->nspare < p->max_spare) {
				b->next = p->spare;
				p->spare = b;
				p->nspare++;
				b = NULL;
			}
			/* Memory was released, or a block can be reused. */
			pthread_cond_broadcast(&p->cv);
			pthread_mutex_unlock(&p->mu);
			if (b != NULL) {
				oblock_free(a->sh, p, b);
			}
		}
		if (atomic_load(&p->failed)) {
			return;
		}
	}
}

/* Release a leaf no worker adopted (after an error). */
static void release_item(arena *a, item *it) {
	if (it->kind == ITEM_VBIN) {
		vbin_hdr h;
		memcpy(&h, it->leaf, sizeof h);
		free(h.base);
	} else if (it->kind == ITEM_BIN) {
		bin *b = it->leaf;
		for (sink *k = b->head, *next; k != NULL; k = next) {
			next = k->next;
			free(k->buf);
			free(k);
		}
		if (b->fd >= 0) {
			close(b->fd);
		}
		free(b->buf);
	}
	sh_sub(a->sh, it->mem);
}

/* Add a worker's counts and times to d.  The workers' "most at once"
 * counts are added up, as they may all peak together. */
static void add_stats(bds_stats *d, const bds_stats *w) {
	d->temp_bytes += w->temp_bytes;
	d->max_nodes += w->max_nodes;
	d->max_vbins += w->max_vbins;
	d->max_sbins += w->max_sbins;
	d->max_sinks += w->max_sinks;
	d->max_fbins += w->max_fbins;
	d->insert_time += w->insert_time;
	d->sort_time += w->sort_time;
	d->write_time += w->write_time;
	d->temp_write_time += w->temp_write_time;
	d->temp_read_time += w->temp_read_time;
}

/* Split the main arena's trie into items and tasks.  Returns -1 if out of
 * memory, leaving the trie alone. */
static int plan_tasks(arena *a, par *p, size_t *max_items, size_t *prefix_bytes) {
	*max_items = 0;
	*prefix_bytes = 0;
	measure(a, a->root, 0, max_items, prefix_bytes);
	p->items = mem_alloc(a, *max_items * sizeof(item));
	p->tasks = mem_alloc(a, *max_items * sizeof(task));
	p->prefixes = mem_alloc(a, *prefix_bytes + 1);
	if (p->items == NULL || p->tasks == NULL || p->prefixes == NULL) {
		return -1;
	}
	collect(a, p, a->root, 0, 0);
	a->root = NULL;

	/* Group the items into tasks of at least a block of keys. */
	uint64_t cost = 0;
	for (size_t i = 0; i < p->nitems; i++) {
		if (i == 0 || cost >= a->cfg.block) {
			task *t = &p->tasks[p->ntasks++];
			memset(t, 0, sizeof *t);
			t->first = i;
			cost = 0;
		}
		task *t = &p->tasks[p->ntasks - 1];
		t->count++;
		t->need += item_need(&p->items[i]);
		cost += p->items[i].cost;
	}
	return 0;
}

/* Write out the main arena's trie using worker threads. */
static int parallel_write(bds_sorter *s, FILE *out) {
	arena *a = s->main;
	struct timespec start, end;
	phase(a, PH_NONE);
	clock_gettime(CLOCK_MONOTONIC, &start);

	par p;
	memset(&p, 0, sizeof p);
	p.block_bytes = sizeof(oblock) + a->cfg.block + a->cfg.pad;
	size_t max_items, prefix_bytes;
	phase(a, PH_SORT);
	int status = plan_tasks(a, &p, &max_items, &prefix_bytes);
	phase(a, PH_NONE);

	size_t nworkers = status < 0 ? 0 : (size_t)a->cfg.threads;
	if (nworkers > p.ntasks) {
		nworkers = p.ntasks;
	}
	p.max_spare = 2 * nworkers;
	arena *workers[256] = {NULL};
	pthread_t threads[256];
	size_t started = 0;
	pthread_mutex_init(&p.mu, NULL);
	pthread_cond_init(&p.cv, NULL);
	for (size_t i = 0; i < nworkers; i++) {
		workers[i] = arena_new(&a->cfg, a->sh, 0);
		if (workers[i] == NULL) {
			break;
		}
		workers[i]->par = &p;
		if (pthread_create(&threads[i], NULL, worker_main, workers[i]) != 0) {
			break;
		}
		started++;
	}
	if (started == 0 && p.ntasks > 0) {
		par_fail(&p, "cannot start a thread");
	}
	write_tasks(a, &p, out);
	if (!atomic_load(&p.failed) && fflush(out) != 0) {
		char eb[128], msg[160];
		snprintf(msg, sizeof msg, "writing output: %s", errmsg(errno, eb, sizeof eb));
		par_fail(&p, msg);
	}
	for (size_t i = 0; i < started; i++) {
		pthread_join(threads[i], NULL);
	}
	pthread_cond_destroy(&p.cv);
	pthread_mutex_destroy(&p.mu);

	/* Everything is single-threaded again: release what is left. */
	for (size_t t = 0; t < p.ntasks; t++) {
		for (oblock *b = p.tasks[t].head, *next; b != NULL; b = next) {
			next = b->next;
			oblock_free(a->sh, &p, b);
		}
	}
	for (oblock *b = p.spare, *next; b != NULL; b = next) {
		next = b->next;
		oblock_free(a->sh, &p, b);
	}
	for (size_t i = 0; i < p.nitems; i++) {
		item *it = &p.items[i];
		if (!it->adopted) {
			release_item(a, it);
		}
		if (it->kind == ITEM_BIN) {
			bin_free(a, it->leaf);
		}
	}
	mem_free(a, p.items, max_items * sizeof(item));
	mem_free(a, p.tasks, max_items * sizeof(task));
	mem_free(a, p.prefixes, prefix_bytes + 1);

	/* The workers' peaks follow the main arena's (loading). */
	bds_stats ws;
	memset(&ws, 0, sizeof ws);
	size_t leaked = a->mem - a->fixed_mem;
	for (size_t i = 0; i < nworkers && workers[i] != NULL; i++) {
		arena *w = workers[i];
		if (w->cur != NULL) {
			oblock_free(a->sh, &p, w->cur);
			w->cur = NULL;
		}
		w->obuf = NULL; /* pointed into w->cur, which arena_free must not free */
		add_stats(&ws, &w->st);
		leaked += w->mem - w->fixed_mem;
		arena_free(w);
	}
	bds_stats *st = &a->st;
	st->max_nodes = MAX(st->max_nodes, ws.max_nodes);
	st->max_vbins = MAX(st->max_vbins, ws.max_vbins);
	st->max_sbins = MAX(st->max_sbins, ws.max_sbins);
	st->max_sinks = MAX(st->max_sinks, ws.max_sinks);
	st->max_fbins = MAX(st->max_fbins, ws.max_fbins);
	st->temp_bytes += ws.temp_bytes;
	st->insert_time += ws.insert_time;
	st->sort_time += ws.sort_time;
	st->write_time += ws.write_time;
	st->temp_write_time += ws.temp_write_time;
	st->temp_read_time += ws.temp_read_time;
	st->threads = (int)started;
	clock_gettime(CLOCK_MONOTONIC, &end);
	st->total_time += elapsed(&start, &end);
	st->leaked_memory = leaked;

	if (status < 0) {
		return -1;
	}
	if (atomic_load(&p.failed)) {
		snprintf(s->err, sizeof s->err, "%s", p.err);
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------------- */
/* Public interface                                                       */
/* ---------------------------------------------------------------------- */

bds_sorter *bds_new(const bds_options *opt, char *err, size_t errlen) {
	bds_sorter *s = calloc(1, sizeof *s);
	const char *problem = s == NULL ? "out of memory" : config_init(&s->cfg, opt);
	if (problem == NULL) {
		s->sh = malloc(sizeof *s->sh);
		if (s->sh == NULL) {
			problem = "out of memory";
		} else {
			atomic_init(&s->sh->mem, 0);
			atomic_init(&s->sh->peak, 0);
			if ((s->main = arena_new(&s->cfg, s->sh, 1)) == NULL) {
				problem = "out of memory";
			}
		}
	}
	if (problem != NULL) {
		if (err != NULL && errlen > 0) {
			snprintf(err, errlen, "%s", problem);
		}
		bds_free(s);
		return NULL;
	}
	return s;
}

void bds_free(bds_sorter *s) {
	if (s == NULL) {
		return;
	}
	arena_free(s->main);
	free(s->sh);
	free(s->cfg.temp_dir);
	free(s);
}

const char *bds_error(const bds_sorter *s) {
	return s->err[0] != '\0' ? s->err : s->main->err;
}

void bds_get_stats(const bds_sorter *s, bds_stats *stats) {
	*stats = s->main->st;
	stats->peak_memory = atomic_load(&s->sh->peak);
}

/* Refuse to work after an error or once the output has been written. */
static int check_usable(bds_sorter *s) {
	if (s->err[0] != '\0' || s->main->err[0] != '\0') {
		return -1;
	}
	if (s->written) {
		snprintf(s->err, sizeof s->err, "keys have already been written");
		return -1;
	}
	return 0;
}

int bds_add(bds_sorter *s, FILE *in) {
	if (check_usable(s) < 0) {
		return -1;
	}
	return arena_add(s->main, in);
}

int bds_add_buffer(bds_sorter *s, const void *data, size_t len) {
	if (check_usable(s) < 0) {
		return -1;
	}
	return arena_add_buffer(s->main, data, len);
}

int bds_write(bds_sorter *s, FILE *out) {
	if (check_usable(s) < 0) {
		return -1;
	}
	s->written = 1;
	if (s->cfg.threads > 1) {
		return parallel_write(s, out);
	}
	return arena_write(s->main, out);
}
