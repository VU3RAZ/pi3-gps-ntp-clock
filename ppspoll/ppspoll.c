// ppspoll: timestamp the GPS PPS edge on a dedicated, isolated CPU core by polling the GPIO level
// register directly (no interrupts), and feed the result to chrony through a SOCK refclock.
//
// Each second it sleeps until 0.5 ms before the expected edge, then busy-polls GPLEV0 until the rising
// edge appears and for POST more iterations after it.
//
// Method 1 (default, "fit"): after every GPIO read it reads the ARM generic timer (cntvct_el0, 19.2 MHz)
// into a ring buffer. A GPIO read costs a near-constant ~58 ns on a Pi 3, so before the edge the loop
// is a metronome (~78 ns per iteration, counter steps 1,2,1,2...). A least-squares line through the
// counter values of the PRE iterations before the edge gives each iteration's time to a few ns, well
// below the 52 ns counter tick; it is extrapolated to the edge, which lies between iteration k-1 (low)
// and k (high) and is timestamped at fit(k - 0.5): +/- half an iteration (~22 ns rms).
// Only pre-edge points are fitted: after the edge the kernel's own PPS interrupt handler (on another
// core) competes for the peripheral bus and slows the loop for ~40 us. The pulse is dropped if the
// pre-edge line is bent (max residual > -m ns: something interrupted the loop) or if the edge
// iteration itself took more than 3 counter ticks (the PPS interrupt landed on this core: ~12 us stall).
// Counter -> CLOCK_REALTIME: clock_gettime() reads the same counter, so 48 readings of
// [counter | clock_gettime | counter] fix the offset to ~1 ns, every second, just before the edge.
// All time arithmetic is integer relative to a base: a double cannot hold epoch nanoseconds
// (resolution 256 ns at 1.8e18).
//
// Method 0 ("bracket", -M 0, the previous version): one clock_gettime() between GPIO reads, the edge
// bracketed by the clock reads before the last low and after the first high read (~260 ns), midpoint
// taken; dropped if the bracket exceeds -m ns.
//
// Lost pulses (GPS outage): the system clock keeps running on chrony's last frequency, so a returning
// pulse is still within microseconds of the whole second. The cheap ±window at the whole second is
// therefore tried every second; the expensive wide scan (busy for up to 1.5 s, for a badly-set clock)
// runs after misses 10-12, then backs off: every 8th miss up to 30, every 30th up to 120, then every 60th.
// (Short GPS fades of a few seconds are common here; a wide scan for each was wasted heat on core 3.)
//
// SIGHUP reopens the -l pulse log (for logrotate).
//
// Usage: ppspoll [-c cpu] [-g gpio] [-s socket] [-w window_us] [-m max_ns] [-M 0|1] [-l pulses.csv]
//   defaults: -c 3 -g 21 -s /run/chrony/ppspoll.sock -w 500 -M 1 -m 120 (method 0 default -m 2000)
// chrony.conf:  refclock SOCK /run/chrony/ppspoll.sock refid PPSP poll 2 filter 4 precision 1e-7 prefer
//
// Build: gcc -O2 -Wall -Wextra -o ppspoll ppspoll.c       (aarch64 only)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define SOCK_MAGIC 0x534f434b
struct sock_sample {           // chrony refclock_sock.c protocol
    struct timeval tv;
    double offset;
    int pulse;
    int leap;
    int _pad;
    int magic;
};

#define RING 512               // power of two, > PRE + POST
#define PRE 128
#define POST 16           // keep polling a little after the edge (not fitted)
#define EDGE_MAX_TICKS 3
#define NCAL 48
#define CAL_MAX_W 4           // widest [cnt|clock_gettime|cnt] reading used, ticks

// wide (1.5 s) acquisition scan on this consecutive miss? Narrow whole-second windows otherwise.
static int wide_due(int m) {
    if (m < 10) return 0;
    if (m < 13) return 1;
    return m % (m < 30 ? 8 : m < 120 ? 30 : 60) == 0;
}

