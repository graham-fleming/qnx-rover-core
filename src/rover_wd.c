/*
 * rover_wd.c - Rover Core watchdog.
 *
 * Starts motor_svc as a child process and keeps it alive.
 *  - Crash detection: the main thread blocks in waitpid(). The instant the
 *    child dies (kill -9, segfault, anything) the kernel wakes us up.
 *  - Hang detection: a second thread checks the heartbeat counter motor_svc
 *    bumps every 10 ms in shared memory. If it stops for HANG_MS, we kill
 *    the stuck process ourselves, which turns a hang into a crash.
 * On death we respawn immediately. motor_svc reloads its state from shared
 * memory, so targets and encoder ticks carry on where they were.
 *
 * Usage: rover_wd [path-to-motor_svc]   (default: ./motor_svc next to rover_wd)
 */
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <sys/neutrino.h>
#include <sys/dispatch.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>
#include "rover.h"

#define HANG_MS   100
#define WD_PRIO   55     /* above everything else: recovery must not wait */

extern char **environ;
static rover_shm_t *g;
static volatile pid_t child = -1;
static char svc_path[PATH_MAX];

/* ---- recovery history, served over QNX message passing ------------------------
 * hist[] is a ring: the main thread appends, the server thread copies it into a
 * reply. One mutex with priority inheritance guards it (the server runs at a lower
 * priority than the watchdog, so the watchdog must never wait on it for long). */
#define HIST_PRIO 30
static pthread_mutex_t hist_mx;
static wd_rec_t hist[WD_HIST_N];
static uint32_t hist_total;           /* recoveries ever recorded; hist[(total-1) % N] is the newest */

static void hist_add(const wd_rec_t *r)
{
    pthread_mutex_lock(&hist_mx);
    hist[hist_total % WD_HIST_N] = *r;
    hist_total++;
    pthread_mutex_unlock(&hist_mx);
}

static void *history_server(void *arg)
{
    (void)arg;
    name_attach_t *att = name_attach(NULL, WD_HISTORY_NAME, 0);
    if (!att) { perror("rover_wd: name_attach " WD_HISTORY_NAME); return NULL; }
    printf("rover_wd: history service \"%s\" ready (chid %d)\n", WD_HISTORY_NAME, att->chid);
    fflush(stdout);
    static union { uint16_t type; wd_req_t req; struct _pulse pulse; } msg;   /* big enough for any message we accept */
    for (;;) {
        int rcvid = MsgReceive(att->chid, &msg, sizeof(msg), NULL);
        if (rcvid < 0) { if (errno == EINTR) continue; perror("rover_wd: MsgReceive"); return NULL; }
        if (rcvid == 0) continue;                       /* a pulse (client disconnected, unblock...): nothing to answer */
        if (msg.type == _IO_CONNECT) {                  /* name_open() sends this when a client attaches */
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (msg.type != WD_MSG_GET) { MsgError(rcvid, ENOSYS); continue; }
        static wd_reply_t out;
        pthread_mutex_lock(&hist_mx);
        out.total_restarts = hist_total;
        out.count = hist_total < WD_HIST_N ? hist_total : WD_HIST_N;
        for (uint32_t i = 0; i < out.count; i++) out.rec[i] = hist[(hist_total - 1 - i) % WD_HIST_N];   /* newest first */
        pthread_mutex_unlock(&hist_mx);
        size_t len = offsetof(wd_reply_t, rec) + out.count * sizeof(wd_rec_t);
        MsgReply(rcvid, EOK, &out, len);
    }
}

static long long fl_ticks(void) { return llround(g->m[0].pos_rev * TICKS_PER_REV); }

/* Ask the NEW motor_svc (through its /dev file, like any client) for the front-left ticks. */
static long long fl_ticks_via_dev(void)
{
    char p[64], buf[160]; long long t = -1; double a, b, c; char nm[8];
    snprintf(p, sizeof(p), MOTOR_PATH_FMT, MOTOR_NAMES[0]);
    int fd = open(p, O_RDONLY);
    if (fd < 0) return fl_ticks();
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n > 0) { buf[n] = 0; if (sscanf(buf, "%7s speed=%lf target=%lf duty=%lf ticks=%lld", nm, &a, &b, &c, &t) != 5) t = fl_ticks(); }
    return t < 0 && n <= 0 ? fl_ticks() : t;
}

static pid_t spawn_svc(void)
{
    pid_t pid;
    char *argv[] = { svc_path, NULL };
    int rc = posix_spawn(&pid, svc_path, NULL, NULL, argv, environ);
    if (rc != 0) { fprintf(stderr, "rover_wd: spawn %s: %s\n", svc_path, strerror(rc)); return -1; }
    return pid;
}

