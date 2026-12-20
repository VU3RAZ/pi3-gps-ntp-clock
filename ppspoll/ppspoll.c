// ppspoll: timestamp the GPS PPS edge on a dedicated, isolated CPU core by polling the GPIO level
// register directly (no interrupts), and feed the result to chrony through a SOCK refclock.
//
// Each second it sleeps until shortly before the expected edge, then busy-polls GPLEV0 until the
// rising edge appears. The edge lies between the last "low" read and the first "high" read; the
// edge is bracketed by the clock reads before the last low read and after the first high read; the
// timestamp is the midpoint. If that interval is wider than --max-gap ns (the loop was interrupted
// right at the edge), the sample is dropped instead of being sent.
//
// Usage: ppspoll [-c cpu] [-g gpio] [-s socket] [-w window_us] [-m max_gap_ns]
//   defaults: -c 3 -g 21 -s /run/chrony/ppspoll.sock -w 500 -m 2000
// chrony.conf:  refclock SOCK /run/chrony/ppspoll.sock refid PPSP poll 4 filter 16 precision 1e-7
//
// Build: gcc -O2 -Wall -Wextra -o ppspoll ppspoll.c
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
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

static volatile sig_atomic_t running = 1;
static void on_signal(int s) { (void) s; running = 0; }

static inline int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t) ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int sock_open(const char *path) {
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    if (connect(fd, (struct sockaddr *) &a, sizeof a) < 0) { close(fd); return -1; }
    return fd;
}

int main(int argc, char **argv) {
    int cpu = 3, pin = 21, window_us = 500, max_gap = 2000;
    const char *sock_path = "/run/chrony/ppspoll.sock";
    int opt;
    while ((opt = getopt(argc, argv, "c:g:s:w:m:")) != -1) {
        switch (opt) {
        case 'c': cpu = atoi(optarg); break;
        case 'g': pin = atoi(optarg); break;
        case 's': sock_path = optarg; break;
        case 'w': window_us = atoi(optarg); break;
        case 'm': max_gap = atoi(optarg); break;
        default: fprintf(stderr, "usage: %s [-c cpu] [-g gpio] [-s socket] [-w window_us] [-m max_gap_ns]\n", argv[0]); return 2;
        }
    }
    if (pin < 0 || pin > 31) { fprintf(stderr, "gpio must be 0-31 (bank 0)\n"); return 2; }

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

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    setvbuf(stdout, NULL, _IOLBF, 0);

    int sfd = -1;
    int64_t expected = 0;          // expected next edge (ns, CLOCK_REALTIME); 0 = acquiring
    long n_sent = 0, n_gap = 0, n_miss = 0, n_nosock = 0;
    double gap_sum = 0;
    int64_t stat_t = now_ns();
    printf("ppspoll: cpu %d gpio %d socket %s window ±%d us max-gap %d ns\n", cpu, pin, sock_path, window_us, max_gap);

    while (running) {
        int64_t deadline;
        if (expected) {
            int64_t wake = expected - (int64_t) window_us * 1000;
            struct timespec ws = {.tv_sec = wake / 1000000000LL, .tv_nsec = wake % 1000000000LL};
            while (clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &ws, NULL) == EINTR && running) {}
            deadline = expected + (int64_t) window_us * 1000;
        } else {
            deadline = now_ns() + 1500000000LL;      // acquisition: poll up to 1.5 s
        }
        // Find a low level first (the pulse is ~100 ms wide; if we wake inside it, wait for it to end).
        int64_t t = now_ns();
        while (running && (*gplev0 & mask) && t < deadline) t = now_ns();
        // One clock read between consecutive GPIO reads: t_prev2 < read[k-1] < t_prev1 < read[k] < tr.
        // If read[k-1] was low and read[k] is high, the edge lies in [t_prev2, tr]. Bracketing with the
        // clock reads on BOTH sides means any interruption anywhere in between (including the kernel PPS
        // interrupt that the edge itself triggers) widens the gap and the sample is rejected.
        int64_t t_prev1 = now_ns(), t_prev2 = t_prev1;
        int found = 0;
        while (running && t_prev1 < deadline) {
            uint32_t v = *gplev0;
            int64_t tr = now_ns();
            if (v & mask) {
                int64_t gap = tr - t_prev2;
                int64_t edge = t_prev2 + gap / 2;
                found = 1;
                if (gap > max_gap) {
                    n_gap++;
                } else {
                    if (sfd < 0) sfd = sock_open(sock_path);
                    struct sock_sample s = {0};
                    s.tv.tv_sec = edge / 1000000000LL;
                    s.tv.tv_usec = (edge % 1000000000LL) / 1000;
                    s.offset = (edge % 1000000000LL) * 1e-9;   // fraction of the second at the pulse (like the kernel PPS driver)
                    s.pulse = 1;
                    s.magic = SOCK_MAGIC;
                    if (sfd < 0 || send(sfd, &s, sizeof s, 0) != (ssize_t) sizeof s) {
                        n_nosock++;
                        if (sfd >= 0) { close(sfd); sfd = -1; }
                    } else {
                        n_sent++;
                        gap_sum += gap;
                    }
                }
                expected = edge + 1000000000LL;
                break;
            }
            t_prev2 = t_prev1;
            t_prev1 = tr;
        }
        if (!found && running) {
            n_miss++;
            expected = 0;                            // re-acquire
        }
        int64_t tn = now_ns();
        if (tn - stat_t >= 60000000000LL) {
            printf("ppspoll: last 60 s: sent %ld, dropped (gap>%d ns) %ld, missed %ld, socket errors %ld, mean gap %.0f ns\n",
                   n_sent, max_gap, n_gap, n_miss, n_nosock, n_sent ? gap_sum / n_sent : 0.0);
            n_sent = n_gap = n_miss = n_nosock = 0;
            gap_sum = 0;
            stat_t = tn;
        }
    }
    printf("ppspoll: exiting\n");
    return 0;
}
