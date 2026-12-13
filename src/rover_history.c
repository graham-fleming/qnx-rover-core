/*
 * rover_history.c - print rover_wd's recovery history (QNX message passing demo).
 *
 * name_open() finds the channel rover_wd registered with name_attach(), MsgSend()
 * sends one small request and blocks until rover_wd's MsgReply() brings back the
 * history. Usage: rover_history
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/dispatch.h>
#include "rover.h"

int main(void)
{
    int coid = name_open(WD_HISTORY_NAME, 0);
    if (coid < 0) { perror("name_open " WD_HISTORY_NAME " (is rover_wd running?)"); return 1; }
    wd_req_t req = { .type = WD_MSG_GET, .max = WD_HIST_N };
    wd_reply_t rep;
    int n = MsgSend(coid, &req, sizeof(req), &rep, sizeof(rep));
    if (n < 0) { perror("MsgSend"); return 1; }
    printf("rover_wd has restarted motor_svc %u time(s); newest first:\n", rep.total_restarts);
    printf("  #   old->new pid     detect   spawn    total   fl ticks before -> after\n");
    for (uint32_t i = 0; i < rep.count; i++) {
        const wd_rec_t *r = &rep.rec[i];
        printf("%3u   %5d -> %-5d  ", r->seq, r->old_pid, r->new_pid);
        if (r->detect_ms >= 0) printf("%6.2f", r->detect_ms); else printf("   n/a");
        printf("  %6.2f  %7.2f   %lld -> %lld  %s\n", r->spawn_ms, r->total_ms,
               (long long)r->ticks_before, (long long)r->ticks_after, r->preserved ? "kept" : "RESET");
    }
    name_close(coid);
    return 0;
}
