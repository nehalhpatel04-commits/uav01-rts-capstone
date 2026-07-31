# UAV-01 Demo Video — Script

**Total: aim for ~3:30. Max 4–5 min.** Read the **SAY** parts out loud. The **SHOW** parts are just what's on your screen — don't read those.

---

## 1. Intro — max 0:30
**SHOW:** your portfolio site homepage, or the Wokwi project.

**SAY:**
> Hey, so this is my final project for real-time systems. It's called UAV-01. Basically it's a drone telemetry system — it grabs flight data, processes it, and sends it out. And it's built to show off the real-time stuff and how it handles getting overloaded without crashing. It runs FreeRTOS on an ESP32, and I'm running it in a simulator called Wokwi. It's all one program.

---

## 2. Live demo — max 1:00
**SHOW:** the Wokwi serial monitor, running with `INDUCE_OVERLOAD = 0`.

**SAY:**
> Okay so here it is running. There's two cores. Core 1 does all the real-time work. One task makes a data frame 20 times a second and puts it in a queue. Another task pulls those frames out and processes them. Then a coordinator waits for both of those to finish, and when they do, it tells the downlink task to send the frame off.
>
> Core 0 is my ground station. It just prints what's going on once a second — how full the queue is, how many frames got dropped, the timing, and heartbeats so I know every task is alive. Right now the queue's at zero and nothing's dropped, so everything's keeping up fine.
>
> Oh, and if I press this button, that's a manual mark from the pilot — it goes straight through an interrupt to the downlink. There it is.

---

## 3. Diagram + timing — max 1:00
**SHOW:** the architecture diagram, then scroll to the task table (on your site).

**SAY:**
> So here's the diagram of how it all connects. I used three different tools to pass data between tasks, and I picked each one for a reason. The queue is the buffer between the sampler and the processor. The event group is what waits for both things to be done before moving on. And the task notification is the fast way the coordinator wakes up the downlink.
>
> And these are my timing numbers — I got them all from my own runs. The sampler takes like 35 microseconds, the processor 6, the coordinator about 1.4 milliseconds. When you add up how busy the core is, it's around 3 percent, which is super low, so it's totally fine with a ton of room to spare. Also the notification was faster than the semaphore — 37 versus 42 microseconds — which is why I used it for the important path.

---

## 4. The fault (best part) — max 1:00
**SHOW:** change `INDUCE_OVERLOAD` to `1`, rerun, and point at `q_depth` and `dropped` climbing.

**SAY:**
> Now here's the fun part. I flip one switch that makes the processor way too slow — like 90 milliseconds per frame, which is way over its deadline. Watch what happens.
>
> The queue fills up — see it climbing — and then it maxes out at 16 out of 16. And dropped starts going up: 2, 11, 20, and it just keeps counting.
>
> But the whole point is it doesn't crash. Instead of freezing or running out of memory, it just throws away the oldest frame and keeps the newest one, because the newest data is what actually matters. That's the graceful degradation. And look — the heartbeats are still going the whole time, so the system's still alive. It slows down on purpose instead of dying.

---

## 5. What's next — max 0:30
**SHOW:** your site or the GitHub repo.

**SAY:**
> So yeah, what's next. There's a web version I started where you could see all this in a browser instead of the terminal. And if this was a real product, I'd add a backup sensor and make it restart itself if a task dies. But the main stuff is all here — real-time data, timing I actually measured, and it survives when things go wrong. Thanks for watching.

---

### Recording tips
- Record the two Wokwi runs (nominal, then overload) **first**, then talk over the footage. Way easier than doing it live.
- **Zoom the serial monitor font up** so the numbers are readable on camera. The dropped-frames climbing is your best moment — make sure people can see it.
- Do one part at a time and stitch them together. You don't have to nail all 3:30 in one take.
