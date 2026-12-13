/*
 * rover.h - shared definitions for Rover Core (QNX 8.0).
 *
 * All three programs (motor_svc, rover_ctl, rover_wd) map one POSIX shared
 * memory object, /rover_state. The motor service keeps its live state there,
 * so if it is killed (even with kill -9) the state survives in RAM and the
 * restarted process picks up exactly where the old one stopped.
 */
#ifndef ROVER_H
#define ROVER_H

#include <stdint.h>
#include <sys/types.h>
#include <sys/iomsg.h>

#define NMOTORS        4
#define SHM_NAME       "/rover_state"
#define ROVER_MAGIC    0x524F5652u          /* "ROVR" */
#define ROVER_VERSION  3
#define MOTOR_PATH_FMT "/dev/rover/motor/%s"

/* Simulated motor: duty in [-1,1] -> speed in RPM, first-order lag. */
#define MOTOR_MAX_RPM  300.0                /* no-load speed at duty 1.0 */
#define MOTOR_TAU_S    0.15                 /* time constant (s) */
#define TICKS_PER_REV  1024                 /* encoder resolution */
#define CTL_RING       256                  /* periods kept for the timing graph */
#define HOG_MAX        2                    /* CPU hog processes (one per core in the VM) */
#define HOG_PRIO       10                   /* hogs run at the default priority, far below the control loop */
#define TELEMETRY_PORT 8080                 /* rover_telemetry TCP port in the VM */

static const char *const MOTOR_NAMES[NMOTORS] = { "fl", "fr", "rl", "rr" };
/* Each wheel loses a different share of its speed to friction/load, so an
 * open-loop duty gives four different speeds. The PI loop fixes that. */
static const double MOTOR_LOAD[NMOTORS] = { 0.05, 0.10, 0.08, 0.12 };

typedef struct {
    double   target_rpm;   /* set by "speed N"          */
    double   duty;         /* set by "duty X" (control) */
    double   speed_rpm;    /* simulated actual speed    */
    double   pos_rev;      /* integrated wheel position */
    uint64_t t_ns;         /* CLOCK_MONOTONIC of last physics update */
} motor_state_t;

typedef struct {
    /* control-loop timing, written by rover_ctl (for the telemetry bridge) */
    uint64_t ticks;
    double   last_period_ms, min_ms, avg_ms, max_ms;
    uint64_t late;          /* periods longer than 10.5 ms */
    uint64_t io_errors;     /* failed reads/writes (e.g. motor_svc restarting) */
    /* every recent period, for the live timing graph (session 2) */
    uint64_t ring_head;     /* total periods written; newest is ring[(ring_head-1) % CTL_RING] */
    float    ring[CTL_RING];
} ctl_stats_t;

typedef struct {
    uint32_t      magic, version;
    pid_t         svc_pid;      /* current motor_svc pid */
    uint32_t      svc_starts;   /* how many times motor_svc has started */
    uint64_t      heartbeat;    /* bumped by motor_svc every 10 ms */
    uint64_t      hb_ns;        /* CLOCK_MONOTONIC of last heartbeat */
    motor_state_t m[NMOTORS];
    ctl_stats_t   ctl;
    /* watchdog bookkeeping */
    uint32_t      wd_restarts;
    double        wd_last_restart_ms; /* death detected -> paths back */
    /* added for the live demo (session 2b) */
    uint64_t      kill_ns;            /* when the web view's "kill motor" sent SIGKILL (0 if killed some other way) */
    double        wd_last_detect_ms;  /* SIGKILL sent -> watchdog woke up from waitpid (-1 = not measured) */
    double        wd_last_spawn_ms;   /* watchdog woke up -> new motor_svc spawned */
    int32_t       ctl_prio;           /* priority rover_ctl is running at right now */
    int32_t       ctl_prio_req;       /* set by the web view; rover_ctl applies it on its next tick (0 = none) */
    uint64_t      ctl_cpu_ns;         /* CPU time rover_ctl has used (CLOCK_THREAD_CPUTIME_ID) */
    int32_t       hog_n;              /* hog processes running */
    pid_t         hog_pid[HOG_MAX];
    uint64_t      hog_cpu_ns[HOG_MAX];/* CPU time each hog has used, written by the hog itself */
} rover_shm_t;

/* ---- Recovery history: QNX native message passing (session 2c) --------------
 * rover_wd keeps the last WD_HIST_N motor_svc recoveries in its own memory and
 * serves them on a named channel. rover_telemetry (and the rover_history tool)
 * attach with name_open("rover/wd_history"), MsgSend() one request and get the
 * whole history back in the MsgReply(). No shared memory involved. */
#define WD_HISTORY_NAME "rover/wd_history"
#define WD_HIST_N       8
#define WD_MSG_GET      (_IO_MAX + 1)       /* user message types must be above _IO_MAX */

typedef struct {
    uint32_t seq;                /* restart number, 1, 2, 3 ...                      */
    int32_t  old_pid, new_pid;   /* motor_svc before / after                         */
    double   detect_ms;          /* SIGKILL sent -> watchdog woke up (-1 = not measured) */
    double   spawn_ms;           /* watchdog woke up -> new motor_svc spawned        */
    double   total_ms;           /* watchdog woke up -> all four /dev paths back     */
    int64_t  ticks_before;       /* front-left encoder ticks when the old one died   */
    int64_t  ticks_after;        /* ... and when the new one answered                */
    uint32_t preserved;          /* 1 = state survived (ticks kept counting, not reset) */
    uint32_t signal;             /* signal that killed it (0 = it exited)            */
    uint64_t uptime_ms;          /* CLOCK_MONOTONIC ms when the recovery finished    */
} wd_rec_t;

typedef struct { uint16_t type; uint16_t max; } wd_req_t;      /* what the client sends */
typedef struct {                                               /* what rover_wd replies */
    uint32_t total_restarts;     /* restarts since rover_wd started                  */
    uint32_t count;              /* entries below (newest first, at most WD_HIST_N)  */
    wd_rec_t rec[WD_HIST_N];
} wd_reply_t;

/* Maps (creating if needed) the shared state. Returns NULL on error. */
rover_shm_t *rover_shm_map(int *created);
uint64_t     now_ns(void);

#endif
