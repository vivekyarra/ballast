# Ballast: architecture and interface contract

This file is the contract between components. Change it only together with every component it affects.

## Processes (all run on QNX 8.0; also build natively on Linux for development)

| Process | Role | Rate | Criticality |
|---|---|---|---|
| `ballast-plant` | Simulated grid + facility: point of common coupling (PCC) 3-phase waveforms, frequency, voltage; facility power = racks + cooling − energy storage (ESS); fault injection | 4800 samples/s (60 Hz × 80) | Plant model (HIL stand-in) |
| `ballast-rec` | Disturbance recorder: consumes every sample, triggers, writes COMTRADE records, counts lost samples | every sample | **Highest**: must never lose a sample |
| `ballast-ctl` | Oscillation detector, damping (power floor, stagger, ESS), ride-through supervisor | 1 kHz control tick | **Hard real-time** |
| `ballast-ops` | HTTP + WebSocket gateway: serves `web/`, fleet coordinator (phone racks + simulated racks), UI telemetry, operator commands, event files | soft (20 Hz UI) | Best effort, capped |

Shared state (the 4,800 samples/s ring, rack actuation, counters) lives in one POSIX shared-memory object, `/ballast` (`target/common/ballast.h`). Its readers poll it on their own periodic ticks; there are no wake-up pulses.

**Commands (control plane).** UI → `ballast-ops` (or `echo ACTIVE > /dev/ballast/mode` → `ballast-dev`) → `MsgSend()` to the name `ballast-ctl` (`name_attach`, message type `0x0400`, `target/common/ctlmsg.c`). The controller's command thread runs at the sender's priority (priority inheritance), validates the command, applies mode changes itself and forwards fault-injection commands to `ballast-plant` through the plant's shm mailbox (`cmd_plant`, polled every 1 ms). When a client process dies the controller receives `_PULSE_CODE_DISCONNECT`. Off QNX (development builds), `bl_ctl_command()` falls back to writing the shm mailboxes directly.

**Restarts.** `ballast-plant` creates `/ballast`; if SLM restarts it while the other processes run, it re-attaches to the existing segment without clearing it and continues the sample index where it stopped.

## Electrical conventions
- Nominal: 60 Hz, 230 kV line-to-line at the PCC, values reported in **per unit** (`v_pu`) and **MW**.
- Facility: N racks (max 16), each representing a block of GPUs. Rack power: `idle_mw + (busy_mw − idle_mw) × activity`, where activity = 1 during a training step, `filler` during the idle phase, and 0 otherwise. Defaults: busy 12 MW, idle 3 MW per rack. 8 racks give a facility of about 100 MW.
- ESS: rating ±40 MW, 20 MWh. A positive `ess_mw` means discharging (it reduces grid draw).
- Grid draw: `p_grid = Σ rack + cooling_mw − ess_mw`.

## WebSocket endpoints (served by `ballast-ops`, default port 8080)

All messages are JSON objects with a string field `"t"` (type). Timestamps `ts` are milliseconds (float), server clock, unless stated otherwise.

### `/ws/rack`: one connection per phone ("rack")
Client → server:
```json
{"t":"hello","name":"Pixel 7","caps":{"webgpu":true}}
{"t":"busy","n":123,"on":true,"cts":1733800000123.4}     // step n compute started (client clock)
{"t":"busy","n":123,"on":false,"cts":1733800000831.0}    // step n compute finished
{"t":"pong","sts":12345.6,"cts":1733800000000.0}          // reply to ping (clock offset estimate)
```
Server → client:
```json
{"t":"welcome","rack":3,"label":"RACK-03"}
{"t":"ping","sts":12345.6}
{"t":"step","n":124,"start_in_ms":40,"work_ms":700,"period_ms":1200,"filler":0.0}
{"t":"cmd","filler":0.55,"offset_ms":150,"state":"FLOOR"}  // Ballast actuation; state is FLOOR (Ballast active) or FREE (bypass)
```
- `step`: start real compute after `start_in_ms + offset_ms`, keep it up for `work_ms`, then go idle until the next `step`. During idle, if `filler > 0`, run filler compute at a duty cycle of `filler`.
- The phone shows state full-screen: green = computing, dark = idle, amber = filler, red = disconnected. It shows the rack label large.

