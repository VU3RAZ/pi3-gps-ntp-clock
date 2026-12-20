// Cost of the pieces of a PPS read bracket on a Pi 3: GPIO level read, clock_gettime, raw counter read.
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static inline uint64_t cnt(void) { uint64_t v; __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v) :: "memory"); return v; }
static inline uint64_t frq(void) { uint64_t v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); return v; }
static inline int64_t rt(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return t.tv_sec * 1000000000LL + t.tv_nsec; }
static int cmp(const void *a, const void *b) { int64_t x = *(int64_t *)a, y = *(int64_t *)b; return (x > y) - (x < y); }
#define N 200000
static int64_t d[N];
static void report(const char *name, double scale) {
    qsort(d, N, sizeof d[0], cmp);
    printf("%-44s p1 %7.1f  p50 %7.1f  p99 %7.1f  p99.9 %8.1f  ns\n", name, d[N/100]*scale, d[N/2]*scale, d[N*99/100]*scale, d[N*999/1000]*scale);
}
int main(int argc, char **argv) {
    int cpu = argc > 1 ? atoi(argv[1]) : 2;
    cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s); sched_setaffinity(0, sizeof s, &s);
    int fd = open("/dev/gpiomem", O_RDONLY | O_SYNC);
    volatile uint32_t *g = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    volatile uint32_t *lev = g + 0x34 / 4;
    double tick = 1e9 / frq();
    printf("counter frequency %lu Hz (%.2f ns/tick), cpu %d\n", (unsigned long) frq(), tick, cpu);
    uint32_t sink = 0;
    // 1. one loop iteration of the CURRENT ppspoll: gpio read + clock_gettime
    for (int i = 0; i < N; i++) { int64_t a = rt(); sink += *lev; int64_t b = rt(); sink += *lev; int64_t c = rt(); d[i] = c - a; (void) b; }
    report("current: 2x(gpio read + clock_gettime)", 1);
    // 2. clock_gettime alone, measured in counter ticks around it
    for (int i = 0; i < N; i++) { uint64_t a = cnt(); int64_t t = rt(); uint64_t b = cnt(); d[i] = b - a; (void) t; }
    report("cnt | clock_gettime | cnt (ticks->ns)", tick);
    // 3. new loop iteration: gpio read + (dsb ld; isb; mrs cntvct), two iterations = bracket
    for (int i = 0; i < N; i++) {
        uint64_t a = cnt();
        sink += *lev; __asm__ volatile("dsb ld" ::: "memory"); uint64_t b = cnt();
        sink += *lev; __asm__ volatile("dsb ld" ::: "memory"); uint64_t c = cnt();
        d[i] = c - a; (void) b;
    }
    report("new: 2x(gpio read + dsb + cntvct) (ticks)", tick);
    // 4. counter read alone
    for (int i = 0; i < N; i++) { uint64_t a = cnt(); uint64_t b = cnt(); d[i] = b - a; }
    report("cntvct read alone (ticks)", tick);
    // 5. gpio read alone, timed over 1000 reads
    for (int i = 0; i < N / 100; i++) { int64_t a = rt(); for (int k = 0; k < 1000; k++) sink += *lev; __asm__ volatile("dsb ld" ::: "memory"); d[i] = rt() - a; }
    for (int i = N / 100; i < N; i++) d[i] = d[i % (N / 100)];
    report("1000 gpio reads (ns per 1000)", 1);
    // 6. calibration pair: how often does clock_gettime fit within 0 or 1 counter ticks?
    long w[8] = {0};
    for (int i = 0; i < N; i++) { uint64_t a = cnt(); int64_t t = rt(); uint64_t b = cnt(); (void) t; w[b - a < 7 ? b - a : 7]++; }
    printf("cnt|clock_gettime|cnt width in ticks: 0:%ld 1:%ld 2:%ld 3:%ld 4:%ld 5:%ld 6:%ld 7+:%ld\n", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    return sink == 12345;
}
