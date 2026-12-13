/*
 * ballast.h - shared-memory layout and constants shared by all Ballast processes.
 * See docs/PROTOCOL.md. Builds on QNX 8.0 (qcc) and Linux (gcc) for development.
 */
#ifndef BALLAST_H
#define BALLAST_H

#include <stdint.h>
#include <stdatomic.h>

#define BL_SHM_NAME        "/ballast"
#define BL_MAGIC           0x42414C4Cu /* "BALL" */
#define BL_VERSION         3u

#define BL_F_NOM_HZ        60.0
#define BL_FS_HZ           4800u              /* 80 samples per 60 Hz cycle */
#define BL_RING_SAMPLES    (BL_FS_HZ * 8u)    /* 8 s of history */
#define BL_REPLAY_MAX      1200u              /* recorded-event points (20 min at 1 s) */
#define BL_MAX_RACKS       16
#define BL_CTL_HZ          1000u
#define BL_PWR_FS_HZ       100u               /* decimated power series for the detector */
#define BL_PWR_RING        (BL_PWR_FS_HZ * 30u)

#define BL_V_LL_KV         230.0
#define BL_RACK_BUSY_MW    12.0
#define BL_RACK_IDLE_MW    3.0
#define BL_COOLING_MW      8.0
#define BL_ESS_MAX_MW      40.0
#define BL_ESS_MWH         20.0

/* One waveform sample at the PCC */
typedef struct {
    uint64_t idx;        /* monotonically increasing sample index */
    double   t_s;        /* plant time, seconds */
    float    va, vb, vc; /* kV instantaneous phase-to-neutral */
    float    ia, ib, ic; /* kA instantaneous */
    float    p_mw;       /* facility grid draw (instantaneous, 3-phase) */
    float    f_hz;       /* grid frequency */
    float    v_pu;       /* positive-sequence magnitude, per unit */
    uint8_t  rt_active;  /* ride-through active */
    uint8_t  _pad[7];
} bl_sample_t;

typedef enum { BL_SRC_NONE = 0, BL_SRC_VIRTUAL = 1, BL_SRC_PHONE = 2, BL_SRC_GPU = 3 } bl_src_t;

typedef struct {
    _Atomic uint32_t online;
    uint32_t src;              /* bl_src_t */
    _Atomic uint32_t busy;     /* 1 while a training step computes */
    _Atomic uint32_t on_ups;   /* 1 if transferred to backup (lost to the grid) */
    float    activity;         /* 0..1 actual activity used by the plant */
    float    p_mw;             /* rack power last computed by the plant */
    float    filler_cmd;       /* commanded filler duty during idle (ctl -> ops) */
    float    offset_ms_cmd;    /* commanded stagger offset (ctl -> ops) */
    uint32_t step_n;
    float    meas_w, rated_w, idle_w;   /* BL_SRC_GPU: measured GPU power and its range (W) */
    double   meas_t;                    /* bl_now_s() of the last power sample */
    char     label[16];
    char     name[32];
} bl_rack_t;

typedef enum { BL_MODE_BYPASS = 0, BL_MODE_ACTIVE = 1 } bl_mode_t;
typedef enum { BL_RT_NORMAL = 0, BL_RT_HOLD = 1, BL_RT_STAGGER = 2, BL_RT_RECOVER = 3 } bl_rt_t;

typedef struct {
    _Atomic uint32_t seq;       /* incremented by ops for each new command */
    uint32_t kind;              /* bl_cmd_kind_t */
    float    a, b;              /* parameters */
} bl_cmd_t;

typedef enum {
    BL_CMD_NONE = 0, BL_CMD_SET_MODE = 1, BL_CMD_INJECT_SAG = 2, BL_CMD_INJECT_FREQ = 3,
    BL_CMD_REPLAY = 4             /* play the recorded event in replay_* (a = 1 start, 0 stop) */
} bl_cmd_kind_t;

