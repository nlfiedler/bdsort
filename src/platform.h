/*
 * Copyright 2026 Nathan Fiedler. All rights reserved.
 * Use of this source code is governed by a BSD-style
 * license that can be found in the LICENSE file.
 *
 * The operating system services bdsort needs beyond standard C: threads, a
 * monotonic clock, temporary files, and a few queries.  platform_posix.c
 * implements them for Linux and macOS, platform_win32.c for Windows.
 */

#ifndef BDSORT_PLATFORM_H
#define BDSORT_PLATFORM_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef _WIN32
/* The layouts of SRWLOCK and CONDITION_VARIABLE, so that this header need
 * not include <windows.h>; platform_win32.c checks that they match.  All
 * zero bytes is a valid unlocked mutex and condition variable. */
typedef struct { void *ptr; } plat_mutex;
typedef struct { void *ptr; } plat_cond;
typedef struct {
	void *handle;
	void *(*fn)(void *);
	void *arg;
} plat_thread;
#else
#include <pthread.h>
typedef pthread_mutex_t plat_mutex;
typedef pthread_cond_t plat_cond;
typedef pthread_t plat_thread;
#endif

void plat_mutex_init(plat_mutex *m);
void plat_mutex_destroy(plat_mutex *m);
void plat_mutex_lock(plat_mutex *m);
void plat_mutex_unlock(plat_mutex *m);

void plat_cond_init(plat_cond *c);
void plat_cond_destroy(plat_cond *c);
/* May return without a broadcast; callers wait in a loop. */
void plat_cond_wait(plat_cond *c, plat_mutex *m);
void plat_cond_broadcast(plat_cond *c);

/* Run fn(arg) in a new thread; returns 0, or -1 if it cannot be started.
 * *t must stay in place until plat_thread_join. */
int plat_thread_create(plat_thread *t, void *(*fn)(void *), void *arg);
void plat_thread_join(plat_thread *t);

/* Nanoseconds from a monotonic clock with an arbitrary origin. */
uint64_t plat_nanotime(void);

/* Processors available to this process; at least 1. */
int plat_cpu_count(void);

/*
 * Temporary files.  A file is removed when it is closed, or when the process
 * exits.  PLAT_NO_FILE means no file; valid files are never negative.  On
 * failure, the functions below put the operating system's description of
 * the problem in err (errlen bytes) and return a negative value.
 */
typedef intptr_t plat_file;
#define PLAT_NO_FILE ((plat_file)-1)

plat_file plat_temp_file(const char *dir, char *err, size_t errlen);
/* Write all n bytes: 0 or -1. */
int plat_write(plat_file f, const void *p, size_t n, char *err, size_t errlen);
/* Read n bytes, or fewer only at the end of the file: the count, or -1. */
ptrdiff_t plat_read(plat_file f, void *p, size_t n, char *err, size_t errlen);
/* Go back to the start of the file: 0 or -1. */
int plat_rewind(plat_file f, char *err, size_t errlen);
void plat_close(plat_file f);

/* How many files this process may have open, or SIZE_MAX if there is no
 * practical limit. */
size_t plat_file_limit(void);
/* Ask for a higher limit on open files, if there is one. */
void plat_raise_file_limit(void);

/* The system's directory for temporary files, used when $TMPDIR is not
 * set: "/tmp", or the Windows temporary directory (in buf, n bytes). */
const char *plat_temp_dir(char *buf, size_t n);

/* The description of errno value e, in buf (n bytes); thread safe. */
const char *plat_strerror(int e, char *buf, size_t n);

/* Read and write f as bytes: no newline translation on Windows. */
void plat_binary_mode(FILE *f);

#endif /* BDSORT_PLATFORM_H */
