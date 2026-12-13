# Ballast host tools

Stdlib-only Python 3 tools that run on a laptop (no QNX needed). GPU compute needs PyTorch; nothing else is a pip dependency for networking.

## gpu_bridge.py: a real GPU as one Ballast rack

Joins `ws://HOST:PORT/ws/rack` like a phone, so the facility oscillation includes **real measured watts**.

```
python3 tools/gpu_bridge.py --host 192.168.1.20 --port 8080 --trace run.csv --duration 120
python3 tools/gpu_bridge.py --host 127.0.0.1 --replay tools/traces/sample_training.csv   # no GPU
```

| Flag | Meaning |
|---|---|
| `--host`, `--port` | ballast-ops (default 127.0.0.1:8080) |
| `--trace FILE` | write CSV `time_s,watts,busy,filler` (20 ms samples) |
| `--replay FILE` | replay a recorded trace (looped) through the same protocol; no GPU, torch or NVML needed |
| `--duration S` | stop after S seconds (0 = until Ctrl-C) |
| `--gpu N` | GPU index |

Behaviour:
- Real mode needs PyTorch with CUDA (otherwise it exits with a clear message and code 2). `step` runs an MLP forward+backward loop (fp16 autocast, falls back to big matmuls) for `work_ms`, after `start_in_ms + cmd.offset_ms`. During idle it runs the same compute at duty cycle `filler` (100 ms windows): the real power floor.
- Power: `pynvml` (`pip install nvidia-ml-py`) `nvmlDeviceGetPowerUsage` every 20 ms; falls back to `nvidia-smi ... power.draw -lms 50`. Sent at about 20 Hz as the mean of the samples since the last message.
- Prints one status line per second: watts, busy, filler, step, state, power messages sent.

Messages sent (client to server):
```json
{"t":"hello","name":"NVIDIA GeForce RTX 4060 Laptop GPU","src":"gpu","rated_w":115.0,"idle_w":8.3}
{"t":"busy","n":124,"on":true,"cts":1733800000123.4}
{"t":"busy","n":124,"on":false,"cts":1733800000831.0}
{"t":"power","w":287.4,"cts":1733800000150.2}
{"t":"pong","sts":12345.6,"cts":1733800000000.0}
```
`idle_w` is measured for 0.5 s before connecting. In replay mode rated/idle come from the trace (98th / 3rd percentile). In replay mode the watts follow the file, while busy/filler messages still follow the server's steps.

Traces: `tools/traces/rtx3050_laptop_2026-12-10.csv` is a 16-minute run on an NVIDIA RTX 3050 Laptop GPU following Ballast's step commands (NVML-measured watts). `tools/traces/sample_training.csv` is a compact 60 s reference profile (about 300 W busy, 60 W idle, 1.25 s step with 0.75 s compute) used by the tests.

## event_analyst.py: COMTRADE to event report

Reads an IEEE C37.111-2013 ASCII record (`.cfg`+`.dat`, channels VA,VB,VC,IA,IB,IC,P,F + TRIG,RT_ACTIVE) and writes `EVxxxx.report.md` next to it (and prints it).

```
python3 tools/event_analyst.py EV0003 --dir /tmp/ballast/events
python3 tools/event_analyst.py /tmp/ballast/events/EV0003.cfg
python3 tools/event_analyst.py --all --dir /tmp/ballast/events     # every event in index.json (or every .cfg)
```

Computed: pre-fault and minimum voltage (mean of three one-cycle RMS values, pu on 230 kV LL), sag depth and time below 0.9 pu, frequency excursion, grid draw before/after and load lost, RT_ACTIVE, dominant oscillation of P (Hann-windowed DFT, 0.1-5 Hz).

Classification rules (first match wins):
1. Voltage < 0.90 pu for at least 8 ms: **sag with load loss** if end-of-record draw is down by more than max(5 MW, 10 %), else **sag ridden through**.
2. |frequency deviation| >= 0.05 Hz: **frequency event**.
3. Dominant P oscillation >= max(3 MW, 4 % of mean): **forced oscillation**.
4. Otherwise: no significant disturbance.

The report has a headline, timeline, measurements table, interpretation, "what Ballast did", recommended follow-up and the data source. With a 2.5 s record the oscillation frequency resolution is only about 0.4 Hz; the report says so.

Optional: if `ANTHROPIC_API_KEY` is set, a narrative from model `claude-sonnet-5-5` is appended under a labelled section. Only the computed measurements are sent, never the raw files; any error skips it silently. The rule-based report is complete without it.

## Tests

```
bash tests/tools/run.sh
```
Covers the analyst on generated records (0.7 pu / 300 ms sag, load loss, oscillation, frequency), the bridge protocol (against a small WebSocket server and against the real Ballast backend in `--replay` mode) and the NVML power-source selection.
