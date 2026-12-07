/*
 * Copyright 2009 David B. Ring. All rights reserved.
 * Use of this source code is governed by a BSD-style
 * license that can be found in the LICENSE file.
 *
 * Multikey quicksort (Bentley & Sedgewick, "Fast Algorithms for Sorting and
 * Searching Strings", 1997), iterative, with ninther pivot selection for
 * large partitions and insertion sort for small ones.
 */

#include <stdlib.h>

#include "mkqsort.h"

/* Partitions smaller than this are insertion sorted. */
#define INSERTION_CUTOFF 13
/* Partitions larger than this use the median of three medians as pivot. */
#define NINTHER_CUTOFF 31
/* Run stacks up to this many entries live on the C stack. */
#define LOCAL_STACK 256

typedef unsigned char uchar;

typedef struct {
	uchar **base;
	size_t n;
	size_t depth;
} run;

#define CH(p, d) ((*(p))[d])

static inline void swap(uchar **a, uchar **b) {
	uchar *t = *a;
	*a = *b;
	*b = t;
}

static inline void vecswap(uchar **a, uchar **b, size_t n) {
	while (n-- > 0) {
		swap(a++, b++);
	}
}

static uchar **med3(uchar **a, uchar **b, uchar **c, size_t d) {
	int va = CH(a, d), vb = CH(b, d), vc;
	if (va == vb) {
		return a;
	}
	vc = CH(c, d);
	if (vc == va || vc == vb) {
		return c;
	}
	return va < vb ? (vb < vc ? b : (va < vc ? c : a))
	               : (vb > vc ? b : (va < vc ? a : c));
}

void insertion_sort(uchar **p, size_t n, size_t depth) {
	for (size_t r = 1; r < n; r++) {
		uchar *rs = p[r];
		size_t l;
		for (l = r; l > 0; l--) {
			const uchar *ls = p[l - 1];
			size_t d = depth;
			int lc, rc;
			do {
				rc = rs[d];
				lc = ls[d++];
			} while (lc == rc && rc != 0);
			if (rc >= lc) {
				break;
			}
			p[l] = p[l - 1];
		}
		p[l] = rs;
	}
}

/* Queue a partition: small ones are sorted at once, others are stacked. */
static inline void push(run **sp, uchar **base, size_t n, size_t depth) {
	if (n < 2) {
		return;
	}
	if (n < INSERTION_CUTOFF) {
		insertion_sort(base, n, depth);
		return;
	}
	(*sp)->base = base;
	(*sp)->n = n;
	(*sp)->depth = depth;
	(*sp)++;
}

int mkqsort(uchar **strings, size_t n, size_t depth) {
	run local[LOCAL_STACK];
	run *stack = local;

	if (n < INSERTION_CUTOFF) {
		insertion_sort(strings, n, depth);
		return 0;
	}
	/*
	 * Every stacked run is a disjoint slice of at least INSERTION_CUTOFF
	 * elements, which bounds the stack size.
	 */
	size_t capacity = n / INSERTION_CUTOFF + 1;
	if (capacity > LOCAL_STACK) {
		stack = malloc(capacity * sizeof(run));
		if (stack == NULL) {
			return -1;
		}
	}

	run *sp = stack;
	push(&sp, strings, n, depth);
	while (sp > stack) {
		sp--;
		uchar **p = sp->base;
		n = sp->n;
		size_t d = sp->depth;

		/* Choose a pivot and move it to the front. */
		uchar **l = p, **m = p + n / 2, **r = p + n - 1;
		if (n > NINTHER_CUTOFF) {
			size_t k = n / 8;
			l = med3(l, l + k, l + 2 * k, d);
			m = med3(m - k, m, m + k, d);
			r = med3(r - 2 * k, r - k, r, d);
		}
		m = med3(l, m, r, d);
		swap(p, m);
		int pivot = CH(p, d);

		/*
		 * Split-end partitioning: elements equal to the pivot collect at
		 * both ends ([p, ol) and (or, end)), smaller ones in [ol, il) and
		 * larger ones in (ir, or].
		 */
		uchar **end = p + n;
		uchar **il = p + 1, **ir = end - 1, **ol, **or;
		while (il <= ir && CH(il, d) == pivot) {
			il++;
		}
		ol = il;
		while (il <= ir && CH(ir, d) == pivot) {
			ir--;
		}
		or = ir;
		for (;;) {
			int k;
			while (il <= ir && (k = CH(il, d) - pivot) <= 0) {
				if (k == 0) {
					swap(ol++, il);
				}
				il++;
			}
			while (il <= ir && (k = CH(ir, d) - pivot) >= 0) {
				if (k == 0) {
					swap(ir, or--);
				}
				ir--;
			}
			if (il > ir) {
				break;
			}
			swap(il++, ir--);
		}

		/* Move the equal elements from the ends into the middle. */
		size_t nlo = (size_t)(il - ol);
		size_t nhi = (size_t)(or - ir);
		size_t neq = n - nlo - nhi;
		size_t k = (size_t)(ol - p);
		if (k > nlo) {
			k = nlo;
		}
		vecswap(p, il - k, k);
		k = (size_t)(end - or - 1);
		if (k > nhi) {
			k = nhi;
		}
		vecswap(il, end - k, k);

		/* Strings equal to the pivot continue at the next byte, unless
		 * the pivot was the terminator, in which case they are identical. */
		if (pivot != 0) {
			push(&sp, p + nlo, neq, d + 1);
		}
		push(&sp, p, nlo, d);
		push(&sp, end - nhi, nhi, d);
	}

	if (stack != local) {
		free(stack);
	}
	return 0;
}