static volatile sig_atomic_t running = 1, reopen_log = 0;
static void on_signal(int s) { (void) s; running = 0; }
static void on_hup(int s) { (void) s; reopen_log = 1; }   // logrotate: reopen the pulse log

static FILE *open_log(const char *path) {
    FILE *f = fopen(path, "a");
    if (!f) { perror(path); return NULL; }
    if (ftell(f) == 0) fprintf(f, "edge_ns,sent,period_ns,max_resid_ns,cal_agree\n");
    return f;
}

static inline int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t) ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
static inline uint64_t cnt(void) {
    uint64_t v;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v) :: "memory");
    return v;
}
static inline uint64_t cnt_freq(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}
// GPIO level read that has completed before the next counter read
static inline uint32_t gpio_read(volatile uint32_t *lev) {
    uint32_t v = *lev;
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static int sock_open(const char *path) {
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    if (connect(fd, (struct sockaddr *) &a, sizeof a) < 0) { close(fd); return -1; }
    return fd;
}

// Counter -> CLOCK_REALTIME: realtime(c) = tref + K + (c - cref) * tick_ns   (K small, in ns).
// clock_gettime() converts the counter value it read internally, which lies in [a, b] for each
// [a = cnt | t = clock_gettime | b = cnt] reading. The true K is the one value consistent with every
// reading; candidates come from each reading's endpoints. Returns 0 on success.
struct cal { uint64_t a[NCAL], b[NCAL]; int64_t t[NCAL]; };
// Taking the readings is fast (~10 us); solving is not (up to ~1 ms at 600 MHz), so the readings are
// taken before the edge and solved after it.
static void cal_take(struct cal *cl) {
    for (int i = 0; i < NCAL; i++) { cl->a[i] = cnt(); cl->t[i] = now_ns(); cl->b[i] = cnt(); }
}
static int cal_solve(const struct cal *cl, double tick_ns, uint64_t *cref, int64_t *tref, double *K, int *agree) {
    const uint64_t *a = cl->a, *b = cl->b;
    const int64_t *t = cl->t;
    uint64_t c0 = a[0];
    int64_t t0 = t[0];
    int best_n = 0;
    double best_k = 0;
    // Readings are usually 1-2 ticks wide; at reduced CPU clock (e.g. 600 MHz after under-voltage)
    // clock_gettime takes longer and they widen, so accept up to CAL_MAX_W ticks.
    for (int j = 0; j < NCAL; j++) {
        if (b[j] - a[j] > CAL_MAX_W) continue;
        for (uint64_t cj = a[j]; cj <= b[j]; cj++) {
            double kc = (double) (t[j] - t0) - (double) (cj - c0) * tick_ns;
            int n = 0;
            double ksum = 0;
            for (int i = 0; i < NCAL; i++) {
                if (b[i] - a[i] > CAL_MAX_W) continue;
                for (uint64_t ci = a[i]; ci <= b[i]; ci++) {
                    double ki = (double) (t[i] - t0) - (double) (ci - c0) * tick_ns;
                    if (fabs(ki - kc) <= 2.0) { n++; ksum += ki; break; }
                }
            }
            if (n > best_n) { best_n = n; best_k = ksum / n; }
        }
    }
    *agree = best_n;
    if (best_n < NCAL / 2) return -1;
    *cref = c0;
    *tref = t0;
    *K = best_k;
    return 0;
}

static int send_pulse(int *sfd, const char *sock_path, int64_t edge) {
    if (*sfd < 0) *sfd = sock_open(sock_path);
    struct sock_sample s = {0};
    s.tv.tv_sec = edge / 1000000000LL;
    s.tv.tv_usec = (edge % 1000000000LL) / 1000;
    s.offset = (edge % 1000000000LL) * 1e-9;   // fraction of the second at the pulse (like the kernel PPS driver)
    s.pulse = 1;
    s.magic = SOCK_MAGIC;
    if (*sfd < 0 || send(*sfd, &s, sizeof s, 0) != (ssize_t) sizeof s) {
        if (*sfd >= 0) { close(*sfd); *sfd = -1; }
        return -1;
    }
    return 0;
}

int main(int argc, char **argv) {
    int cpu = 3, pin = 21, window_us = 500, max_ns = -1, method = 1;
    const char *sock_path = "/run/chrony/ppspoll.sock", *log_path = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "c:g:s:w:m:M:l:")) != -1) {
        switch (opt) {
        case 'c': cpu = atoi(optarg); break;
        case 'g': pin = atoi(optarg); break;
        case 's': sock_path = optarg; break;
        case 'w': window_us = atoi(optarg); break;
        case 'm': max_ns = atoi(optarg); break;
        case 'M': method = atoi(optarg); break;
        case 'l': log_path = optarg; break;
        default:
            fprintf(stderr, "usage: %s [-c cpu] [-g gpio] [-s socket] [-w window_us] [-m max_ns] [-M 0|1] [-l pulses.csv]\n", argv[0]);
            return 2;
        }
    }
    if (pin < 0 || pin > 31) { fprintf(stderr, "gpio must be 0-31 (bank 0)\n"); return 2; }
    if (max_ns < 0) max_ns = method ? 120 : 2000;

    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof set, &set) < 0) { perror("sched_setaffinity"); return 1; }
    // Real-time priority above chronyd (FIFO 60) so it cannot preempt the poll window.
    // Polling is ~1 ms per second, far inside the kernel's RT throttle (950 ms/s).
    struct sched_param sp = {.sched_priority = 70};
    if (sched_setscheduler(0, SCHED_FIFO, &sp) < 0) perror("SCHED_FIFO (continuing)");
    if (mlockall(MCL_CURRENT | MCL_FUTURE) < 0) perror("mlockall (continuing)");

    int mfd = open("/dev/gpiomem", O_RDONLY | O_SYNC);
    if (mfd < 0) { perror("/dev/gpiomem"); return 1; }
    volatile uint32_t *gpio = mmap(NULL, 4096, PROT_READ, MAP_SHARED, mfd, 0);
    if (gpio == MAP_FAILED) { perror("mmap"); return 1; }
    volatile uint32_t *gplev0 = gpio + 0x34 / 4;
    const uint32_t mask = 1u << pin;
    const double tick_ns = 1e9 / (double) cnt_freq();

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    struct sigaction sh = {.sa_handler = on_hup};      // no SA_RESTART needed: only interrupts the sleep
    sigaction(SIGHUP, &sh, NULL);
    setvbuf(stdout, NULL, _IOLBF, 0);
    FILE *lf = log_path ? open_log(log_path) : NULL;

    static uint64_t ring[RING];
    int sfd = -1;
    int64_t expected = 0;          // expected next edge (ns, CLOCK_REALTIME); 0 = acquiring
    long n_sent = 0, n_drop = 0, n_miss = 0, n_nosock = 0, n_calfail = 0, n_stall = 0, n_miss_early = 0, n_miss_high = 0, n_wide = 0;
    int64_t wake_late_max = 0;
    int consec_miss = 0, dbg_left = 0;
    long n_calfail_found = 0;
    double width_sum = 0, resid_sum = 0;
    int64_t stat_t = now_ns();
    printf("ppspoll: method %s, cpu %d gpio %d socket %s window ±%d us, drop limit %d ns, counter %.3f ns/tick%s%s\n",
           method ? "fit" : "bracket", cpu, pin, sock_path, window_us, max_ns, tick_ns,
           lf ? ", pulse log " : "", lf ? log_path : "");

    while (running) {
        int64_t deadline;
        if (!expected && !wide_due(consec_miss)) {
            // the system clock is disciplined, so the edge is at (or within microseconds of) a whole second
            int64_t n = now_ns();
            expected = (n / 1000000000LL + 1) * 1000000000LL;
            if (expected - n < (int64_t) window_us * 1000 + 2000000) expected += 1000000000LL;
        }
        if (expected) {
            int64_t wake = expected - (int64_t) window_us * 1000;
            struct timespec ws = {.tv_sec = wake / 1000000000LL, .tv_nsec = wake % 1000000000LL};
            while (clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &ws, NULL) == EINTR && running) {}
            int64_t late = now_ns() - wake;
            if (late > wake_late_max) wake_late_max = late;
            deadline = expected + (int64_t) window_us * 1000;
        } else {
            deadline = now_ns() + 1500000000LL;      // wide acquisition: poll up to 1.5 s (with breaks, see below)
            n_wide++;
        }
        // Find a low level first (the pulse is ~100 ms wide; if we wake inside it, wait for it to end).
        int64_t t = now_ns();
        while (running && (gpio_read(gplev0) & mask) && t < deadline) t = now_ns();
        if (t >= deadline) n_miss_high++;          // pin never went low inside the window
        int found = 0, sent = 0;
        int64_t edge = 0;
        double width = 0, resid = 0;
        int agree = 0;

        if (method == 1) {
            static struct cal cl;
            cal_take(&cl);
            // rough counter deadline from one reading (good to ~100 ns, plenty for a deadline)
            uint64_t dl_cnt = cl.a[NCAL - 1] + (uint64_t) ((double) (deadline - cl.t[NCAL - 1]) / tick_ns);
            uint32_t i = 0, k = 0;
            int have_low = 0;
            uint64_t last_break = cnt(), brk_ticks = (uint64_t) (200e6 / tick_ns);
            while (running) {
                uint32_t v = gpio_read(gplev0);
                uint64_t c = cnt();
                ring[i & (RING - 1)] = c;
                if (!found) {
                    if (v & mask) {
                        if (have_low) { found = 1; k = i; }
                    } else {
                        have_low = 1;
                    }
                    if (!found && c >= dl_cnt) break;
                    if (!found && !expected && c - last_break >= brk_ticks) {   // wide acquisition only
                        struct timespec pause = {0, 5000000L};
                        nanosleep(&pause, NULL);
                        last_break = cnt();
                        have_low = 0;                     // re-establish a low reading after the pause
                    }
                } else if (i - k >= POST) {
                    break;
                }
                i++;
            }
            uint64_t cref = 0;
            int64_t tref = 0;
            double K = 0;
            if (cal_solve(&cl, tick_ns, &cref, &tref, &K, &agree) < 0) {
                // skip this pulse only; the next window comes from the previous prediction
                n_calfail++;
                if (found) { found = 0; n_calfail_found++; }
                if (expected) expected += 1000000000LL;
                else { struct timespec pause = {0, 100000000L}; nanosleep(&pause, NULL); }
                goto stats;
            }
            if (!found && expected && dbg_left > 0) {
                dbg_left--;
                uint32_t lv = gpio_read(gplev0) & mask;
                int64_t nn = now_ns();
                printf("ppspoll: miss: iterations %u, have_low %d, pin now %d, stopped %+lld us from expected, "
                       "dl_cnt-cref %llu ticks, cal K %.1f ns agree %d\n", i, have_low, lv ? 1 : 0,
                       (long long) ((nn - expected) / 1000), (unsigned long long) (dl_cnt - cref), K, agree);
            }
            if (found && k >= 32) {
                // least-squares line through counter vs iteration index, iterations [k-PRE, k-1]
                uint32_t j0 = k >= PRE ? k - PRE : 0;
                uint64_t ck1 = ring[(k - 1) & (RING - 1)];
                double n = k - j0, sx = 0, sy = 0, sxx = 0, sxy = 0;
                for (uint32_t j = j0; j < k; j++) {
                    double x = (double) j - k, y = (double) (int64_t) (ring[j & (RING - 1)] - ck1);
                    sx += x; sy += y; sxx += x * x; sxy += x * y;
                }
                double b = (n * sxy - sx * sy) / (n * sxx - sx * sx), a = (sy - b * sx) / n;   // y(x) = a + b x, x = j - k
                double mr = 0;
                for (uint32_t j = j0; j < k; j++) {
                    double x = (double) j - k, y = (double) (int64_t) (ring[j & (RING - 1)] - ck1);
                    double r = fabs(y - (a + b * x));
                    if (r > mr) mr = r;
                }
                uint64_t edge_step = ring[k & (RING - 1)] - ck1;   // counter ticks taken by the edge iteration
                width = b * tick_ns;                  // one iteration = the interval the edge lies in
                resid = mr * tick_ns;
                double edge_ticks = (double) (int64_t) (ck1 - cref) + a - 0.5 * b;   // fit at x = -0.5
                edge = tref + (int64_t) llround(K + edge_ticks * tick_ns);
                if (resid <= max_ns && edge_step <= EDGE_MAX_TICKS && width > 20 && width < 400) {
                    if (send_pulse(&sfd, sock_path, edge) == 0) { n_sent++; sent = 1; width_sum += width; resid_sum += resid; }
                    else n_nosock++;
                } else {
                    n_drop++;
                    if (edge_step > EDGE_MAX_TICKS) n_stall++;
                }
                // next window from the raw counter at the edge iteration (no fit involved): robust even
                // when this pulse's fit was bad
                int64_t raw_edge = tref + (int64_t) llround(K + (double) (int64_t) (ring[k & (RING - 1)] - cref) * tick_ns);
                expected = raw_edge + 1000000000LL;
            } else if (found) {
                found = 0;                            // edge too soon after waking to fit: treat as missed
                n_miss_early++;
            }
        } else {
            // method 0: clock read between consecutive GPIO reads, edge bracketed on both sides
            int64_t t_prev1 = now_ns(), t_prev2 = t_prev1;
            while (running && t_prev1 < deadline) {
                uint32_t v = gpio_read(gplev0);
                int64_t tr = now_ns();
                if (v & mask) {
                    int64_t gap = tr - t_prev2;
                    edge = t_prev2 + gap / 2;
                    width = gap;
                    found = 1;
                    if (gap <= max_ns) {
                        if (send_pulse(&sfd, sock_path, edge) == 0) { n_sent++; sent = 1; width_sum += gap; }
                        else n_nosock++;
                    } else {
                        n_drop++;
                    }
                    expected = edge + 1000000000LL;
                    break;
                }
                t_prev2 = t_prev1;
                t_prev1 = tr;
            }
        }
        if (reopen_log && log_path) {                // after the pulse, never inside the poll window
            reopen_log = 0;
            if (lf) fclose(lf);
            lf = open_log(log_path);
        }
    stats:
        if (found && lf) fprintf(lf, "%lld,%d,%.1f,%.1f,%d\n", (long long) edge, sent, width, resid, agree);
        if (!found && running) {
            n_miss++;
            consec_miss++;
            expected = 0;                            // re-acquire: whole-second window; wide scans per wide_due()
        } else if (found) {
            consec_miss = 0;
        }
        int64_t tn = now_ns();
        if (tn - stat_t >= 60000000000LL) {
            // first part kept compatible with clockdash's parser: "mean gap" = mean width of the interval
            // the edge is known to lie in (method 1: one loop iteration; method 0: the clock bracket)
            printf("ppspoll: last 60 s: sent %ld, dropped (gap>%d ns) %ld, missed %ld, socket errors %ld, mean gap %.0f ns, "
                   "method %s, mean fit residual %.0f ns, edge stalls %ld, calibration failures %ld, missed: early %ld high %ld, max wake lateness %lld us, wide scans %ld\n",
                   n_sent, max_ns, n_drop, n_miss, n_nosock, n_sent ? width_sum / n_sent : 0.0,
                   method ? "fit" : "bracket", n_sent ? resid_sum / n_sent : 0.0, n_stall, n_calfail, n_miss_early, n_miss_high, (long long) (wake_late_max / 1000), n_wide);
            if (lf) fflush(lf);
            n_sent = n_drop = n_miss = n_nosock = n_calfail = n_stall = n_miss_early = n_miss_high = n_wide = 0;
            wake_late_max = 0;
            width_sum = resid_sum = 0;
            stat_t = tn;
        }
    }
    if (lf) fclose(lf);
    printf("ppspoll: exiting\n");
    return 0;
}
