# UAV-01 Telemetry Pipeline — Real-Time Systems Final Capstone

Dual-core FreeRTOS telemetry pipeline on the ESP32-S3, simulated in Wokwi. Built for EEL 4775 (Summer '26). This is my App 5 IPC pipeline, finished, themed, and hardened with a graceful-degradation path and a fault-injection demo.

## One sentence

A dual-core telemetry system that samples, processes, and downlinks UAV flight data, built to show real-time IPC and graceful degradation for a flight-software role.

## Demo

- **Video:** `PASTE_YOUTUBE_OR_WOKWI_LINK`
- **Live Wokwi:** `PATEL-FINAL-RTS26Summer` — https://wokwi.com/projects/471090244979722241
- Runs in Wokwi out of the box on the serial monitor. No Wi-Fi needed.

## Architecture

Two cores, two jobs.

**Core 1 is the real-time plane.** A sensor sampler builds a telemetry frame 20 times a second and pushes it into a queue. A processor pulls frames off, runs a small integer filter, and flags out-of-range attitude. A coordinator waits for *both* "produced" and "processed" to fire (event group), then pokes the downlink task (task notification) to commit the frame. A button ISR can also poke the downlink directly — that's a manual pilot mark.

**Core 0 is the observability plane.** A ground-station task prints queue depth, event bits, drop count, worst-case timing, and heartbeats once a second. That's my window into the system.

Diagram: `architecture.svg`.

## Tasks & timing (WCET evidence)

Real-time tasks are pinned to Core 1; the monitor lives on Core 0. So the schedulability sum below is Core 1 only, single-processor — which is what makes the Rate-Monotonic math valid. WCETs are the measured worst case from my own nominal Wokwi run.

| Task | Core | Period T (ms) | WCET C (µs) | U = C/T | Priority |
|------|:----:|--------------:|------------:|--------:|---------:|
| sensor_sampler | 1 | 50 | 35 | 0.0007 | 8 |
| telem_processor | 1 | 50 | 6 | 0.0001 | 8 |
| flight_coordinator | 1 | 50 | 1370 | 0.0274 | 9 |
| groundstation_monitor | 0 | 1000 | — | — (Core 0) | 4 |

**Core-1 utilization U = 0.0282.** The RM bound for 3 tasks is about 0.78, so I'm way under it — schedulable with tons of headroom. (downlink and semlat are event-driven, not periodic, so they're not in the sum; the monitor is on its own core.)

One honest note: the coordinator's number is the biggest because its timing window catches the context switch into the higher-priority downlink task (which logs on that cycle). So it's wall-clock service time through the handoff, not pure CPU time. The sampler and processor are measured *before* they signal, so those are clean.

Straight from my nominal ground-station block:

```
---- UAV-01 GROUND STATION  (overload=0) ----
 PIPE   q_depth=0/16  evt=0x00  produced=708 processed=708 dropped=0
 WCET   sampler=35 us  processor=6 us  coord=1370 us
 WAKE   notification=37 us   binary_sem=42 us
 HB     coord=708  downlink=708
```

## Hazard analysis & standard mapping

| # | Hazard | Effect | Mitigation (in my design) | Standard |
|---|--------|--------|---------------------------|----------|
| H1 | Queue overflow — sampler outruns processor | Lost frames, unbounded memory | Fixed-depth queue + drop-oldest, drops counted | DO-178C robustness |
| H2 | Processor overrun — C exceeds its 50 ms period | Telemetry goes stale | Detected via queue depth + drops → degrade | DO-178C worst-case timing analysis |
| H3 | ISR latency / missed wake | Late pilot-mark downlink | ISR does give-from-ISR only; latency measured & bounded | DO-178C interrupt handling |
| H4 | Cross-plane interference — monitor steals real-time cycles | Jitter in the 20 Hz loop | Real-time on Core 1, monitor on Core 0 | ARINC 653-style partitioning |
| H5 | Dead task — sampler or processor hangs | Silent loss of telemetry | Per-task heartbeats make a dead task visible | DO-178C health monitoring |
| H6 | Priority inversion if a shared lock were added | High-priority task blocked | No shared locks (queue + notification instead) | DO-178C / RMA scheduling |

DO-178C is a software-assurance process standard, so I'm mapping each hazard to the objective it touches (timing analysis, robustness, partitioning) rather than a runtime clause. ARINC 653 is the avionics partitioning standard — it's what the two-core split is modeled on.

## Graceful degradation

