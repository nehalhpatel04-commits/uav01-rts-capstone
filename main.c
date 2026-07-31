/*
 * ============================================================================
 *  UAV-01 Telemetry Pipeline  -  Real-Time Systems Final Capstone
 *  EEL 4775 - Summer '26   |   built on the App 5 dual-core IPC scaffold
 * ----------------------------------------------------------------------------
 *  A dual-core telemetry pipeline for UAV-01:
 *
 *    CORE 1 (real-time plane)
 *      sensor_sampler   -> produces telemetry frames at 20 Hz            [QUEUE producer]
 *      telem_processor  -> consumes + processes frames                   [QUEUE consumer]
 *      flight_coord     -> waits for produced+processed rendezvous       [EVENT GROUP]
 *                          then signals the downlink                     [TASK NOTIFICATION]
 *      downlink_resp    -> commits/downlinks a frame on notify           [TASK NOTIFICATION]
 *                          (also woken by the pilot-mark button ISR)
 *    CORE 0 (observability plane)
 *      groundstation    -> prints queue depth, event bits, drops, WCETs,
 *                          wake-latency, heartbeats once a second
 *
 *  Three IPC primitives, each with a defended role (see README):
 *    Queue             fixed FIFO of telemetry frames, sampler -> processor
 *    Event group       N-way rendezvous: fire only when BOTH bits are set
 *    Task notification fast 1-to-1 wake: coord -> downlink, and ISR -> downlink
 *
 *  CAPSTONE ADDITIONS (this file, on top of the provided scaffold):
 *    - GRACEFUL DEGRADATION: drop-oldest back-pressure when the queue is full,
 *      so the real-time producer is never blocked. Dropped frames are counted.
 *    - FAULT INJECTION (INDUCE_OVERLOAD): inflates the processor's per-frame
 *      service time so the queue saturates on demand -> shows degradation
 *      working, no crash.
 *    - TIMING: per-task WCET + notification-vs-semaphore wake latency, printed
 *      in the ground-station block. These are your task-table / analysis numbers.
 *
 *  Wokwi notes:
 *    - Output uses printf (this environment suppresses ESP_LOGI / INFO logs).
 *    - Tasks are created downlink-first, so the notification target handle is
 *      valid before the coordinator or the button ISR ever signals it.
 *    - The overload fault uses a blocking delay (not a busy-spin) so the idle
 *      task still runs and the task watchdog is never starved.
 *
 * ----------------------------------------------------------------------------
 *  Scaffold Code - AI usage (provided by course):
 *    USE_WEBSERVER switch, serial/web monitor, per-task heartbeats, event-group
 *    + notification plumbing, button ISR, task commenting.
 *  Capstone Code - AI usage (added, reviewed/edited by author):
 *    producer/consumer bodies, UAV-01 theme rename, telem_frame_t + queue size,
 *    drop-oldest degradation, INDUCE_OVERLOAD fault path, WCET + latency
 *    instrumentation, printf output, enriched ground-station block.
 *  All measured numbers in the write-up come from the author's own Wokwi runs.
 * ============================================================================
 */

#ifndef USE_WEBSERVER
#define USE_WEBSERVER 0        /* 0 = serial monitor (Wokwi, default), 1 = web */
#endif

/* FAULT INJECTION: flip to 1, rebuild, and re-run for the video's failure demo. */
#ifndef INDUCE_OVERLOAD
#define INDUCE_OVERLOAD 0      /* 1 = slow the processor to saturate the queue  */
#endif

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_attr.h"

#if USE_WEBSERVER
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "esp_http_server.h"
#endif

#define BUTTON_GPIO GPIO_NUM_18

static const char *TAG = "uav01";

/* ---------------------------- tuning ---------------------------- */
#define PRODUCER_PERIOD_MS  50       /* 20 Hz sensor sampler                     */
#define QUEUE_DEPTH         16       /* see README: 20 Hz * ~0.8 s stall = 16    */
#define OVERLOAD_PROC_MS    90       /* fault: 90 ms/frame -> can't keep 20 Hz   */

