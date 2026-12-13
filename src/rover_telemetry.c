/*
 * rover_telemetry.c - Rover Core telemetry bridge (runs on QNX, in the VM).
 *
 * A small TCP server on port 8080. Once a client connects:
 *   OUT: every 50 ms, one JSON line with the whole rover state, read
 *        straight from the shared memory object /rover_state (no messages,
 *        so watching the rover never slows it down).
 *   IN:  text command lines from the client, e.g.
 *          drive 150 150 150 150     -> all four wheel targets (fl fr rl rr)
 *          speed fl 120              -> one wheel
 *        These are forwarded by writing "speed N" to /dev/rover/motor/<wheel>,
 *        so driving goes through the motor service's resource manager,
 *        exactly like `echo` from the shell.
 *
 * QEMU forwards host 127.0.0.1:8080 to this port (see start-vm.sh), and the
 * host relay (web/relay.mjs) turns the stream into a WebSocket for the browser.
 *
 * It runs at a normal priority (10), well below the control loop (50):
 * a slow network or a stuck browser can never delay a control tick.
 *
 * Usage: rover_telemetry [port]
 */
#include <errno.h>
#include <sys/neutrino.h>
#include <sys/dispatch.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <sys/wait.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include "rover.h"

#define SEND_PERIOD_NS  50000000ull     /* 20 updates per second */
#define MAX_PERIODS     64              /* timing samples per update at most */

static rover_shm_t *g;

/* Forward one wheel target through the resource manager. open/write/close
 * each time: simple, and it naturally reconnects to a restarted motor_svc. */
static int set_speed(int i, double rpm)
{
    char path[64], cmd[32];
    snprintf(path, sizeof(path), MOTOR_PATH_FMT, MOTOR_NAMES[i]);
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int len = snprintf(cmd, sizeof(cmd), "speed %.1f", rpm);
    int rc = (write(fd, cmd, len) == len) ? 0 : -1;
    close(fd);
    return rc;
}

static int wheel_index(const char *name)
{
    for (int i = 0; i < NMOTORS; i++) if (strcmp(name, MOTOR_NAMES[i]) == 0) return i;
    return -1;
}

/* ---- kill motor_svc: the same SIGKILL as `kill -9` in a shell ---- */
static const char *kill_motor(void)
{
    pid_t pid = g->svc_pid;
    if (pid <= 0) return "kill: motor_svc not running";
    g->kill_ns = now_ns();             /* lets the watchdog report how long it took to notice */
    if (kill(pid, SIGKILL) != 0) { g->kill_ns = 0; return "kill: failed"; }
    printf("rover_telemetry: SIGKILL -> motor_svc pid %d\n", pid); fflush(stdout);
    return NULL;
}

/* ---- CPU hogs: busy loops at priority 10 (the control loop runs at 50) ---- */
static void hog_main(int idx)
{
    struct sched_param sp = { .sched_priority = HOG_PRIO };
    pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    volatile unsigned long x = 0;
    for (;;) {
        for (int k = 0; k < 100000; k++) x += k;
        struct timespec ts; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        g->hog_cpu_ns[idx] = (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
    }
}

static void hogs_stop(void)
{
    for (int i = 0; i < HOG_MAX; i++) if (g->hog_pid[i] > 0) { kill(g->hog_pid[i], SIGKILL); waitpid(g->hog_pid[i], NULL, 0); g->hog_pid[i] = 0; }
    g->hog_n = 0;
}

static const char *hogs_start(void)
{
    if (g->hog_n) return NULL;
    for (int i = 0; i < HOG_MAX; i++) {
        g->hog_cpu_ns[i] = 0;
        pid_t p = fork();
        if (p == 0) { hog_main(i); _exit(0); }
        if (p < 0) { hogs_stop(); return "hog: fork failed"; }
        g->hog_pid[i] = p;
    }
    g->hog_n = HOG_MAX;
    printf("rover_telemetry: %d CPU hogs started at priority %d\n", HOG_MAX, HOG_PRIO); fflush(stdout);
    return NULL;
}

/* ---- recovery history from rover_wd, over QNX message passing --------------------
 * name_open() finds rover_wd's channel by name; MsgSend() asks, MsgReply() answers.
 * We ask once at startup and again whenever the shared restart counter moves
 * (rover_wd records the recovery first, then bumps the counter). If rover_wd is
 * not there, we retry about once a second. The send has a 200 ms timeout so a stuck
 * server can never freeze the telemetry stream. */
static int          hist_coid = -1;
static int          hist_up;
static wd_reply_t   hist_cache;
static uint64_t     hist_next_try;

static void history_poll(void)
{
    if (hist_up && hist_cache.total_restarts == g->wd_restarts) return;   /* up to date */
    uint64_t t = now_ns();
    if (t < hist_next_try) return;
    hist_next_try = t + 250000000ull;
    if (hist_coid < 0) {
        hist_coid = name_open(WD_HISTORY_NAME, 0);
        if (hist_coid < 0) { hist_up = 0; hist_next_try = t + 1000000000ull; return; }
        printf("rover_telemetry: attached to \"%s\"\n", WD_HISTORY_NAME); fflush(stdout);
    }
    wd_req_t req = { .type = WD_MSG_GET, .max = WD_HIST_N };
    wd_reply_t rep; memset(&rep, 0, sizeof(rep));
    uint64_t to = 200000000ull;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &to, NULL);
    int n = MsgSend(hist_coid, &req, sizeof(req), &rep, sizeof(rep));
    /* MsgSend() returns the status passed to MsgReply() (0 = EOK), or -1 with errno set. The data is in rep. */
    if (n < 0 || rep.count > WD_HIST_N) {      /* server gone or restarted: reconnect later */
        name_close(hist_coid); hist_coid = -1; hist_up = 0; hist_next_try = t + 1000000000ull;
        return;
    }
    hist_cache = rep; hist_up = 1;
}

