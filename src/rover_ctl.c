/*
 * rover_ctl.c - Rover Core control loop.
 *
 * A high-priority (SCHED_FIFO 50) loop woken every 10 ms by a QNX timer
 * pulse. Each tick it reads every wheel from the motor service, runs a PI
 * speed controller, writes the new duty back, and measures how late or
 * early the tick arrived (timing jitter).
 *
 * Usage: rover_ctl [-t seconds] [-p kp] [-i ki] [-P prio] [-q]
 *   -t  stop after N seconds and print a summary (default: run forever)
 *   -p  proportional gain (duty per RPM of error)   default 0.002
 *   -i  integral gain     (duty per RPM*s of error)  default 0.02
 *   -P  real-time priority (default 50; try 10 next to a CPU hog to see why it matters)
 *   -q  quiet: no per-second status line
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include "rover.h"

#define PULSE_TICK   (_PULSE_CODE_MINAVAIL + 2)
#define PERIOD_NS    10000000ull     /* 10 ms */
static int CTL_PRIO = 50;

/* HANDS-ON EXERCISE 1: tune these (or pass -p / -i). */
static double KP = 0.002;
static double KI = 0.02;

static volatile sig_atomic_t stop_flag;
static void on_sig(int s) { (void)s; stop_flag = 1; }

typedef struct { int fd; double integ; } wheel_t;

static int wheel_open(wheel_t *w, int i)
{
    char path[64];
    snprintf(path, sizeof(path), MOTOR_PATH_FMT, MOTOR_NAMES[i]);
    w->fd = open(path, O_RDWR);
    return w->fd;
}

static void wheel_drop(wheel_t *w) { if (w->fd >= 0) close(w->fd); w->fd = -1; }

static int start_timer(timer_t *tid, int coid, int prio)
{
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, prio, PULSE_TICK, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, tid) == -1) return -1;
    struct itimerspec its = { .it_value = { 0, PERIOD_NS }, .it_interval = { 0, PERIOD_NS } };
    return timer_settime(*tid, 0, &its, NULL);
}