/* ---------- themed telemetry frame (the queue item) ---------- */
typedef struct {
    uint32_t seq;             /* frame sequence number                          */
    uint32_t timestamp_ms;    /* sample time                                    */
    int16_t  attitude_mdeg;   /* pitch, millidegrees (integer -> Wokwi-friendly)*/
    int16_t  rate_mdps;       /* angular rate, milli-deg/s                       */
} telem_frame_t;

/* ---------- IPC objects (created in app_main, used everywhere) ---------- */
static QueueHandle_t      telem_q;       /* depth QUEUE_DEPTH, item telem_frame_t */
static EventGroupHandle_t evt_group;
static TaskHandle_t       downlink_handle;
static SemaphoreHandle_t  sig_sem;       /* binary: for the latency comparison    */

/* Event-group bit definitions */
#define EV_BIT_DATA_PRODUCED  (1 << 0)
#define EV_BIT_DATA_PROCESSED (1 << 1)

/* Per-task heartbeats — proof of life for the monitor. */
static volatile uint32_t hb_prod, hb_cons, hb_coord, hb_resp;

/* ---------- capstone metrics (telemetry evidence) ---------- */
static volatile uint32_t frames_dropped;      /* graceful-degradation counter    */
static volatile uint32_t frames_processed;
static volatile int64_t  prod_wcet_us;        /* worst sampler loop work          */
static volatile int64_t  cons_wcet_us;        /* worst per-frame service time      */
static volatile int64_t  coord_wcet_us;       /* worst coordinator work           */
static volatile int64_t  notify_send_ts_us;   /* stamped just before a notify     */
static volatile int64_t  sem_send_ts_us;      /* stamped just before a sem give   */
static volatile int64_t  notif_latency_max_us;/* notify send -> downlink wake     */
static volatile int64_t  sem_latency_max_us;  /* sem give   -> taker wake         */
static volatile bool     g_pilot_mark;        /* set by button ISR                */

/* ---------- Sensor sampler (Core 1) — QUEUE producer ----------
 * Builds a themed telemetry frame and pushes it. Back-pressure = DROP-OLDEST:
 * if the queue is full we discard the stalest frame and keep the freshest,
 * so the real-time sampler never blocks. Dropped frames are counted.
 */
static void sensor_sampler_task(void *arg)
{
    uint32_t seq = 0;
    for (;;) {
        int64_t t0 = esp_timer_get_time();

        telem_frame_t f = {
            .seq           = seq,
            .timestamp_ms  = (uint32_t)(esp_timer_get_time() / 1000),
            .attitude_mdeg = (int16_t)(((seq % 360) * 100) - 18000), /* sawtooth  */
            .rate_mdps     = (int16_t)(((seq % 60) * 50) - 1500),
        };
        seq++;

        /* ---- GRACEFUL DEGRADATION: drop-oldest, never block the sampler ---- */
        if (xQueueSend(telem_q, &f, 0) != pdTRUE) {
            telem_frame_t stale;
            if (xQueueReceive(telem_q, &stale, 0) == pdTRUE) {
                frames_dropped++;
            }
            xQueueSend(telem_q, &f, 0);   /* room now exists for the fresh frame  */
        }

        xEventGroupSetBits(evt_group, EV_BIT_DATA_PRODUCED);

        int64_t c = esp_timer_get_time() - t0;
        if (c > prod_wcet_us) prod_wcet_us = c;
        hb_prod++;
        vTaskDelay(pdMS_TO_TICKS(PRODUCER_PERIOD_MS));
    }
}

/* ---------- Telemetry processor (Core 1) — QUEUE consumer ----------
 * Blocks on the queue, does bounded processing, sets the processed bit.
 * Under INDUCE_OVERLOAD its per-frame service time is inflated past the 50 ms
 * period (via a blocking delay, so the idle task still runs), the queue backs
 * up, and the sampler's drop-oldest policy kicks in. That is the degradation.
 */
