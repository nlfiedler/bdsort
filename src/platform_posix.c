/*
 * Copyright 2026 Nathan Fiedler. All rights reserved.
 * Use of this source code is governed by a BSD-style
 * license that can be found in the LICENSE file.
 *
 * Platform services for Linux, macOS, and other POSIX systems.
 */

#define _POSIX_C_SOURCE 200809L
/* macOS hides _SC_NPROCESSORS_ONLN (an extension) without this. */
#define _DARWIN_C_SOURCE

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "platform.h"

void plat_mutex_init(plat_mutex *m) {
	pthread_mutex_init(m, NULL);
}

void plat_mutex_destroy(plat_mutex *m) {
	pthread_mutex_destroy(m);
}

void plat_mutex_lock(plat_mutex *m) {
	pthread_mutex_lock(m);
}

void plat_mutex_unlock(plat_mutex *m) {
	pthread_mutex_unlock(m);
}

void plat_cond_init(plat_cond *c) {
	pthread_cond_init(c, NULL);
}

void plat_cond_destroy(plat_cond *c) {
	pthread_cond_destroy(c);
}

void plat_cond_wait(plat_cond *c, plat_mutex *m) {
	pthread_cond_wait(c, m);
}

void plat_cond_broadcast(plat_cond *c) {
	pthread_cond_broadcast(c);
}

int plat_thread_create(plat_thread *t, void *(*fn)(void *), void *arg) {
	return pthread_create(t, NULL, fn, arg) == 0 ? 0 : -1;
}

void plat_thread_join(plat_thread *t) {
	pthread_join(*t, NULL);
}

uint64_t plat_nanotime(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

int plat_cpu_count(void) {
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	return n < 1 ? 1 : n > INT32_MAX ? INT32_MAX : (int)n;
}

plat_file plat_temp_file(const char *dir, char *err, size_t errlen) {
	size_t len = strlen(dir) + 32;
	char *path = malloc(len);
	if (path == NULL) {
		snprintf(err, errlen, "out of memory");
		return PLAT_NO_FILE;
	}
	snprintf(path, len, "%s/bdsort.XXXXXX", dir);
	int fd = mkstemp(path);
	if (fd < 0) {
		plat_strerror(errno, err, errlen);
	} else {
		unlink(path); /* removed automatically when closed */
	}
	free(path);
	return fd < 0 ? PLAT_NO_FILE : (plat_file)fd;
}

int plat_write(plat_file f, const void *p, size_t n, char *err, size_t errlen) {
	const unsigned char *q = p;
	while (n > 0) {
		ssize_t w = write((int)f, q, n);
		if (w < 0) {
			if (errno == EINTR) {
				continue;
			}
			plat_strerror(errno, err, errlen);
			return -1;
		}
		q += w;
		n -= (size_t)w;
	}
	return 0;
}

ptrdiff_t plat_read(plat_file f, void *p, size_t n, char *err, size_t errlen) {
	unsigned char *q = p;
	size_t got = 0;
	while (got < n) {
		ssize_t r = read((int)f, q + got, n - got);
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			plat_strerror(errno, err, errlen);
			return -1;
		}
		if (r == 0) {
			break;
		}
		got += (size_t)r;
	}
	return (ptrdiff_t)got;
}

int plat_rewind(plat_file f, char *err, size_t errlen) {
	if (lseek((int)f, 0, SEEK_SET) < 0) {
		plat_strerror(errno, err, errlen);
		return -1;
	}
	return 0;
}

void plat_close(plat_file f) {
	close((int)f);
}

size_t plat_file_limit(void) {
	struct rlimit rl;
	if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY) {
		return SIZE_MAX;
	}
	return (size_t)rl.rlim_cur;
}

/* Allow enough open files for the temporary bucket files. */
void plat_raise_file_limit(void) {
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

const char *plat_temp_dir(char *buf, size_t n) {
	(void)buf;
	(void)n;
	return "/tmp";
}

const char *plat_strerror(int e, char *buf, size_t n) {
	if (strerror_r(e, buf, n) != 0) {
		snprintf(buf, n, "error %d", e);
	}
	return buf;
}

void plat_binary_mode(FILE *f) {
	(void)f;
}