int main(int argc, char **argv)
{
    double run_s = 0; int quiet = 0, opt;
    while ((opt = getopt(argc, argv, "t:p:i:P:q")) != -1) {
        switch (opt) {
        case 't': run_s = atof(optarg); break;
        case 'p': KP = atof(optarg); break;
        case 'i': KI = atof(optarg); break;
        case 'P': CTL_PRIO = atoi(optarg); break;
        case 'q': quiet = 1; break;
        default: fprintf(stderr, "usage: %s [-t sec] [-p kp] [-i ki] [-P prio] [-q]\n", argv[0]); return 2;
        }
    }
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);

    rover_shm_t *g = rover_shm_map(NULL);
    if (!g) return 1;

    /* 1. Make this thread real-time: FIFO scheduling at priority 50. */
    struct sched_param sp = { .sched_priority = CTL_PRIO };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0)
        fprintf(stderr, "rover_ctl: warning: could not set priority %d\n", CTL_PRIO);

    g->ctl_prio = CTL_PRIO; g->ctl_prio_req = 0;

    /* 2. A private channel, and a connection to it so the timer can send us pulses. */
    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);

    /* 3. A periodic timer whose "signal" is a pulse on that channel. The pulse carries a priority too. */
    timer_t tid;
    if (start_timer(&tid, coid, CTL_PRIO) == -1) { perror("timer_create"); return 1; }

    wheel_t w[NMOTORS];
    for (int i = 0; i < NMOTORS; i++) { w[i].fd = -1; w[i].integ = 0; wheel_open(&w[i], i); }

    const double cps = (double)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    uint64_t last = 0, ticks = 0;
    /* stats: per-second window and whole run */
    double wmin = 1e9, wmax = 0, wsum = 0; uint64_t wn = 0;
    double tmin = 1e9, tmax = 0, tsum = 0; uint64_t tn = 0, late = 0, ioerr = 0, in01 = 0, in05 = 0;
    FILE *log = fopen("/tmp/rover_ctl.log", "w");

    printf("rover_ctl: pid %d prio %d, period 10 ms, kp=%.4f ki=%.4f\n", getpid(), CTL_PRIO, KP, KI);
    fflush(stdout);

    while (!stop_flag) {
        struct _pulse pulse;
        /* 4. Sleep until the timer pulse arrives. */
        if (MsgReceivePulse(chid, &pulse, sizeof(pulse), NULL) == -1) {
            if (errno == EINTR) continue;
            perror("MsgReceivePulse"); break;
        }
        if (pulse.code != PULSE_TICK) continue;

        /* The web view can ask us to change priority (demo: drop to 10 next to the CPU hogs). */
        int req = g->ctl_prio_req;
        if (req > 0 && req != CTL_PRIO) {
            CTL_PRIO = req;
            struct sched_param np = { .sched_priority = CTL_PRIO };
            pthread_setschedparam(pthread_self(), SCHED_FIFO, &np);
            timer_delete(tid);
            start_timer(&tid, coid, CTL_PRIO);          /* new pulses now carry the new priority */
            g->ctl_prio = CTL_PRIO; g->ctl_prio_req = 0;
            last = 0;                                    /* don't count the switch as a late tick */
            continue;
        }

        /* 5. Measure the real period since the previous tick. */
        uint64_t now = ClockCycles();
        if (last) {
            double ms = (now - last) * 1000.0 / cps;
            if (ms < wmin) wmin = ms;
            if (ms > wmax) wmax = ms;
            wsum += ms; wn++;
            if (ms < tmin) tmin = ms;
            if (ms > tmax) tmax = ms;
            tsum += ms; tn++;
            if (ms > 10.5) late++;
            if (fabs(ms - 10.0) <= 0.1) in01++;
            if (fabs(ms - 10.0) <= 0.5) in05++;
            g->ctl.last_period_ms = ms;
            g->ctl.ring[g->ctl.ring_head % CTL_RING] = (float)ms;
            g->ctl.ring_head++;
        }
        last = now;
        ticks++;

        /* 6. Closed-loop speed control, one PI controller per wheel. */
        const double dt = PERIOD_NS / 1e9;
        for (int i = 0; i < NMOTORS; i++) {
            if (w[i].fd < 0 && wheel_open(&w[i], i) < 0) { ioerr++; continue; }
            char buf[160];
            ssize_t n = pread(w[i].fd, buf, sizeof(buf) - 1, 0);
            if (n <= 0) { ioerr++; wheel_drop(&w[i]); continue; }  /* motor_svc gone: reopen next tick */
            buf[n] = '\0';
            double speed, target, duty;
            char name[8];
            if (sscanf(buf, "%7s speed=%lf target=%lf duty=%lf", name, &speed, &target, &duty) != 4) { ioerr++; continue; }

            double err = target - speed;
            w[i].integ += err * dt;
            /* anti-windup: keep the integral term within the duty range */
            double ilim = KI > 0 ? 1.0 / KI : 0;
            if (w[i].integ >  ilim) w[i].integ =  ilim;
            if (w[i].integ < -ilim) w[i].integ = -ilim;
            double u = KP * err + KI * w[i].integ;
            if (u > 1.0) u = 1.0;
            if (u < -1.0) u = -1.0;

            char cmd[32];
            int len = snprintf(cmd, sizeof(cmd), "duty %.4f", u);
            if (write(w[i].fd, cmd, len) != len) { ioerr++; wheel_drop(&w[i]); }
        }

        /* 7. Publish stats for the telemetry bridge, print once a second. */
        g->ctl.ticks = ticks; g->ctl.late = late; g->ctl.io_errors = ioerr;
        if (ticks % 2 == 0) {                            /* CPU time this loop has used, for the web view's load bars */
            struct timespec cpu; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
            g->ctl_cpu_ns = (uint64_t)cpu.tv_sec * 1000000000ull + cpu.tv_nsec;
        }
        if (tn) { g->ctl.min_ms = tmin; g->ctl.max_ms = tmax; g->ctl.avg_ms = tsum / tn; }
        if (ticks % 100 == 0 && wn) {
            char line[256];
            snprintf(line, sizeof(line),
                     "[ctl %4llus] period ms min/avg/max %.3f/%.3f/%.3f  late %llu  ioerr %llu  rpm fl %.0f fr %.0f rl %.0f rr %.0f",
                     (unsigned long long)(ticks / 100), wmin, wsum / wn, wmax,
                     (unsigned long long)late, (unsigned long long)ioerr,
                     g->m[0].speed_rpm, g->m[1].speed_rpm, g->m[2].speed_rpm, g->m[3].speed_rpm);
            if (!quiet) { puts(line); fflush(stdout); }
            if (log) { fputs(line, log); fputc('\n', log); fflush(log); }
            wmin = 1e9; wmax = 0; wsum = 0; wn = 0;
        }
        if (run_s > 0 && ticks >= (uint64_t)(run_s * 100)) break;
    }

    printf("rover_ctl summary: %llu periods, min %.3f ms, avg %.3f ms, max %.3f ms, late(>10.5ms) %llu, io errors %llu\n"
           "                   within +/-0.1 ms: %.2f%%, within +/-0.5 ms: %.2f%%\n",
           (unsigned long long)tn, tmin, tn ? tsum / tn : 0, tmax, (unsigned long long)late, (unsigned long long)ioerr,
           tn ? 100.0 * in01 / tn : 0, tn ? 100.0 * in05 / tn : 0);
    if (log) fclose(log);
    return 0;
}
