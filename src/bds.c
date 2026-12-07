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

#define _POSIX_C_SOURCE 200809L /* strdup */

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bdsort.h"
#include "mkqsort.h"
#include "platform.h"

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
	uchar *buf;          /* active block: block + pad bytes in a sink bin,
	                        fbuf + pad in a file bin */
	uchar *ap;           /* append position in buf */
	uchar *lim;          /* buf + block, or buf + fbuf: full beyond this */
	uint64_t file_bytes; /* written to the temporary file */
	uint64_t count;      /* number of strings in the bin */
	size_t nblocks;      /* full blocks held; orders the spill heap */
	size_t heap_index;   /* position in the spill heap, if in memory */
	sink *head, *tail;   /* full blocks in memory, oldest first */
	plat_file fd;        /* temporary file, or PLAT_NO_FILE (negative)
	                        while in memory */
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
	uint32_t spill_level; /* vbins this large may be spilled to files */
	uint32_t burst_level;
	size_t max_count;    /* largest bin sorted directly by mkqsort */
	size_t file_limit;   /* bucket limit (TFLIM in the original) */
	size_t fbuf;         /* capacity of a file bin's buffer */
	size_t mem_limit;    /* memory limit for the whole sorter */
	size_t max_files;    /* open temporary files, all threads together */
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
	atomic_size_t files; /* temporary files open, at most cfg.max_files */
} shared;

typedef struct par par;
typedef struct oblock oblock;
typedef struct loadq loadq;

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
	node *staging;       /* worker: holds leaves taken from other arenas */
	uchar *ibuf;         /* input: pad bytes of carry space + a block */
	size_t carry;        /* bytes of an incomplete key before ibuf + pad */
	uchar *prefix;       /* output: bytes leading to the current node */
	uchar **ptrs;        /* output: strings of the bin being sorted */
	uchar *carry_buf;    /* output: string split between two blocks */
	uchar *obuf;         /* output buffer: block + pad bytes */
	size_t olen;
	FILE *out;           /* where flush_output writes; NULL in a worker */

	loadq *lq;           /* input loaders only (see "Parallel input") */

	/* Output workers only (see "Parallel output"). */
	par *par;
	oblock *cur;         /* the output block obuf belongs to, or NULL */
	size_t task;         /* task being worked on */

	bds_stats st;
	enum phase phase;
	uint64_t mark;       /* plat_nanotime of the last phase switch */
	char err[256];
} arena;

struct bds_sorter {
	config cfg;
	shared *sh;          /* allocated separately so const sorters can read it */
	arena *main;         /* loads all input if single-threaded */
	loadq *lq;           /* the input loaders, if several threads */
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
	return plat_strerror(e, buf, n);
}

/* Seconds between two plat_nanotime readings. */
static double elapsed(uint64_t a, uint64_t b) {
	return (double)(b - a) / 1e9;
}

