/*
 * Copyright 2009 David B. Ring. All rights reserved.
 * Use of this source code is governed by a BSD-style
 * license that can be found in the LICENSE file.
 */

#ifndef BDSORT_MKQSORT_H
#define BDSORT_MKQSORT_H

#include <stddef.h>

/*
 * Sort an array of pointers to NUL-terminated strings into unsigned byte
 * order (the same order as strcmp in the C locale).  All strings must share
 * the same first `depth` bytes; comparison starts at that offset.
 *
 * mkqsort is the Bentley-Sedgewick multikey quicksort; arrays shorter than
 * a small cutoff are handed to insertion_sort.  Returns 0 on success, or -1
 * if it could not allocate its work stack (only possible for very large n).
 */
int mkqsort(unsigned char **strings, size_t n, size_t depth);
void insertion_sort(unsigned char **strings, size_t n, size_t depth);

#endif
