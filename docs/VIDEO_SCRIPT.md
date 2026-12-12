# Ballast: video script (target 2:50, hard limit under 3:00)

**Backbone: one commissioning run.** Press **Run commissioning test** on the iPad (or `echo start > /dev/ballast/commission` on QNX). The wall captions each of the six phases itself and ends with the certificate, so the whole demo is one repeatable ~100 s take. Film it once with a camera on the TV, phones and iPad, then cut in the QNX shell shots and the voice-over.

Pace: about 150 words per minute. Record the voice-over after the footage and trim it to fit. No music, or only royalty-free music you have rights to.

## Shot list

### 1. Hook: 0:00-0:18 (VO ~43 words)
**On screen:** Close shot of the racks in a row: four phones and the Xbox One, flashing green together (phase 1 of the run is already going); the friend's GPU laptop in frame if you have that footage. Cut to the TV wall: facility power swinging, spectrum spike at 0.8 Hz. Caption: "NERC Level 3 alert, May 2026: computational loads."
**Voice-over:**
> In May, NERC issued a rare Level 3 alert about AI data centers. Thousands of GPUs training one model switch between full power and idle in lockstep. These phones and this Xbox are doing exactly that, real compute, same instant. To the grid, that is one huge oscillating load.

### 2. The problem, live (phases 1-2): 0:18-0:50 (VO ~70 words)
**On screen:** TV wall: caption banner "PHASE 1/6 · Baseline, Ballast OFF"; scoreboard OFF column filling in (oscillation 27 MW, ramp ~850 MW/s). Then "PHASE 2/6 · Grid fault, Ballast OFF": phones all turn red at once, rack tiles show BACKUP, grid draw drops ~67 to ~7 MW. Caption: "Grid is simulated."
**Voice-over:**
> Ballast starts its own commissioning test. Phase one, Ballast off: the facility swings twenty-seven megawatts at point eight hertz, eight hundred megawatts per second of ramp, right on a grid oscillation mode. Phase two: a grid fault sags the voltage for three hundred milliseconds. Every rack's power supply sees it at the same instant, and they all jump to backup together. That is the 2024 Virginia event, in miniature.

### 3. Ballast on (phases 3-4): 0:50-1:30 (VO ~80 words)
**On screen:** "PHASE 3/6 · Ballast ON": spectrum spike collapses, power trace flattens, phones desynchronize with some amber (filler), scoreboard ON column fills in. "PHASE 4/6 · Grid fault, Ballast ON": phones stay green, ride-through badge HOLD, 0 racks dropped. Then the iPad opens the COMTRADE record (waveforms, trigger line). Caption: "IEEE C37.111 COMTRADE: the fault record NERC asks for."
**Voice-over:**
> Phase three, Ballast on. It finds the oscillation, then commands the racks: a power floor so power never collapses between steps, staggered starts, and storage to absorb the rest. Twenty-seven megawatts falls to under one, and the ramp drops more than ten times. Phase four, the same fault. Ballast holds every rack on the grid through the sag: zero load lost. And its recorder has written a standard COMTRADE fault record, opened right here.

### 4. QNX under the hood (phase 5 + shell): 1:30-2:15 (VO ~105 words)
**On screen:** "PHASE 5/6 · Stress the gateway": wall shows STRESS · GATEWAY CORE, then STRESS · CONTROLLER CORE; the gateway row shows FIFO 99 refused; recorder lost = 0. Cut to terminal (large font), `ssh -p 2222 root@localhost`: `cat /dev/ballast/status` (sched lines: FIFO 100/90/80 on CPUs 1/2/0, gateway SPORADIC on CPU 3; last line: `least_priv ... DENIED by security policy`), then `slay ballast-ops`, wall reconnects within seconds, samples still rising. Captions: "QNX 8.0 x86_64, QEMU/KVM", "No APS on QNX 8.0: FIFO + runmasks + SPORADIC + procmgr_ability", "Nested virtualization; real hardware not tested."
**Voice-over:**
> Phase five floods Ballast's own web gateway, first on its own core, then on the controller's core. The controller still meets its deadlines. When the gateway tries to escalate, QNX refuses: a kernel security policy gives every Ballast process only what it needs, and the network-facing data server cannot even reach the controller. Underneath, this is QNX 8.0 on this laptop. Ballast is files: cat dev ballast status. Commands travel by QNX message passing, at the sender's priority. Kill the gateway: the controller gets a disconnect pulse that instant, SLM restarts it, and recording never stops.

