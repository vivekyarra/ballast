#ifndef TEST_UTIL_H
#define TEST_UTIL_H
#include <math.h>
#include <stdio.h>
static int g_fail = 0;
#define CHECK(name, cond) do { int ok_ = !!(cond); \
    printf("%s: %s\n", ok_ ? "PASS" : "FAIL", name); if (!ok_) g_fail++; } while (0)
#define CHECK_NEAR(name, val, expect, tol) do { double v_ = (val), e_ = (expect), t_ = (tol); \
    int ok_ = fabs(v_ - e_) <= t_; \
    printf("%s: %s (got %.6g, want %.6g +/- %.3g)\n", ok_ ? "PASS" : "FAIL", name, v_, e_, t_); \
    if (!ok_) g_fail++; } while (0)
#endif