### `/ws/ui`: dashboard (TV) and console (iPad)
Server → client, about 20 Hz:
```json
{"t":"telemetry","ts":12345.6,
 "p_mw":96.2,"v_pu":1.0,"f_hz":60.002,"ess_mw":-3.1,"soc":0.52,
 "osc_amp_mw":18.4,"osc_hz":0.83,"osc_alarm":true,
 "mode":"ACTIVE","rt_state":"NORMAL",
 "racks":[{"id":0,"label":"RACK-00","src":"phone","name":"Pixel 7","busy":true,"p_mw":12.0,"filler":0.0,"offset_ms":0,"online":true,"on_ups":false}],
 "counters":{"samples":123456,"lost":0,"ctl_ticks":4567,"ctl_missed":0,"events":3},
 "ctl_exec_us":3.2,"ctl_wcet_us":41.0,"stress":false,
 "sched":{"plant":"FIFO 40 cpumask 0x1","rec":"FIFO 50 cpumask 0x2","ctl":"FIFO 30 cpumask 0x4","ops":"SPORADIC 10"}}
```
`rt_state` is one of `NORMAL|HOLD|STAGGER|RECOVER`. `racks[].on_ups` is true while the rack is transferred to backup (lost to the grid). `sched` describes the real-time isolation of each process (QNX 8.0 has no adaptive partitioning: SCHED_FIFO + CPU runmasks, and a SCHED_SPORADIC budget on `ballast-ops`). `ctl_exec_us` / `ctl_wcet_us` are the control tick's average and worst execution time; `stress` is true while the ops stress is on.
Server → client, every 1 s:
```json
{"t":"spectrum","f0":0.1,"df":0.1,"amp":[0.1,0.2,"..."],"window_s":20}
{"t":"wave","fs":4800,"va":[...],"ia":[...]}   // last 2 cycles, for the scope view
```
On a new event:
```json
{"t":"event","id":"EV0003","ts":12345.6,"kind":"SAG","detail":"V=0.72 pu for 180 ms; ride-through held; 0 racks dropped","files":["/events/EV0003.cfg","/events/EV0003.dat"]}
```
Client → server (console):
```json
{"t":"set_mode","mode":"ACTIVE"}            // or "BYPASS" (Ballast off: shows the problem)
{"t":"inject","kind":"sag","depth_pu":0.7,"dur_ms":200}
{"t":"inject","kind":"freq","df_hz":-0.2,"dur_ms":3000}
{"t":"stress","on":true}                    // floods ballast-ops; its SCHED_SPORADIC budget keeps rec/ctl unaffected
{"t":"ack","id":"EV0003"}
{"t":"sim_racks","count":5}                 // number of simulated racks to add
{"t":"replay","event":"gb-2019-08-09","max_s":120}   // replay a real recorded grid event (see below)
{"t":"replay","action":"stop"}
```

### Real grid-event replay
`web/grid-events/<id>.csv` holds a recorded event: `#` header lines (`name`, `nominal_hz`, `source`, `licence`, `attribution`), then `t_s,f_hz` at a fixed spacing. `ballast-ops` loads it into shared memory (`replay_df_pu[]`, at most 1,200 points) and sends `BL_CMD_REPLAY` to `ballast-ctl`, which validates it and forwards it to `ballast-plant`. The plant plays the per-unit deviation `(f − nominal) / nominal` on its 60 Hz model, interpolating between points. With Ballast ACTIVE the controller's **frequency response** answers: outside a ±0.03 Hz dead band, storage output proportional to the deviation, full ±30 MW at ±0.5 Hz (discharging when frequency is low). It uses storage only: the power floor that damps the training oscillation is kept, and 10 MW of the 40 MW storage rating stays available for damping. The oscillation detector removes the linear trend from its 20 s window and searches from 0.2 Hz, so the load step caused by the response is not mistaken for an oscillation.

Included: `gb-2019-08-09`, the GB power cut of 9 August 2019, 300 s from 16:52:20 BST at 1 s resolution, unmodified values from NESO's System Frequency Data (lowest 48.787 Hz at 16:53:49). Licence: NESO Open Data Licence. Attribution: *Supported by National Energy SO Open Data*.

During a replay, telemetry carries `"replay":{"name":...,"t_s":...,"dur_s":...}` and `"ffr_mw"`. At the end, `ballast-ops` broadcasts and stores (`GET /replay.json`):
```json
{"t":"replay","status":"done","id":"gb-2019-08-09","name":"...","mode":"ACTIVE","nadir_hz":58.54,"nadir_t_s":89,
 "ffr_peak_mw":40,"ffr_mwh":0.9,"p_pre_mw":56,"p_min_mw":20,"events":1,"attribution":"Supported by National Energy SO Open Data"}
```