### 5. Verdict and close (phase 6): 2:15-2:50 (VO ~75 words)
**On screen:** TV: full-screen certificate, "Grid-interface commissioning: PASS", six green rows (oscillation, ride-through, ramp, recording, control loop, escalation), evidence COMTRADE IDs. Optional 3 s insert: `cat /dev/ballast/commission` on QNX. End card: repo URL, "Prototype: simulated grid, example limits, not a certified device". Captions: "FERC directed mandatory standards", "Emerald AI: $150M at $1.05B, minutes layer".
**Voice-over:**
> Phase six: the verdict. Ballast commissions the facility against stated limits and issues a certificate, with the fault records as evidence. That is the commissioning process NERC asked utilities to establish. Flexing data-center load over minutes already raised one hundred fifty million dollars. The sub-second layer has no owner. It needs an operating system that guarantees when. Ballast, on QNX.

## Word budget

| Segment | Window | Seconds | VO words (approx) |
|---|---|---|---|
| 1. Hook | 0:00-0:18 | 18 | 43 |
| 2. Problem (phases 1-2) | 0:18-0:50 | 32 | 70 |
| 3. Ballast on (phases 3-4) | 0:50-1:30 | 40 | 80 |
| 4. QNX under the hood (phase 5) | 1:30-2:15 | 45 | 105 |
| 5. Verdict and close | 2:15-2:50 | 35 | 75 |
| **Total** | 2:50 | 170 | ~373 |

The commissioning run takes ~110 s in real time (25 + 12 + 30 + 12 + 24 + 5). Speed up phase 1 and phase 3 in the edit (2x) to fit the windows; the captions on the wall stay readable.

## Shooting checklist

**Before**
- [ ] Double-click `host\demo.cmd` (or `bash host/demo.sh` in WSL). It builds, boots QNX and prints the URLs. Wait for "Startup complete".
- [ ] Once, as administrator: `host\enable_lan_access.ps1` so phones, TV and iPad reach the laptop over Wi-Fi.
- [ ] TV: `http://<laptop-ip>:8080/wall.html` · iPad: `/console.html` · phones: scan the QR code on the wall (or open `/rack.html`), tap "Tap to start" on each.
- [ ] Phones: full brightness, auto-lock off, rotation locked, Do Not Disturb on. Over plain http they compute with WebGL2 (WebGPU needs https); that is expected.
- [ ] Laptop terminal: `ssh -p 2222 root@localhost`, font at least 18 pt.
- [ ] Xbox One: Edge, `http://<laptop-ip>:8080/rack.html`, "Tap to start" with the controller (if it misbehaves, add `?backend=js`). Its tile reads "Xbox One".
- [ ] GPU laptop footage (recorded separately): `nvidia-smi` watts rising and falling plus the wall's GPU tile. Without the laptop, the real run replays: `python tools/gpu_bridge.py --host <laptop-ip> --replay tools/traces/rtx3050_laptop_2026-12-10.csv` (tile name says "Replay").
- [ ] Optional 10 s insert after phase 4 or at the end: console, *Replay a real grid event* (ACTIVE): the wall banner shows the 9 Aug 2019 GB frequency and Ballast's 30 MW response. Footage: `media\wall_replay_gb2019.mp4`.
- [ ] Close Chrome, ChatGPT and other heavy apps, and keep the other projects' VMs paused: the QNX VM shares the laptop's CPU, and a saturated host starves it (with seven other VMs running, C5 failed). Rehearse one full commissioning run before the real take.

**Recording**
- [ ] One locked-off camera shot of TV + phones + iPad for the whole run; OBS screen capture of the wall in parallel (1920x1080, 30 fps) for clean inserts.
- [ ] Separate take of the terminal segment (`cat /dev/ballast/status`, `slay ballast-ops`, `cat /dev/ballast/commission`).
- [ ] Voice-over recorded separately in a quiet room.

**Content rules**
- [ ] No copyrighted music.
- [ ] No QNX benchmarks and no comparison with other operating systems; only Ballast's own measurements.
- [ ] Never claim adaptive partitioning on QNX 8.0.
- [ ] On screen: grid simulated, example limits, prototype.
- [ ] Final length under 3:00; upload public to YouTube; paste the link into Devpost.
