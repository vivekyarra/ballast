# Ballast: the millisecond layer between AI data centers and the grid

**QNX Global Hackathon 2026 · Category: Robotics & Medical** (real-time applications where timing, safety, or reliability is critical)

Thousands of GPUs training one model switch between full power and idle in lockstep. To the grid, an AI campus looks like a huge load that **oscillates**, and when a fault dips the voltage, every rack's power supply jumps to backup **at the same instant**. NERC issued a rare **Level 3 Essential Action alert** about these loads in May 2026, including **fault recording of computational loads**.

Software that flexes data-center load over *minutes* already exists. Ballast works at the **sub-second** layer, where the oscillations and the mass load drops happen. That layer is hard real-time by nature, so Ballast runs on **QNX OS 8.0**.

### Commissioning certificate: PASS on QNX 8.0
NERC's May 2026 alert asks utilities to establish a **commissioning process** for computational loads. Ballast runs one on itself: press **Run commissioning test** on the console, or from the QNX shell `echo start > /dev/ballast/commission`. A scripted six-phase run (baseline, fault, Ballast on, fault, gateway stress, verdict) measures the live system against stated limits and issues a certificate (`cat /dev/ballast/commission`), with the COMTRADE records as evidence. The same run is the demo's autopilot, with a caption on the wall for each phase.

