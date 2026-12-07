/*
 * Copyright 2026 Nathan Fiedler. All rights reserved.
 * Use of this source code is governed by a BSD-style
 * license that can be found in the LICENSE file.
 *
 * getopt_long for systems without <getopt.h> (Windows).  Options must come
 * before the operands, as with POSIX getopt; "--" ends the options, and a
 * long option may be abbreviated to any unique prefix.
 */

#ifndef BDSORT_GETOPT_LONG_H
#define BDSORT_GETOPT_LONG_H

struct option {
	const char *name;
	int has_arg;   /* no_argument, required_argument, or optional_argument */
	int *flag;     /* if not NULL, set *flag to val and return 0 */
	int val;
};

#define no_argument 0
#define required_argument 1
#define optional_argument 2

extern char *optarg;
extern int optind, opterr, optopt;

int getopt_long(int argc, char *const argv[], const char *optstring,
                const struct option *longopts, int *longindex);

#endif /* BDSORT_GETOPT_LONG_H */
