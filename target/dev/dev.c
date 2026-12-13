/*
 * ballast-dev - QNX resource manager exposing Ballast as files.
 *
 *   /dev/ballast/status   read : live status (text)
 *   /dev/ballast/events   read : recorded disturbances (COMTRADE index, JSON)
 *   /dev/ballast/racks    read : rack table (text)
 *   /dev/ballast/commission read: last commissioning certificate (JSON); write "start": run it
 *   /dev/ballast/mode     read : "ACTIVE" | "BYPASS"
 *                         write: "ACTIVE" / "BYPASS"  ->  commands ballast-ctl
 *
 * Any POSIX client works:  cat /dev/ballast/status ;  echo ACTIVE > /dev/ballast/mode
 * Only root may write /dev/ballast/mode and /dev/ballast/commission (mode 0600; the
 * resource-manager framework checks the client's credentials). Mode changes are forwarded
 * to ballast-ctl over the control plane (MsgSend), where the controller applies them.
 *
 * QNX only (uses the resource-manager framework: dispatch_*, resmgr_*, iofunc_*).
 */
#include "../common/ballast.h"
#include "../common/ctlmsg.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>

static bl_shm_t *S;
static char g_events[200] = "/tmp/ballast/events";

enum { N_STATUS, N_EVENTS, N_RACKS, N_MODE, N_COMMISSION, N_COUNT };
static const char *g_names[N_COUNT] = { "status", "events", "racks", "mode", "commission" };
static iofunc_attr_t g_attr[N_COUNT];
static resmgr_connect_funcs_t g_cf;
static resmgr_io_funcs_t g_iof;

static const char *rt_name(uint32_t r)
{
    switch (r) { case BL_RT_HOLD: return "HOLD"; case BL_RT_STAGGER: return "STAGGER";
                 case BL_RT_RECOVER: return "RECOVER"; default: return "NORMAL"; }
}

static int render(int which, char *buf, int cap)
{
    uint64_t wh = atomic_load(&S->w_head);
    const bl_sample_t *sm = wh ? &S->ring[(wh - 1) % BL_RING_SAMPLES] : NULL;
    int n = 0;
    switch (which) {
    case N_STATUS:
        n = snprintf(buf, (size_t)cap,
            "mode         %s\n"
            "ride_through %s\n"
            "grid_draw    %.2f MW\n"
            "voltage      %.4f pu\n"
            "frequency    %.4f Hz\n"
            "ess          %.2f MW  soc %.1f %%\n"
            "oscillation  %.2f MW at %.3f Hz  alarm %s\n"
            "samples      %llu  lost %llu\n"
            "ctl_ticks    %llu  missed %llu  exec %.1f us  wcet %.1f us\n"
            "control_plane MsgSend to ballast-ctl: %u client(s), %llu command(s), last handled at prio %d, %u disconnect pulse(s)\n"
            "events       %llu\n"
            "sched        plant[%s] rec[%s] ctl[%s] ops[%s]\n"
            "clock_tick   %.0f us\n"
            "ctl_wake_late_us  <50:%llu <100:%llu <250:%llu <500:%llu <1000:%llu <5000:%llu >=5000:%llu\n"
            "freq_response %.1f MW from storage%s%s\n"
            "least_priv   ballast-pmu -> ballast-ctl command channel: %s\n",
            atomic_load(&S->mode) == BL_MODE_ACTIVE ? "ACTIVE" : "BYPASS",
            rt_name(atomic_load(&S->rt_state)),
            sm ? sm->p_mw : 0.0, sm ? sm->v_pu : 0.0, sm ? sm->f_hz : 0.0,
            S->ess_mw, S->soc * 100.0,
            S->osc_amp_mw, S->osc_hz, atomic_load(&S->osc_alarm) ? "YES" : "no",
            (unsigned long long)atomic_load(&S->rec_samples), (unsigned long long)atomic_load(&S->rec_lost),
            (unsigned long long)atomic_load(&S->ctl_ticks), (unsigned long long)atomic_load(&S->ctl_missed),
            S->ctl_exec_us, S->ctl_wcet_us,
            atomic_load(&S->ctl_clients), (unsigned long long)atomic_load(&S->ctl_cmds),
            S->ctl_last_cmd_prio, atomic_load(&S->ctl_disconnects),
            (unsigned long long)atomic_load(&S->rec_events),
            S->sched_desc[0], S->sched_desc[1], S->sched_desc[2], S->sched_desc[3],
            S->clock_period_us,
            (unsigned long long)atomic_load(&S->ctl_late_hist[0]), (unsigned long long)atomic_load(&S->ctl_late_hist[1]),
            (unsigned long long)atomic_load(&S->ctl_late_hist[2]), (unsigned long long)atomic_load(&S->ctl_late_hist[3]),
            (unsigned long long)atomic_load(&S->ctl_late_hist[4]), (unsigned long long)atomic_load(&S->ctl_late_hist[5]),
            (unsigned long long)atomic_load(&S->ctl_late_hist[6]),
            S->ffr_mw, atomic_load(&S->replay_active) ? "  replaying: " : "",
            atomic_load(&S->replay_active) ? S->replay_name : "",
            S->pmu_ctl_probe < 0 ? "not checked" :
            S->pmu_ctl_probe == 0 ? "OPEN (no security policy restricts it)" :
            (S->pmu_ctl_probe == EACCES || S->pmu_ctl_probe == EPERM) ? "DENIED by security policy" :
            S->pmu_ctl_probe == ENOSYS ? "n/a (not QNX)" : strerror(S->pmu_ctl_probe));
        break;
    case N_RACKS: {
        n = snprintf(buf, (size_t)cap, "id label    src   state    power_mw filler offset_ms name\n");
        uint32_t nr = atomic_load(&S->n_racks);
        for (uint32_t i = 0; i < nr && i < BL_MAX_RACKS && n < cap - 120; i++) {
            bl_rack_t *r = &S->racks[i];
            if (!atomic_load(&r->online)) continue;
            const char *st = atomic_load(&r->on_ups) ? "BACKUP" : atomic_load(&r->busy) ? "COMPUTE" : "IDLE";
            const char *src = r->src == BL_SRC_PHONE ? "phone" : r->src == BL_SRC_GPU ? "gpu" : "virtual";
            n += snprintf(buf + n, (size_t)(cap - n), "%2u %-8s %-5s %-8s %8.2f %6.2f %9.0f %s\n",
                          i, r->label, src, st, r->p_mw, r->filler_cmd, r->offset_ms_cmd, r->name);
        }
        break; }
    case N_MODE:
        n = snprintf(buf, (size_t)cap, "%s\n", atomic_load(&S->mode) == BL_MODE_ACTIVE ? "ACTIVE" : "BYPASS");
        break;
    case N_COMMISSION: {
        char p[260]; snprintf(p, sizeof p, "%s/commissioning.json", g_events);
        FILE *f = fopen(p, "rb");
        if (!f) { n = snprintf(buf, (size_t)cap, "no commissioning run yet: echo start > /dev/ballast/commission\n"); break; }
        n = (int)fread(buf, 1, (size_t)cap - 2, f); fclose(f);
        buf[n++] = '\n';
        break; }
    case N_EVENTS: {
        char p[260]; snprintf(p, sizeof p, "%s/index.json", g_events);
        FILE *f = fopen(p, "rb");
        if (!f) { n = snprintf(buf, (size_t)cap, "[]\n"); break; }
        n = (int)fread(buf, 1, (size_t)cap - 1, f);
        fclose(f);
        break; }
    }
    if (n < 0) n = 0;
    if (n > cap - 1) n = cap - 1;
    return n;
}