static void telem_processor_task(void *arg)
{
    telem_frame_t f;
    int32_t attitude_filt = 0;   /* simple integer low-pass state                */
    for (;;) {
        if (xQueueReceive(telem_q, &f, pdMS_TO_TICKS(100)) == pdTRUE) {
            int64_t t0 = esp_timer_get_time();

            /* themed processing: cheap integer filter + range check */
            attitude_filt += (f.attitude_mdeg - attitude_filt) / 4;
            bool out_of_range = (attitude_filt > 12000 || attitude_filt < -12000);
            (void)out_of_range;

#if INDUCE_OVERLOAD
            vTaskDelay(pdMS_TO_TICKS(OVERLOAD_PROC_MS));  /* FAULT: slow service   */
#endif
            int64_t c = esp_timer_get_time() - t0;        /* per-frame service time */
            if (c > cons_wcet_us) cons_wcet_us = c;

            frames_processed++;
            xEventGroupSetBits(evt_group, EV_BIT_DATA_PROCESSED);
        }
        hb_cons++;
    }
}

/* ---------- Flight coordinator (Core 1) — EVENT GROUP + NOTIFICATION ----------
 * Waits for BOTH bits (produced AND processed), then wakes the downlink via a
 * direct task notification. Also fires a binary semaphore so we can measure
 * notification latency vs semaphore latency under identical conditions.
 */
static void flight_coordinator_task(void *arg)
{
    const EventBits_t wait_mask = EV_BIT_DATA_PRODUCED | EV_BIT_DATA_PROCESSED;
    for (;;) {
        EventBits_t got = xEventGroupWaitBits(evt_group, wait_mask,
                                              pdTRUE,   /* clear on exit */
                                              pdTRUE,   /* wait for ALL  */
                                              portMAX_DELAY);
        if ((got & wait_mask) == wait_mask) {
            int64_t t0 = esp_timer_get_time();

            /* signal path A: direct task notification (measured by downlink) */
            notify_send_ts_us = esp_timer_get_time();
            xTaskNotifyGive(downlink_handle);

            /* signal path B: binary semaphore (measured by sem_latency_task) */
            sem_send_ts_us = esp_timer_get_time();
            xSemaphoreGive(sig_sem);

            int64_t c = esp_timer_get_time() - t0;
            if (c > coord_wcet_us) coord_wcet_us = c;
            hb_coord++;
        }
    }
}

/* ---------- Downlink responder (Core 1) — NOTIFICATION target ----------
 * Wakes on notification from the coordinator OR the pilot-mark button ISR.
 * Measures the notification wake latency (send stamp -> here). Routine logs
 * are throttled to ~1/sec so they don't bury the ground-station block; a
 * button-driven pilot mark always prints.
 */
static void downlink_responder_task(void *arg)
{
    int64_t last_log_us = 0;
    for (;;) {
        uint32_t n = ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (n == 0) continue;

        int64_t now = esp_timer_get_time();
        int64_t lat = now - notify_send_ts_us;
        if (lat > notif_latency_max_us) notif_latency_max_us = lat;
        hb_resp++;

        if (g_pilot_mark) {                          /* button path: always show  */
            g_pilot_mark = false;
            printf("[downlink] PILOT MARK (manual) committed\n");
        } else if (now - last_log_us > 1000000) {    /* routine: at most 1/sec    */
            last_log_us = now;
            printf("[downlink] frame committed / downlinked (total=%lu)\n",
                   (unsigned long)hb_resp);
        }
    }
}

/* ---------- Latency comparison task (Core 1) ----------
 * Only job: take the coordinator's binary semaphore and record wake latency,
 * so the README can compare NOTIFICATION vs BINARY SEMAPHORE with real numbers.
 */
static void sem_latency_task(void *arg)
{
    for (;;) {
        xSemaphoreTake(sig_sem, portMAX_DELAY);
        int64_t lat = esp_timer_get_time() - sem_send_ts_us;
        if (lat > sem_latency_max_us) sem_latency_max_us = lat;
    }
}

/* ---------- Pilot-mark button ISR — notify downlink directly ---------- */
static volatile int64_t last_edge_us;
static void IRAM_ATTR button_isr(void *arg)
{
    int64_t now = esp_timer_get_time();
    if (now - last_edge_us < 200) return;   /* debounce                          */
    last_edge_us = now;

    g_pilot_mark = true;                    /* mark this wake as pilot-driven     */
    notify_send_ts_us = now;                /* stamp so ISR wake latency is valid */
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(downlink_handle, &woken);
    portYIELD_FROM_ISR(woken);
}

