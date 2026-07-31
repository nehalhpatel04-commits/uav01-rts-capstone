# Contributing to UAV-01

Small project, but here's how to build on it if you want to.

## What this is
A dual-core FreeRTOS telemetry pipeline for the ESP32-S3, built for a real-time systems course. Sampler → queue → processor → event-group rendezvous → task-notification → downlink, with a ground-station monitor on the other core.

## Build & run
- Board: ESP32-S3, ESP-IDF 5.x, FreeRTOS.
- Open the project in Wokwi, drop in `main.c`, hit run.
- Watch the serial monitor — the ground-station block prints once a second.

## Two switches at the top of `main.c`
- `USE_WEBSERVER` — `0` serial monitor (default), `1` web monitor (stub, needs Wi-Fi).
- `INDUCE_OVERLOAD` — `0` nominal, `1` slows the processor to force the queue to saturate.

## Conventions (please keep these)
- **Use `printf` for output, not `ESP_LOGI`.** This Wokwi setup strips INFO logs.
- **Integer math only** in the hot path — floats are slow in the simulator.
- **4096-byte task stacks** minimum.
- **Create a notification target task before anything signals it** (see the app_main comment — this bit me once).
- **Model "slow" work with a blocking delay, not a busy-spin**, or you starve the idle task and trip the watchdog.
- Keep AI-assisted code attributed in the header, per course policy.

## Good first additions
- Finish the web monitor (`webmonitor_task`) — port an HTTP server and render the same fields.
- Add a redundant sampler + a watchdog-driven restart for a dead task.
- Clean up the coordinator's WCET measurement so it excludes the downlink handoff.

## Reporting issues
Open an issue with your serial output pasted in — the ground-station block usually shows what went wrong.
