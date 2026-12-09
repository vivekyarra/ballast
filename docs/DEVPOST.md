# Ballast: Devpost submission text

**Category:** Robotics & Medical Â· **QNX:** OS 8.0 (x86_64, QEMU/KVM) Â· **Repo:** https://github.com/vivekyarra/ballast Â· **Licence:** MIT

## Tagline (200 characters max)

A hard real-time recorder and controller that damps AI-training power oscillations and rides through voltage sags, built on QNX 8.0 for the sub-second grid layer.

## Elevator pitch

Thousands of GPUs training one model swing between full power and idle in lockstep, and when the grid dips they drop to backup together. NERC issued a Level 3 alert about this in May 2026. Ballast is the sub-second layer: it records disturbances as COMTRADE, finds the forced oscillation, damps it, and stages ride-through so racks do not all leave at once. Five phones act as GPU racks doing real WebGPU compute in lockstep.

## Inspiration

In May 2026 NERC issued a rare Level 3 Essential Action alert on large computational loads, with fault recording of those loads among its essential actions. The background is concrete: in July 2024 a fault led to roughly 1,500 MW of data-center load switching to backup at once (NERC incident review), and FERC has directed mandatory standards.

Minutes-scale flexibility is already a funded market; Emerald AI raised $150M at a $1.05B valuation in August 2026. The oscillations and mass load drops happen in the sub-second range, and we could not find an entry or product aimed at that layer. It needs a recorder that never drops a sample, a controller with hard deadlines, and a UI that can never starve either one. That is a scheduling problem, which is why we built it on QNX.

## What it does

Ballast runs four jobs against a simulated point of common coupling (PCC):

1. **Record.** 3-phase voltage and current at 4,800 samples/s, with IEEE C37.111-2013 COMTRADE files written on sags, frequency excursions, oscillation alarms and load loss. Every sample is counted.
2. **Detect.** A spectral tracker (0.1-20 Hz, 20 s window) finds the forced oscillation created by the training-step rhythm.
3. **Damp.** A 1 kHz controller commands the racks: a power floor (filler work between steps), staggered step starts, and modeled energy storage.
4. **Ride through.** On a sag it holds racks on the grid within an envelope, and if the sag persists it transfers them to backup one at a time.
5. **Commission.** NERC's alert asks for a commissioning process for computational loads. Ballast runs one on itself: a six-phase test (baseline, fault, Ballast on, fault, gateway stress, verdict) against stated limits, ending in a PASS/FAIL certificate with COMTRADE evidence. Start it from the console or from QNX with `echo start > /dev/ballast/commission`. The same run is the demo autopilot.

Commissioning certificate, measured on QNX 8.0 (example limits): **PASS** on two consecutive runs. C1 oscillation 0.6 MW, ≤ 5 (off: 27.2, −98%) · C2 0 of 5 racks lost on a 0.7 pu / 300 ms sag (off: 5 of 5) · C3 ramp rate P99 103 MW/s (peak 129), ≤ 150 (off: P99 823, peak 854) · C4 0 of 687,408 samples lost, COMTRADE records written · C5 control loop isolated from gateway stress: on-time ticks unchanged (33.8% under stress vs 29.0% baseline on a host saturated by other apps; 92–95% on a quiet host) · C6 gateway priority escalation refused.

Measured by Ballast's own software on QNX 8.0 (x86_64, QEMU with KVM):

| Scenario | Ballast off (bypass) | Ballast on |
|---|---|---|
| Forced oscillation at 0.80 Hz | 27.2 MW | 0.6 MW |
| Voltage sag 0.7 pu for 300 ms | 5 of 5 racks drop to backup | 0 of 5 |
| Recorder | hundreds of thousands of samples, 0 lost | |
| Control loop (1 kHz) | 92-95% of ticks within their period; 99.9% of wake-ups within 1 ms, none beyond 5 ms; 4.0 us mean execution per tick | |