/* Charge the time since the last switch to the current phase, then switch. */
static enum phase phase(arena *a, enum phase next) {
	enum phase prev = a->phase;
	uint64_t now = plat_nanotime();
	double t = elapsed(a->mark, now);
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

static int write_all(arena *a, plat_file fd, const uchar *p, size_t n) {
	char eb[128];
	if (plat_write(fd, p, n, eb, sizeof eb) < 0) {
		return fail(a, "writing temporary file: %s", eb);
	}
	return 0;
}

/*
 * A new temporary file, removed when closed, in *fd.  Returns 1, or 0 if
 * all the open files the limit allows are taken (by any thread), or -1 on
 * error.  Close it with temp_close.
 */
static int temp_file(arena *a, plat_file *fd) {
	size_t n = atomic_load_explicit(&a->sh->files, memory_order_relaxed);
	do {
		if (n >= a->cfg.max_files) {
			return 0;
		}
	} while (!atomic_compare_exchange_weak_explicit(&a->sh->files, &n, n + 1,
	                                                memory_order_relaxed,
	                                                memory_order_relaxed));
	char eb[128];
	*fd = plat_temp_file(a->cfg.temp_dir, eb, sizeof eb);
	if (*fd < 0) {
		atomic_fetch_sub_explicit(&a->sh->files, 1, memory_order_relaxed);
		fail(a, "creating temporary file in %s: %s", a->cfg.temp_dir, eb);
		return -1;
	}
	return 1;
}

static void temp_close(shared *sh, plat_file fd) {
	plat_close(fd);
	atomic_fetch_sub_explicit(&sh->files, 1, memory_order_relaxed);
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

/* Bytes allocated for a bin's active block. */
static size_t bin_buf_size(const arena *a, const bin *b) {
	return (b->fd >= 0 ? a->cfg.fbuf : a->cfg.block) + a->cfg.pad;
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
	b->fd = PLAT_NO_FILE;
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

/* Move a sink bin's full blocks to a new temporary file (bdsNuFBin).
 * Returns 0, or 1 if no more files may be opened, or -1 on error. */
static int spill(arena *a, bin *b) {
	plat_file fd;
	int r = temp_file(a, &fd);
	if (r <= 0) {
		return r < 0 ? -1 : 1;
	}
	enum phase prev = phase(a, PH_TEMP_WRITE);
	heap_remove(a, b);
	a->sbins--;
	a->fbins++;
	note_counts(a);
	for (sink *k = b->head, *next; k != NULL; k = next) {
		next = k->next;
		if (write_all(a, fd, k->buf, a->cfg.block) < 0) {
			temp_close(a->sh, fd);
			return -1;
		}
		a->st.temp_bytes += a->cfg.block;
		b->file_bytes += a->cfg.block;
		mem_free(a, k->buf, a->cfg.sink_size);
		mem_free(a, k, sizeof *k);
		a->sinks--;
		b->head = next;
	}
	b->tail = NULL;
	/* Write the active block too, and switch to a file bin's buffer. */
	size_t used = (size_t)(b->ap - b->buf);
	uchar *buf = write_all(a, fd, b->buf, used) < 0 ? NULL
	             : mem_alloc(a, a->cfg.fbuf + a->cfg.pad);
	if (buf == NULL) {
		temp_close(a->sh, fd);
		return -1;
	}
	a->st.temp_bytes += used;
	b->file_bytes += used;
	mem_free(a, b->buf, a->cfg.sink_size);
	b->buf = b->ap = buf;
	b->lim = buf + a->cfg.fbuf;
	b->fd = fd;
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
		int r = spill(a, a->heap[0]);
		if (r != 0) {
			/* Out of files, memory stays over the (soft) limit. */
			return r < 0 ? -1 : 0;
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
		mem_free(a, buf, a->cfg.sink_size);
		mem_free(a, k, sizeof *k);
		if (b != NULL) {
			bin_free(a, b);
		}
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
	b->lim = buf + a->cfg.block;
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
	uchar *limit = b->lim;
	size_t over = (size_t)(end - limit);
	if (b->fd < 0) {
		b->nblocks++;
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
		b->lim = buf + a->cfg.block;
		heap_up(a, b->heap_index);
	} else {
		enum phase prev = phase(a, PH_TEMP_WRITE);
		if (write_all(a, b->fd, b->buf, a->cfg.fbuf) < 0) {
			return -1;
		}
		a->st.temp_bytes += a->cfg.fbuf;
		b->file_bytes += a->cfg.fbuf;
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

static int over_limit(const arena *a, size_t need) {
	return atomic_load_explicit(&a->sh->mem, memory_order_relaxed) + need > a->cfg.mem_limit;
}

/*
 * Write the strings [h->base, end) of a full vbin to a new temporary file
 * and make *out a file bin for them, freeing the vbin.  Used when the vbin
 * should grow but memory is short.  Returns 1, or 0 if no more files may
 * be opened, or -1 on error; the vbin stays valid unless it returns 1.
 */
static int vbin_spill(arena *a, const vbin_hdr *h, uchar *end, bin **out) {
	size_t used = (size_t)(end - h->base);
	plat_file fd;
	int r = temp_file(a, &fd);
	if (r <= 0) {
		return r;
	}
	enum phase prev = phase(a, PH_TEMP_WRITE);
	bin *b = bin_new(a);
	uchar *buf = b == NULL ? NULL : mem_alloc(a, a->cfg.fbuf + a->cfg.pad);
	if (buf == NULL || write_all(a, fd, h->base, used) < 0) {
		if (b != NULL) {
			mem_free(a, buf, a->cfg.fbuf + a->cfg.pad);
			bin_free(a, b);
		}
		temp_close(a->sh, fd);
		phase(a, prev);
		return -1;
	}
	a->st.temp_bytes += used;
	b->file_bytes = used;
	b->fd = fd;
	b->buf = b->ap = buf;
	b->lim = buf + a->cfg.fbuf;
	b->count = h->count;
	vbin_free(a, h->base, h->level);
	a->fbins++;
	note_counts(a);
	phase(a, prev);
	*out = b;
	return 1;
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
 * Adding a key to the vbin at nd->slot[ch] failed after the key overwrote
 * the header at the vbin's old tail.  Store the header after the key
 * instead, in the slack every bin buffer has, so that the slot is valid for
 * cleanup again; unless burst has already replaced the slot.  Returns -1.
 */
static int vbin_add_failed(node *nd, int ch, const void *old_tail, const vbin_hdr *h,
                           uchar *end) {
	if (nd->slot[ch] == old_tail) {
		memcpy(end, h, sizeof *h);
		nd->slot[ch] = end;
	}
	return -1;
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
			if (t > bn->lim) {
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
						return vbin_add_failed(nd, slot, v, &h, t);
					}
					a->trie_bytes += (uint64_t)(b - key);
					continue;
				}
				if (h.level == a->cfg.max_level) {
					bin *bn = make_sink_bin(a, h.base, limit, t, h.count);
					if (bn == NULL) {
						return vbin_add_failed(nd, slot, v, &h, t);
					}
					nd->slot[slot] = bn;
					a->trie_bytes += (uint64_t)(b - key);
					continue;
				}
				/* A large vbin that cannot grow within the memory limit,
				 * even after spilling sink bins, goes to a file. */
				size_t grown = a->cfg.level_size[h.level + 1] + a->cfg.pad;
				if (h.level >= a->cfg.spill_level && over_limit(a, grown)) {
					if (reserve(a, grown) < 0) {
						return vbin_add_failed(nd, slot, v, &h, t);
					}
					bin *bn;
					int r = over_limit(a, grown) ? vbin_spill(a, &h, t, &bn) : 0;
					if (r < 0) {
						return vbin_add_failed(nd, slot, v, &h, t);
					}
					if (r > 0) {
						nd->slot[slot] = bn;
						a->trie_bytes += (uint64_t)(b - key);
						continue;
					}
				}
				uchar *grown_end = vbin_grow(a, &h, t);
				if (grown_end == NULL) {
					return vbin_add_failed(nd, slot, v, &h, t);
				}
				t = grown_end;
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
 * Insert the NUL-terminated strings in [p, q), each preceded by r[0..rlen),
 * into the trie below rt.  With a prefix, the keys are put together in
 * a->ibuf first.
 */
static int insert_prefixed(arena *a, node *rt, const uchar *r, size_t rlen,
                           const uchar *p, const uchar *q) {
	if (rlen == 0) {
		return insert_keys(a, rt, p, q, 0, 0);
	}
	uchar *buf = a->ibuf;
	size_t len = 0;
	while (p < q) {
		size_t n = strlen((const char *)p) + 1;
		if (len + rlen + n > a->cfg.block) {
			if (insert_keys(a, rt, buf, buf + len, 0, 0) < 0) {
				return -1;
			}
			len = 0;
		}
		memcpy(buf + len, r, rlen);
		memcpy(buf + len + rlen, p, n);
		len += rlen + n;
		p += n;
	}
	return len > 0 ? insert_keys(a, rt, buf, buf + len, 0, 0) : 0;
}

/* Insert the key r[0..rlen) `count` times into the trie below rt. */
static int insert_repeated(arena *a, node *rt, const uchar *r, size_t rlen,
                           uint64_t count) {
	if (rlen == 0) {
		rt->nulls += count;
		return 0;
	}
	uchar *buf = a->ibuf;
	size_t per = a->cfg.block / (rlen + 1);
	size_t fill = count < per ? (size_t)count : per;
	for (size_t i = 0; i < fill; i++) {
		memcpy(buf + i * (rlen + 1), r, rlen);
		buf[i * (rlen + 1) + rlen] = 0;
	}
	while (count > 0) {
		size_t n = count < fill ? (size_t)count : fill;
		if (insert_keys(a, rt, buf, buf + n * (rlen + 1), 0, 0) < 0) {
			return -1;
		}
		count -= n;
	}
	return 0;
}

/*
 * Insert the NUL-terminated strings in [p, q), each preceded by r[0..rlen),
 * into the trie below rt.  A string may be split between consecutive chunks;
 * its first part is kept in a->carry_buf between calls.
 */
static int reload_chunk(arena *a, node *rt, const uchar *r, size_t rlen,
                        size_t *clen, const uchar *p, const uchar *q) {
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
		if (insert_prefixed(a, rt, r, rlen, carry, carry + *clen) < 0) {
			return -1;
		}
		*clen = 0;
		p = z + 1;
	}
	const uchar *last = q;
	while (last > p && last[-1] != 0) {
		last--;
	}
	if (last > p && insert_prefixed(a, rt, r, rlen, p, last) < 0) {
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

/* Insert the strings of a sink or file bin, each preceded by r[0..rlen),
 * into the trie below rt, then release the bin (bdsAddSink and
 * bdsAddTFile).  Returns 0, or -1 with the bin still valid but partly used. */
static int load_bin(arena *a, node *rt, bin *b, const uchar *r, size_t rlen) {
	size_t clen = 0;
	size_t bufsize = bin_buf_size(a, b);
	if (b->fd < 0) {
		phase(a, PH_INSERT);
		heap_remove(a, b);
		a->sbins--;
		for (sink *k = b->head, *next; k != NULL; k = next) {
			next = k->next;
			if (reload_chunk(a, rt, r, rlen, &clen, k->buf, k->buf + a->cfg.block) < 0) {
				return -1;
			}
			mem_free(a, k->buf, a->cfg.sink_size);
			mem_free(a, k, sizeof *k);
			a->sinks--;
			b->head = next;
		}
		b->tail = NULL;
		if (reload_chunk(a, rt, r, rlen, &clen, b->buf, b->ap) < 0) {
			return -1;
		}
	} else {
		phase(a, PH_TEMP_WRITE);
		if (write_all(a, b->fd, b->buf, (size_t)(b->ap - b->buf)) < 0) {
			return -1;
		}
		a->st.temp_bytes += (uint64_t)(b->ap - b->buf);
		char eb[128];
		if (plat_rewind(b->fd, eb, sizeof eb) < 0) {
			fail(a, "rewinding temporary file: %s", eb);
			return -1;
		}
		for (;;) {
			phase(a, PH_TEMP_READ);
			ptrdiff_t n = plat_read(b->fd, b->buf, a->cfg.fbuf, eb, sizeof eb);
			if (n < 0) {
				fail(a, "reading temporary file: %s", eb);
				return -1;
			}
			if (n == 0) {
				break;
			}
			phase(a, PH_INSERT);
			if (reload_chunk(a, rt, r, rlen, &clen, b->buf, b->buf + n) < 0) {
				return -1;
			}
		}
		temp_close(a->sh, b->fd);
		b->fd = PLAT_NO_FILE;
		a->fbins--;
	}
	if (clen != 0) {
		fail(a, "internal error: bin ends inside a string");
		return -1;
	}
	mem_free(a, b->buf, bufsize);
	bin_free(a, b);
	return 0;
}

/* Build a sub-trie from the strings of a sink or file bin, then release the
 * bin. */
static node *reload_bin(arena *a, bin *b) {
	node *rt = node_new(a);
	if (rt == NULL) {
		return NULL;
	}
	a->pending = rt;
	a->trie_bytes = 0;
	if (load_bin(a, rt, b, NULL, 0) < 0) {
		return NULL;
	}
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
	c->spill_level = 0;
	while (c->level_size[c->spill_level] < c->block / 8) {
		c->spill_level++;
	}
	c->burst_level = (uint32_t)opt->burst_level;
	if (c->burst_level >= c->max_level) {
		c->burst_level = c->max_level - 1;
	}
	c->mem_limit = opt->memory_limit;
	c->threads = opt->threads;
	c->max_count = opt->cache_size / 2 / sizeof(uchar *);

	size_t file_limit = (size_t)opt->max_temp_files;
	size_t open_limit = plat_file_limit();
	/* Leave room for standard streams, inputs, and the caller's files.
	 * Buckets that cannot get a file stay in memory, over the limit. */
	c->max_files = open_limit == SIZE_MAX ? SIZE_MAX
	               : open_limit > 64 ? open_limit - 64 : open_limit / 2;
	if (open_limit != SIZE_MAX) {
		size_t avail = open_limit > 64 ? open_limit - 64 : 8;
		/* With threads, every loader and output worker has buckets of its
		 * own, and loaders' file bins stay open while workers spill. */
		if (opt->threads > 1) {
			avail /= 2 * (size_t)opt->threads;
			if (avail < 8) {
				avail = 8;
			}
		}
		if (file_limit > avail) {
			file_limit = avail;
		}
	}
	c->file_limit = file_limit;
	/* A file bin only collects keys to write, so a small buffer will do;
	 * there may be many (one set per loader thread). */
	c->fbuf = (size_t)64 << 10;
	if (c->fbuf < 2 * c->pad) {
		c->fbuf = 2 * c->pad;
	}
	if (c->fbuf > c->block) {
		c->fbuf = c->block;
	}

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
	char dirbuf[512];
	if (dir == NULL || dir[0] == '\0') {
		dir = getenv("TMPDIR");
	}
	if (dir == NULL || dir[0] == '\0') {
		dir = plat_temp_dir(dirbuf, sizeof dirbuf);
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
			mem_free(a, b->buf, bin_buf_size(a, b));
			if (b->fd >= 0) {
				temp_close(a->sh, b->fd);
			}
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
	if (a->staging != NULL) {
		free_subtree(a, a->staging);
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

/* Which buffers an arena needs: the main arena reads input into ibuf and
 * writes output from obuf; output workers use ibuf as scratch space and
 * write into output blocks; input loaders are given their input. */
enum { ARENA_IBUF = 1, ARENA_OBUF = 2 };

/* Create an arena with an empty trie. */
static arena *arena_new(const config *cfg, shared *sh, int bufs) {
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

	if (((bufs & ARENA_IBUF) &&
	     (a->ibuf = mem_alloc(a, cfg->pad + cfg->block + 1)) == NULL) ||
	    ((bufs & ARENA_OBUF) && (a->obuf = mem_alloc(a, cfg->block + cfg->pad)) == NULL)) {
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
/* Parallel input                                                         */
/* ---------------------------------------------------------------------- */

/*
 * With several threads, the calling thread only reads.  It cuts the input
 * into chunks of a block that end at a delimiter (the incomplete key at the
 * end moves to the next chunk) and queues them.  Loader threads take chunks
 * in turn, check their keys, and insert them into tries of their own, one
 * per loader arena; bds_write merges the tries (see "Parallel output").
 *
 * Chunks are numbered so that errors come out as if the input had been
 * loaded in order: the error in the earliest chunk wins, and its line
 * number counts the keys of all the chunks before it.  Loaders always
 * finish the chunks before an error, so those counts are known.
 */

typedef struct chunk {
	struct chunk *next;
	size_t seq;
	size_t start, end;   /* complete keys at buf[start..end) */
	int long_tail;       /* followed by a key that is too long */
	uchar buf[];         /* pad + block + 1 bytes */
} chunk;

enum { LOAD_OK, LOAD_NUL, LOAD_LONG, LOAD_OTHER };

struct loadq {
	/* mu guards everything here but `failed` and the loaders' arenas;
	 * cv signals any change. */
	plat_mutex mu;
	plat_cond cv;
	chunk *head, *tail;  /* chunks waiting for a loader */
	chunk *spare;        /* chunks not in use */
	size_t nchunks;      /* chunks allocated */
	size_t max_chunks;
	size_t outstanding;  /* chunks queued or being loaded */
	size_t next_seq;
	int closing;         /* loaders should exit */
	uint64_t *counts;    /* keys in each chunk, by number */
	size_t counts_cap;
	atomic_int failed;
	size_t err_seq;      /* the earliest chunk with an error */
	int err_kind;
	uint64_t err_line;   /* LOAD_LONG: the line within that chunk */
	char err[256];       /* LOAD_OTHER: the message */
	size_t chunk_bytes;
	shared *sh;
	/* Owned by the calling thread. */
	arena *loaders[256];
	plat_thread threads[256];
	size_t nloaders;
	int stopped;         /* the loader threads have exited */
	uchar *carry;        /* an incomplete key waiting for the next chunk */
	size_t carry_len;
};

/* Check the keys in [p, q), each ending with the delimiter, counting the
 * good ones before any bad one. */
static int check_chunk(const config *c, const uchar *p, const uchar *q, uint64_t *n) {
	*n = 0;
	if (memchr(p, 0, (size_t)(q - p)) != NULL) {
		return LOAD_NUL;
	}
	while (p < q) {
		const uchar *d = memchr(p, c->delim, (size_t)(q - p));
		if ((size_t)(d - p) > c->max_key) {
			return LOAD_LONG;
		}
		(*n)++;
		p = d + 1;
	}
	return LOAD_OK;
}

static void *loader_main(void *arg) {
	arena *a = arg;
	loadq *q = a->lq;
	plat_mutex_lock(&q->mu);
	for (;;) {
		while (q->head == NULL && !q->closing) {
			plat_cond_wait(&q->cv, &q->mu);
		}
		chunk *ck = q->head;
		if (ck == NULL) {
			break;
		}
		q->head = ck->next;
		if (q->head == NULL) {
			q->tail = NULL;
		}
		int failed = atomic_load(&q->failed);
		int skip = failed && ck->seq > q->err_seq;
		plat_mutex_unlock(&q->mu);

		uint64_t n = 0;
		int kind = LOAD_OK;
		if (!skip) {
			const uchar *p = ck->buf + ck->start, *e = ck->buf + ck->end;
			phase(a, PH_READ);
			kind = check_chunk(&a->cfg, p, e, &n);
			if (kind == LOAD_OK && ck->long_tail) {
				kind = LOAD_LONG;
			}
			/* After an error, chunks before it are only counted. */
			if (kind == LOAD_OK && !failed) {
				phase(a, PH_INSERT);
				if (insert_keys(a, a->root, p, e, a->cfg.delim, 1) < 0) {
					kind = LOAD_OTHER;
				}
			}
			phase(a, PH_NONE);
			a->st.keys += n;
		}

		plat_mutex_lock(&q->mu);
		q->counts[ck->seq] = n;
		if (kind != LOAD_OK && (!atomic_load(&q->failed) || ck->seq < q->err_seq)) {
			q->err_seq = ck->seq;
			q->err_kind = kind;
			q->err_line = n + 1;
			snprintf(q->err, sizeof q->err, "%s", a->err);
			atomic_store(&q->failed, 1);
		}
		ck->next = q->spare;
		q->spare = ck;
		q->outstanding--;
		plat_cond_broadcast(&q->cv);
	}
	plat_mutex_unlock(&q->mu);
	return NULL;
}

/* A free chunk, waiting for one if all are in use; NULL if out of memory. */
static chunk *chunk_get(loadq *q) {
	plat_mutex_lock(&q->mu);
	while (q->spare == NULL && q->nchunks >= q->max_chunks) {
		plat_cond_wait(&q->cv, &q->mu);
	}
	chunk *ck = q->spare;
	if (ck != NULL) {
		q->spare = ck->next;
	} else {
		q->nchunks++;
	}
	plat_mutex_unlock(&q->mu);
	if (ck == NULL) {
		if ((ck = malloc(q->chunk_bytes)) == NULL) {
			plat_mutex_lock(&q->mu);
			q->nchunks--;
			plat_mutex_unlock(&q->mu);
			return NULL;
		}
		sh_add(q->sh, q->chunk_bytes);
	}
	return ck;
}

static void chunk_unget(loadq *q, chunk *ck) {
	plat_mutex_lock(&q->mu);
	ck->next = q->spare;
	q->spare = ck;
	plat_cond_broadcast(&q->cv);
	plat_mutex_unlock(&q->mu);
}

/* Queue a chunk for the loaders. */
static int chunk_put(loadq *q, chunk *ck) {
	plat_mutex_lock(&q->mu);
	if (q->next_seq == q->counts_cap) {
		size_t cap = q->counts_cap ? 2 * q->counts_cap : 1024;
		uint64_t *counts = realloc(q->counts, cap * sizeof *counts);
		if (counts == NULL) {
			ck->next = q->spare;
			q->spare = ck;
			plat_mutex_unlock(&q->mu);
			return -1;
		}
		q->counts = counts;
		q->counts_cap = cap;
	}
	ck->seq = q->next_seq++;
	ck->next = NULL;
	if (q->tail != NULL) {
		q->tail->next = ck;
	} else {
		q->head = ck;
	}
	q->tail = ck;
	q->outstanding++;
	plat_cond_broadcast(&q->cv);
	plat_mutex_unlock(&q->mu);
	return 0;
}

/* Let the loader threads finish and exit; their tries stay. */
static void load_stop(loadq *q) {
	if (q->stopped) {
		return;
	}
	plat_mutex_lock(&q->mu);
	q->closing = 1;
	plat_cond_broadcast(&q->cv);
	plat_mutex_unlock(&q->mu);
	for (size_t i = 0; i < q->nloaders; i++) {
		plat_thread_join(&q->threads[i]);
	}
	q->stopped = 1;
	for (chunk *ck = q->spare, *next; ck != NULL; ck = next) {
		next = ck->next;
		free(ck);
		sh_sub(q->sh, q->chunk_bytes);
	}
	q->spare = NULL;
	q->nchunks = 0;
}

static void load_free(loadq *q) {
	if (q == NULL) {
		return;
	}
	load_stop(q);
	for (size_t i = 0; i < q->nloaders; i++) {
		arena_free(q->loaders[i]);
	}
	plat_cond_destroy(&q->cv);
	plat_mutex_destroy(&q->mu);
	free(q->counts);
	free(q->carry);
	free(q);
}

/* Start the loader threads. */
static loadq *load_start(const config *cfg, shared *sh) {
	loadq *q = calloc(1, sizeof *q);
	if (q == NULL) {
		return NULL;
	}
	plat_mutex_init(&q->mu);
	plat_cond_init(&q->cv);
	atomic_init(&q->failed, 0);
	q->sh = sh;
	q->chunk_bytes = sizeof(chunk) + cfg->pad + cfg->block + 1;
	q->max_chunks = 2 * (size_t)cfg->threads + 2;
	q->carry = malloc(cfg->pad);
	if (q->carry == NULL) {
		q->stopped = 1;
		load_free(q);
		return NULL;
	}
	for (int i = 0; i < cfg->threads; i++) {
		arena *a = arena_new(cfg, sh, 0);
		if (a == NULL) {
			break;
		}
		a->lq = q;
		if (plat_thread_create(&q->threads[q->nloaders], loader_main, a) != 0) {
			arena_free(a);
			break;
		}
		q->loaders[q->nloaders++] = a;
	}
	if (q->nloaders == 0) {
		q->stopped = 1;
		load_free(q);
		return NULL;
	}
	return q;
}

/* The message for the error the loaders found first. */
static void load_error(const loadq *q, size_t max_key, char *buf, size_t n) {
	if (q->err_kind == LOAD_NUL) {
		snprintf(buf, n, "input contains a NUL byte, which is not supported");
	} else if (q->err_kind == LOAD_LONG) {
		uint64_t line = q->err_line;
		for (size_t i = 0; i < q->err_seq; i++) {
			line += q->counts[i];
		}
		snprintf(buf, n, "line %llu is longer than the maximum key length (%zu bytes)",
		         (unsigned long long)line, max_key);
	} else {
		snprintf(buf, n, "%s", q->err);
	}
}

/*
 * Read one input (from `in`, or else from data[0..len)) and have the loaders
 * insert it.  Returns when all of it is in the tries, 0 or -1 (with the
 * error in s->err).
 */
static int par_add(bds_sorter *s, FILE *in, const uchar *data, size_t len) {
	if (s->lq == NULL && (s->lq = load_start(&s->cfg, s->sh)) == NULL) {
		snprintf(s->err, sizeof s->err, "cannot start a thread");
		return -1;
	}
	loadq *q = s->lq;
	arena *m = s->main;
	const config *c = &s->cfg;
	uint64_t t0, t1, t2;
	t0 = plat_nanotime();
	char problem[256] = "";
	int stop = 0;
	while (!stop && !atomic_load(&q->failed)) {
		chunk *ck = chunk_get(q);
		if (ck == NULL) {
			snprintf(problem, sizeof problem, "out of memory");
			break;
		}
		uchar *base = ck->buf + c->pad;
		memcpy(base - q->carry_len, q->carry, q->carry_len);
		t1 = plat_nanotime();
		size_t n;
		if (in != NULL) {
			n = fread(base, 1, c->block, in);
		} else {
			n = len < c->block ? len : c->block;
			if (n > 0) {
				memcpy(base, data, n);
				data += n;
				len -= n;
			}
		}
		t2 = plat_nanotime();
		m->st.read_time += elapsed(t1, t2);
		if (n == 0) {
			chunk_unget(q, ck);
			break;
		}
		m->st.bytes_in += n;
		uchar *start = base - q->carry_len, *end = base + n, *last = end;
		while (last > start && last[-1] != c->delim) {
			last--;
		}
		size_t tail = (size_t)(end - last);
		ck->start = (size_t)(start - ck->buf);
		ck->end = (size_t)(last - ck->buf);
		ck->long_tail = tail > c->max_key;
		if (ck->long_tail) {
			stop = 1; /* the loader reports it, with its line number */
		} else {
			memcpy(q->carry, last, tail);
			q->carry_len = tail;
		}
		if (last == start && !ck->long_tail) {
			chunk_unget(q, ck);
		} else if (chunk_put(q, ck) < 0) {
			snprintf(problem, sizeof problem, "out of memory");
			break;
		}
	}
	if (problem[0] == '\0' && in != NULL && ferror(in)) {
		char eb[128];
		snprintf(problem, sizeof problem, "reading input: %s", errmsg(errno, eb, sizeof eb));
	}
	/* End of the input: supply a missing final delimiter. */
	if (problem[0] == '\0' && !stop && q->carry_len > 0 && !atomic_load(&q->failed)) {
		chunk *ck = chunk_get(q);
		if (ck == NULL) {
			snprintf(problem, sizeof problem, "out of memory");
		} else {
			memcpy(ck->buf + c->pad, q->carry, q->carry_len);
			ck->buf[c->pad + q->carry_len] = (uchar)c->delim;
			ck->start = c->pad;
			ck->end = c->pad + q->carry_len + 1;
			ck->long_tail = 0;
			q->carry_len = 0;
			if (chunk_put(q, ck) < 0) {
				snprintf(problem, sizeof problem, "out of memory");
			}
		}
	}

	/* Wait until every chunk is loaded. */
	plat_mutex_lock(&q->mu);
	while (q->outstanding > 0) {
		plat_cond_wait(&q->cv, &q->mu);
	}
	plat_mutex_unlock(&q->mu);
	t2 = plat_nanotime();
	m->st.total_time += elapsed(t0, t2);

	if (atomic_load(&q->failed)) {
		load_error(q, c->max_key, s->err, sizeof s->err);
		return -1;
	}
	if (problem[0] != '\0') {
		snprintf(s->err, sizeof s->err, "%s", problem);
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------------- */
/* Parallel output                                                        */
/* ---------------------------------------------------------------------- */

/*
 * With several threads, bds_write walks the loaded tries (one per input
 * loader, see "Parallel input") in lockstep and turns them into a sequence
 * of "items" in output order: the keys that end at a node, and what hangs
 * from each slot.  Where only one trie has something in a slot and it is a
 * leaf (vbin or bin), that leaf is the item.  Where several do, and they
 * are all nodes, the walk goes down into them.  Otherwise the item is a
 * "multi" item: a list of "sources", the leaves found there and every leaf
 * and key count below the nodes found there, each with its path relative to
 * the slot.  Leaves are detached from their arenas' accounts when they are
 * listed, and nodes are released, so workers never look at another arena's
 * nodes.
 *
 * Runs of consecutive items form "tasks" of at least a block of keys each.
 * Worker threads take tasks in order, each with its own arena.  For a
 * plain item, a worker adopts the leaf (moving it to its own memory account
 * and bin pool) and writes it exactly as emit does in the single-threaded
 * case.  For a multi item, it takes the sources one by one and inserts their
 * keys into one new sub-trie, which it then writes; a few small vbins are
 * simply sorted together.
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

enum { ITEM_NULLS, ITEM_VBIN, ITEM_BIN, ITEM_MULTI };

/* A leaf, or a count of keys, from one arena. */
typedef struct source {
	void *leaf;          /* vbin tail, or bin in its arena's pool */
	arena *from;
	uint64_t nulls;      /* ITEM_NULLS: keys equal to the path */
	uint64_t cost;       /* bytes of keys, roughly */
	size_t mem;          /* memory the leaf holds */
	size_t path;         /* offset in par->prefixes of the path from the */
	size_t path_len;     /*   item's slot to the source's node... */
	int c;               /*   and the leaf's slot in that node, or -1 */
	int kind;
	int taken;           /* by a worker */
} source;

typedef struct item {
	source s;            /* the leaf or keys, unless ITEM_MULTI */
	size_t prefix;       /* offset of the prefix in par->prefixes */
	size_t depth;        /* prefix length */
	int c;               /* the slot of the leaf or sources */
	int kind;
	size_t first, count; /* ITEM_MULTI: its sources */
	uint64_t cost;
	size_t need;         /* memory needed to write it, roughly */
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
	plat_mutex mu;
	plat_cond cv;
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
	source *sources;
	size_t nsources;
	uchar *prefixes;
	size_t prefix_len;
	size_t block_bytes;  /* sizeof(oblock) + block + pad */
	/* Used while collecting: the nodes being walked in lockstep. */
	arena **ga;
	node **gn;
	size_t gtop;
};

static void par_fail(par *p, const char *msg) {
	plat_mutex_lock(&p->mu);
	if (!atomic_load(&p->failed)) {
		snprintf(p->err, sizeof p->err, "%s", msg);
		atomic_store(&p->failed, 1);
	}
	plat_cond_broadcast(&p->cv);
	plat_mutex_unlock(&p->mu);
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
	plat_mutex_lock(&p->mu);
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
		plat_cond_broadcast(&p->cv);
	}
	if (refill && a->cur == NULL && p->spare != NULL) {
		a->cur = p->spare;
		p->spare = a->cur->next;
		p->nspare--;
	}
	plat_mutex_unlock(&p->mu);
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
	plat_mutex_lock(&p->mu);
	while (!atomic_load(&p->failed) && a->task != p->head &&
	       atomic_load_explicit(&a->sh->mem, memory_order_relaxed) + p->reserved +
	               need > a->cfg.mem_limit) {
		plat_cond_wait(&p->cv, &p->mu);
	}
	p->reserved += need;
	plat_mutex_unlock(&p->mu);
	return atomic_load(&p->failed) ? -1 : 0;
}

/* Count the nodes, leaves, prefix bytes, and depth of the trie below nd. */
static void measure(const arena *a, const node *nd, size_t depth, size_t *entries,
                    size_t *bytes, size_t *max_depth) {
	*entries += 1;
	if (depth > *max_depth) {
		*max_depth = depth;
	}
	for (int c = 1; c < NSLOTS; c++) {
		const void *v = nd->slot[c];
		if (v == NULL) {
			continue;
		}
		if (is_node(a, v)) {
			*bytes += depth + 1;
			measure(a, v, depth + 1, entries, bytes, max_depth);
		} else {
			*entries += 1;
		}
	}
}

/* Memory needed to write a source beyond what it holds, roughly: a sub-trie
 * takes about 1.1 times the size of its keys, and one rebuilt from memory
 * frees the old blocks as it goes. */
static size_t source_need(const source *s) {
	if (s->kind == ITEM_BIN && ((const bin *)s->leaf)->fd >= 0) {
		return (size_t)(s->cost + s->cost / 8);
	}
	return (size_t)(s->cost / 4);
}

/* Describe the leaf v of arena a in s, detaching it from a's accounts. */
static void detach_leaf(arena *a, void *v, source *s) {
	memset(s, 0, sizeof *s);
	s->leaf = v;
	s->from = a;
	if (is_bin(a, v)) {
		bin *b = v;
		s->kind = ITEM_BIN;
		s->cost = (uint64_t)(b->ap - b->buf) +
		          (b->fd >= 0 ? b->file_bytes : (uint64_t)b->nblocks * a->cfg.block);
		s->mem = bin_buf_size(a, b);
		if (b->fd < 0) {
			s->mem += b->nblocks * (a->cfg.sink_size + sizeof(sink));
			heap_remove(a, b);
			a->sbins--;
			a->sinks -= b->nblocks;
		} else {
			a->fbins--;
		}
	} else {
		vbin_hdr h;
		memcpy(&h, v, sizeof h);
		s->kind = ITEM_VBIN;
		s->cost = (uint64_t)((uchar *)v - h.base);
		s->mem = a->cfg.level_size[h.level] + a->cfg.pad;
		a->vbins--;
	}
	a->mem -= s->mem;
}

static item *new_item(par *p, int kind, size_t depth, size_t poff, int c) {
	item *it = &p->items[p->nitems++];
	memset(it, 0, sizeof *it);
	it->kind = kind;
	it->depth = depth;
	it->prefix = poff;
	it->c = c;
	return it;
}

static source *add_source(par *p, item *it) {
	it->count++;
	return &p->sources[p->nsources++];
}

/* List as sources of `it` everything below nd (of arena a), whose path from
 * the item's slot is at par->prefixes + poff; release the nodes. */
static void flatten(par *p, item *it, arena *a, node *nd, size_t poff, size_t len) {
	if (nd->nulls > 0) {
		source *s = add_source(p, it);
		memset(s, 0, sizeof *s);
		s->kind = ITEM_NULLS;
		s->from = a;
		s->nulls = nd->nulls;
		s->cost = nd->nulls * (it->depth + 2 + len);
		s->path = poff;
		s->path_len = len;
		s->c = -1;
	}
	for (int c = 1; c < NSLOTS; c++) {
		void *v = nd->slot[c];
		if (v == NULL) {
			continue;
		}
		if (is_node(a, v)) {
			size_t off = p->prefix_len;
			memcpy(p->prefixes + off, p->prefixes + poff, len);
			p->prefixes[off + len] = (uchar)c;
			p->prefix_len += len + 1;
			flatten(p, it, a, v, off, len + 1);
			continue;
		}
		source *s = add_source(p, it);
		detach_leaf(a, v, s);
		s->path = poff;
		s->path_len = len;
		s->c = c;
	}
	node_free(a, nd);
}

/*
 * Turn the tries below nodes gn[0..k) (of arenas ga[0..k)), all at the
 * prefix at par->prefixes + poff, into items in output order.  Leaves are
 * detached from their arenas' accounts, to be adopted by workers; nodes are
 * released.
 */
static void collect(par *p, arena **ga, node **gn, size_t k, size_t depth,
                    size_t poff) {
	uint64_t nulls = 0;
	for (size_t j = 0; j < k; j++) {
		nulls += gn[j]->nulls;
	}
	if (nulls > 0) {
		item *it = new_item(p, ITEM_NULLS, depth, poff, -1);
		it->s.kind = ITEM_NULLS;
		it->s.nulls = nulls;
		it->cost = nulls * (depth + 1);
	}
	/* Room for the children of this level. */
	arena **ca = p->ga + p->gtop;
	node **cn = p->gn + p->gtop;
	p->gtop += k;
	for (int c = 1; c < NSLOTS; c++) {
		size_t kn = 0, kl = 0, leaf = 0;
		for (size_t j = 0; j < k; j++) {
			void *v = gn[j]->slot[c];
			if (v == NULL) {
				continue;
			}
			if (is_node(ga[j], v)) {
				ca[kn] = ga[j];
				cn[kn++] = v;
			} else {
				kl++;
				leaf = j;
			}
		}
		if (kn == 0 && kl == 0) {
			continue;
		}
		if (kl == 0) {
			size_t off = p->prefix_len;
			memcpy(p->prefixes + off, p->prefixes + poff, depth);
			p->prefixes[off + depth] = (uchar)c;
			p->prefix_len += depth + 1;
			collect(p, ca, cn, kn, depth + 1, off);
			continue;
		}
		if (kn == 0 && kl == 1) {
			item *it = new_item(p, ITEM_VBIN, depth, poff, c);
			detach_leaf(ga[leaf], gn[leaf]->slot[c], &it->s);
			it->kind = it->s.kind;
			it->cost = it->s.cost;
			it->need = source_need(&it->s);
			continue;
		}
		item *it = new_item(p, ITEM_MULTI, depth, poff, c);
		it->first = p->nsources;
		for (size_t j = 0; j < k; j++) {
			void *v = gn[j]->slot[c];
			if (v == NULL) {
				continue;
			}
			if (is_node(ga[j], v)) {
				flatten(p, it, ga[j], v, 0, 0);
			} else {
				source *s = add_source(p, it);
				detach_leaf(ga[j], v, s);
				s->c = -1;
			}
		}
		for (size_t i = it->first; i < it->first + it->count; i++) {
			it->cost += p->sources[i].cost;
			it->need += source_need(&p->sources[i]);
		}
	}
	p->gtop -= k;
	for (size_t j = 0; j < k; j++) {
		node_free(ga[j], gn[j]);
	}
}

/* Take over a leaf: account for it, and hang it from slot c of nd. */
static int adopt(arena *a, source *s, node *nd, int c) {
	if (s->kind == ITEM_VBIN) {
		a->vbins++;
		nd->slot[c] = s->leaf;
	} else {
		const bin *src = s->leaf;
		bin *b = bin_new(a);
		if (b == NULL) {
			return -1;
		}
		b->buf = src->buf;
		b->ap = src->ap;
		b->lim = src->lim;
		b->file_bytes = src->file_bytes;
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
		nd->slot[c] = b;
	}
	a->mem += s->mem;
	s->taken = 1;
	note_counts(a);
	return 0;
}

/* Write a plain item: put it under a holding node and walk that. */
static int write_item(arena *a, par *p, item *it) {
	node *hold = node_new(a);
	if (hold == NULL) {
		return -1;
	}
	a->walk_root = hold;
	if (it->kind == ITEM_NULLS) {
		hold->nulls = it->s.nulls;
	} else if (adopt(a, &it->s, hold, it->c) < 0) {
		return -1;
	}
	memcpy(a->prefix, p->prefixes + it->prefix, it->depth);
	if (emit(a, hold, it->depth) < 0) {
		return -1;
	}
	a->walk_root = NULL;
	return 0;
}

/* Sort the strings of a few vbins hanging from stg->slot[1..n] together,
 * write them, and free the vbins. */
static int write_vbins(arena *a, node *stg, size_t n, size_t depth, int c) {
	phase(a, PH_SORT);
	size_t count = 0;
	for (size_t j = 1; j <= n; j++) {
		vbin_hdr h;
		memcpy(&h, stg->slot[j], sizeof h);
		uchar *q = h.base;
		for (uint32_t i = 0; i < h.count; i++) {
			a->ptrs[count++] = q;
			q += strlen((char *)q) + 1;
		}
	}
	if (mkqsort(a->ptrs, count, 0) < 0) {
		return fail(a, "out of memory");
	}
	phase(a, PH_WRITE);
	for (size_t i = 0; i < count; i++) {
		if (put_key(a, depth, c, a->ptrs[i]) < 0) {
			return -1;
		}
	}
	for (size_t j = 1; j <= n; j++) {
		vbin_hdr h;
		memcpy(&h, stg->slot[j], sizeof h);
		vbin_free(a, h.base, h.level);
		stg->slot[j] = NULL;
	}
	return 0;
}

/* Write a multi item: insert its sources' keys into one sub-trie (or sort a
 * few small vbins together), then walk it. */
static int write_multi(arena *a, par *p, item *it) {
	source *ss = &p->sources[it->first];
	node *stg = node_new(a);
	if (stg == NULL) {
		return -1;
	}
	a->staging = stg;
	memcpy(a->prefix, p->prefixes + it->prefix, it->depth);

	int direct = it->count < NSLOTS;
	uint64_t strings = 0;
	for (size_t j = 0; j < it->count && direct; j++) {
		if (ss[j].kind != ITEM_VBIN || ss[j].path_len != 0 || ss[j].c >= 0) {
			direct = 0;
		} else {
			vbin_hdr h;
			memcpy(&h, ss[j].leaf, sizeof h);
			strings += h.count;
		}
	}
	if (direct && strings <= a->cfg.max_count) {
		for (size_t j = 0; j < it->count; j++) {
			if (adopt(a, &ss[j], stg, (int)j + 1) < 0) {
				return -1;
			}
		}
		if (write_vbins(a, stg, it->count, it->depth, it->c) < 0) {
			return -1;
		}
		node_free(a, stg);
		a->staging = NULL;
		return 0;
	}

	node *rt = node_new(a);
	if (rt == NULL) {
		return -1;
	}
	a->pending = rt;
	a->trie_bytes = 0;
	phase(a, PH_INSERT);
	uchar path[4096 + 1];
	for (size_t j = 0; j < it->count; j++) {
		source *s = &ss[j];
		size_t len = s->path_len;
		memcpy(path, p->prefixes + s->path, len);
		if (s->c >= 0) {
			path[len++] = (uchar)s->c;
		}
		if (s->kind == ITEM_NULLS) {
			if (insert_repeated(a, rt, path, len, s->nulls) < 0) {
				return -1;
			}
			continue;
		}
		if (adopt(a, s, stg, 1) < 0) {
			return -1;
		}
		if (s->kind == ITEM_VBIN) {
			uchar *tail = stg->slot[1];
			vbin_hdr h;
			memcpy(&h, tail, sizeof h);
			if (insert_prefixed(a, rt, path, len, h.base, tail) < 0) {
				return -1;
			}
			vbin_free(a, h.base, h.level);
		} else if (load_bin(a, rt, stg->slot[1], path, len) < 0) {
			return -1;
		}
		stg->slot[1] = NULL;
	}
	node_free(a, stg);
	a->staging = NULL;

	node *hold = node_new(a);
	if (hold == NULL) {
		return -1;
	}
	hold->slot[it->c] = rt;
	a->pending = NULL;
	a->walk_root = hold;
	if (emit(a, hold, it->depth) < 0) {
		return -1;
	}
	a->walk_root = NULL;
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
		if ((it->kind == ITEM_MULTI ? write_multi(a, p, it) : write_item(a, p, it)) < 0) {
			return -1;
		}
	}
	if (queue_output(a, 0) < 0) {
		return -1;
	}
	plat_mutex_lock(&p->mu);
	t->done = 1;
	p->reserved -= t->need;
	plat_cond_broadcast(&p->cv);
	plat_mutex_unlock(&p->mu);
	return 0;
}

static void *worker_main(void *arg) {
	arena *a = arg;
	par *p = a->par;
	for (;;) {
		plat_mutex_lock(&p->mu);
		size_t t = p->next_task;
		int stop = t >= p->ntasks || atomic_load(&p->failed);
		if (!stop) {
			p->next_task++;
		}
		plat_mutex_unlock(&p->mu);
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
		plat_mutex_lock(&p->mu);
		p->head = t;
		plat_cond_broadcast(&p->cv);
		plat_mutex_unlock(&p->mu);
		for (;;) {
			plat_mutex_lock(&p->mu);
			while (tk->head == NULL && !tk->done && !atomic_load(&p->failed)) {
				plat_cond_wait(&p->cv, &p->mu);
			}
			oblock *b = atomic_load(&p->failed) ? NULL : tk->head;
			if (b != NULL) {
				tk->head = b->next;
				if (tk->head == NULL) {
					tk->tail = NULL;
				}
			}
			plat_mutex_unlock(&p->mu);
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
			plat_mutex_lock(&p->mu);
			if (p->nspare < p->max_spare) {
				b->next = p->spare;
				p->spare = b;
				p->nspare++;
				b = NULL;
			}
			/* Memory was released, or a block can be reused. */
			plat_cond_broadcast(&p->cv);
			plat_mutex_unlock(&p->mu);
			if (b != NULL) {
				oblock_free(a->sh, p, b);
			}
		}
		if (atomic_load(&p->failed)) {
			return;
		}
	}
}

/* Release a leaf no worker took (after an error), and return a bin's
 * record to its arena. */
static void release_source(shared *sh, source *s) {
	if (!s->taken && s->kind == ITEM_VBIN) {
		vbin_hdr h;
		memcpy(&h, s->leaf, sizeof h);
		free(h.base);
		sh_sub(sh, s->mem);
	} else if (!s->taken && s->kind == ITEM_BIN) {
		bin *b = s->leaf;
		for (sink *k = b->head, *next; k != NULL; k = next) {
			next = k->next;
			free(k->buf);
			free(k);
		}
		if (b->fd >= 0) {
			temp_close(sh, b->fd);
		}
		free(b->buf);
		sh_sub(sh, s->mem);
	}
	if (s->kind == ITEM_BIN) {
		bin_free(s->from, s->leaf);
	}
}

/* Add an arena's counts and times to d.  The "most at once" counts are
 * added up, as the arenas may all peak together. */
static void add_stats(bds_stats *d, const bds_stats *w) {
	d->keys += w->keys;
	d->temp_bytes += w->temp_bytes;
	d->max_nodes += w->max_nodes;
	d->max_vbins += w->max_vbins;
	d->max_sbins += w->max_sbins;
	d->max_sinks += w->max_sinks;
	d->max_fbins += w->max_fbins;
	d->read_time += w->read_time;
	d->insert_time += w->insert_time;
	d->sort_time += w->sort_time;
	d->write_time += w->write_time;
	d->temp_write_time += w->temp_write_time;
	d->temp_read_time += w->temp_read_time;
}

/* Sizes of the arrays plan_tasks allocates. */
typedef struct plan_sizes {
	size_t entries, prefix_bytes, levels;
} plan_sizes;

/* Split the tries of arenas ar[0..n) into items and tasks.  Returns -1 if
 * out of memory, leaving the tries alone. */
static int plan_tasks(arena *a, par *p, arena **ar, size_t n, plan_sizes *z) {
	memset(z, 0, sizeof *z);
	for (size_t i = 0; i < n; i++) {
		size_t max_depth = 0;
		measure(ar[i], ar[i]->root, 0, &z->entries, &z->prefix_bytes, &max_depth);
		if (max_depth + 2 > z->levels) {
			z->levels = max_depth + 2;
		}
	}
	/* The roots, then room for the children of each level. */
	z->levels *= n;
	p->items = mem_alloc(a, z->entries * sizeof(item));
	p->sources = mem_alloc(a, z->entries * sizeof(source));
	p->tasks = mem_alloc(a, z->entries * sizeof(task));
	p->prefixes = mem_alloc(a, z->prefix_bytes + 1);
	p->ga = mem_alloc(a, z->levels * sizeof(arena *));
	p->gn = mem_alloc(a, z->levels * sizeof(node *));
	if (p->items == NULL || p->sources == NULL || p->tasks == NULL ||
	    p->prefixes == NULL || p->ga == NULL || p->gn == NULL) {
		return -1;
	}
	for (size_t i = 0; i < n; i++) {
		p->ga[i] = ar[i];
		p->gn[i] = ar[i]->root;
		ar[i]->root = NULL;
	}
	p->gtop = n;
	collect(p, p->ga, p->gn, n, 0, 0);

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
		t->need += p->items[i].need;
		cost += p->items[i].cost;
	}
	return 0;
}

static void free_plan(arena *a, par *p, const plan_sizes *z) {
	mem_free(a, p->items, z->entries * sizeof(item));
	mem_free(a, p->sources, z->entries * sizeof(source));
	mem_free(a, p->tasks, z->entries * sizeof(task));
	mem_free(a, p->prefixes, z->prefix_bytes + 1);
	mem_free(a, p->ga, z->levels * sizeof(arena *));
	mem_free(a, p->gn, z->levels * sizeof(node *));
}

/* Write out the tries of arenas ar[0..n) using worker threads.  Bookkeeping
 * goes in the main arena. */
static int parallel_write(bds_sorter *s, arena **ar, size_t n, FILE *out) {
	arena *a = s->main;
	uint64_t start, end;
	phase(a, PH_NONE);
	start = plat_nanotime();

	par p;
	memset(&p, 0, sizeof p);
	p.block_bytes = sizeof(oblock) + a->cfg.block + a->cfg.pad;
	plan_sizes z;
	phase(a, PH_SORT);
	int status = plan_tasks(a, &p, ar, n, &z);
	phase(a, PH_NONE);

	size_t nworkers = status < 0 ? 0 : (size_t)a->cfg.threads;
	if (nworkers > p.ntasks) {
		nworkers = p.ntasks;
	}
	p.max_spare = 2 * nworkers;
	arena *workers[256] = {NULL};
	plat_thread threads[256];
	size_t started = 0;
	plat_mutex_init(&p.mu);
	plat_cond_init(&p.cv);
	for (size_t i = 0; i < nworkers; i++) {
		workers[i] = arena_new(&a->cfg, a->sh, ARENA_IBUF);
		if (workers[i] == NULL) {
			break;
		}
		workers[i]->par = &p;
		if (plat_thread_create(&threads[i], worker_main, workers[i]) != 0) {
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
		plat_thread_join(&threads[i]);
	}
	plat_cond_destroy(&p.cv);
	plat_mutex_destroy(&p.mu);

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
		if (p.items[i].kind == ITEM_VBIN || p.items[i].kind == ITEM_BIN) {
			release_source(a->sh, &p.items[i].s);
		}
	}
	for (size_t i = 0; i < p.nsources; i++) {
		release_source(a->sh, &p.sources[i]);
	}
	free_plan(a, &p, &z);

	/* The workers' peaks follow the loaders'. */
	bds_stats ws;
	memset(&ws, 0, sizeof ws);
	size_t leaked = 0;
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
	end = plat_nanotime();
	st->total_time += elapsed(start, end);
	if (status == 0) {
		for (size_t i = 0; i < n; i++) {
			if (ar[i] != a) {
				leaked += ar[i]->mem - ar[i]->fixed_mem;
			}
		}
		st->leaked_memory = leaked + (a->mem - a->fixed_mem);
	}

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
			atomic_init(&s->sh->files, 0);
			if ((s->main = arena_new(&s->cfg, s->sh, ARENA_IBUF | ARENA_OBUF)) == NULL) {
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
	load_free(s->lq);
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
	if (s->lq != NULL) {
		/* The loaders' counts and times (their arenas are not shared, but
		 * they are only read once the loaders are idle). */
		bds_stats ls;
		memset(&ls, 0, sizeof ls);
		for (size_t i = 0; i < s->lq->nloaders; i++) {
			add_stats(&ls, &s->lq->loaders[i]->st);
		}
		stats->keys += ls.keys;
		stats->temp_bytes += ls.temp_bytes;
		stats->read_time += ls.read_time;
		stats->insert_time += ls.insert_time;
		stats->temp_write_time += ls.temp_write_time;
		stats->max_nodes = MAX(stats->max_nodes, ls.max_nodes);
		stats->max_vbins = MAX(stats->max_vbins, ls.max_vbins);
		stats->max_sbins = MAX(stats->max_sbins, ls.max_sbins);
		stats->max_sinks = MAX(stats->max_sinks, ls.max_sinks);
		stats->max_fbins = MAX(stats->max_fbins, ls.max_fbins);
	}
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
	if (s->cfg.threads > 1) {
		return par_add(s, in, NULL, 0);
	}
	return arena_add(s->main, in);
}

int bds_add_buffer(bds_sorter *s, const void *data, size_t len) {
	if (check_usable(s) < 0) {
		return -1;
	}
	if (s->cfg.threads > 1) {
		return par_add(s, NULL, data, len);
	}
	return arena_add_buffer(s->main, data, len);
}

int bds_write(bds_sorter *s, FILE *out) {
	if (check_usable(s) < 0) {
		return -1;
	}
	s->written = 1;
	if (s->cfg.threads > 1) {
		if (s->lq == NULL) {
			return parallel_write(s, &s->main, 1, out); /* no input */
		}
		load_stop(s->lq);
		return parallel_write(s, s->lq->loaders, s->lq->nloaders, out);
	}
	return arena_write(s->main, out);
}
