/*
 * motor_svc.c - Rover Core motor service (a QNX resource manager).
 *
 * Registers four paths with the QNX process manager:
 *     /dev/rover/motor/fl  fr  rl  rr
 * After that, ordinary POSIX calls on those paths (open/read/write, so also
 * `cat` and `echo` in the shell) arrive here as QNX messages.
 *
 *   echo "speed 150" > /dev/rover/motor/fl   -> sets the target speed (RPM)
 *   echo "duty 0.5"  > /dev/rover/motor/fl   -> sets motor drive (control loop uses this)
 *   cat /dev/rover/motor/fl                  -> "fl speed=148.9 target=150.0 duty=0.553 ticks=123456"
 *
 * The motor itself is simulated: a first-order lag from duty to speed, and
 * encoder ticks that integrate the speed. All state lives in shared memory
 * (/rover_state, see rover.h), so a restarted motor_svc resumes from it.
 */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include "rover.h"

#define PULSE_HEARTBEAT (_PULSE_CODE_MINAVAIL + 1)

/* Our per-path "attribute" structure: the standard iofunc_attr_t first
 * (iofunc helpers need it), then which motor this path is. */
typedef struct {
    iofunc_attr_t attr;
    int           idx;
} motor_attr_t;

static rover_shm_t *g;
static motor_attr_t g_attr[NMOTORS];

/* Advance one motor's physics to "now". Between updates the duty is
 * constant, so we can use the exact solution of the first-order lag:
 *   v(t) = v_ss + (v0 - v_ss) * e^(-t/tau)
 * and its integral for the position. No physics thread needed. */
static void physics_update(int i, uint64_t now)
{
    motor_state_t *m = &g->m[i];
    if (m->t_ns == 0 || now <= m->t_ns) { m->t_ns = now; return; }
    double dt  = (now - m->t_ns) / 1e9;
    double vss = m->duty * MOTOR_MAX_RPM * (1.0 - MOTOR_LOAD[i]);
    double a   = exp(-dt / MOTOR_TAU_S);
    double v0  = m->speed_rpm;
    m->speed_rpm = vss + (v0 - vss) * a;
    m->pos_rev  += (vss * dt + (v0 - vss) * MOTOR_TAU_S * (1.0 - a)) / 60.0; /* RPM -> rev/s */
    m->t_ns = now;
}

/* read(): format a one-line status. Supports plain read() (uses the file
 * offset, so `cat` sees EOF after one line) and pread() (offset in message). */
static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) return status;

    off_t off;
    int xtype = msg->i.xtype & _IO_XTYPE_MASK;
    if (xtype == _IO_XTYPE_OFFSET) {
        off = ((struct _xtype_offset *)(&msg->i + 1))->offset;
    } else if (xtype == _IO_XTYPE_NONE) {
        off = ocb->offset;
    } else {
        return ENOSYS;
    }

    int i = ((motor_attr_t *)ocb->attr)->idx;
    physics_update(i, now_ns());
    motor_state_t *m = &g->m[i];
    static char buf[160];
    int len = snprintf(buf, sizeof(buf), "%s speed=%.1f target=%.1f duty=%.3f ticks=%lld\n",
                       MOTOR_NAMES[i], m->speed_rpm, m->target_rpm, m->duty,
                       (long long)llround(m->pos_rev * TICKS_PER_REV));

    size_t n = 0;
    if (off < len) {
        n = (size_t)(len - off);
        if (n > msg->i.nbytes) n = msg->i.nbytes;
    }
    if (xtype == _IO_XTYPE_NONE) ocb->offset += n;
    _IO_SET_READ_NBYTES(ctp, n);
    if (n == 0) return _RESMGR_NPARTS(0);
    SETIOV(ctp->iov, buf + off, n);
    return _RESMGR_NPARTS(1);
}

