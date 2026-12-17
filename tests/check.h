/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef RB_TEST_CHECK_H
#define RB_TEST_CHECK_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

static int rb_test_failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            rb_test_failures++;                                                                    \
        }                                                                                          \
    } while (0)

#define CHECK_EQ(expected, actual)                                                                 \
    do {                                                                                           \
        unsigned long long _exp = (unsigned long long)(expected);                                  \
        unsigned long long _act = (unsigned long long)(actual);                                    \
        if (_exp != _act) {                                                                        \
            fprintf(stderr, "FAIL %s:%d: %s: expected 0x%llx, got 0x%llx\n", __FILE__, __LINE__,   \
                    #actual, _exp, _act);                                                          \
            rb_test_failures++;                                                                    \
        }                                                                                          \
    } while (0)

#define RUN_TEST(fn)                                                                               \
    do {                                                                                           \
        int _before = rb_test_failures;                                                            \
        fn();                                                                                      \
        printf("%s %s\n", rb_test_failures == _before ? "ok  " : "FAIL", #fn);                     \
    } while (0)

#endif
