# Ballast: video script (target 2:50, hard limit under 3:00)

Pace: about 150 words per minute. Voice-over is recorded after the screen capture and trimmed to fit. No music, or only royalty-free music you own the rights to.

## Shot list

### 1. Hook: 0:00-0:20 (VO: 47 words)
**On screen:** Close shot of the five phones in a row, screens flashing green together. Cut to the TV wall: facility power, flat then beginning to ripple. Caption: "NERC Level 3 alert, May 2026: computational loads."
**Voice-over:**
> In May, NERC issued a Level 3 alert about AI data centers. Thousands of GPUs training one model switch between full power and idle in lockstep. Here are five phones doing exactly that, real compute, same instant. To the grid, that is one very large, oscillating load.

### 2. The problem, live: 0:20-0:55 (VO: 76 words)
**On screen:** TV wall in BYPASS: power trace swinging, spectrum peak at 0.8 Hz. iPad console: tap "Sag 0.7 pu / 300 ms". Phones all turn dark/red at once; TV shows 69 MW dropping to 9 MW. Captions: "Ballast OFF: 27 MW swing at 0.8 Hz", "5 of 5 racks to backup", "Grid is simulated."
**Voice-over:**
> This is Ballast in bypass: off. Facility power swings about twenty-seven megawatts at point eight hertz, the rhythm of the training step. The spectrum shows one sharp peak. Now a grid fault: voltage sags to point seven per unit for three hundred milliseconds. Every rack's power supply sees it at the same instant, and all five jump to backup together. Sixty-nine megawatts becomes nine. That is the July 2024 failure, in miniature, on a model grid.

### 3. Ballast on: 0:55-1:35 (VO: 77 words)
**On screen:** iPad: switch mode to ACTIVE. TV: spectrum peak shrinks, trace flattens; caption "27.2 MW to 0.6 MW". Phones desynchronize, some amber (filler). Repeat the sag: phones stay green, TV shows "ride-through held, 0 racks dropped". iPad opens the COMTRADE record: waveforms with pre- and post-trigger. Caption: "IEEE C37.111 COMTRADE: the fault record NERC asks for."
**Voice-over:**
> Now Ballast on. It finds the oscillation in the spectrum, then commands the racks: a power floor, so power never collapses between steps, staggered step starts, and energy storage to absorb what is left. The swing falls from twenty-seven megawatts to under one. Same sag again: zero of five racks drop. Ride-through holds. And the recorder writes a standard COMTRADE file, the fault record NERC asks for, with pre-trigger and post-trigger waveforms, opened here on the iPad.

### 4. QNX under the hood: 1:35-2:20 (VO: 110 words)
**On screen:** Terminal (large font), SSH into the QNX guest: `cat /dev/ballast/status`, scroll to the sched lines (FIFO 80/100/90 with cpumasks, SPORADIC 10 on CPU 3). Then `slay ballast-ops`; wait for respawn; show the recorder sample counter still rising, lost = 0. Then console: Stress ON; TV shows "priority escalation REFUSED", counters unchanged, lost = 0. Then `echo ACTIVE > /dev/ballast/mode` and show the mode flip on the TV. Captions: "QNX 8.0 x86_64 in QEMU/KVM", "Resource manager: /dev/ballast/*", "No APS on 8.0: FIFO + runmasks + SPORADIC", "Nested virtualization: 99.9% of wake-ups within 1 ms. Real hardware not tested."
**Voice-over:**
> Under the hood this is QNX 8.0, in QEMU on this laptop. Ballast is files: cat dev ballast status shows the plant, recorder and controller each at a FIFO priority, pinned to their own cores, and the gateway on a sporadic budget of twenty-five milliseconds per hundred. QNX 8.0 has no adaptive partitioning, so we use what it does have. Kill the gateway: it respawns, and recording never stops. Flood it with load: still zero samples lost. And the mode is a file: echo ACTIVE into dev ballast mode. One honest caveat: this is nested virtualization, where ninety-seven percent of one-kilohertz control ticks land on time. Real hardware is next.

### 5. Market and close: 2:20-2:50 (VO: 72 words)
**On screen:** TV wall with the full dashboard, phones in frame. End card with the repo URL and "Prototype: simulated grid, not a certified device." Captions: "NERC Level 3 alert (May 2026)", "FERC directed mandatory standards", "Emerald AI: $150M at $1.05B, minutes layer". Hold the end card for 4 s.
**Voice-over:**
> Flexing data-center load over minutes is already a funded market: Emerald AI raised one hundred fifty million dollars in August. The sub-second layer has no owner, FERC has directed mandatory standards, and NERC wants fault recording of these loads, which Ballast already produces. Ballast is a prototype. The grid is a model, and every number is Ballast's own. But the milliseconds layer needs an operating system that guarantees when. Ballast, on QNX.

## Word counts

| Segment | Time window | Seconds | VO words | Words per minute |
|---|---|---|---|---|
| 1. Hook | 0:00-0:20 | 20 | 47 | 141 |
| 2. Problem | 0:20-0:55 | 35 | 76 | 130 |
| 3. Ballast on | 0:55-1:35 | 40 | 77 | 115 |
| 4. QNX under the hood | 1:35-2:20 | 45 | 110 | 147 |
| 5. Market and close | 2:20-2:50 | 30 | 72 | 144 |
| **Total** | 2:50 | 170 | **382** | 135 |

The windows leave a little room for on-screen actions to finish between lines. If the cut runs long, drop the "Flood it" action in segment 4 first.

## Shooting checklist

**Devices and layout**
- [ ] Five phones in a row on a stand, screens at full brightness, auto-lock and rotation off, Do Not Disturb on, each running `rack.html` and labeled RACK-00 to RACK-04.
- [ ] TV on `wall.html`, iPad on `console.html`, laptop terminal SSH'd into the guest (`ssh -p 2222 root@localhost`), font at least 18 pt.
- [ ] Optional: GPU laptop running `tools/gpu_bridge.py`; film as an insert only if it is stable (decide on the day: only if the GPU laptop is available).

**Network and settings**
- [ ] All devices on one 5 GHz Wi-Fi network (or the laptop as hotspot), no VPN; test from each phone before filming.
- [ ] Boot QNX with `host/build_image.sh run`; confirm `http://localhost:8080` loads on the TV and that the guest clock is correct before recording.
- [ ] Reset to BYPASS and zero events before the first take.

**Recording**
- [ ] OBS: 1920x1080, 30 fps, one scene for TV wall + phones (camera), one for terminal, one for iPad (screen mirror or camera). Record at 1080p MP4.
- [ ] Film physical shots (phones, TV, iPad) with a camera or second phone, locked off; record the voice-over separately in a quiet room.
- [ ] Rehearse the order: bypass, sag, ACTIVE, sag, COMTRADE, terminal, kill gateway, stress, mode echo.
- [ ] Capture each segment as its own take so timing can be trimmed.

**Content rules**
- [ ] No copyrighted music; silence or music you own.
- [ ] No QNX benchmarks and no comparison to other operating systems; only Ballast's own counters.
- [ ] Never say adaptive partitioning is used on 8.0.
- [ ] State on screen that the grid is simulated and Ballast is a prototype.
- [ ] Final length under 3:00; upload public to YouTube and paste the link into Devpost.