/* Wait until all four /dev/rover/motor paths exist again. */
static void wait_paths(void)
{
    for (;;) {
        int ok = 1;
        for (int i = 0; i < NMOTORS && ok; i++) {
            char p[64]; snprintf(p, sizeof(p), MOTOR_PATH_FMT, MOTOR_NAMES[i]);
            if (access(p, F_OK) != 0) ok = 0;
        }
        if (ok) return;
        struct timespec ts = { 0, 100000 };   /* 0.1 ms */
        nanosleep(&ts, NULL);
    }
}

static void *hang_thread(void *arg)
{
    (void)arg;
    for (;;) {
        struct timespec ts = { 0, 20000000 }; /* check every 20 ms */
        nanosleep(&ts, NULL);
        pid_t c = child;
        if (c <= 0 || g->hb_ns == 0) continue;
        uint64_t age_ms = (now_ns() - g->hb_ns) / 1000000;
        if (g->svc_pid == c && age_ms > HANG_MS) {
            printf("rover_wd: motor_svc pid %d heartbeat stale (%llu ms) -> SIGKILL\n", c, (unsigned long long)age_ms);
            fflush(stdout);
            g->hb_ns = 0;
            kill(c, SIGKILL);
        }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        snprintf(svc_path, sizeof(svc_path), "%s", argv[1]);
    } else {
        char self[PATH_MAX]; snprintf(self, sizeof(self), "%s", argv[0]);
        snprintf(svc_path, sizeof(svc_path), "%s/motor_svc", dirname(self));
    }
    if ((g = rover_shm_map(NULL)) == NULL) return 1;

    struct sched_param sp = { .sched_priority = WD_PRIO };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    g->hb_ns = 0;
    child = spawn_svc();
    if (child < 0) return 1;
    wait_paths();
    printf("rover_wd: pid %d supervising motor_svc pid %d (%s)\n", getpid(), child, svc_path);
    fflush(stdout);

    pthread_t th;
    pthread_create(&th, NULL, hang_thread, NULL);   /* inherits priority 55 */

    /* The history server: its own thread at a lower priority, so answering questions can never delay a restart. */
    pthread_mutexattr_t ma; pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&hist_mx, &ma);
    pthread_attr_t ta; pthread_attr_init(&ta);
    pthread_attr_setinheritsched(&ta, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&ta, SCHED_RR);
    struct sched_param hp = { .sched_priority = HIST_PRIO };
    pthread_attr_setschedparam(&ta, &hp);
    pthread_t hs;
    if (pthread_create(&hs, &ta, history_server, NULL) != 0) fprintf(stderr, "rover_wd: could not start history thread\n");

    for (;;) {
        int status;
        pid_t dead = waitpid(child, &status, 0);     /* block until it dies */
        if (dead == -1) { if (errno == EINTR) continue; perror("waitpid"); return 1; }
        uint64_t t0 = now_ns();
        long long ticks_before = fl_ticks();         /* the dead process left its state in shared memory */
        /* Only a kill sent from the web view leaves a timestamp, so only then can we say how long detection took. */
        uint64_t kns = g->kill_ns;
        double detect = (kns && t0 >= kns && t0 - kns < 2000000000ull) ? (t0 - kns) / 1e6 : -1;
        g->kill_ns = 0;
        g->hb_ns = 0;
        child = spawn_svc();
        if (child < 0) return 1;
        double spawn_ms = (now_ns() - t0) / 1e6;
        wait_paths();
        double ms = (now_ns() - t0) / 1e6;
        wd_rec_t r = {
            .seq = g->wd_restarts + 1, .old_pid = dead, .new_pid = child,
            .detect_ms = detect, .spawn_ms = spawn_ms, .total_ms = ms,
            .ticks_before = ticks_before, .ticks_after = fl_ticks_via_dev(),
            .signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0,
            .uptime_ms = now_ns() / 1000000ull,
        };
        /* "preserved": the encoder state was not reset (the motor ran on from where it was, within one second of travel). */
        r.preserved = (g->magic == ROVER_MAGIC && llabs(r.ticks_after - r.ticks_before) < 5200) ? 1 : 0;
        hist_add(&r);                                /* history first, then the counter the bridge watches */
        g->wd_last_detect_ms = detect;
        g->wd_last_spawn_ms = spawn_ms;
        g->wd_restarts++;
        g->wd_last_restart_ms = ms;
        if (WIFSIGNALED(status))
            printf("rover_wd: motor_svc pid %d killed by signal %d -> restarted as pid %d, paths back in %.2f ms (restart #%u)\n",
                   dead, WTERMSIG(status), child, ms, g->wd_restarts);
        else
            printf("rover_wd: motor_svc pid %d exited (%d) -> restarted as pid %d, paths back in %.2f ms (restart #%u)\n",
                   dead, WEXITSTATUS(status), child, ms, g->wd_restarts);
        fflush(stdout);
    }
}