These timings were taken under nested virtualization (Windows, WSL2, KVM, QNX). We have not tested real hardware.

**Demo hardware:** a laptop running QNX in QEMU; five phones as GPU racks running real WebGPU compute in lockstep; a TV as the control-room wall; an iPad as the operator console (mode, sag injection, stress, COMTRADE viewer); optionally a real NVIDIA GPU streaming measured watts (`tools/gpu_bridge.py`).

## How we built it

Five QNX processes share one POSIX shared-memory object (`/ballast`):

- `ballast-plant` (FIFO 40, CPU0): grid and facility model.
- `ballast-rec` (FIFO 50, CPU1): recorder; the capture thread never does I/O.
- `ballast-ctl` (FIFO 30, CPU2): 1 kHz damping and ride-through; the spectrum runs in a separate FIFO 15 thread.
- `ballast-ops` (SCHED_SPORADIC, 25 ms per 100 ms): HTTP/WebSocket gateway and fleet step clock.
- `ballast-dev`: resource manager exposing `/dev/ballast/{status,events,racks,mode}`.

Phones connect over WebSocket (`/ws/rack`), receive step commands, and do real compute; their busy and idle timing feeds the facility model. Rack power magnitudes are modeled from that state. The wire protocol is documented in `docs/PROTOCOL.md`. We also build the code natively on Linux for development and CI, with unit tests for the DSP, COMTRADE writer and network layer, and an end-to-end scenario (`tests/e2e/scenario.py`).

## Evidence of QNX use

| QNX technology | File / function |
|---|---|
| Resource manager (`dispatch_*`, `resmgr_attach`, `iofunc_*`); `echo ACTIVE > /dev/ballast/mode` | `target/dev/dev.c` |
| `SCHED_FIFO` and `ThreadCtl(_NTO_TCTL_RUNMASK)` per process | `target/common/rt.c` `bl_rt_fifo()` |
| `SCHED_SPORADIC` budget (25 ms per 100 ms) on the gateway | `target/common/rt.c` `bl_rt_sporadic()`, `target/ops/ops.c` |
| Per-thread CPU-time clocks (control execution, average and worst case) | `target/ctl/ctl.c` |
| Priority-inheriting mutex between capture and writer threads | `target/rec/rec.c` |
| Absolute-time `clock_nanosleep` loops at 1 kHz and 4.8 kHz | `target/common/shm.c` |
| `procmgr_timer_tolerance` high-resolution timers; periodic tick (optional timer, `SIGEV_PULSE`, `MsgReceivePulse` with `BALLAST_TICK=pulse`) | `target/common/rt.c` `bl_rt_hires_timers()`, `bl_tick_start()`, `bl_tick_wait()` |
| `procmgr_ability()`: gateway drops and locks priority > 63, spawn, fork; escalation attempt refused | `target/common/rt.c` `bl_rt_drop_privilege()`, `target/ops/ops.c` |
| Native message passing with priority inheritance: operator commands `MsgSend()` to `name_attach("ballast-ctl")`, handled at the sender's priority | `target/ctl/ctl.c` `cmd_thread()`, `target/common/ctlmsg.c` |
| `_PULSE_CODE_DISCONNECT`: the controller learns instantly when the gateway dies | `target/ctl/ctl.c` |
| SLM supervision with `<SLM:repair>restart</SLM:repair>` per process | `host/build_image.sh` (`slm.custom`) |
| IEEE C37.118.2-2011 synchrophasor server, port 4712 | `target/pmu/pmu.c` |
| Bootable image via `mkqnximage` with `startup-x86 -f` | `host/build_image.sh` |

QNX OS 8.0 does not provide the adaptive partitioning scheduler (APS), and QNX's documentation says so. We do not claim it. Isolation comes from FIFO priorities, CPU runmasks, sporadic-server budgets and thread CPU clocks.

## Challenges we ran into

