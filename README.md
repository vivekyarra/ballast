# Ballast

**The millisecond safety layer between AI data centers and the power grid. Built on QNX OS 8.0.**

QNX Global Hackathon 2026 · Robotics & Medical (real-time systems where timing, safety and reliability are critical)

**[▶ Watch the 2-minute demo](https://youtu.be/-P-77W_EXUM)**: a TV, an iPad, four phones and an NVIDIA GPU run as one AI data center against QNX OS 8.0.

[![Ballast demo video](https://img.youtube.com/vi/-P-77W_EXUM/sddefault.jpg)](https://youtu.be/-P-77W_EXUM)

![Ballast live: the control-room wall on the TV and four phones as GPU racks](docs/assets/hero.jpg)

## The problem

In July 2024 a short fault on the grid in Northern Virginia made data centers drop **1,500 MW** of load at the same moment ([NERC incident review](https://nerc.com/pa/rrm/ea/Documents/Incident_Review_Large_Load_Loss.pdf)). In May 2026 NERC issued a rare **Level 3 alert** on large computational loads, asking for commissioning and fault recording of these loads ([NERC](https://www.nerc.com/newsroom/nerc-issues-level-3-alert-reliability-guideline-focused-on-large-load-challenges)).

The cause is AI training. Thousands of GPUs that train one model switch between full power and idle together, every second. To the grid, an AI campus is one huge load that **swings**, and when the voltage dips, every rack's power supply jumps to backup **at the same instant**.

Tools that shift data-center load over minutes exist. These events happen in **milliseconds**. That layer needs hard real-time guarantees, so Ballast runs on **QNX OS 8.0**.

## What Ballast does

| | |
|---|---|
| **Records** | A disturbance recorder captures 3-phase voltage and current at the point of common coupling at 4,800 samples/s and writes **IEEE C37.111 COMTRADE** records on every sag, frequency excursion, oscillation and load loss. Every sample is accounted for. |
| **Detects** | A spectral tracker (0.1–20 Hz) finds the oscillation that the training rhythm creates. |
| **Damps** | A 1 kHz controller commands the racks: a **power floor** between steps, **staggered** step starts, and **battery storage** for the rest. |
| **Rides through** | On a voltage sag it holds every rack on the grid; on a long sag it moves racks to backup **one at a time**, never all at once. |
| **Responds** | A **fast frequency response** answers a falling grid frequency with up to 30 MW from storage, in real time. |
| **Commissions** | One button runs an automatic six-phase grid test and issues a **PASS/FAIL certificate** with the COMTRADE records as evidence. |

## The live system

![The control-room wall, served live by Ballast on QNX OS 8.0](docs/assets/wall.jpg)

| Operator console: one tap starts the grid test | Real grid data: the GB power cut of 9 August 2019 |
|---|---|
| ![Operator console](docs/assets/console.jpg) | ![Real-event replay on the wall](docs/assets/replay.jpg) |

![Four racks computing in step, with Ballast's staggered offsets (0, 150, 300, 450 ms)](docs/assets/racks.jpg)

- **Four phones are GPU racks.** Each runs real compute (WebGPU, WebGL2 or JavaScript) in step, like one AI training job. Phones, tablets and console browsers join by scanning the QR code on the wall.
- **The TV is the control-room wall**: facility power, oscillation spectrum, voltage, frequency, rack states, recorder health and the commissioning banner.
- **The iPad is the operator console**: mode, fault injection, real-event replay, gateway stress and a COMTRADE waveform viewer.
- **A real NVIDIA GPU joins as a rack** through [`tools/gpu_bridge.py`](tools/gpu_bridge.py), with NVML-measured watts.
- **Ballast runs on QNX OS 8.0** on the laptop, against a real-time grid model of the point of common coupling (hardware-in-the-loop).

![A real NVIDIA GPU laptop as a rack (left), next to the console running the grid test (right)](docs/assets/gpu.jpg)

## Results

Commissioning certificate from the live run with four phones, on QNX OS 8.0 with the security policy enforced:

| | Criterion (example limits) | Measured | |
|---|---|---|---|
| C1 | Forced oscillation, Ballast ON ≤ 5 MW | **0.3 MW** (OFF: 20.7 MW, −99%) | PASS |
| C2 | Ride-through, 0.7 pu sag for 300 ms: 0 racks lost | **0 of 4** (OFF: 4 of 4) | PASS |
| C3 | Ramp rate (99th percentile, 50 ms), Ballast ON ≤ 150 MW/s | **P99 43 MW/s**, peak 69 (OFF: P99 498, peak 570) | PASS |
| C4 | Disturbance recording: 0 samples lost, faults recorded | **0 lost of 4,652,479**; 3 COMTRADE records | PASS |
| C5 | 1 kHz control loop meets its deadlines under gateway stress (≥ 90% on time and ≥ baseline − 5 points), stress on the gateway's core and then on the controller's own core | **99.8%** and **98.7%** (baseline 99.9%; 100.0% of wake-ups ≤ 1 ms) | PASS |
| C6 | Gateway priority escalation refused | **refused** (Operation not permitted) | PASS |

![Commissioning certificate from a repeat run on QNX OS 8.0, security policy enforced: PASS, 6 of 6](docs/assets/certificate.jpg)

| Scenario | Ballast OFF | Ballast ON |
|---|---|---|
| Forced oscillation from synchronized training (0.8 Hz) | 20–27 MW | **0.2–0.3 MW** |
| Voltage sag 0.7 pu / 300 ms | every rack drops to backup | **0 racks drop**, ride-through holds |
| Real event: GB power cut, 9 Aug 2019 (NESO data) | no response | **30 MW frequency response**, grid draw 60 → 23 MW, 0.81 MWh |
| Disturbance recording | | **0 samples lost**, through gateway stress, gateway restart and plant restart |
| Gateway tries to escalate to priority 99 | | **refused** by its own ability lock and by the kernel security policy |
| Synchrophasor server opens the controller's command channel | | **denied** by the kernel security policy |
| Non-root write to `/dev/ballast/mode` | | **permission denied** |

All figures are Ballast's own measurements on QNX OS 8.0 (x86_64, QEMU/KVM), in line with the QNX Everywhere licence.

## Architecture

```
 ballast-plant  FIFO 80,  CPU0   grid + facility model, 4,800 samples/s ──┐  POSIX shared memory (/ballast)
 ballast-rec    FIFO 100, CPU1   recorder: capture thread never does I/O ─┤
 ballast-ctl    FIFO 90,  CPU2   1 kHz damping, ride-through, frequency ──┤
                                 response; analysis thread (FIFO 25)      │
 ballast-ops    SPORADIC 10→1,   HTTP/WebSocket gateway, fleet clock ─────┼──► TV wall · iPad console · phone/GPU racks
                CPU3, no prio>63                                          │
 ballast-dev    resource manager /dev/ballast/{status,events,racks,mode,commission}
 ballast-pmu    C37.118 server   synchrophasor stream on port 4712 ───────┘

 Commands: console ──► ballast-ops ──MsgSend (priority inheritance)──► ballast-ctl ──► plant mailbox
 Supervision: SLM, one security type per process, kernel-enforced policy (secpol)
```

Message formats and interfaces: [`docs/PROTOCOL.md`](docs/PROTOCOL.md).

## QNX technologies used (where to look)

| QNX technology | What Ballast does with it | Where |
|---|---|---|
| **Native message passing** with priority inheritance | Operator commands `MsgSend()` to `name_attach("ballast-ctl")`; the command thread runs at the sender's priority, so a gateway command can never preempt the priority-90 loop | [`target/ctl/ctl.c`](target/ctl/ctl.c) `cmd_thread()`, [`target/common/ctlmsg.c`](target/common/ctlmsg.c) |
| **Disconnect pulses** | `_PULSE_CODE_DISCONNECT` tells the controller the instant the gateway dies | [`target/ctl/ctl.c`](target/ctl/ctl.c) |
| **Pulse-driven 1 kHz tick** | `timer_create` → `SIGEV_PULSE` → `MsgReceivePulse` at the loop's own priority on a fixed-priority channel, with `procmgr_timer_tolerance` high-resolution timers | [`target/common/rt.c`](target/common/rt.c) |
| **Security policy (secpol)** | One security type per process; policy generated with `secpolgenerate`, reviewed and enforced; each process gets only the priorities and channels it needs | [`target/qnx/ballast.secpol`](target/qnx/ballast.secpol), [`host/build_image.sh`](host/build_image.sh) |
| **SLM** | Every process is an SLM component with dependencies and automatic restart; a restarted plant re-attaches to shared memory and the recorder resumes with no lost samples | [`host/build_image.sh`](host/build_image.sh), [`target/common/shm.c`](target/common/shm.c) |
| **Resource manager** | Ballast as files: `cat /dev/ballast/status`, `echo start > /dev/ballast/commission`; root-only control files | [`target/dev/dev.c`](target/dev/dev.c) |
| **CPU runmasks** | Plant, recorder and controller each own a core | [`target/common/rt.c`](target/common/rt.c) `bl_rt_fifo()` |
| **`SCHED_SPORADIC`** | The web gateway runs on a capped CPU budget | [`target/common/rt.c`](target/common/rt.c) `bl_rt_sporadic()` |
| **`procmgr_ability()`** | The gateway drops and locks high priorities, spawn and fork | [`target/common/rt.c`](target/common/rt.c) `bl_rt_drop_privilege()` |
| **Thread CPU-time clocks** | Control-loop execution time, average and worst case | [`target/ctl/ctl.c`](target/ctl/ctl.c) |
| **Priority-inheriting mutex** | Between the recorder's capture and writer threads | [`target/rec/rec.c`](target/rec/rec.c) |
| **mkqnximage + startup customization** | Bootable image with SLM, secpol and correct guest timekeeping (`startup-x86 -f`) | [`host/build_image.sh`](host/build_image.sh) |

## Speaks the grid's language

- **IEEE C37.118.2-2011 synchrophasor stream** on port 4712: voltage and current phasors, frequency, ROCOF and power at 30 or 60 frames/s, readable by standard PMU tools such as openPDC.
- **IEEE C37.111-2013 COMTRADE** fault records, one per disturbance, viewable in the console and turned into NERC-style event reports by [`tools/event_analyst.py`](tools/event_analyst.py).
- **Real grid data.** NESO's recorded 1-second frequency from the GB power cut of 9 August 2019 (lowest 48.787 Hz), replayed on the 60 Hz model; Ballast answers with its fast frequency response. Data: *Supported by National Energy SO Open Data* ([`web/grid-events/gb-2019-08-09.csv`](web/grid-events/gb-2019-08-09.csv)).

Ballast complements protection relays: a relay protects the line; Ballast shapes the load on it.

## Quick start

**Requirements:** QNX SDP 8.0 (QNX Everywhere), a Linux host or WSL2 with KVM, Python 3. **Toolchain:** `qcc` (`gcc_ntox86_64`). **Target:** x86_64 QEMU/KVM image built with `mkqnximage`.

```bash
# One command: build, boot QNX 8.0 in QEMU and print the URL for each device
bash host/demo.sh                     # Windows: double-click host\demo.cmd

# Or step by step
source ~/qnx800/qnxsdp-env.sh
make qnx                              # build/qnx-x86_64/ballast-*
BALLAST_SECPOL=secure bash host/build_image.sh run    # boot with the security policy enforced

# Run the automated grid test on QNX and print the certificate
bash host/commission_qnx.sh
```

Then open from any device on the same network (Windows host: run `host\enable_lan_access.ps1` once as administrator):

| Device | URL |
|---|---|
| TV (control-room wall) | `http://<host>:8080/wall.html` |
| iPad (operator console) | `http://<host>:8080/console.html` |
| Phones, tablets, consoles (GPU racks) | `http://<host>:8080/rack.html`, or scan the QR code on the wall |
| NVIDIA GPU laptop | `python tools/gpu_bridge.py --host <host>` |

On QNX: `ssh -p 2222 root@localhost "cat /dev/ballast/status"`.

## Repository layout

| Path | Contents |
|---|---|
| [`target/`](target/) | QNX processes: `plant`, `rec`, `ctl`, `ops` (with `net/` HTTP/WebSocket server), `dev`, `pmu`; shared code in `common/`; DSP in `dsp/`; security policy and start script in `qnx/` |
| [`web/`](web/) | Control-room wall, operator console and rack pages; real grid-event data in `grid-events/` |
| [`host/`](host/) | Image build (SLM, secpol), one-command launcher, on-target checks |
| [`tools/`](tools/) | GPU bridge, COMTRADE event analyst, recorded GPU traces |
| [`tests/`](tests/) | Unit, integration, end-to-end, synchrophasor and tools tests |
| [`docs/`](docs/) | Interfaces and message formats ([`PROTOCOL.md`](docs/PROTOCOL.md)), images |
| [`codelab/`](codelab/) | QNX codelab: *Turn a Real-Time System into Files with a QNX 8.0 Resource Manager* |

## Testing

CI ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)) builds with `-Wall -Wextra` and runs on every change:

- Unit tests: DSP, COMTRADE writer, HTTP/WebSocket server, JSON
- IEEE C37.118 client test: CRC, frame rates, phasor and power consistency
- End-to-end scenario and the full automated commissioning run on the real backend
- Plant and recorder restart with shared state kept and no samples lost
- Real-event replay (GB 9 August 2019) in BYPASS and ACTIVE
- GPU bridge protocol, NVML power-source selection and event-analyst reports

On QNX: [`host/commission_qnx.sh`](host/commission_qnx.sh), [`host/qnx_features.sh`](host/qnx_features.sh) (control plane, disconnect pulse, SLM restart), [`host/qnx_checks.sh`](host/qnx_checks.sh) (stress, access control), [`host/qnx_plant_restart.sh`](host/qnx_plant_restart.sh), [`host/secpol_exercise.sh`](host/secpol_exercise.sh).

## Codelab

*Turn a Real-Time System into Files with a QNX 8.0 Resource Manager*: [`codelab/`](codelab/markdown/qnx-resmgr-telemetry/qnx-resmgr-telemetry.md), submitted to the QNX codelabs repository as [qnx/codelabs#118](https://github.com/qnx/codelabs/pull/118).

## Sources

- NERC Level 3 alert on large loads (May 2026): https://www.nerc.com/newsroom/nerc-issues-level-3-alert-reliability-guideline-focused-on-large-load-challenges
- NERC incident review, 1,500 MW data-center load loss: https://nerc.com/pa/rrm/ea/Documents/Incident_Review_Large_Load_Loss.pdf
- AI data centers and grid power challenges (2026): https://arxiv.org/html/2610.09060v1
- Forced oscillations induced by AI workloads: https://arxiv.org/pdf/2609.27698

## Team

Built by [@vivekyarra](https://github.com/vivekyarra).

## License

[MIT](LICENSE)
