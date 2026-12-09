/*
 * ctlmsg.h - control-plane messages to ballast-ctl (QNX native message passing).
 *
 * ballast-ctl attaches the name "ballast-ctl" (name_attach). Clients (ballast-ops,
 * ballast-dev) connect with name_open() and MsgSend() a bl_ctlmsg_t; the reply is a
 * bl_ctlreply_t. Because QNX message passing is priority-inheriting, the controller's
 * command thread runs at the *sender's* priority while it handles a command: a command
 * from the best-effort gateway is processed at the gateway's priority and can never
 * preempt the 1 kHz control loop. When a client process dies, the kernel delivers a
 * _PULSE_CODE_DISCONNECT pulse and the controller knows immediately.
 *
 * On non-QNX builds the same functions fall back to the shared-memory mailbox.
 */
#ifndef BALLAST_CTLMSG_H
#define BALLAST_CTLMSG_H

#include <stdint.h>
#include "ballast.h"

#define BL_CTL_NAME      "ballast-ctl"
#define BL_CTLMSG_TYPE   0x0400      /* above _IO_MAX (0x1FF): not an I/O message */

typedef struct {
    uint16_t type;        /* BL_CTLMSG_TYPE */
    uint16_t subtype;     /* 0 */
    uint32_t kind;        /* bl_cmd_kind_t */
    float    a, b;
} bl_ctlmsg_t;

typedef struct {
    int32_t  status;      /* EOK or errno */
    int32_t  handled_prio;/* priority the controller's command thread ran at */
} bl_ctlreply_t;

/* client side: connect now (so the controller learns of this client and gets a disconnect
 * pulse if it dies). Returns 0 or an errno. */
int bl_ctl_connect(void);
/* Least-privilege probe: may this process open the controller's command channel at all?
   Opens and closes the channel without sending anything. 0 = allowed, else errno; on non-QNX
   builds always ENOSYS. Used by ballast-pmu, which must NOT have this right under the policy. */
int bl_ctl_probe(void);

/* client side: send a command to ballast-ctl. Returns EOK or an errno. */
int bl_ctl_command(bl_shm_t *s, uint32_t kind, float a, float b, int *handled_prio);

#endif
