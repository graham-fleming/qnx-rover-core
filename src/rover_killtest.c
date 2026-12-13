/*
 * rover_killtest.c - measure end-to-end recovery after kill -9.
 *
 * Reads motor_svc's pid from shared memory, records the time, sends
 * SIGKILL, then waits until a NEW motor_svc answers a real read() on
 * /dev/rover/motor/fl. Prints the gap. Also checks the encoder ticks kept
 * counting (state was restored, not reset to zero).
 *
 * Usage: rover_killtest [rounds]   (default 5)
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "rover.h"

static long long read_ticks(void)
{
    int fd = open("/dev/rover/motor/fl", O_RDONLY);
    if (fd < 0) return -1;
    char buf[160]; ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    long long t; double a, b, c; char nm[8];
    if (sscanf(buf, "%7s speed=%lf target=%lf duty=%lf ticks=%lld", nm, &a, &b, &c, &t) != 5) return -1;
    return t;
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 5;
    rover_shm_t *g = rover_shm_map(NULL);
    if (!g) return 1;
    double sum = 0, mx = 0, mn = 1e9;
    for (int r = 1; r <= rounds; r++) {
        pid_t old = g->svc_pid;
        long long before = read_ticks();
        if (old <= 0 || before < 0) { fprintf(stderr, "motor_svc not running\n"); return 1; }
        uint64_t t0 = now_ns();
        g->kill_ns = t0;                    /* lets rover_wd report its detection time */
        kill(old, SIGKILL);
        long long after;
        for (;;) {
            if (g->svc_pid != old && (after = read_ticks()) >= 0) break;
            struct timespec ts = { 0, 50000 }; nanosleep(&ts, NULL);
            if (now_ns() - t0 > 5000000000ull) { fprintf(stderr, "no recovery within 5 s\n"); return 1; }
        }
        double ms = (now_ns() - t0) / 1e6;
        sum += ms; if (ms > mx) mx = ms; if (ms < mn) mn = ms;
        printf("round %d: killed pid %d -> pid %d answering in %.2f ms; fl ticks %lld -> %lld (%s)\n",
               r, old, g->svc_pid, ms, before, after, after >= before ? "kept" : "RESET!");
        fflush(stdout);
        sleep(1);
    }
    printf("recovery after kill -9: min %.2f ms, avg %.2f ms, max %.2f ms over %d rounds\n", mn, sum / rounds, mx, rounds);
    return 0;
}
