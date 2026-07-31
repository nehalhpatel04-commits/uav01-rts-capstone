# Final Reflection — UAV-01 Telemetry Pipeline

## What I'd do differently

I'd wire in the timing measurement from the start. I built the pipeline first and bolted on the WCET and latency instrumentation later, which meant re-running everything a bunch of times once I actually needed numbers. If I'd planned for the measurement up front, the ground-station block would've been right the first time.

I'd also clean up how I measure the coordinator. Right now its worst-case number is inflated because the higher-priority downlink task preempts it *inside* my timing window, so I'm partly measuring a context switch instead of pure coordinator work. It's honest, but it's not the cleanest number. Next time I'd close the timing window before the handoff.

And I'd probably just finish the web monitor instead of leaving it a stub. The serial ground station works great, but a browser dashboard would've made the demo look more like a real product.

## What was harder than expected

Honestly, the platform fought me more than the RTOS did.

First, my logs just didn't show up. I had the whole thing running and the serial monitor was blank. Nothing was wrong with my code — this Wokwi setup strips INFO-level logs, so every `ESP_LOGI` was silently dropped. I switched everything to `printf` and it all appeared. That one cost me way more time than it should have.

Then the startup crash. My coordinator tried to signal the downlink task before I'd actually created it, so the whole thing crashed instantly in a boot loop and never even printed the banner. Turns out the *order* you create tasks in matters — the notification target has to exist before anything pokes it. Creating the downlink task first fixed it.

Then the watchdog. My first overload demo made the processor busy-spin for 90 milliseconds a frame, and it hogged the core so hard the idle task never got to run, so the watchdog killed it. I learned that "slow" needs to mean *blocked*, not *spinning* — if you spin, you starve everything else on the core, including the stuff that keeps the system alive.

None of those were the "hard RTOS concept" I expected to struggle with. They were all the gap between code that looks correct and code that actually survives on the hardware.

## The most valuable thing I learned

Graceful degradation is a design decision you make on purpose — it doesn't just happen.

The boring part of a real-time system is when everything's fine and the queue is empty. The interesting part is what it does when it *can't* keep up. I had to actually choose: block the producer? Grow the queue forever? Crash? I chose to drop the oldest frame and keep the newest, so the freshest telemetry always wins and the system keeps flying. That one choice is the difference between a demo that falls over under load and one that survives it.

That's the thing I'll carry into the next project and talk about in an interview. Don't just build the happy path. Build the failure behavior, and be able to explain why you built it that way.
