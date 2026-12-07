/*
 * Copyright 2026 Nathan Fiedler. All rights reserved.
 * Use of this source code is governed by a BSD-style
 * license that can be found in the LICENSE file.
 *
 * getopt_long for systems without <getopt.h>; see getopt_long.h.  Error
 * messages follow GNU getopt's.
 */

#include <stdio.h>
#include <string.h>

#include "getopt_long.h"

char *optarg;
int optind = 1;
int opterr = 1;
int optopt;

/* Position of the next option letter in argv[optind] ("-vj4"), or 0 when
 * the next option starts a new argument. */
static size_t nextchar;

static int long_option(int argc, char *const argv[], const struct option *longopts,
                       int *longindex) {
	const char *arg = argv[optind++];
	const char *name = arg + 2;
	const char *eq = strchr(name, '=');
	size_t len = eq != NULL ? (size_t)(eq - name) : strlen(name);
	int found = -1;
	int ambiguous = 0;
	for (int i = 0; longopts[i].name != NULL; i++) {
		if (strncmp(longopts[i].name, name, len) != 0) {
			continue;
		}
		if (strlen(longopts[i].name) == len) {
			found = i; /* an exact match wins over prefixes */
			ambiguous = 0;
			break;
		}
		if (found < 0) {
			found = i;
		} else {
			ambiguous = 1;
		}
	}
	optopt = 0;
	if (found < 0 || ambiguous) {
		if (opterr) {
			fprintf(stderr, ambiguous ? "%s: option '%.*s' is ambiguous\n"
			                          : "%s: unrecognized option '%.*s'\n",
			        argv[0], (int)len + 2, arg);
		}
		return '?';
	}

	const struct option *o = &longopts[found];
	if (o->has_arg == no_argument) {
		if (eq != NULL) {
			if (opterr) {
				fprintf(stderr, "%s: option '--%s' doesn't allow an argument\n",
				        argv[0], o->name);
			}
			optopt = o->flag == NULL ? o->val : 0;
			return '?';
		}
	} else if (eq != NULL) {
		optarg = (char *)(eq + 1);
	} else if (o->has_arg == required_argument) {
		if (optind >= argc) {
			if (opterr) {
				fprintf(stderr, "%s: option '--%s' requires an argument\n", argv[0],
				        o->name);
			}
			optopt = o->flag == NULL ? o->val : 0;
			return '?';
		}
		optarg = argv[optind++];
	}
	if (longindex != NULL) {
		*longindex = found;
	}
	if (o->flag != NULL) {
		*o->flag = o->val;
		return 0;
	}
	return o->val;
}

int getopt_long(int argc, char *const argv[], const char *optstring,
                const struct option *longopts, int *longindex) {
	optarg = NULL;
	if (nextchar == 0) {
		if (optind >= argc) {
			return -1;
		}
		const char *arg = argv[optind];
		if (arg[0] != '-' || arg[1] == '\0') {
			return -1; /* an operand, or "-" for standard input */
		}
		if (strcmp(arg, "--") == 0) {
			optind++;
			return -1;
		}
		if (arg[1] == '-') {
			return long_option(argc, argv, longopts, longindex);
		}
		nextchar = 1;
	}

	const char *arg = argv[optind];
	int c = (unsigned char)arg[nextchar++];
	const char *spec = c == ':' ? NULL : strchr(optstring, c);
	int last = arg[nextchar] == '\0'; /* no more letters in this argument */
	int colon = optstring[0] == ':';  /* report a missing argument as ':' */
	if (spec == NULL) {
		optopt = c;
		if (last) {
			nextchar = 0;
			optind++;
		}
		if (opterr && !colon) {
			fprintf(stderr, "%s: invalid option -- '%c'\n", argv[0], c);
		}
		return '?';
	}
	if (spec[1] != ':') {
		if (last) {
			nextchar = 0;
			optind++;
		}
		return c;
	}

	/* The option takes an argument: the rest of this one ("-j4"), or the
	 * next one ("-j 4") unless the argument is optional. */
	size_t rest = nextchar;
	nextchar = 0;
	optind++;
	if (!last) {
		optarg = (char *)(arg + rest);
	} else if (spec[2] != ':') {
		if (optind >= argc) {
			optopt = c;
			if (opterr && !colon) {
				fprintf(stderr, "%s: option requires an argument -- '%c'\n", argv[0], c);
			}
			return colon ? ':' : '?';
		}
		optarg = argv[optind++];
	}
	return c;
}
