/*
 * Copyright 2026 Nathan Fiedler. All rights reserved.
 * Use of this source code is governed by a BSD-style
 * license that can be found in the LICENSE file.
 *
 * Platform services for Windows.
 *
 * Temporary files are Win32 handles rather than C runtime descriptors: the
 * runtime allows at most 8192 descriptors, which threads would have to
 * share, and FILE_FLAG_DELETE_ON_CLOSE removes the file however the process
 * ends, like unlinking an open file on POSIX systems.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform.h"

_Static_assert(sizeof(plat_mutex) == sizeof(SRWLOCK), "plat_mutex is not an SRWLOCK");
_Static_assert(sizeof(plat_cond) == sizeof(CONDITION_VARIABLE),
               "plat_cond is not a CONDITION_VARIABLE");

/* Describe a Win32 error code: FormatMessage, less its final ".\r\n". */
static void win_error(DWORD code, char *err, size_t errlen) {
	if (errlen == 0) {
		return;
	}
	DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
	                         NULL, code, 0, err, errlen > 0xFFFF ? 0xFFFF : (DWORD)errlen,
	                         NULL);
	if (n == 0) {
		snprintf(err, errlen, "error %lu", (unsigned long)code);
		return;
	}
	while (n > 0 && (err[n - 1] == '\r' || err[n - 1] == '\n' || err[n - 1] == ' ' ||
	                 err[n - 1] == '.')) {
		n--;
	}
	err[n] = '\0';
}

void plat_mutex_init(plat_mutex *m) {
	InitializeSRWLock((PSRWLOCK)m);
}

void plat_mutex_destroy(plat_mutex *m) {
	(void)m; /* SRW locks need no cleanup */
}

void plat_mutex_lock(plat_mutex *m) {
	AcquireSRWLockExclusive((PSRWLOCK)m);
}

void plat_mutex_unlock(plat_mutex *m) {
	ReleaseSRWLockExclusive((PSRWLOCK)m);
}

void plat_cond_init(plat_cond *c) {
	InitializeConditionVariable((PCONDITION_VARIABLE)c);
}

void plat_cond_destroy(plat_cond *c) {
	(void)c; /* condition variables need no cleanup */
}

void plat_cond_wait(plat_cond *c, plat_mutex *m) {
	SleepConditionVariableSRW((PCONDITION_VARIABLE)c, (PSRWLOCK)m, INFINITE, 0);
}

void plat_cond_broadcast(plat_cond *c) {
	WakeAllConditionVariable((PCONDITION_VARIABLE)c);
}

/* Threads start here, to call a function of the POSIX shape. */
static unsigned __stdcall thread_start(void *p) {
	plat_thread *t = p;
	t->fn(t->arg);
	return 0;
}

int plat_thread_create(plat_thread *t, void *(*fn)(void *), void *arg) {
	t->fn = fn;
	t->arg = arg;
	/* _beginthreadex, not CreateThread, so that the C runtime is set up
	 * for the thread. */
	uintptr_t h = _beginthreadex(NULL, 0, thread_start, t, 0, NULL);
	if (h == 0) {
		return -1;
	}
	t->handle = (void *)h;
	return 0;
}

void plat_thread_join(plat_thread *t) {
	WaitForSingleObject(t->handle, INFINITE);
	CloseHandle(t->handle);
}

uint64_t plat_nanotime(void) {
	static LARGE_INTEGER freq; /* constant, so racing to set it is harmless */
	if (freq.QuadPart == 0) {
		QueryPerformanceFrequency(&freq);
	}
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	uint64_t c = (uint64_t)now.QuadPart, f = (uint64_t)freq.QuadPart;
	/* In two parts, as c * 1e9 would overflow. */
	return c / f * 1000000000u + c % f * 1000000000u / f;
}

int plat_cpu_count(void) {
	DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
	return n < 1 ? 1 : n > INT_MAX ? INT_MAX : (int)n;
}

plat_file plat_temp_file(const char *dir, char *err, size_t errlen) {
	static volatile LONG counter;
	size_t dlen = strlen(dir);
	const char *sep = dlen > 0 && (dir[dlen - 1] == '\\' || dir[dlen - 1] == '/') ? "" : "\\";
	size_t len = dlen + 64;
	char *path = malloc(len);
	if (path == NULL) {
		snprintf(err, errlen, "out of memory");
		return PLAT_NO_FILE;
	}
	/* Unique within the process thanks to the counter; CREATE_NEW guards
	 * against a stale file left with the same name. */
	DWORD code = ERROR_FILE_EXISTS;
	for (int tries = 0; tries < 100 && code == ERROR_FILE_EXISTS; tries++) {
		snprintf(path, len, "%s%sbdsort.%lu.%ld.tmp", dir, sep,
		         (unsigned long)GetCurrentProcessId(), (long)InterlockedIncrement(&counter));
		HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW,
		                       FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
		if (h != INVALID_HANDLE_VALUE) {
			free(path);
			return (plat_file)(intptr_t)h;
		}
		code = GetLastError();
	}
	free(path);
	win_error(code, err, errlen);
	return PLAT_NO_FILE;
}

/* ReadFile and WriteFile take 32-bit sizes. */
#define MAX_IO ((DWORD)1 << 30)

int plat_write(plat_file f, const void *p, size_t n, char *err, size_t errlen) {
	const unsigned char *q = p;
	while (n > 0) {
		DWORD want = n > MAX_IO ? MAX_IO : (DWORD)n;
		DWORD done;
		if (!WriteFile((HANDLE)f, q, want, &done, NULL)) {
			win_error(GetLastError(), err, errlen);
			return -1;
		}
		q += done;
		n -= done;
	}
	return 0;
}

ptrdiff_t plat_read(plat_file f, void *p, size_t n, char *err, size_t errlen) {
	unsigned char *q = p;
	size_t got = 0;
	while (got < n) {
		size_t left = n - got;
		DWORD want = left > MAX_IO ? MAX_IO : (DWORD)left;
		DWORD done;
		if (!ReadFile((HANDLE)f, q + got, want, &done, NULL)) {
			win_error(GetLastError(), err, errlen);
			return -1;
		}
		if (done == 0) {
			break;
		}
		got += done;
	}
	return (ptrdiff_t)got;
}

int plat_rewind(plat_file f, char *err, size_t errlen) {
	LARGE_INTEGER zero;
	zero.QuadPart = 0;
	if (!SetFilePointerEx((HANDLE)f, zero, NULL, FILE_BEGIN)) {
		win_error(GetLastError(), err, errlen);
		return -1;
	}
	return 0;
}

void plat_close(plat_file f) {
	CloseHandle((HANDLE)f);
}

size_t plat_file_limit(void) {
	return SIZE_MAX; /* handles are limited only by memory */
}

void plat_raise_file_limit(void) {
}

const char *plat_temp_dir(char *buf, size_t n) {
	DWORD len = n > MAX_PATH + 1 ? MAX_PATH + 1 : (DWORD)n;
	DWORD got = GetTempPathA(len, buf);
	if (got == 0 || got >= len) {
		return ".";
	}
	/* Drop the trailing separator, except from a root like "C:\". */
	if (got > 3 && (buf[got - 1] == '\\' || buf[got - 1] == '/')) {
		buf[got - 1] = '\0';
	}
	return buf;
}

const char *plat_strerror(int e, char *buf, size_t n) {
	if (strerror_s(buf, n, e) != 0) {
		snprintf(buf, n, "error %d", e);
	}
	return buf;
}

void plat_binary_mode(FILE *f) {
	_setmode(_fileno(f), _O_BINARY);
}
