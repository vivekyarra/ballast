/* ctlmsg.c - client side of the ballast-ctl control plane (see ctlmsg.h). */
#include "ctlmsg.h"
#include <errno.h>
#include <stdatomic.h>
#ifdef __QNX__
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <unistd.h>
#endif

#ifdef __QNX__
static int coid = -1;
#endif

int bl_ctl_connect(void)
{
#ifdef __QNX__
    if (coid == -1) coid = name_open(BL_CTL_NAME, 0);
    if (coid == -1) return errno;
    /* one no-op round trip so the controller registers this client immediately */
    bl_ctlmsg_t m = { BL_CTLMSG_TYPE, 0, BL_CMD_NONE, 0, 0 };
    bl_ctlreply_t r;
    if (MsgSend(coid, &m, sizeof m, &r, sizeof r) == -1) { name_close(coid); coid = -1; return errno; }
#endif
    return 0;
}

int bl_ctl_probe(void)
{
#ifdef __QNX__
    int c = name_open(BL_CTL_NAME, 0);
    if (c == -1) return errno ? errno : EACCES;
    name_close(c);
    return 0;
#else
    return ENOSYS;
#endif
}

int bl_ctl_command(bl_shm_t *s, uint32_t kind, float a, float b, int *handled_prio)
{
#ifdef __QNX__
    bl_ctlmsg_t m = { BL_CTLMSG_TYPE, 0, kind, a, b };
    bl_ctlreply_t r = { 0, 0 };
    for (int attempt = 0; attempt < 2; attempt++) {
        if (coid == -1) coid = name_open(BL_CTL_NAME, 0);
        if (coid == -1) break;
        if (MsgSend(coid, &m, sizeof m, &r, sizeof r) == -1) {
            name_close(coid); coid = -1;           /* controller restarted: reconnect once */
            continue;
        }
        if (handled_prio) *handled_prio = r.handled_prio;
        return r.status;
    }
    return errno ? errno : EHOSTDOWN;
#else
    /* development builds: shared-memory mailbox */
    if (kind == BL_CMD_SET_MODE) {
        s->cmd_ctl.kind = kind; s->cmd_ctl.a = a; s->cmd_ctl.b = b;
        atomic_fetch_add(&s->cmd_ctl.seq, 1);
    } else {
        s->cmd_plant.kind = kind; s->cmd_plant.a = a; s->cmd_plant.b = b;
        atomic_fetch_add(&s->cmd_plant.seq, 1);
    }
    if (handled_prio) *handled_prio = -1;
    return 0;
#endif
}