#if USE_WEBSERVER
/* ---------- Web monitor (Core 0) [USE_WEBSERVER = 1] ----------
 * Optional deliverable: port App 1's HTTP server here and render the same
 * fields (queue depth, event bits, heartbeats, drops, WCETs) over HTTP.
 */
static void webmonitor_task(void *arg)
{
    printf("[webmon] stub - port App 1's HTTP server here (USE_WEBSERVER=1)\n");
    for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
}
#else
/* ---------- Ground-station monitor (Core 0) [USE_WEBSERVER = 0] ----------
 * Prints one clean evidence block per second (printf so Wokwi shows it).
 * Copy these numbers into the task table, hazard analysis, and analysis.
 */
static void groundstation_monitor_task(void *arg)
{
    for (;;) {
        UBaseType_t depth = uxQueueMessagesWaiting(telem_q);
        EventBits_t bits  = xEventGroupGetBits(evt_group);

        printf("\n---- UAV-01 GROUND STATION  (overload=%d) ----\n", INDUCE_OVERLOAD);
        printf(" PIPE   q_depth=%u/%d  evt=0x%02x  produced=%lu processed=%lu dropped=%lu\n",
               (unsigned)depth, QUEUE_DEPTH, (unsigned)bits,
               (unsigned long)hb_prod, (unsigned long)frames_processed,
               (unsigned long)frames_dropped);
        printf(" WCET   sampler=%lld us  processor=%lld us  coord=%lld us\n",
               (long long)prod_wcet_us, (long long)cons_wcet_us, (long long)coord_wcet_us);
        printf(" WAKE   notification=%lld us   binary_sem=%lld us\n",
               (long long)notif_latency_max_us, (long long)sem_latency_max_us);
        printf(" HB     coord=%lu  downlink=%lu\n",
               (unsigned long)hb_coord, (unsigned long)hb_resp);
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
#endif /* USE_WEBSERVER */

/* ---------------------------- app_main ---------------------------- */
void app_main(void)
{
    esp_log_level_set(TAG, ESP_LOG_INFO);     /* (output goes via printf below)   */

    printf("\n==== UAV-01 Telemetry Pipeline starting ====\n");
    printf("Monitor: %s  |  INDUCE_OVERLOAD=%d\n",
           USE_WEBSERVER ? "WEB" : "SERIAL", INDUCE_OVERLOAD);

    telem_q   = xQueueCreate(QUEUE_DEPTH, sizeof(telem_frame_t));
    evt_group = xEventGroupCreate();
    sig_sem   = xSemaphoreCreateBinary();

    /* avoid a bogus first-latency sample */
    notify_send_ts_us = esp_timer_get_time();
    sem_send_ts_us    = esp_timer_get_time();

    /* Core 1 — real-time plane. 4096-byte stacks.
     * ORDER MATTERS: create the downlink target FIRST so downlink_handle is
     * valid before the coordinator or the button ISR ever notifies it. */
    xTaskCreatePinnedToCore(downlink_responder_task, "downlink", 4096, NULL, 12, &downlink_handle, APP_CPU_NUM);
    xTaskCreatePinnedToCore(sem_latency_task,        "semlat",   4096, NULL, 11, NULL,             APP_CPU_NUM);
    xTaskCreatePinnedToCore(sensor_sampler_task,     "sampler",  4096, NULL,  8, NULL,             APP_CPU_NUM);
    xTaskCreatePinnedToCore(telem_processor_task,    "proc",     4096, NULL,  8, NULL,             APP_CPU_NUM);
    xTaskCreatePinnedToCore(flight_coordinator_task, "coord",    4096, NULL,  9, NULL,             APP_CPU_NUM);

    /* Core 0 — observability plane */
#if USE_WEBSERVER
    xTaskCreatePinnedToCore(webmonitor_task,             "webmon",  4096, NULL, 4, NULL, PRO_CPU_NUM);
#else
    xTaskCreatePinnedToCore(groundstation_monitor_task, "gnd",     4096, NULL, 4, NULL, PRO_CPU_NUM);
#endif

    /* Pilot-mark button ISR */
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE, .intr_type = GPIO_INTR_NEGEDGE,
    };
    gpio_config(&cfg);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(BUTTON_GPIO, button_isr, NULL);
}