typedef struct {
    uint32_t magic, version;
    /* waveform ring (plant -> rec, ctl) */
    _Atomic uint64_t w_head;            /* next index to be written */
    bl_sample_t ring[BL_RING_SAMPLES];
    /* decimated power series (plant -> ctl) */
    _Atomic uint64_t p_head;
    float    p_ring[BL_PWR_RING];
    /* racks (ops <-> plant <-> ctl) */
    bl_rack_t racks[BL_MAX_RACKS];
    _Atomic uint32_t n_racks;
    /* controller outputs (ctl -> plant, ops) */
    _Atomic uint32_t mode;              /* bl_mode_t */
    _Atomic uint32_t rt_state;          /* bl_rt_t */
    float    ess_cmd_mw;                /* + discharge */
    float    ess_mw, soc;               /* plant feedback */
    float    osc_amp_mw, osc_hz;
    _Atomic uint32_t osc_alarm;
    float    spectrum[200];             /* 0.1..20.0 Hz, 0.1 Hz bins, MW amplitude */
    _Atomic uint32_t spectrum_seq;
    /* counters */
    _Atomic uint64_t rec_samples, rec_lost, rec_events;
    _Atomic uint64_t rec_rd;                /* recorder read position: a restarted recorder resumes here */
    _Atomic uint64_t ctl_ticks, ctl_missed;
    float    ctl_exec_us, ctl_wcet_us;      /* CPU time per control tick (thread clock) */
    /* control-loop wake-up lateness histogram: <50,<100,<250,<500,<1000,<5000,>=5000 us */
    _Atomic uint64_t ctl_late_hist[7];
    float    clock_period_us;               /* OS timer tick in effect (QNX ClockPeriod) */
    _Atomic uint32_t commission_req;        /* incremented by ballast-dev: start a commissioning run */
    /* control plane (QNX message passing to ballast-ctl) */
    _Atomic uint32_t ctl_clients;           /* connected command clients */
    _Atomic uint32_t ctl_disconnects;       /* disconnect pulses received (a client died) */
    _Atomic uint64_t ctl_cmds;              /* commands handled via MsgSend */
    double   ctl_last_disconnect_s;         /* bl_now_s() of the last disconnect pulse */
    int32_t  ctl_last_cmd_prio;             /* priority the command thread ran at (inherited) */
    char     sched_desc[4][48];             /* plant, rec, ctl, ops */
    /* command mailbox (ops -> ctl/plant) */
    bl_cmd_t cmd_ctl, cmd_plant;
    /* process ids (status display); chid_* are unused, kept for layout compatibility */
    int32_t pid_plant, pid_rec, pid_ctl, pid_ops;
    int32_t chid_rec, chid_ctl;
    /* fast frequency response (ctl): storage discharge commanded because frequency is low */
    float    ffr_mw;
    /* least-privilege probe by ballast-pmu: 0 = it CAN open the controller's command channel,
       else the errno (EACCES under the security policy); -1 = not run */
    int32_t  pmu_ctl_probe;
    /* replay of a real recorded grid event (ops loads the trace, the plant plays it) */
    float    replay_df_pu[BL_REPLAY_MAX];   /* frequency deviation, per unit of nominal */
    uint32_t replay_n;                      /* points */
    float    replay_dt_s;                   /* spacing */
    char     replay_name[64];
    _Atomic uint32_t replay_active;
    float    replay_t_s;                    /* position in the trace */
} bl_shm_t;

/* shm helpers (target/common/shm.c) */
bl_shm_t *bl_shm_open(int create);
extern int bl_shm_reattached;            /* bl_shm_open(1) kept an existing valid segment */
void      bl_shm_close(bl_shm_t *s);
double    bl_now_s(void);                 /* CLOCK_MONOTONIC seconds */
void      bl_sleep_until(double t_s);     /* absolute CLOCK_MONOTONIC sleep */

#endif