## HTTP (ballast-ops)
- `GET /`: redirects to `/wall.html`
- `GET /wall.html`, `/console.html`, `/rack.html`, `/js/*`, `/css/*`: static files from `web/`
- `GET /events/`: JSON list of events `[{"id","ts","kind","detail"}]`
- `GET /events/<id>.cfg|.dat`: COMTRADE files
- `GET /api/status`: last telemetry JSON

## COMTRADE output (`ballast-rec`)
IEEE C37.111-2013, ASCII `.dat`. Analog channels: VA, VB, VC (kV), IA, IB, IC (kA), P (MW), F (Hz). Digital channels: TRIG, RT_ACTIVE. 0.5 s pre-trigger, 2.0 s post-trigger, at 4800 Hz. The station name is `BALLAST`.

## Honesty rules (visible in UI and README)
- Rack *timing* comes from real compute on phones; rack *power magnitudes* are modeled (or measured from a GPU, when available).
- The grid is a model. Ballast is a prototype controller, not a certified device.
- No QNX performance claims. Counters describe Ballast's own behaviour (samples lost, control deadlines met).

## Commissioning (automated grid-interface test)
Start it from the console (`{"t":"commission","action":"start"}`, stop with `"action":"stop"`) or on QNX with
`echo start > /dev/ballast/commission`. While running, manual `set_mode`/`inject`/`stress` commands are ignored.