static int which_of(iofunc_ocb_t *ocb)
{
    for (int i = 0; i < N_COUNT; i++) if (ocb->attr == &g_attr[i]) return i;
    return -1;
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    static char buf[65536];
    int len = render(which_of(ocb), buf, (int)sizeof buf);
    off_t off = ocb->offset;
    size_t nbytes = 0;
    if (off < len) {
        nbytes = (size_t)(len - off);
        if (nbytes > msg->i.nbytes) nbytes = msg->i.nbytes;
    }
    ocb->offset += (off_t)nbytes;
    if (nbytes) ocb->attr->flags |= IOFUNC_ATTR_ATIME;
    _IO_SET_READ_NBYTES(ctp, nbytes);
    return _RESMGR_PTR(ctp, buf + off, nbytes);
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (status != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    int which = which_of(ocb);
    if (which != N_MODE && which != N_COMMISSION) return EROFS;
    char in[32] = "";
    size_t n = _IO_WRITE_GET_NBYTES(msg);
    size_t take = n < sizeof in - 1 ? n : sizeof in - 1;
    if (resmgr_msgget(ctp, in, take, sizeof(msg->i)) == -1) return errno;
    in[take] = 0;
    if (which == N_COMMISSION) {
        if (strncasecmp(in, "start", 5)) return EINVAL;
        atomic_fetch_add(&S->commission_req, 1);
        _IO_SET_WRITE_NBYTES(ctp, n);
        return EOK;
    }
    float v;
    if (!strncasecmp(in, "ACTIVE", 6)) v = 1.0f;
    else if (!strncasecmp(in, "BYPASS", 6)) v = 0.0f;
    else return EINVAL;
    int r = bl_ctl_command(S, BL_CMD_SET_MODE, v, 0, NULL);   /* MsgSend to ballast-ctl */
    if (r != EOK) return r;
    _IO_SET_WRITE_NBYTES(ctp, n);
    ocb->attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    return EOK;
}

int main(void)
{
    const char *d = getenv("BALLAST_EVENTS");
    if (d) snprintf(g_events, sizeof g_events, "%s", d);
    S = bl_shm_open(0);
    if (!S) return 1;

    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("dispatch_create"); return 1; }
    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 4096;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_cf, _RESMGR_IO_NFUNCS, &g_iof);
    g_iof.read = io_read;
    g_iof.write = io_write;

    for (int i = 0; i < N_COUNT; i++) {
        iofunc_attr_init(&g_attr[i], S_IFNAM | (i == N_MODE || i == N_COMMISSION ? 0600 : 0444), NULL, NULL);
        char path[64];
        snprintf(path, sizeof path, "/dev/ballast/%s", g_names[i]);
        if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &g_cf, &g_iof, &g_attr[i]) == -1) {
            perror(path); return 1;
        }
    }
    fprintf(stderr, "ballast-dev: /dev/ballast/{status,events,racks,mode} ready\n");

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) { perror("dispatch_block"); return 1; }
        dispatch_handler(ctp);
    }
}