/* write(): parse a command. */
static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (status != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    char buf[64];
    size_t n = msg->i.nbytes;
    size_t take = n < sizeof(buf) - 1 ? n : sizeof(buf) - 1;
    /* The data follows the io_write header in the client's message. */
    if (resmgr_msgread(ctp, buf, take, sizeof(msg->i)) < 0) return errno;
    buf[take] = '\0';

    int i = ((motor_attr_t *)ocb->attr)->idx;
    motor_state_t *m = &g->m[i];
    double v;
    physics_update(i, now_ns());          /* apply the old duty up to now */
    if (sscanf(buf, "speed %lf", &v) == 1) {
        if (v >  MOTOR_MAX_RPM) v =  MOTOR_MAX_RPM;
        if (v < -MOTOR_MAX_RPM) v = -MOTOR_MAX_RPM;
        m->target_rpm = v;
    } else if (sscanf(buf, "duty %lf", &v) == 1) {
        if (v >  1.0) v =  1.0;
        if (v < -1.0) v = -1.0;
        m->duty = v;
    }
    /* HANDS-ON EXERCISE 2: add a "stop" command here (see session-1-walkthrough.md). */
    else {
        return EINVAL;                    /* shell shows "Invalid argument" */
    }

    _IO_SET_WRITE_NBYTES(ctp, n);         /* tell the client we took all bytes */
    if (n > 0) ocb->attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    return _RESMGR_NPARTS(0);
}

/* Heartbeat pulse, every 10 ms, arrives through the same dispatch loop as
 * client messages. If the loop is stuck, the heartbeat stops and the
 * watchdog notices. We also advance physics so shared memory is fresh. */
static int on_heartbeat(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    (void)ctp; (void)code; (void)flags; (void)handle;
    uint64_t t = now_ns();
    for (int i = 0; i < NMOTORS; i++) physics_update(i, t);
    g->hb_ns = t;
    g->heartbeat++;
    return 0;
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    int created;
    if ((g = rover_shm_map(&created)) == NULL) return 1;

    /* Run at a fixed real-time priority (just below the control loop).
     * Note: when a higher-priority client sends us a message, QNX
     * temporarily raises us to its priority (priority inheritance). */
    struct sched_param sp = { .sched_priority = 45 };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    g->svc_starts++;
    g->svc_pid = getpid();
    if (created || g->svc_starts == 1) {
        printf("motor_svc: pid %d, fresh state\n", getpid());
    } else {
        printf("motor_svc: pid %d, start #%u, resumed saved state:", getpid(), g->svc_starts);
        for (int i = 0; i < NMOTORS; i++)
            printf(" %s target=%.0f ticks=%lld", MOTOR_NAMES[i], g->m[i].target_rpm,
                   (long long)llround(g->m[i].pos_rev * TICKS_PER_REV));
        printf("\n");
    }
    fflush(stdout);

    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("dispatch_create"); return 1; }

    static resmgr_connect_funcs_t cf;
    static resmgr_io_funcs_t      iof;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
    iof.read  = io_read;
    iof.write = io_write;

    resmgr_attr_t ra = { .nparts_max = 1, .msg_max_size = 2048 };
    for (int i = 0; i < NMOTORS; i++) {
        char path[64];
        snprintf(path, sizeof(path), MOTOR_PATH_FMT, MOTOR_NAMES[i]);
        iofunc_attr_init(&g_attr[i].attr, S_IFCHR | 0666, NULL, NULL);
        g_attr[i].idx = i;
        if (resmgr_attach(dpp, &ra, path, _FTYPE_ANY, 0, &cf, &iof, &g_attr[i].attr) == -1) {
            fprintf(stderr, "motor_svc: resmgr_attach %s: %s\n", path, strerror(errno));
            return 1;
        }
    }

    /* 10 ms heartbeat timer that delivers a pulse into our own dispatch loop. */
    if (pulse_attach(dpp, 0, PULSE_HEARTBEAT, on_heartbeat, NULL) == -1) {
        perror("pulse_attach"); return 1;
    }
    int coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, 45, PULSE_HEARTBEAT, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { .it_value = { 0, 10000000 }, .it_interval = { 0, 10000000 } };
    timer_settime(tid, 0, &its, NULL);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) { perror("dispatch_block"); return 1; }
        dispatch_handler(ctp);
    }
}