Phases: 1 Baseline, Ballast OFF (25 s) · 2 Grid fault, Ballast OFF (12 s) · 3 Ballast ON (30 s) · 4 Grid fault, Ballast ON (12 s) · 5 Stress the gateway (24 s: 12 s on the gateway core, then 12 s on the controller's core) · 6 Verdict (5 s).

Server → `/ws/ui`, about 2 Hz while running:
```json
{"t":"commission","status":"running","phase":3,"phases":6,"title":"Ballast ON","caption":"...","t_left":12.5}
```
When finished (also written to `<events>/commissioning.json`, served at `GET /commissioning.json`, readable as `cat /dev/ballast/commission`):
```json
{"t":"commission","status":"done","verdict":"PASS","ts":1796820000000,
 "results":[{"id":"C1","name":"Forced oscillation, Ballast ON","limit":"<= 5.0 MW","measured":"1.1 MW (OFF: 27.2 MW, -96%)","pass":true}],
 "note":"Example limits for demonstration; set per interconnection agreement. Grid is simulated.",
 "evidence":["/events/EV0001.cfg","/events/EV0002.cfg"]}
```
Criteria: C1 oscillation (Ballast ON) ≤ 5 MW · C2 0 racks lost on a 0.7 pu / 300 ms sag · C3 99th-percentile ramp over 50 ms spans (Ballast ON, steady window) ≤ 150 MW/s, peak also reported · C4 0 samples lost and faults recorded · C5 1 kHz control loop meets its deadlines under gateway stress: on-time ticks (skipped ticks count as missed) ≥ 90%, and ≥ same-mode baseline (last 15 s of phase 3) − 5 points, in two windows: stress on the gateway core, and stress moved onto the controller's own core (the FIFO 90 loop must preempt it) · C6 gateway priority escalation refused, with the real error reported. C5 and C6 test QNX mechanisms; on any other OS they are reported as N/A and are not part of the verdict.

Additional telemetry fields: `ramp_mw_s` (max |dP/dt| over the last second, 50 ms span), `score` (`{"bypass":{...},"active":{...}}` with `osc_mw`, `racks_dropped`, `ramp_mw_s`, null until measured), `commissioning` (bool), `escalation` (`untested`|`refused`|`ALLOWED`). GPU racks: `racks[].gpu_w` (measured watts). Rack hello may carry `"src":"gpu","rated_w":W,"idle_w":W`, followed by `{"t":"power","w":W}` messages.

## Synchrophasor output (IEEE C37.118)
`ballast-pmu` serves an IEEE C37.118.2-2011 stream over TCP (default port 4712, `-p`). It reads the 4800 Hz waveform ring in shared memory (never writes it) and runs its own estimator. Options: `-i` IDCODE (default 1), `-r` frames/s (10, 30 or 60; default 30), `-a` start transmitting on connect, `-V` SYNC version nibble (default 2). Up to 8 clients, all non-blocking: a slow client loses its own data frames, nothing else. As the standard requires, transmission starts OFF until the client sends "turn on" (unless `-a`). Process: SCHED_FIFO 20, high-resolution timers.

**Framing.** Every frame: SYNC (2) FRAMESIZE (2) IDCODE (2) SOC (4) FRACSEC (4: quality byte 0, then 24-bit count of 1/1 000 000 s) ... CHK (2) = CRC-CCITT (poly 0x1021, init 0xFFFF, no reflection) over all preceding bytes. SYNC = 0xAA, then frame type in bits 6-4 (data 0, header 1, CFG-1 2, CFG-2 3, command 4) and the version in bits 3-0. Version 2 is C37.118.2-2011, so by default the SYNC words are 0xAA02 (data), 0xAA12, 0xAA22, 0xAA32, 0xAA42; `-V 1` emits the C37.118-2005 values 0xAA01/0xAA11/0xAA21/0xAA31/0xAA41. Incoming commands are accepted with either version. CFG-3 is not implemented.

**Commands** (CMD word of a 0xAA4x frame whose IDCODE matches; others are ignored): 1 transmission off, 2 transmission on, 3 send HDR, 4 send CFG-1 (same body as CFG-2, typed as CFG-1), 5 send CFG-2. Anything else (e.g. 6, CFG-3) is ignored.

**CFG-2** (434 bytes): TIME_BASE 1 000 000, one PMU, STN `BALLAST PCC`, FORMAT 0x000F (float FREQ/DFREQ, float analog, float phasors, polar), PHNMR 5 (`VA VB VC V1 I1`; PHUNIT type 0 = voltage for the first four, 1 = current for I1; the scale factor is unused with float data), ANNMR 1 (`P_MW`), DGNMR 1 (16 names: `RT_ACTIVE`, `OSC_ALARM`, `MODE_ACTIVE`, `SPARE03`..`SPARE15`; valid-bits mask 0x0007), FNOM 0 (60 Hz), CFGCNT 1, DATA_RATE = `-r`.

**Data frame** (72 bytes): STAT (2), 5 phasors as float32 magnitude + float32 angle (8 bytes each), FREQ float32, DFREQ float32, P_MW float32, digital word (2).
- Phasors: RMS **volts** (phase-to-neutral) and **amps**; angle in radians (-pi..pi). V1 and I1 are positive-sequence components of the three phases.
- Estimator: one-cycle (80-sample) rectangular DFT aligned to 60 Hz, reference cos(2 pi 60 t) with t = sample index / 4800 (plant time, not UTC). The phasors are for the window centred on the frame time. The reported angle therefore advances by 360 deg per second per Hz of deviation, as in the standard.
- FREQ: in floating-point format the standard defines FREQ as the **actual frequency in Hz** (the "deviation from nominal in mHz" definition applies to the 16-bit integer format). Estimated from the V1 phase advance over one cycle, centred on the frame time. DFREQ = ROCOF in **Hz/s** (floating-point format sends the true value; the "x100" scaling is for the integer format), computed as the change of FREQ over the preceding 100 ms (so centred 50 ms earlier).
- P_MW: one-cycle mean of the plant's `p_mw`. Digital bits: 0 = ride-through active, 1 = oscillation alarm, 2 = Ballast ACTIVE mode.
- Invalid data (plant absent or samples missing): phasor/FREQ/DFREQ/analog fields are NaN, digital 0, STAT bit 15 (data invalid) and bit 14 (PMU error) set. Frames keep their cadence.

**Time and synchronisation: honest status.** Frame stamps are the host `CLOCK_REALTIME` aligned to frame boundaries (FRACSEC is `round(k * 10^6 / rate)`, so 30 fps is rounded to whole microseconds). Ballast has no GPS/IRIG source and does not discipline the clock, so STAT always has bit 13 (PMU sync error) set and bits 5-4 = 11 (unlocked for more than 1000 s); the FRACSEC time-quality code is left at 0, so consumers must use STAT, not that code, to judge time. Phasor angles are referenced to plant time, not to the UTC second, so they are not absolute synchrophasors and must not be compared across devices. This is a prototype and is not a certified PMU (no C37.118.1 compliance testing).

Test: `bash tests/pmu/run.sh` (host build, native plant, independent Python client; also checks against the plant's shared-memory values).