| | Criterion (example limits) | Measured on QNX 8.0 | |
|---|---|---|---|
| C1 | Forced oscillation, Ballast ON ≤ 5 MW | 0.2 MW (OFF: 27.2 MW, −99%) | PASS |
| C2 | Ride-through, 0.7 pu sag for 300 ms: 0 racks lost | 0 of 5 (OFF: 5 of 5) | PASS |
| C3 | Ramp rate (99th percentile of 50 ms spans), Ballast ON ≤ 150 MW/s | P99 63 MW/s, peak 68 (OFF: P99 818, peak 847) | PASS |
| C4 | Disturbance recording: 0 samples lost, faults recorded | 0 lost of 570,337; 3 COMTRADE records | PASS |
| C5 | 1 kHz control loop meets its deadlines under gateway stress: ≥ 90% of ticks on time **and** ≥ same-mode baseline − 5 points (skipped ticks count as missed), with the stress first on the gateway's core, then moved onto the controller's own core | 99.1% (gateway core), 97.7% (controller's core); baseline 99.7% | PASS |
| C6 | Gateway priority escalation refused | refused (Operation not permitted), by the gateway's own lock and by the security policy | PASS |

Measured on QNX 8.0 in QEMU/KVM under WSL2 with the **security policy enforced** (`BALLAST_SECPOL=secure`) and the laptop otherwise idle. Earlier builds without the policy passed too (for example C5 98.4% / 99.8%, 99.5% / 100.0%). C5 can fail: with seven other VMs loading the same laptop it did (90.7% under stress vs 98.0% baseline). See [Timing](#timing).

### Why QNX
Ballast is built from QNX mechanisms, not just POSIX real-time calls:
- **Control plane over native message passing with priority inheritance.** Operator commands (mode, fault injection) go to the controller with `MsgSend()` to the name `ballast-ctl`. The controller's command thread runs at the **sender's** priority, so a command from the best-effort gateway is handled at priority 10 and can never preempt the priority-90 control loop. `/dev/ballast/status` shows the inherited priority.
- **Instant failure notice.** When the gateway dies, the kernel delivers a `_PULSE_CODE_DISCONNECT` pulse to the controller, which logs it and keeps controlling. The data plane (1 kHz rack actuation) stays in shared memory, where it belongs.
- **SLM supervision.** Every Ballast process is an SLM component with dependencies and `<SLM:repair>restart</SLM:repair>`: kill the gateway and SLM restarts it while the recorder and controller run on. Kill the plant, which owns the shared memory, and SLM restarts it and its dependents: the plant re-attaches to the existing segment instead of clearing it, the recorder resumes from its last read position, and no sample is lost.
- **A resource manager**: Ballast is a set of files (`/dev/ballast/{status,events,racks,mode,commission}`); `cat` and `echo` work, and the resource-manager framework enforces root-only control files.
- **CPU runmasks, `SCHED_SPORADIC` budgets and `procmgr_ability()`**: critical threads own cores 0–2 at priorities 80–100; the gateway runs on core 3 under a sporadic budget and has locked itself out of priorities above 63, spawn and fork.
- **Startup customization** so the guest keeps correct time under nested KVM (`startup-x86 -f`).
- **A pulse-driven 1 kHz tick**: `timer_create` → `SIGEV_PULSE` → `MsgReceivePulse` with `procmgr_timer_tolerance` high-resolution timers (QNX 8.0 keeps a 1 ms clock tick; `ClockPeriod()` is not supported). A thread that receives a pulse runs at the pulse's priority, so the tick pulse carries the loop's own priority on a fixed-priority channel (`pidin` shows the loop at `90f`). `BALLAST_TICK=sleep` selects absolute `clock_nanosleep` instead; on the same idle host both met C5 with similar margins.

- **A security policy the kernel enforces (secpol).** Each Ballast process runs as its own security type, and QNX's policy grants each only what it was observed to need: the plant may raise itself to priority 80, the controller to 90, the recorder to 100, the gateway to 10. The network-facing synchrophasor server **cannot even open the controller's command channel**: it tries at startup and `/dev/ballast/status` reports `DENIED by security policy`. The policy was generated with `secpolgenerate` while every feature ran, then reviewed by hand; two generated rules were tightened (see the header of [`target/qnx/ballast.secpol`](target/qnx/ballast.secpol)). Build with `BALLAST_SECPOL=secure`; commissioning, SLM restarts, replay and the synchrophasor stream all pass with it enforced.

QNX OS 8.0 has no adaptive partitioning (APS), so Ballast doesn't claim it.

### Speaks the grid's language
- **IEEE C37.118.2-2011 synchrophasor stream** on port 4712 (`ballast-pmu`): voltage, positive-sequence and current phasors, frequency, ROCOF, power and status at 30 or 60 frames/s. It is the format grid operators use to watch for oscillations, so tools such as openPDC or a PMU connection tester can display Ballast's measurements. The stream flags honestly that the clock is not GPS-locked.
- **IEEE C37.111-2013 COMTRADE** fault records for every disturbance (one record per frequency excursion, however long it lasts).
- **Replays a real grid event.** The GB power cut of 9 August 2019: NESO's recorded 1-second grid frequency (lowest 48.787 Hz on a 50 Hz system), replayed as a per-unit deviation on Ballast's 60 Hz model. With Ballast ACTIVE, its **fast frequency response** discharges storage in proportion to the frequency deviation (full 30 MW at 0.5 Hz low; the other 10 MW of storage and the power floor keep damping the training oscillation): on QNX, with the security policy enforced, the facility's grid draw fell from 60 MW to 23 MW during the event, 0.81 MWh delivered, with no oscillation alarm and one COMTRADE record. In BYPASS, nothing responds. Console: *Replay a real grid event*. Data: *Supported by National Energy SO Open Data* (NESO Open Data Licence).

**Ballast and Grid Relay Lab are complementary, not duplicates:** a protection relay protects the line; Ballast shapes the load on it.

## What it does
1. **Record.** A disturbance recorder captures 3-phase voltage/current at the point of common coupling at 4,800 samples/s and writes **IEEE C37.111-2013 COMTRADE** records on sags, frequency excursions, oscillation alarms and load loss. It accounts for every sample.
2. **Detect.** A spectral tracker (0.1–20 Hz, 20 s window) finds the forced oscillation that the training-step rhythm creates.
3. **Damp.** At 1 kHz, Ballast commands the racks: a **power floor** (filler work so power doesn't collapse between steps), **staggered** step starts, and **energy storage** that absorbs the remaining swing.
4. **Ride through.** On a voltage sag, Ballast holds the racks on the grid within an envelope, and if the sag lasts longer, it transfers racks to backup **one at a time** instead of all at once.
5. **Commission.** It tests itself against interconnection limits (oscillation, ride-through, ramp rate, recording, control timing, privilege) and issues a PASS/FAIL certificate with evidence.

## Measurements (QNX 8.0, QEMU/KVM)
| | Ballast off (bypass) | Ballast on |
|---|---|---|
| Forced oscillation from synchronized training (0.8 Hz) | **27.2 MW** | **0.2 MW** |
| Voltage sag 0.7 pu / 300 ms | **5 of 5 racks drop to backup** (69 → 9 MW) | **0 racks drop**: ride-through held |
| Disturbance recording | 0 samples lost | **0 samples lost** in every run, including gateway stress, the gateway being killed and the plant being killed and restarted by SLM |
| Gateway tries to escalate to FIFO 99 | n/a | **refused** (Operation not permitted: abilities dropped and locked) |
| Non-root `echo ACTIVE > /dev/ballast/mode` | n/a | **Permission denied** |
| Real event: GB 9 Aug 2019 frequency (NESO data), 120 s | no response; facility keeps drawing | **30 MW frequency response**, grid draw 60 → 23 MW, 0.81 MWh, oscillation stays damped; replayed nadir 58.545 Hz (recording 48.787 Hz × 60/50 = 58.544) |
| Synchrophasor server opens the controller's command channel | n/a | **denied by the security policy** (`BALLAST_SECPOL=secure`) |

*Measured on **QNX OS 8.0 x86_64 in QEMU/KVM** by Ballast's own software (`tests/e2e/scenario.py`, `host/qnx_checks.sh`). The grid is a model; rack timing comes from real compute; rack power is modeled (or measured from a GPU with `tools/gpu_bridge.py`).*

## Timing
All figures come from Ballast's own software on QNX 8.0 in QEMU/KVM inside WSL2 (Windows → Hyper-V → WSL2 → KVM → QNX), not real hardware. When the host pauses a virtual CPU, QNX sees that time as if the thread had been running; those ticks are counted as missed, not hidden. [`host/run_whpx.ps1`](host/run_whpx.ps1) boots the same image with QEMU for Windows on the Windows Hypervisor Platform, one layer fewer; it needs that Windows feature enabled (administrator, reboot) and has not been measured yet.

On an otherwise idle laptop: 98–100% of 1 kHz control ticks on time across baseline and both stress windows; 99.9–100% of wake-ups within 1 ms; under 1 µs mean execution per tick. The on-time ratio depends on what else the host runs: with seven other VMs on the same laptop the baseline fell to 98.0% and stress on the gateway core to 90.7%, and C5 failed. Close other applications and VMs before a demo.

## Architecture (QNX OS 8.0)
```
 ballast-plant  FIFO 80, CPU0   grid + facility model, 4800 samples/s  ──┐ POSIX shared memory (/ballast)
 ballast-rec    FIFO 100,CPU1   recorder: capture thread never does I/O ─┤
 ballast-ctl    FIFO 90, CPU2   1 kHz damping + ride-through; analysis ──┤
                                thread (FIFO 25) does the spectrum        │
 ballast-ops    SPORADIC 10→1,  HTTP/WebSocket gateway, fleet step clock ─┤──► TV wall / iPad console / phone racks
                CPU3, no prio>63                                           │
 ballast-dev    resource mgr    /dev/ballast/{status,events,racks,mode,commission}
 ballast-pmu    C37.118 server  synchrophasor stream on port 4712 ────────┘
```

## Evidence of QNX use (for reviewers)
| QNX technology | Where |
|---|---|
| **Resource manager** (`dispatch_*`, `resmgr_attach`, `iofunc_*`): Ballast as files, `echo ACTIVE > /dev/ballast/mode` | [`target/dev/dev.c`](target/dev/dev.c) |
| **CPU runmasks**: `ThreadCtl(_NTO_TCTL_RUNMASK)` pins plant/recorder/controller to their own cores | [`target/common/rt.c`](target/common/rt.c) `bl_rt_fifo()` |
| **SCHED_SPORADIC** budget caps the best-effort gateway (the demo floods it; recording and control are unaffected) | [`target/common/rt.c`](target/common/rt.c) `bl_rt_sporadic()`, [`target/ops/ops.c`](target/ops/ops.c) |
| **Per-thread CPU-time clocks**: control-loop execution time, average and worst case | [`target/ctl/ctl.c`](target/ctl/ctl.c) |
| **`procmgr_ability()`**: the gateway drops and locks priorities above 63, spawn and fork, so even a compromised gateway cannot outrank the recorder/controller (its escalation attempt is refused) | [`target/common/rt.c`](target/common/rt.c) `bl_rt_drop_privilege()` |
| **Pulse-driven tick**: `timer_create` → `SIGEV_PULSE` → `MsgReceivePulse` at the loop's own priority on a fixed-priority channel, with `procmgr_timer_tolerance` high-resolution timers; resynchronises after a stall (`BALLAST_TICK=sleep` for `clock_nanosleep`) | [`target/common/rt.c`](target/common/rt.c) `bl_rt_hires_timers()`, `bl_tick_wait()` |
| Root-only control file: non-root writes to `/dev/ballast/mode` are refused by the resource manager | [`target/dev/dev.c`](target/dev/dev.c) |
| Startup customization: `startup-x86 -f <TSC Hz>` and a longer disk wait so QNX keeps correct time under nested KVM | [`host/build_image.sh`](host/build_image.sh) |
| Priority-inheriting mutex between capture and writer threads | [`target/rec/rec.c`](target/rec/rec.c) |
| Absolute-time `clock_nanosleep` loops for the plant and recorder | [`target/common/shm.c`](target/common/shm.c) |
| **Native message passing with priority inheritance**: operator commands `MsgSend()` to `name_attach("ballast-ctl")`; the command thread runs at the sender's priority (status shows it) | [`target/ctl/ctl.c`](target/ctl/ctl.c) `cmd_thread()`, [`target/common/ctlmsg.c`](target/common/ctlmsg.c) |
| **Disconnect pulses**: `_PULSE_CODE_DISCONNECT` tells the controller the instant a client (the gateway) dies | [`target/ctl/ctl.c`](target/ctl/ctl.c) `cmd_thread()` |
| **SLM** supervision: each process an SLM component with dependencies and `<SLM:repair>restart</SLM:repair>` | [`host/build_image.sh`](host/build_image.sh) (`slm.custom`) |
| **IEEE C37.118.2-2011** synchrophasor server (port 4712) | [`target/pmu/pmu.c`](target/pmu/pmu.c) |
| **Security policy (secpol)**: one security type per process (`<SLM:type>`), policy generated with `secpolgenerate`, reviewed, and enforced (`--secpol=secure`); the synchrophasor server is denied the controller's channel | [`target/qnx/ballast.secpol`](target/qnx/ballast.secpol), [`host/build_image.sh`](host/build_image.sh), [`host/secpol_exercise.sh`](host/secpol_exercise.sh), [`target/pmu/pmu.c`](target/pmu/pmu.c) probe |
| Real-event replay and fast frequency response: replay validated and forwarded over the same `MsgSend` control plane | [`target/plant/plant.c`](target/plant/plant.c), [`target/ctl/ctl.c`](target/ctl/ctl.c), [`target/ops/ops.c`](target/ops/ops.c) |
| Fallback without SLM: shell respawn of best-effort services | [`target/qnx/ballast-start.sh`](target/qnx/ballast-start.sh) (`BALLAST_SLM=0`) |

> **Note on QNX 8.0:** QNX OS 8.0 does **not** provide the adaptive partitioning scheduler (APS); QNX's documentation states this. Ballast isolates its critical paths with the mechanisms 8.0 *does* provide: FIFO priorities, CPU runmasks, sporadic-server budgets and thread CPU clocks.

## Build and run
**QNX version:** QNX SDP 8.0 (QNX Everywhere, non-commercial). **Target:** x86_64 QEMU (KVM) via `mkqnximage` (`bash host/build_image.sh run`; SSH `-p 2222`, web `:8080`). **Toolchain:** `qcc` from SDP 8.0 (`gcc_ntox86_64`).

**Fastest path:** double-click `host\demo.cmd` (or `bash host/demo.sh` in WSL2). It builds, boots QNX in QEMU and prints the URL for each device.

```bash
# 1. QNX build (on a Linux host / WSL2 with SDP 8.0 installed)
source ~/qnx800/qnxsdp-env.sh
make qnx                      # -> build/qnx-x86_64/ballast-{plant,rec,ctl,ops,dev}

# 2. Host build for development and CI (Linux)
make && make test
bash host/run_native.sh 8080 5     # then open http://localhost:8080/
python3 tests/e2e/scenario.py      # four-phase scenario
python3 tests/e2e/replay.py        # real 9 Aug 2019 GB event, BYPASS and ACTIVE

# 3. Security policy enforced by the QNX kernel (see target/qnx/ballast.secpol)
BALLAST_SECPOL=secure bash host/build_image.sh run
BALLAST_SECPOL=open   bash host/build_image.sh run   # regenerate: then bash host/secpol_exercise.sh
```
Then open, from any device on the same network:
- `http://<host>:8080/wall.html`: control-room wall (TV)
- `http://<host>:8080/console.html`: operator console (iPad): mode, sag/frequency injection, stress, COMTRADE viewer
- `http://<host>:8080/rack.html`: a phone, tablet or console browser (Edge on Xbox works) becomes a GPU rack running real compute in lockstep: WebGPU, else WebGL2, else JavaScript (a backend that never answers is skipped after 4 s; `?backend=webgl2` or `?backend=js` forces one)

## Also in this repo
- **Codelab** (qnx/codelabs format): *Turn a Real-Time System into Files with a QNX 8.0 Resource Manager*: [`codelab/markdown/qnx-resmgr-telemetry/`](codelab/markdown/qnx-resmgr-telemetry/qnx-resmgr-telemetry.md)
- **Real GPU racks**: [`tools/gpu_bridge.py`](tools/gpu_bridge.py) streams NVML-measured watts of a real PyTorch training loop (or replays a recorded trace); [`tools/traces/rtx3050_laptop_2026-12-10.csv`](tools/traces/rtx3050_laptop_2026-12-10.csv) is a real 16-minute run on an NVIDIA RTX 3050 Laptop GPU following Ballast's step commands (a busy phase every 1.3 s; 12–50 W measured by NVML). Finding: on this laptop GPU the measured power hardly drops in the 0.5 s gaps between steps (mean 40.7 W computing, 42.4 W in the gaps): the GPU stays clocked up and NVML reports a smoothed average. The lockstep power swing that Ballast damps is modeled from data-center behaviour; this run does not show it on a laptop GPU
- **Event analyst**: [`tools/event_analyst.py`](tools/event_analyst.py) turns each COMTRADE record into a NERC-style event report
- **On-target checks**: [`host/qnx_checks.sh`](host/qnx_checks.sh) (stress, kill/respawn, access control), [`host/qnx_features.sh`](host/qnx_features.sh) (control plane, disconnect pulse, SLM restart), [`host/qnx_plant_restart.sh`](host/qnx_plant_restart.sh) (kill the shared-memory owner), [`host/commission_qnx.sh`](host/commission_qnx.sh); [`tests/e2e/plant_restart.sh`](tests/e2e/plant_restart.sh); [`tests/e2e/scenario.py`](tests/e2e/scenario.py)
- **Synchrophasor client test**: [`tests/pmu/`](tests/pmu/) (CRC, rates, phasor and power consistency)
- **Codelab PR**: [qnx/codelabs#118](https://github.com/qnx/codelabs/pull/118)
- **Phones on Wi-Fi**: [`host/enable_lan_access.ps1`](host/enable_lan_access.ps1) (run as administrator)
- **Real grid event data**: [`web/grid-events/gb-2019-08-09.csv`](web/grid-events/gb-2019-08-09.csv), unmodified 1-second values from NESO's System Frequency Data, with source, report and licence in its header
- **Demo recording**: [`host/record_wall.ps1`](host/record_wall.ps1) records the wall during a commissioning run

## Honesty
- The grid and the facility's electrical scale are a **model** (hardware-in-the-loop stand-in). Ballast is a **prototype controller**, not a certified protective device.
- Rack **timing** is real compute on phones; rack **power** is modeled from busy/idle state.
- In the real-event replay the recorded frequency is a **boundary condition**: Ballast cannot change what the GB grid did in 2019, so the replay measures Ballast's response (MW, MWh), not an effect on that frequency. The event happened on a 50 Hz grid; it is replayed as a per-unit deviation on a 60 Hz model.
- In line with the QNX Everywhere licence, this project publishes **no benchmarks of QNX itself and no comparison with other operating systems**; all figures describe Ballast's own software.

## Why it matters (sources)
- NERC Level 3 alert on large loads (May 2026): https://www.nerc.com/newsroom/nerc-issues-level-3-alert-reliability-guideline-focused-on-large-load-challenges
- NERC large load loss incident review (1,500 MW data-center load loss): https://nerc.com/pa/rrm/ea/Documents/Incident_Review_Large_Load_Loss.pdf
- AI data centers and grid power challenges (review, 2026): https://arxiv.org/html/2610.09060v1
- Forced oscillations induced by AI workloads: https://arxiv.org/pdf/2609.27698

MIT License.
