/* Built and preloaded by tests/test_waits_ignore_date.glow on Linux: the
   date clock reads one hour ahead, as after the date is changed. */
#define _GNU_SOURCE
#include <time.h>
#include <dlfcn.h>

int clock_gettime(clockid_t c, struct timespec *ts) {
    static int (*real)(clockid_t, struct timespec *);
    if (!real) real = (int (*)(clockid_t, struct timespec *))dlsym(RTLD_NEXT, "clock_gettime");
    int r = real(c, ts);
    if (c == CLOCK_REALTIME) ts->tv_sec += 3600;
    return r;
}
