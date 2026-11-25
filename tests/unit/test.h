/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test.h - a minimal unit test harness: CHECK() counts failures, RUN()
 * runs one test function, and the program exits 1 on any failure.
 */
#ifndef SSPACES_TEST_H
#define SSPACES_TEST_H

#include <stdio.h>

static int test_failures;
static int test_checks;

#define CHECK(cond) do { \
	test_checks++; \
	if (!(cond)) { \
		test_failures++; \
		fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, \
			__LINE__, #cond); \
	} \
} while (0)

#define RUN(fn) do { \
	int before = test_failures; \
	fn(); \
	printf("%s %s\n", test_failures == before ? "ok  " : "FAIL", #fn); \
} while (0)

#define TEST_DONE(name) do { \
	printf("%s: %d checks, %d failed\n", name, test_checks, \
	       test_failures); \
	return test_failures ? 1 : 0; \
} while (0)

#endif /* SSPACES_TEST_H */