- **No APS on 8.0.** Our first design assumed partition budgets. We replaced it with per-process runmasks and FIFO priorities for the critical paths and a sporadic budget for the best-effort gateway, then built a stress mode that floods the gateway to show the isolation.
- **`ClockPeriod()` is unsupported on 8.0.** The tick stays at 1 ms, so we moved to `procmgr_timer_tolerance` high-resolution timers, with an optional timer-to-pulse tick.
- **The guest clock ran about 8x fast under nested KVM.** Timekeeping was wrong until we passed `startup-x86 -f` with the host TSC frequency in a patched `mkqnximage` copy.
- **Boot waited on `/dev/hd0`.** The stock image script gave up before the disk appeared; we lengthened the wait to 60 s.
- **A makefile header-dependency bug corrupted the shared-memory layout.** Changing `ballast.h` did not rebuild every process, so processes disagreed on struct offsets and read garbage. Fixing the dependencies cured it, and it is why the protocol file says to change contracts together.
- **Honest timing under nested virtualization.** Early numbers were noisy, and we chose to publish what we measured (92-95% of ticks within their period, not 100%) and to say where it ran, rather than quote a clean figure.

## Accomplishments we are proud of

- Oscillation reduced from 27.2 MW to 0.6 MW, and 0 of 5 racks dropped on a sag that drops 5 of 5 without Ballast, with 0 of 799,662 samples lost, all measured on QNX 8.0.
- A recorder that accounted for hundreds of thousands of samples with none lost, writing standard COMTRADE files that open in the operator console.
- Real compute, not a slideshow: five phones doing WebGPU work in lockstep generate the load rhythm.
- Automated grid-interface commissioning on QNX: six criteria, a certificate, and evidence files, startable with one tap or one `echo` into a resource manager.
- Ramp rate cut from a 99th percentile of about 823 MW/s to 78 MW/s, a load roughly 10x gentler on the grid.
- A complete operator product, not just a controller: wall, console, event files, protocol documentation, tests and CI.

## What we learned

- On QNX, isolation is something you assemble and then demonstrate. Runmasks, FIFO priorities and a sporadic budget gave a flood-the-gateway demo that is easy to verify.
- Timing claims need a stated environment. Nested virtualization changed what we could say, and the counters (ticks on time, samples lost) turned out to be more useful than any single latency number.
- Resource managers are an excellent operator interface: `cat /dev/ballast/status` replaced a surprising amount of tooling.

## What's next

- Run on real x86 or Arm hardware and report the same counters there.
- Replace modeled rack power with measured power from real GPUs end to end (the `gpu_bridge.py` path).
- Message-passing between processes in place of part of the shared-memory mailbox, and a QNX security policy (secpol) limiting which process types may write rack commands; today this is enforced with root-only resource-manager permissions and procmgr_ability().
- Commissioning-test reports from COMTRADE records.

## Build and run

QNX SDP 8.0 (QNX Everywhere, non-commercial); target x86_64 QEMU with KVM via `mkqnximage`; toolchain `qcc` (`gcc_ntox86_64`).

```bash
source ~/qnx800/qnxsdp-env.sh
make qnx                          # build/qnx-x86_64/ballast-{plant,rec,ctl,ops,dev}
bash host/build_image.sh run      # image + boot in QEMU
make && make test                 # host build and tests (Linux)
python3 tests/e2e/scenario.py     # four-phase scenario
python3 tests/e2e/commission.py   # automated commissioning, prints the certificate
```

Fastest path: double-click `host\demo.cmd` (Windows + WSL2). It builds, boots and prints the device URLs.

Open `http://<host>:8080/wall.html` (TV), `/console.html` (iPad) and `/rack.html` (each phone).

## Honesty

The grid is simulated and rack power is modeled; rack timing is real compute. Ballast is a prototype controller, not a certified protective device. We publish no benchmarks of QNX itself and no comparison with other operating systems; every figure describes Ballast's own software.