/* One command line from the client. Returns a short reply for the log. */
static const char *handle_command(char *line)
{
    double v[4]; char name[8];
    if (sscanf(line, "drive %lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3]) == 4) {
        int bad = 0;
        for (int i = 0; i < NMOTORS; i++) bad |= set_speed(i, v[i]);
        return bad ? "drive: motor_svc not answering" : NULL;
    }
    if (sscanf(line, "speed %7s %lf", name, &v[0]) == 2) {
        int i = wheel_index(name);
        if (i < 0) return "speed: unknown wheel";
        return set_speed(i, v[0]) ? "speed: motor_svc not answering" : NULL;
    }
    if (strcmp(line, "kill motor") == 0) return kill_motor();
    if (strcmp(line, "hog on") == 0)     return hogs_start();
    if (strcmp(line, "hog off") == 0)    { hogs_stop(); return NULL; }
    int prio;
    if (sscanf(line, "ctlprio %d", &prio) == 1) {
        if (prio < 1 || prio > 54) return "ctlprio: out of range";
        g->ctl_prio_req = prio;       /* rover_ctl applies it on its next tick */
        return NULL;
    }
    return "unknown command";
}

/* Build one JSON line. Timing samples since the last update come from the
 * control loop's ring buffer; *last_head remembers where we stopped. */
static int build_json(char *buf, size_t cap, uint64_t *last_head)
{
    uint64_t now = now_ns();
    /* CPU share since the previous update = CPU time used / wall time, one core = 100%. */
    static uint64_t prev_now, prev_ctl, prev_hog[HOG_MAX];
    double wall = prev_now ? (now - prev_now) : 0, ctl_pct = 0, hog_pct[HOG_MAX] = { 0 };
    if (wall > 0) {
        ctl_pct = 100.0 * (g->ctl_cpu_ns - prev_ctl) / wall;
        for (int i = 0; i < HOG_MAX; i++) hog_pct[i] = g->hog_n ? 100.0 * (g->hog_cpu_ns[i] - prev_hog[i]) / wall : 0;
    }
    prev_now = now; prev_ctl = g->ctl_cpu_ns;
    for (int i = 0; i < HOG_MAX; i++) prev_hog[i] = g->hog_cpu_ns[i];
    int n = snprintf(buf, cap, "{\"t\":%.3f,\"wheels\":[", now / 1e6);
    for (int i = 0; i < NMOTORS; i++) {
        motor_state_t *m = &g->m[i];
        n += snprintf(buf + n, cap - n, "%s{\"n\":\"%s\",\"rpm\":%.1f,\"target\":%.1f,\"duty\":%.3f,\"ticks\":%lld}",
                      i ? "," : "", MOTOR_NAMES[i], m->speed_rpm, m->target_rpm, m->duty,
                      (long long)llround(m->pos_rev * TICKS_PER_REV));
    }
    ctl_stats_t *c = &g->ctl;
    uint64_t head = c->ring_head;
    if (head < *last_head) *last_head = head;                    /* control loop restarted */
    uint64_t from = head - *last_head > MAX_PERIODS ? head - MAX_PERIODS : *last_head;
    n += snprintf(buf + n, cap - n,
                  "],\"ctl\":{\"ticks\":%llu,\"last\":%.3f,\"min\":%.3f,\"avg\":%.3f,\"max\":%.3f,\"late\":%llu,\"ioerr\":%llu,\"periods\":[",
                  (unsigned long long)c->ticks, c->last_period_ms, c->min_ms, c->avg_ms, c->max_ms,
                  (unsigned long long)c->late, (unsigned long long)c->io_errors);
    for (uint64_t k = from; k < head; k++)
        n += snprintf(buf + n, cap - n, "%s%.3f", k == from ? "" : ",", c->ring[k % CTL_RING]);
    *last_head = head;
    double hb_age = g->hb_ns ? (now - g->hb_ns) / 1e6 : -1;
    n += snprintf(buf + n, cap - n,
                  "]},\"svc\":{\"pid\":%d,\"starts\":%u,\"hb_age_ms\":%.1f},\"wd\":{\"restarts\":%u,\"last_ms\":%.2f,\"detect_ms\":%.3f,\"spawn_ms\":%.3f},"
                  "\"cpu\":{\"ctl_prio\":%d,\"ctl_pct\":%.1f,\"hog_prio\":%d,\"hogs\":%d,\"hog_pct\":[%.1f,%.1f]},",
                  g->svc_pid, g->svc_starts, hb_age, g->wd_restarts, g->wd_last_restart_ms,
                  g->wd_last_detect_ms, g->wd_last_spawn_ms,
                  g->ctl_prio, ctl_pct, HOG_PRIO, g->hog_n, hog_pct[0], hog_pct[1]);
    /* recovery history, newest first, as answered by rover_wd (see history_poll) */
    n += snprintf(buf + n, cap - n, "\"hist_up\":%d,\"recoveries\":[", hist_up);
    for (uint32_t i = 0; hist_up && i < hist_cache.count; i++) {
        const wd_rec_t *r = &hist_cache.rec[i];
        n += snprintf(buf + n, cap - n,
                      "%s{\"seq\":%u,\"old_pid\":%d,\"new_pid\":%d,\"detect_ms\":%.3f,\"spawn_ms\":%.3f,\"total_ms\":%.3f,"
                      "\"ticks_before\":%lld,\"ticks_after\":%lld,\"preserved\":%u,\"signal\":%u,\"uptime_ms\":%llu}",
                      i ? "," : "", r->seq, r->old_pid, r->new_pid, r->detect_ms, r->spawn_ms, r->total_ms,
                      (long long)r->ticks_before, (long long)r->ticks_after, r->preserved, r->signal,
                      (unsigned long long)r->uptime_ms);
    }
    n += snprintf(buf + n, cap - n, "]}\n");
    return n;
}

int main(int argc, char **argv)
{
    int port = argc > 1 ? atoi(argv[1]) : TELEMETRY_PORT;
    signal(SIGPIPE, SIG_IGN);                 /* a closed client must not kill us */
    if ((g = rover_shm_map(NULL)) == NULL) return 1;

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(ls, 1) < 0) { perror("bind/listen"); return 1; }
    printf("rover_telemetry: pid %d listening on tcp %d\n", getpid(), port);
    fflush(stdout);

    for (;;) {
        int cs = accept(ls, NULL, NULL);      /* one client at a time (the host relay) */
        if (cs < 0) { if (errno == EINTR) continue; perror("accept"); return 1; }
        setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        printf("rover_telemetry: client connected\n"); fflush(stdout);

        uint64_t last_head = g->ctl.ring_head, next = now_ns();
        char in[512]; size_t inlen = 0;
        static char out[8192];
        for (;;) {
            /* Wait for either a command from the client or the next send time. */
            uint64_t t = now_ns();
            uint64_t wait = next > t ? next - t : 0;
            struct timeval tv = { .tv_sec = 0, .tv_usec = (suseconds_t)(wait / 1000) };
            fd_set rf; FD_ZERO(&rf); FD_SET(cs, &rf);
            int r = select(cs + 1, &rf, NULL, NULL, &tv);
            if (r < 0 && errno != EINTR) break;
            if (r > 0 && FD_ISSET(cs, &rf)) {
                ssize_t k = read(cs, in + inlen, sizeof(in) - 1 - inlen);
                if (k <= 0) break;                         /* client went away */
                inlen += k; in[inlen] = '\0';
                char *nl;
                while ((nl = strchr(in, '\n')) != NULL) {  /* one command per line */
                    *nl = '\0';
                    const char *err = handle_command(in);
                    if (err) { printf("rover_telemetry: '%s': %s\n", in, err); fflush(stdout); }
                    inlen -= (nl + 1 - in);
                    memmove(in, nl + 1, inlen + 1);
                }
                if (inlen == sizeof(in) - 1) inlen = 0;   /* overlong junk: drop it */
            }
            if (now_ns() >= next) {
                history_poll();
                int n = build_json(out, sizeof(out), &last_head);
                if (write(cs, out, n) != n) break;
                next += SEND_PERIOD_NS;
                if (next < now_ns()) next = now_ns() + SEND_PERIOD_NS;   /* fell behind: don't burst */
            }
        }
        close(cs);
        hogs_stop();                              /* never leave hogs running with nobody watching */
        g->ctl_prio_req = 50;                     /* and put the control loop back at its normal priority */
        printf("rover_telemetry: client gone\n"); fflush(stdout);
    }
}