When the processor can't keep up, the queue fills. Instead of blocking the sampler (that would stall the whole real-time chain) or crashing, the sampler **drops the oldest frame and keeps the newest**. Freshest telemetry wins — a stale attitude reading is useless, a current one keeps the picture live. Every drop gets counted.

I force this with `INDUCE_OVERLOAD 1`: the processor's per-frame service time jumps to ~90 ms, way over its 50 ms period, so its utilization alone blows past 1.0. Here's my overload run doing exactly that — queue pinned at 16/16, drops climbing, but heartbeats still ticking. It degrades instead of dying:

```
---- UAV-01 GROUND STATION  (overload=1) ----
 PIPE   q_depth=16/16  evt=0x01  produced=607 processed=336 dropped=254
 WCET   sampler=47 us  processor=89790 us  coord=2060 us
 WAKE   notification=36 us   binary_sem=42 us
 HB     coord=336  downlink=336
```

`produced` (607) way ahead of `processed` (336) is the processor falling behind; `dropped=254` is the system shedding load to survive.

## Engineering analysis

**1. Queue depth + back-pressure — why depth 16, and why drop-oldest?**
Producer runs at 20 Hz, so one frame every 50 ms. Depth 16 buffers 16 × 50 ms = 800 ms of processor stall before I lose anything — enough to ride out a normal hiccup with margin. My measured nominal depth was **0** (the queue basically never backs up when the processor keeps up), which confirms 16 is way more headroom than I need day-to-day. Back-pressure is drop-oldest because I never block the real-time sampler, and for telemetry the newest sample is the valuable one. Drop-newest would throw away the freshest data, which is backwards.

**2. Event group vs N semaphores?**
I need to fire only when *both* "produced" AND "processed" have happened. One event group with a 2-bit wait-for-all + clear-on-exit does that in a single call. Two binary semaphores would mean taking both and hand-managing the reset — more code, more ways to miss or double a signal. Event group is the right tool for an N-way rendezvous. The trade-off: an event group is shared and every waiter sees the bits, so for a strict 1-to-1 handoff it's overkill — which is exactly why the coordinator→downlink step uses a task notification instead.

**3. Direct notification vs binary semaphore (measured)?**
Both wake the target task. Task notification is lighter — it lives in the task's own control block, no separate object to allocate, and it's the fastest 1-to-1 signal FreeRTOS has. My measured max wake latency: **notification = 37 µs, binary semaphore = 42 µs**. The notification won, which is what I expected, and it's the hot path (coordinator→downlink fires every cycle). The semaphore is only there as a measured baseline. The catch with notification is it's strictly one target task with one pending signal — fine here because the handoff is 1-to-1.

**4. Why pin the monitor to Core 0 instead of Core 1?**
The real-time work (sampler, processor, coordinator, downlink) gets Core 1 to itself, so its timing is clean and the WCET numbers mean something. The monitor does slow, bursty printing (and would do Wi-Fi/HTTP in web mode) — that's non-real-time, and I don't want it stealing cycles from the pipeline or inflating my measurements. Core 0 isolates the observability plane from the real-time plane. Everything on one core would let a once-a-second print jitter my 20 Hz loop.

## Build & run

- **Board:** ESP32-S3 (dual-core), ESP-IDF 5.x, FreeRTOS.
- **Sim:** Wokwi. Open the project, drop in `main.c`, run.
- **Output:** the serial monitor prints the ground-station block once a second. (Output uses `printf` — this Wokwi setup suppresses `ESP_LOGI`.)
- **Switches** (top of `main.c`):
  - `USE_WEBSERVER` — `0` serial monitor (default, runs in Wokwi), `1` web monitor (optional).
  - `INDUCE_OVERLOAD` — `0` nominal, `1` overload fault demo.
- **Optional:** press the button on GPIO 18 for a manual pilot mark → a `[downlink] PILOT MARK` line.

## Tailored for

Flight-software / avionics intern. The choices lean that way on purpose: a defensible hazard analysis, hard timing evidence, core partitioning like ARINC 653, and a graceful-degradation path that keeps the system flying through a fault instead of crashing. That's the stuff that matters when the software is on something that leaves the ground.

## Honor code

Built on the course App 5 scaffold (event-group + notification plumbing, button ISR, heartbeats, monitor). The producer/consumer logic, theme, degradation policy, fault path, and timing instrumentation are mine. AI (Claude) assisted and I reviewed and edited. All measured numbers are from my own Wokwi runs.
