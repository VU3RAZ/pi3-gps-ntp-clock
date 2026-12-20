// Dump per-iteration counter deltas (ticks) around the PPS rising edge, polling like ppspoll v3.
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
static inline uint64_t cnt(void) { uint64_t v; __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v) :: "memory"); return v; }
static inline uint32_t rd(volatile uint32_t *l) { uint32_t v = *l; __asm__ volatile("dsb ld" ::: "memory"); return v; }
#define N 4096
static uint64_t c[N]; static uint32_t lv[N];
int main(int argc, char **argv) {
    int pulses = argc > 1 ? atoi(argv[1]) : 3;
    cpu_set_t s; CPU_ZERO(&s); CPU_SET(3, &s); sched_setaffinity(0, sizeof s, &s);
    struct sched_param sp = {.sched_priority = 70}; sched_setscheduler(0, SCHED_FIFO, &sp);
    volatile uint32_t *g = mmap(NULL, 4096, PROT_READ, MAP_SHARED, open("/dev/gpiomem", O_RDONLY | O_SYNC), 0);
    volatile uint32_t *lev = g + 0x34 / 4; uint32_t m = 1u << 21;
    for (int p = 0; p < pulses; p++) {
        while (rd(lev) & m) {}                       // wait for low
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        if (ts.tv_nsec < 990000000L) {               // sleep until ~10 ms before the second
            struct timespec w = {ts.tv_sec, 990000000L}; clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &w, NULL);
        }
        int i = 0, k = -1;
        for (;;) {                                   // ring until edge, then 2000 more
            uint32_t v = rd(lev); uint64_t t = cnt();
            c[i % N] = t; lv[i % N] = v & m;
            if (k < 0 && (v & m)) k = i;
            if (k >= 0 && i - k >= 2000) break;
            i++;
        }
        printf("pulse %d: edge at iteration %d\n deltas (ticks) k-40..k+120, '|' marks edge:\n ", p, k);
        for (int j = k - 40; j < k + 120; j++) printf("%s%lu ", j == k ? "| " : "", (unsigned long) (c[j % N] - c[(j - 1) % N]));
        // big gaps anywhere in k-2000..k+2000
        printf("\n gaps > 3 ticks in k-1000..k+2000: ");
        for (int j = k - 1000; j < k + 2000; j++) { uint64_t d = c[j % N] - c[(j - 1) % N]; if (d > 3) printf("[%+d: %lu] ", j - k, (unsigned long) d); }
        uint64_t span = c[(k + 1999) % N] - c[(k - 1000) % N];
        printf("\n mean iteration over 3000: %.1f ns\n", span * 52.083 / 2999);
    }
    return 0;
}
