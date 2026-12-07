/*
 * A minimal unit test harness: TEST(name) defines a test, RUN(name) runs it
 * (or skips it when test names were given on the command line), and the
 * CHECK macros record failures without stopping the test.
 */

#ifndef BDSORT_TEST_H
#define BDSORT_TEST_H

#include <stdio.h>
#include <string.h>

static int test_failures;
static int test_count;
static const char *test_current;
static int test_argc;
static char **test_argv;

/* With arguments, run only the tests named by them. */
static int test_selected(const char *name) {
	if (test_argc < 2) {
		return 1;
	}
	for (int i = 1; i < test_argc; i++) {
		if (strcmp(test_argv[i], name) == 0) {
			return 1;
		}
	}
	return 0;
}

#define TEST_INIT(argc, argv) (test_argc = (argc), test_argv = (argv))

#define TEST(name) static void test_##name(void)

#define RUN(name)                                     \
	do {                                              \
		if (!test_selected(#name)) {                  \
			break;                                    \
		}                                             \
		int before_ = test_failures;                  \
		test_current = #name;                         \
		test_count++;                                 \
		test_##name();                                \
		printf("%s %s\n",                             \
		       test_failures == before_ ? "ok  " : "FAIL", #name); \
		fflush(stdout);                               \
	} while (0)

#define CHECK(cond)                                                     \
	do {                                                                \
		if (!(cond)) {                                                  \
			fprintf(stderr, "%s:%d: %s: check failed: %s\n", __FILE__,  \
			        __LINE__, test_current, #cond);                     \
			test_failures++;                                            \
		}                                                               \
	} while (0)

#define CHECK_EQ_SIZE(a, b)                                             \
	do {                                                                \
		unsigned long long a_ = (unsigned long long)(a);                \
		unsigned long long b_ = (unsigned long long)(b);                \
		if (a_ != b_) {                                                 \
			fprintf(stderr, "%s:%d: %s: %s == %llu, expected %llu\n",   \
			        __FILE__, __LINE__, test_current, #a, a_, b_);      \
			test_failures++;                                            \
		}                                                               \
	} while (0)

#define TEST_SUMMARY()                                                   \
	(printf("%d tests, %d failures\n", test_count, test_failures),     \
	 test_failures == 0 ? 0 : 1)

#endif
