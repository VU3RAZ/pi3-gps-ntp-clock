// How consistent is [cnt | clock_gettime | cnt]? For each reading compute K candidates and show the spread.
#define _GNU_SOURCE
#include <math.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static inline uint64_t cnt(void) { uint64_t v; __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v) :: "memory"); return v; }
static inline int64_t rt(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return t.tv_sec * 1000000000LL + t.tv_nsec; }
int main(void) {
    cpu_set_t s; CPU_ZERO(&s); CPU_SET(2, &s); sched_setaffinity(0, sizeof s, &s);
    const double tk = 1e9 / 19200000.0;
    for (int rep = 0; rep < 3; rep++) {
        uint64_t a[48], b[48]; int64_t t[48];
        for (int i = 0; i < 48; i++) { a[i] = cnt(); t[i] = rt(); b[i] = cnt(); }
        printf("rep %d: K_a = (t-t0) - (a-a0)*tick, ns [width ticks]:\n", rep);
        for (int i = 0; i < 48; i++) {
            double ka = (double) (t[i] - t[0]) - (double) (a[i] - a[0]) * tk;
            printf("%7.1f[%lu] ", ka, (unsigned long) (b[i] - a[i]));
            if (i % 8 == 7) printf("\n");
        }
    }
    return 0;
}
