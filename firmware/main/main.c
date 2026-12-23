// Tether Phase 1, checkpoint 03: ESP32 reads Apple notifications over BLE (ANCS).
//
// The ESP32 advertises as "Tether-A" and solicits ANCS so it can be paired from
// iOS Settings > Bluetooth. After an encrypted, bonded connection it discovers
// ANCS, subscribes to Service Changed, then Data Source, then Notification Source.
//
// Privacy: it requests ONLY the AppIdentifier attribute. It never requests or logs
// titles, subtitles or message text, never performs notification actions (calls
// are never answered or declined), and never logs device addresses. Wi-Fi is not
// started.
//
// LED: blinks once only for a fresh "added" notification whose AppIdentifier
// exactly matches CONFIG_TETHER_APP_ID. With that blank (calibration mode) the LED
// stays off and the log shows each fresh event's AppIdentifier.

#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_app_desc.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "tether";

void ble_store_config_init(void);

/* ---------- ANCS constants (Apple ANCS specification) ---------- */

// 7905F431-B5CE-4E99-A40F-4B1E122D00D0, little-endian byte order
static const ble_uuid128_t UUID_ANCS = BLE_UUID128_INIT(
    0xD0, 0x00, 0x2D, 0x12, 0x1E, 0x4B, 0x0F, 0xA4, 0x99, 0x4E, 0xCE, 0xB5, 0x31, 0xF4, 0x05, 0x79);
// 9FBF120D-6301-42D9-8C58-25E699A21DBD
static const ble_uuid128_t UUID_NS = BLE_UUID128_INIT(
    0xBD, 0x1D, 0xA2, 0x99, 0xE6, 0x25, 0x58, 0x8C, 0xD9, 0x42, 0x01, 0x63, 0x0D, 0x12, 0xBF, 0x9F);
// 69D1D8F3-45E1-49A8-9821-9BBDFDAAD9D9
static const ble_uuid128_t UUID_CP = BLE_UUID128_INIT(
    0xD9, 0xD9, 0xAA, 0xFD, 0xBD, 0x9B, 0x21, 0x98, 0xA8, 0x49, 0xE1, 0x45, 0xF3, 0xD8, 0xD1, 0x69);
// 22EAC6E9-24D6-4BB5-BE44-B36ACE7C7BFB
static const ble_uuid128_t UUID_DS = BLE_UUID128_INIT(
    0xFB, 0x7B, 0x7C, 0xCE, 0x6A, 0xB3, 0x44, 0xBE, 0xB5, 0x4B, 0xD6, 0x24, 0xE9, 0xC6, 0xEA, 0x22);

#define GATT_SVC_UUID16          0x1801
#define SERVICE_CHANGED_UUID16   0x2A05

#define EVT_ADDED     0
#define EVT_MODIFIED  1
#define EVT_REMOVED   2

#define FLAG_SILENT        (1 << 0)
#define FLAG_IMPORTANT     (1 << 1)
#define FLAG_PREEXISTING   (1 << 2)

#define CMD_GET_NOTIF_ATTRS  0
#define ATTR_APP_IDENTIFIER  0

/* ---------- Session state (all cleared on disconnect) ---------- */

typedef enum {
    STEP_IDLE,
    STEP_DISC_ANCS_SVC,
    STEP_DISC_ANCS_CHRS,
    STEP_DISC_GATT_SVC,
    STEP_DISC_GATT_CHRS,
    STEP_DISC_SC_DSC,
    STEP_SUB_SC,
    STEP_DISC_DS_DSC,
    STEP_SUB_DS,
    STEP_DISC_NS_DSC,
    STEP_SUB_NS,
    STEP_READY,
} disc_step_t;

#define MAX_CHRS 8

static struct {
    uint16_t conn;
    bool connected;
    bool encrypted;
    disc_step_t step;

    uint16_t ancs_start, ancs_end;
    uint16_t chr_def[MAX_CHRS];
    int chr_count;
    uint16_t ns_val, cp_val, ds_val;
    uint16_t ns_cccd, ds_cccd;

    uint16_t gatt_start, gatt_end;
    uint16_t sc_val, sc_cccd;

    bool armed;
} s;

static uint8_t own_addr_type;

/* Pending AppIdentifier requests, one in flight at a time. */
#define QUEUE_LEN 16
static uint32_t queue[QUEUE_LEN];
static int q_head, q_count;
static bool req_in_flight;
static uint32_t req_uid;

/* Fresh notification UIDs already handled this session. */
#define SEEN_LEN 32
static uint32_t seen[SEEN_LEN];
static int seen_next, seen_count;

/* Data Source reassembly. */
static uint8_t ds_buf[512];
static uint16_t ds_len;

static struct ble_npl_callout req_timeout;
static struct ble_npl_callout rediscover_co;  /* debounced ANCS rediscovery and retries */
static int ancs_retries;
#define ANCS_MAX_RETRIES 20
static esp_timer_handle_t led_timer;

static void advertise(void);
static int gap_event(struct ble_gap_event *event, void *arg);
static void start_discovery(void);
static void retry_discovery_later(const char *why);
static void schedule_app_check(void);
static void arm_app_kick(const char *why);
static void send_next_request(void);
static void tether_alert_matched(uint32_t uid);

/* ---------- LED ---------- */

#ifdef CONFIG_TETHER_LED_ACTIVE_LOW
#define LED_ON_LEVEL 0
#else
#define LED_ON_LEVEL 1
#endif

static void led_set(bool on)
{
    gpio_set_level((gpio_num_t)CONFIG_TETHER_LED_GPIO, on ? LED_ON_LEVEL : !LED_ON_LEVEL);
}

/* LED patterns: durations in ms, alternating on/off starting with on, 0-terminated.
 * Separate patterns for local registration, remote playback and confirmed delivery. */
static const uint16_t PATTERN_HEARTBEAT[]  = { 150, 150, 350, 0 };            // heartbeat arrived (lub-dub)
static const uint16_t PATTERN_REGISTERED[] = { 60, 0 };                       // server accepted your press
static const uint16_t PATTERN_CONFIRMED[]  = { 120, 120, 120, 120, 120, 0 };  // partner's bracelet played it
static const uint16_t PATTERN_FAILED[]     = { 50, 50, 50, 50, 50, 50, 50, 50, 50, 0 };  // not delivered
static const uint16_t PATTERN_TEST[]       = { 700, 0 };                      // test flash from the app
static const uint16_t PATTERN_MUTE_ON[]    = { 900, 0 };
static const uint16_t PATTERN_MUTE_OFF[]   = { 100, 100, 100, 0 };

static const uint16_t *led_pattern;
static int led_step;

/* Playback tracking: a relayed heartbeat reports "completed" once its pattern has run. */
static bool playback_active;
static uint8_t playback_id[8];
static struct ble_npl_event playback_done_event;

/* Finished playbacks waiting to be reported. Each keeps its own ID, so a heartbeat cut short
 * by the next one is still reported under the right ID. Shared by the LED timer task and the
 * NimBLE host task. */
#define DONE_QUEUE_LEN 8
static uint8_t done_queue[DONE_QUEUE_LEN][8];
static int done_head, done_count;
static portMUX_TYPE done_mux = portMUX_INITIALIZER_UNLOCKED;

/* Patterns asked for while a relayed heartbeat is showing wait their turn, so a heartbeat is
 * never cut short and then reported as played. Guarded by done_mux, like the playback state. */
#define LED_QUEUE_LEN 4
typedef struct {
    const uint16_t *pattern;
    bool has_id;
    uint8_t id[8];
} led_job_t;
static led_job_t led_queue[LED_QUEUE_LEN];
static int led_head, led_count;

#define LED_GAP_MS 200

/* Caller holds done_mux. */
static void led_claim(const led_job_t *job)
{
    led_pattern = job->pattern;
    led_step = 0;
    playback_active = job->has_id;
    if (job->has_id) memcpy(playback_id, job->id, 8);
}

static void led_start(const uint16_t *pattern)
{
    led_set(true);
    esp_timer_start_once(led_timer, (uint64_t)pattern[0] * 1000);
}

static void led_off_cb(void *arg)
{
    if (led_pattern == NULL) { led_set(false); return; }
    led_step++;
    if (led_step == 0) { led_start(led_pattern); return; }  // the gap before a queued pattern
    uint16_t ms = led_pattern[led_step];
    if (ms != 0) {
        led_set((led_step % 2) == 0);
        esp_timer_start_once(led_timer, (uint64_t)ms * 1000);
        return;
    }
    led_set(false);

    bool post = false;
    const uint16_t *next = NULL;
    taskENTER_CRITICAL(&done_mux);
    if (playback_active) {  // the heartbeat ran to its end
        playback_active = false;
        if (done_count < DONE_QUEUE_LEN) {
            memcpy(done_queue[(done_head + done_count) % DONE_QUEUE_LEN], playback_id, 8);
            done_count++;
        }
        post = true;
    }
    led_pattern = NULL;
    if (led_count > 0) {
        led_claim(&led_queue[led_head]);
        next = led_pattern;
        led_head = (led_head + 1) % LED_QUEUE_LEN;
        led_count--;
    }
    taskEXIT_CRITICAL(&done_mux);
    if (post) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &playback_done_event);
    if (next != NULL) {
        led_step = -1;  // dark for a moment, so two patterns don't read as one
        esp_timer_start_once(led_timer, LED_GAP_MS * 1000);
    }
}

/* Stops whatever is showing and drops what is waiting. None of it is reported as played. */
static void led_cancel(void)
{
    esp_timer_stop(led_timer);
    taskENTER_CRITICAL(&done_mux);
    playback_active = false;
    led_pattern = NULL;
    led_count = 0;
    taskEXIT_CRITICAL(&done_mux);
    led_set(false);
}

/* id is set for a relayed heartbeat: it reports "completed" once its whole pattern has run. */
static void led_play_id(const uint16_t *pattern, const uint8_t *id)
{
    led_job_t job = { .pattern = pattern, .has_id = id != NULL };
    if (id != NULL) memcpy(job.id, id, 8);

    bool wait;
    taskENTER_CRITICAL(&done_mux);
    wait = playback_active;
    if (wait && led_count < LED_QUEUE_LEN) {
        led_queue[(led_head + led_count) % LED_QUEUE_LEN] = job;
        led_count++;
    }
    taskEXIT_CRITICAL(&done_mux);
    if (wait) return;

    esp_timer_stop(led_timer);
    taskENTER_CRITICAL(&done_mux);
    led_claim(&job);
    taskEXIT_CRITICAL(&done_mux);
    led_start(pattern);
}

static void led_play(const uint16_t *pattern)
{
    led_play_id(pattern, NULL);
}

static void led_flash_once(void)
{
    led_play(PATTERN_HEARTBEAT);
}

/* ---------- Helpers ---------- */

static const char *event_name(uint8_t id)
{
    switch (id) {
    case EVT_ADDED: return "ADDED";
    case EVT_MODIFIED: return "MODIFIED";
    case EVT_REMOVED: return "REMOVED";
    default: return "UNKNOWN";
    }
}

static const char *category_name(uint8_t id)
{
    static const char *names[] = {
        "Other", "IncomingCall", "MissedCall", "Voicemail", "Social", "Schedule",
        "Email", "News", "HealthAndFitness", "BusinessAndFinance", "Location", "Entertainment",
    };
    return id < sizeof(names) / sizeof(names[0]) ? names[id] : "Unknown";
}

static bool seen_contains(uint32_t uid)
{
    for (int i = 0; i < seen_count; i++) {
        if (seen[i] == uid) return true;
    }
    return false;
}

static void seen_add(uint32_t uid)
{
    seen[seen_next] = uid;
    seen_next = (seen_next + 1) % SEEN_LEN;
    if (seen_count < SEEN_LEN) seen_count++;
}

static void reset_session(void)
{
    memset(&s, 0, sizeof(s));
    s.conn = BLE_HS_CONN_HANDLE_NONE;
    q_head = q_count = 0;
    req_in_flight = false;
    seen_next = seen_count = 0;
    ds_len = 0;
    ble_npl_callout_stop(&req_timeout);
    ble_npl_callout_stop(&rediscover_co);
    ancs_retries = 0;
}

static void reset_ancs_handles(void)
{
    s.ancs_start = s.ancs_end = 0;
    s.chr_count = 0;
    s.ns_val = s.cp_val = s.ds_val = 0;
    s.ns_cccd = s.ds_cccd = 0;
    s.armed = false;
    q_head = q_count = 0;
    req_in_flight = false;
    ds_len = 0;
    ble_npl_callout_stop(&req_timeout);
}

/* End handle for descriptor discovery after a characteristic value handle. */
static uint16_t chr_end_handle(uint16_t val_handle)
{
    uint16_t end = s.ancs_end;
    for (int i = 0; i < s.chr_count; i++) {
        if (s.chr_def[i] > val_handle && s.chr_def[i] - 1 < end) {
            end = s.chr_def[i] - 1;
        }
    }
    return end;
}

/* ---------- AppIdentifier requests ---------- */

static int cp_write_cb(uint16_t conn, const struct ble_gatt_error *error,
                       struct ble_gatt_attr *attr, void *arg)
{
    if (error->status != 0) {
        int att = error->status - BLE_HS_ERR_ATT_BASE;
        ESP_LOGW(TAG, "Control Point write failed uid=%" PRIu32 " status=%d (ANCS code 0x%02X)",
                 req_uid, error->status, att > 0 && att < 0x100 ? att : 0);
        ble_npl_callout_stop(&req_timeout);
        req_in_flight = false;
        ds_len = 0;
        send_next_request();
    }
    return 0;
}

static void send_next_request(void)
{
    if (req_in_flight || q_count == 0 || !s.connected || s.cp_val == 0) return;

    uint32_t uid = queue[q_head];
    q_head = (q_head + 1) % QUEUE_LEN;
    q_count--;

    uint8_t cmd[6] = {
        CMD_GET_NOTIF_ATTRS,
        (uint8_t)(uid & 0xFF), (uint8_t)((uid >> 8) & 0xFF),
        (uint8_t)((uid >> 16) & 0xFF), (uint8_t)((uid >> 24) & 0xFF),
        ATTR_APP_IDENTIFIER,
    };
    req_uid = uid;
    req_in_flight = true;
    ds_len = 0;

    int rc = ble_gattc_write_flat(s.conn, s.cp_val, cmd, sizeof(cmd), cp_write_cb, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "Could not request AppIdentifier uid=%" PRIu32 " rc=%d", uid, rc);
        req_in_flight = false;
        return;
    }
    ble_npl_callout_reset(&req_timeout, ble_npl_time_ms_to_ticks32(3000));
}

static void req_timeout_cb(struct ble_npl_event *ev)
{
    if (!req_in_flight) return;
    ESP_LOGW(TAG, "AppIdentifier timeout uid=%" PRIu32 "; LED stays off", req_uid);
    req_in_flight = false;
    ds_len = 0;
    send_next_request();
}

static void enqueue_request(uint32_t uid)
{
    if (q_count == QUEUE_LEN) {
        ESP_LOGW(TAG, "Request queue full; dropping uid=%" PRIu32 " (LED stays off)", uid);
        return;
    }
    queue[(q_head + q_count) % QUEUE_LEN] = uid;
    q_count++;
    send_next_request();
}

static void handle_app_identifier(uint32_t uid, const uint8_t *val, uint16_t len)
{
    char app[128];
    uint16_t n = len < sizeof(app) - 1 ? len : sizeof(app) - 1;
    for (uint16_t i = 0; i < n; i++) {
        uint8_t c = val[i];
        app[i] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    app[n] = '\0';

    const char *want = CONFIG_TETHER_APP_ID;
    if (want[0] == '\0') {
        ESP_LOGI(TAG, "APPID uid=%" PRIu32 " app=%s -> calibration mode, LED off", uid, app);
    } else if (len == strlen(want) && memcmp(val, want, len) == 0) {
        ESP_LOGI(TAG, "APPID uid=%" PRIu32 " app=%s -> TETHER MATCH", uid, app);
        tether_alert_matched(uid);
    } else {
        ESP_LOGI(TAG, "APPID uid=%" PRIu32 " app=%s -> not Tether, LED off", uid, app);
    }
}

/* Parse a complete Get Notification Attributes response once it has fully arrived. */
static void try_parse_data_source(void)
{
    if (!req_in_flight) { ds_len = 0; return; }
    if (ds_len < 5) return;

    if (ds_buf[0] != CMD_GET_NOTIF_ATTRS) {
        ESP_LOGW(TAG, "Unexpected Data Source command %u; discarding", ds_buf[0]);
        ds_len = 0;
        return;
    }
    uint32_t uid = (uint32_t)ds_buf[1] | ((uint32_t)ds_buf[2] << 8) |
                   ((uint32_t)ds_buf[3] << 16) | ((uint32_t)ds_buf[4] << 24);
    if (ds_len < 8) return;
    uint8_t attr = ds_buf[5];
    uint16_t alen = (uint16_t)ds_buf[6] | ((uint16_t)ds_buf[7] << 8);
    if (ds_len < 8 + alen) return;  // wait for more fragments

    ble_npl_callout_stop(&req_timeout);
    if (uid != req_uid || attr != ATTR_APP_IDENTIFIER) {
        ESP_LOGW(TAG, "Response mismatch (uid=%" PRIu32 ", expected %" PRIu32 "); LED stays off",
                 uid, req_uid);
    } else {
        handle_app_identifier(uid, &ds_buf[8], alen);
    }
    req_in_flight = false;
    ds_len = 0;
    send_next_request();
}

/* ---------- Notification Source ---------- */

/* Replay-burst guard. After an iPhone restart, the first unlock re-sends everything in
 * Notification Center as new "added" events (not flagged pre-existing). Real notifications
 * arrive one at a time, so more than BURST_LIMIT within BURST_WINDOW_MS is treated as a
 * replay: the queue is cleared and nothing is acted on until BURST_QUIET_MS of quiet.
 * A genuine alert caught inside a replay is missed (the sender sees "unconfirmed"),
 * never played late from a stale entry. */
#define BURST_WINDOW_MS 1000
#define BURST_LIMIT     5
#define BURST_QUIET_MS  2000

static int64_t burst_window_start_ms = -100000;
static int burst_count;
static int64_t burst_quiet_until_ms;
static int burst_ignored;

static bool in_replay_burst(void)
{
    int64_t now = esp_timer_get_time() / 1000;
    if (now - burst_window_start_ms > BURST_WINDOW_MS) {
        burst_window_start_ms = now;
        burst_count = 0;
    }
    burst_count++;
    if (burst_count > BURST_LIMIT) {
        if (now >= burst_quiet_until_ms) {
            ESP_LOGW(TAG, "Notification replay burst (iPhone unlocked after a restart?): ignoring until quiet");
            q_head = q_count = 0;   // drop lookups queued from the start of the burst
            burst_ignored = 0;
            arm_app_kick("iPhone unlocked");
        }
        burst_quiet_until_ms = now + BURST_QUIET_MS;
    }
    if (now < burst_quiet_until_ms) {
        burst_ignored++;
        return true;
    }
    if (burst_ignored > 0) {
        ESP_LOGI(TAG, "Replay burst over: %d notifications ignored", burst_ignored);
        burst_ignored = 0;
    }
    return false;
}

static void handle_notification_source(const uint8_t *m, uint16_t len)
{
    if (len < 8) {
        ESP_LOGW(TAG, "Short Notification Source packet (%u bytes)", len);
        return;
    }
    uint8_t evt = m[0], flags = m[1], cat = m[2], count = m[3];
    uint32_t uid = (uint32_t)m[4] | ((uint32_t)m[5] << 8) | ((uint32_t)m[6] << 16) | ((uint32_t)m[7] << 24);
    bool pre = flags & FLAG_PREEXISTING;

    if (evt != EVT_ADDED) {
        ESP_LOGI(TAG, "EVT %s uid=%" PRIu32 " cat=%s -> ignored", event_name(evt), uid, category_name(cat));
        return;
    }
    if (pre) {
        // Pre-existing entries arrive in a burst after subscribing; never act on them.
        ESP_LOGD(TAG, "EVT ADDED (pre-existing) uid=%" PRIu32 " -> ignored", uid);
        return;
    }
    if (in_replay_burst()) {
        return;
    }
    ESP_LOGI(TAG, "EVT ADDED uid=%" PRIu32 " cat=%s count=%u silent=%d important=%d",
             uid, category_name(cat), count, (flags & FLAG_SILENT) ? 1 : 0, (flags & FLAG_IMPORTANT) ? 1 : 0);
    if (!s.armed) {
        ESP_LOGI(TAG, "  not armed yet -> ignored");
        return;
    }
    if (seen_contains(uid)) {
        ESP_LOGI(TAG, "  duplicate uid -> ignored");
        return;
    }
    seen_add(uid);
    enqueue_request(uid);
}

/* ---------- Discovery and subscriptions (one GATT procedure at a time) ---------- */

static int dsc_cb(uint16_t conn, const struct ble_gatt_error *error,
                  uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg);
static int chr_cb(uint16_t conn, const struct ble_gatt_error *error,
                  const struct ble_gatt_chr *chr, void *arg);

static void next_step(void);

static int cccd_write_cb(uint16_t conn, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg)
{
    const char *what = (const char *)arg;
    if (error->status == 0) {
        ESP_LOGI(TAG, "Subscribed: %s", what);
    } else {
        ESP_LOGW(TAG, "Subscribe FAILED: %s status=%d", what, error->status);
    }
    next_step();
    return 0;
}

static void write_cccd(uint16_t handle, uint16_t value, const char *what)
{
    uint8_t v[2] = { (uint8_t)(value & 0xFF), (uint8_t)(value >> 8) };
    int rc = ble_gattc_write_flat(s.conn, handle, v, sizeof(v), cccd_write_cb, (void *)what);
    if (rc != 0) {
        ESP_LOGW(TAG, "Subscribe request failed: %s rc=%d", what, rc);
        next_step();
    }
}

static int dsc_cb(uint16_t conn, const struct ble_gatt_error *error,
                  uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    uint16_t *target = (uint16_t *)arg;
    if (error->status == 0) {
        if (*target == 0 && ble_uuid_cmp(&dsc->uuid.u, BLE_UUID16_DECLARE(BLE_GATT_DSC_CLT_CFG_UUID16)) == 0) {
            *target = dsc->handle;
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "Descriptor discovery error status=%d", error->status);
    }
    next_step();
    return 0;
}

static int chr_cb(uint16_t conn, const struct ble_gatt_error *error,
                  const struct ble_gatt_chr *chr, void *arg)
{
    if (error->status == 0) {
        if (s.step == STEP_DISC_ANCS_CHRS) {
            if (s.chr_count < MAX_CHRS) s.chr_def[s.chr_count++] = chr->def_handle;
            if (ble_uuid_cmp(&chr->uuid.u, &UUID_NS.u) == 0) s.ns_val = chr->val_handle;
            else if (ble_uuid_cmp(&chr->uuid.u, &UUID_CP.u) == 0) s.cp_val = chr->val_handle;
            else if (ble_uuid_cmp(&chr->uuid.u, &UUID_DS.u) == 0) s.ds_val = chr->val_handle;
        } else if (s.step == STEP_DISC_GATT_CHRS) {
            if (ble_uuid_cmp(&chr->uuid.u, BLE_UUID16_DECLARE(SERVICE_CHANGED_UUID16)) == 0) {
                s.sc_val = chr->val_handle;
            }
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "Characteristic discovery error status=%d", error->status);
    }
    next_step();
    return 0;
}

static int svc_cb(uint16_t conn, const struct ble_gatt_error *error,
                  const struct ble_gatt_svc *svc, void *arg)
{
    if (error->status == 0 && svc != NULL) {
        if (s.step == STEP_DISC_ANCS_SVC) {
            s.ancs_start = svc->start_handle;
            s.ancs_end = svc->end_handle;
        } else if (s.step == STEP_DISC_GATT_SVC) {
            s.gatt_start = svc->start_handle;
            s.gatt_end = svc->end_handle;
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE && error->status != 0) {
        ESP_LOGW(TAG, "Service discovery error status=%d", error->status);
    }
    next_step();
    return 0;
}

/* Advance the discovery state machine after the current procedure completes. */
static void next_step(void)
{
    if (!s.connected) return;
    int rc = 0;

    switch (s.step) {
    case STEP_DISC_ANCS_SVC:
        if (s.ancs_start == 0) {
            ESP_LOGW(TAG, "ANCS not found on this pass");
            s.step = STEP_DISC_GATT_SVC;
            rc = ble_gattc_disc_svc_by_uuid(s.conn, BLE_UUID16_DECLARE(GATT_SVC_UUID16), svc_cb, NULL);
            break;
        }
        ESP_LOGI(TAG, "ANCS service found");
        s.step = STEP_DISC_ANCS_CHRS;
        rc = ble_gattc_disc_all_chrs(s.conn, s.ancs_start, s.ancs_end, chr_cb, NULL);
        break;

    case STEP_DISC_ANCS_CHRS:
        ESP_LOGI(TAG, "ANCS characteristics: NotificationSource=%s ControlPoint=%s DataSource=%s",
                 s.ns_val ? "yes" : "NO", s.cp_val ? "yes" : "NO", s.ds_val ? "yes" : "NO");
        if (s.sc_cccd) {  // Service Changed already subscribed (rediscovery)
            s.step = STEP_SUB_SC;
            next_step();
            return;
        }
        s.step = STEP_DISC_GATT_SVC;
        rc = ble_gattc_disc_svc_by_uuid(s.conn, BLE_UUID16_DECLARE(GATT_SVC_UUID16), svc_cb, NULL);
        break;

    case STEP_DISC_GATT_SVC:
        if (s.gatt_start == 0) {
            ESP_LOGW(TAG, "GATT service not found; skipping Service Changed");
            s.step = STEP_SUB_SC;
            next_step();
            return;
        }
        s.step = STEP_DISC_GATT_CHRS;
        rc = ble_gattc_disc_all_chrs(s.conn, s.gatt_start, s.gatt_end, chr_cb, NULL);
        break;

    case STEP_DISC_GATT_CHRS:
        if (s.sc_val == 0) {
            ESP_LOGW(TAG, "Service Changed characteristic not found");
            s.step = STEP_SUB_SC;
            next_step();
            return;
        }
        s.step = STEP_DISC_SC_DSC;
        rc = ble_gattc_disc_all_dscs(s.conn, s.sc_val, s.gatt_end, dsc_cb, &s.sc_cccd);
        break;

    case STEP_DISC_SC_DSC:
        s.step = STEP_SUB_SC;
        if (s.sc_cccd) {
            write_cccd(s.sc_cccd, 0x0002, "Service Changed (indications)");
            return;
        }
        ESP_LOGW(TAG, "Service Changed descriptor not found");
        next_step();
        return;

    case STEP_SUB_SC:
        if (s.ds_val == 0 || s.ns_val == 0 || s.cp_val == 0) {
            s.step = STEP_IDLE;
            retry_discovery_later("ANCS not available yet (the iPhone may still be locked after a restart)");
            return;
        }
        s.step = STEP_DISC_DS_DSC;
        rc = ble_gattc_disc_all_dscs(s.conn, s.ds_val, chr_end_handle(s.ds_val), dsc_cb, &s.ds_cccd);
        break;

    case STEP_DISC_DS_DSC:
        s.step = STEP_SUB_DS;
        if (s.ds_cccd) {
            write_cccd(s.ds_cccd, 0x0001, "ANCS Data Source");
            return;
        }
        s.step = STEP_IDLE;
        retry_discovery_later("Data Source descriptor not found");
        return;

    case STEP_SUB_DS:
        s.step = STEP_DISC_NS_DSC;
        rc = ble_gattc_disc_all_dscs(s.conn, s.ns_val, chr_end_handle(s.ns_val), dsc_cb, &s.ns_cccd);
        break;

    case STEP_DISC_NS_DSC:
        s.step = STEP_SUB_NS;
        if (s.ns_cccd) {
            write_cccd(s.ns_cccd, 0x0001, "ANCS Notification Source");
            return;
        }
        s.step = STEP_IDLE;
        retry_discovery_later("Notification Source descriptor not found");
        return;

    case STEP_SUB_NS:
        s.step = STEP_READY;
        s.armed = true;
        ancs_retries = 0;
        ESP_LOGI(TAG, "READY: ANCS subscribed and armed. Pre-existing notifications are ignored.");
        ESP_LOGI(TAG, "Mode: %s", CONFIG_TETHER_APP_ID[0] ? "match Tether app identifier" :
                                  "calibration (LED never blinks)");
        schedule_app_check();
        return;

    default:
        return;
    }

    if (rc != 0) {
        ESP_LOGW(TAG, "GATT procedure failed to start (step %d, rc=%d)", s.step, rc);
        s.step = STEP_IDLE;
        retry_discovery_later("discovery step failed");
    }
}

static void start_discovery(void)
{
    if (!s.connected || !s.encrypted) return;
    if (s.step != STEP_IDLE && s.step != STEP_READY) return;  // already running
    reset_ancs_handles();
    s.step = STEP_DISC_ANCS_SVC;
    int rc = ble_gattc_disc_svc_by_uuid(s.conn, &UUID_ANCS.u, svc_cb, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "Could not start ANCS discovery rc=%d", rc);
        s.step = STEP_IDLE;
        retry_discovery_later("could not start discovery");
    }
}

/* Runs in the host task. Never starts while another discovery is in flight: Service Changed
 * often arrives twice in a row (for example at the first unlock after an iPhone restart), and
 * overlapping discoveries used to leave ANCS unsubscribed. */
static void rediscover_cb(struct ble_npl_event *ev)
{
    if (!s.connected || !s.encrypted) return;
    if (s.step != STEP_IDLE && s.step != STEP_READY) {
        ble_npl_callout_reset(&rediscover_co, ble_npl_time_ms_to_ticks32(500));
        return;
    }
    ESP_LOGI(TAG, "Rediscovering ANCS");
    s.step = STEP_IDLE;
    start_discovery();
}

static void retry_discovery_later(const char *why)
{
    if (ancs_retries >= ANCS_MAX_RETRIES) {
        ESP_LOGW(TAG, "%s. Gave up after %d tries; it will retry on the next reconnect or service change. "
                      "If this persists, check Settings > Bluetooth > %s (i) > Share System Notifications.",
                 why, ANCS_MAX_RETRIES, CONFIG_TETHER_DEVICE_NAME);
        return;
    }
    ancs_retries++;
    ESP_LOGW(TAG, "%s; retrying in 3 s (%d/%d)", why, ancs_retries, ANCS_MAX_RETRIES);
    ble_npl_callout_reset(&rediscover_co, ble_npl_time_ms_to_ticks32(3000));
}

/* ---------- Tether service (board <-> companion app) ----------
 *
 * Service 8F2C1000-4B6E-4E1A-9D3F-6A2B5C7D0E11, encrypted access only (bonded phone).
 *
 * Event 8F2C1001-... (read/notify), board -> app:
 *   [1][seq u16][uptime ms u32][event id 8]  double press: please submit this event
 *   [2][ANCS uid u32]                        a Tether alert arrived: please check pending work
 *   [3][event id 8][outcome u8]              playback result: 1 completed, 2 muted, 3 expired, 4 duplicate
 *
 * Command 8F2C1002-... (write with response), app -> board:
 *   [0x01]                                   test flash
 *   [0x01][event id 8][pattern u8][remaining ms u16]   play a relayed heartbeat
 *   [0x02][seq u16]                          app received the press (log only)
 *   [0x03][seq u16]                          server accepted the press (one quick tick)
 *   [0x04][event id 8][status u8]            delivery: 1 confirmed, 2 failed, 3 unconfirmed, 4 muted
 *   [0x05]                                   hello: the app is attached on this connection
 */

static const ble_uuid128_t UUID_TETHER_SVC = BLE_UUID128_INIT(
    0x11, 0x0E, 0x7D, 0x5C, 0x2B, 0x6A, 0x3F, 0x9D, 0x1A, 0x4E, 0x6E, 0x4B, 0x00, 0x10, 0x2C, 0x8F);
static const ble_uuid128_t UUID_TETHER_EVT = BLE_UUID128_INIT(
    0x11, 0x0E, 0x7D, 0x5C, 0x2B, 0x6A, 0x3F, 0x9D, 0x1A, 0x4E, 0x6E, 0x4B, 0x01, 0x10, 0x2C, 0x8F);
static const ble_uuid128_t UUID_TETHER_CMD = BLE_UUID128_INIT(
    0x11, 0x0E, 0x7D, 0x5C, 0x2B, 0x6A, 0x3F, 0x9D, 0x1A, 0x4E, 0x6E, 0x4B, 0x02, 0x10, 0x2C, 0x8F);

#define EVT_PRESS          1
#define EVT_CHECK_PENDING  2
#define EVT_PLAY_RESULT    3

#define CMD_PLAY           0x01
#define CMD_APP_ACK        0x02
#define CMD_REGISTERED     0x03
#define CMD_DELIVERY       0x04
#define CMD_HELLO          0x05   /* the app is attached on this connection */

#define OUTCOME_COMPLETED  1
#define OUTCOME_MUTED      2
#define OUTCOME_EXPIRED    3
#define OUTCOME_DUPLICATE  4

#define DELIVERY_CONFIRMED   1
#define DELIVERY_FAILED      2
#define DELIVERY_UNCONFIRMED 3
#define DELIVERY_MUTED       4

static uint16_t tether_evt_handle;
static bool tether_subscribed;   /* CCCD state (restored from the bond, so not proof the app runs) */
static bool app_alive;           /* the app said hello on this connection */

/* If the app hasn't said hello some seconds after ANCS is ready (typically: iPhone restarted
 * and reconnected before its first unlock, so iOS could not relaunch the app), drop the link
 * once so the iPhone reconnects now that it is unlocked; that reconnect relaunches the app. */
#define APP_CHECK_MS       10000
#define KICK_MIN_GAP_MS    30000
static struct ble_npl_callout app_check_co;
static int64_t last_kick_ms = -KICK_MIN_GAP_MS;
/* One reconnect is allowed per unlock signal (Service Changed from the iPhone, or the
 * notification replay at the first unlock), so a reconnect spent while the iPhone was still
 * locked doesn't use up the one that matters. Never more than once per KICK_MIN_GAP_MS. */
static bool kick_armed = true;

static void arm_app_kick(const char *why)
{
    if (app_alive) return;
    if (!kick_armed) ESP_LOGI(TAG, "%s: may reconnect once more if the app doesn't attach", why);
    kick_armed = true;
    schedule_app_check();
}

static void kick_for_app(const char *why)
{
    int64_t now = esp_timer_get_time() / 1000;
    if (!s.connected) return;
    if (!kick_armed || now - last_kick_ms < KICK_MIN_GAP_MS) {
        ESP_LOGI(TAG, "%s; waiting for the iPhone to unlock or for the app to be opened", why);
        return;
    }
    kick_armed = false;
    last_kick_ms = now;
    ESP_LOGW(TAG, "%s: reconnecting once so iOS can relaunch the companion app", why);
    ble_gap_terminate(s.conn, BLE_ERR_REM_USER_CONN_TERM);
}

static void app_check_cb(struct ble_npl_event *ev)
{
    if (s.connected && s.encrypted && !app_alive) kick_for_app("Companion app has not attached");
}

static void schedule_app_check(void)
{
    if (!app_alive) ble_npl_callout_reset(&app_check_co, ble_npl_time_ms_to_ticks32(APP_CHECK_MS));
}
static bool muted;
static uint16_t press_seq;
static uint8_t last_event[16];
static uint16_t last_event_len;

/* Bounded history of relayed event IDs already handled, kept across brief disconnects. */
#define HISTORY_LEN 16
static uint8_t history[HISTORY_LEN][8];
static uint8_t history_outcome[HISTORY_LEN];
static int history_next, history_count;

static int history_find(const uint8_t *id)
{
    for (int i = 0; i < history_count; i++) {
        if (memcmp(history[i], id, 8) == 0) return i;
    }
    return -1;
}

static void history_add(const uint8_t *id, uint8_t outcome)
{
    memcpy(history[history_next], id, 8);
    history_outcome[history_next] = outcome;
    history_next = (history_next + 1) % HISTORY_LEN;
    if (history_count < HISTORY_LEN) history_count++;
}

static void id_hex(const uint8_t *id, char *out)
{
    for (int i = 0; i < 8; i++) sprintf(&out[i * 2], "%02x", id[i]);
    out[16] = '\0';
}

/* Host-task only. Sends one Event notification to the subscribed app. */
static bool notify_app(const uint8_t *buf, uint16_t len)
{
    if (!s.connected || !s.encrypted || !tether_subscribed) return false;
    memcpy(last_event, buf, len);
    last_event_len = len;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(buf, len);
    if (om == NULL) return false;
    return ble_gatts_notify_custom(s.conn, tether_evt_handle, om) == 0;
}

static void send_play_result(const uint8_t *id, uint8_t outcome)
{
    uint8_t msg[10];
    msg[0] = EVT_PLAY_RESULT;
    memcpy(&msg[1], id, 8);
    msg[9] = outcome;
    char hex[17];
    id_hex(id, hex);
    static const char *names[] = { "?", "completed", "muted", "expired", "duplicate" };
    if (notify_app(msg, sizeof(msg))) {
        ESP_LOGI(TAG, "RESULT %s %s -> app", hex, outcome <= 4 ? names[outcome] : "?");
    } else {
        ESP_LOGW(TAG, "RESULT %s %s could not reach the app", hex, outcome <= 4 ? names[outcome] : "?");
    }
}

static void playback_done_cb(struct ble_npl_event *ev)
{
    for (;;) {
        uint8_t id[8];
        bool have = false;
        taskENTER_CRITICAL(&done_mux);
        if (done_count > 0) {
            memcpy(id, done_queue[done_head], 8);
            done_head = (done_head + 1) % DONE_QUEUE_LEN;
            done_count--;
            have = true;
        }
        taskEXIT_CRITICAL(&done_mux);
        if (!have) break;
        send_play_result(id, OUTCOME_COMPLETED);
    }
}

/* A fresh Tether alert matched over ANCS (host task). */
static void tether_alert_matched(uint32_t uid)
{
    uint8_t msg[5] = { EVT_CHECK_PENDING, (uint8_t)uid, (uint8_t)(uid >> 8), (uint8_t)(uid >> 16), (uint8_t)(uid >> 24) };
    if (app_alive && notify_app(msg, sizeof(msg))) {
        ESP_LOGI(TAG, "  -> asked the app to fetch pending heartbeats");
    } else if (muted) {
        ESP_LOGI(TAG, "  -> no app and muted: nothing played");
    } else {
        // Fallback so an expired or closed app still gives a heartbeat (no receipt is possible).
        ESP_LOGW(TAG, "  -> app not listening: playing locally, sender will see 'unconfirmed'");
        led_flash_once();
    }
}

/* The heartbeat pattern takes 650 ms, so one with less time left would finish after expiry. */
#define MIN_PLAY_MS 700

static void handle_play(const uint8_t *cmd, uint16_t len)
{
    const uint8_t *id = &cmd[1];
    uint8_t pattern = cmd[9];
    uint16_t remaining = (uint16_t)(cmd[10] | (cmd[11] << 8));
    char hex[17];
    id_hex(id, hex);

    int h = history_find(id);
    if (h >= 0) {
        ESP_LOGI(TAG, "PLAY %s already handled -> not played again", hex);
        send_play_result(id, OUTCOME_DUPLICATE);
        return;
    }
    if (remaining < MIN_PLAY_MS) {
        ESP_LOGI(TAG, "PLAY %s expired -> not played", hex);
        history_add(id, OUTCOME_EXPIRED);
        send_play_result(id, OUTCOME_EXPIRED);
        return;
    }
    if (muted) {
        ESP_LOGI(TAG, "PLAY %s while muted -> consumed without playing", hex);
        history_add(id, OUTCOME_MUTED);
        send_play_result(id, OUTCOME_MUTED);
        return;
    }
    ESP_LOGI(TAG, "PLAY %s pattern %u (%u ms left) -> HEARTBEAT", hex, pattern, remaining);
    history_add(id, OUTCOME_COMPLETED);
    led_play_id(PATTERN_HEARTBEAT, id);  // reported as completed when its pattern ends
}

static void handle_delivery(const uint8_t *cmd)
{
    char hex[17];
    id_hex(&cmd[1], hex);
    switch (cmd[9]) {
    case DELIVERY_CONFIRMED:
        ESP_LOGI(TAG, "DELIVERY %s confirmed -> three blinks", hex);
        led_play(PATTERN_CONFIRMED);
        break;
    case DELIVERY_FAILED:
        ESP_LOGW(TAG, "DELIVERY %s failed -> fast flicker", hex);
        led_play(PATTERN_FAILED);
        break;
    case DELIVERY_MUTED:
        ESP_LOGI(TAG, "DELIVERY %s: partner is muted (no success shown)", hex);
        break;
    default:
        ESP_LOGI(TAG, "DELIVERY %s unconfirmed (no receipt in time)", hex);
        break;
    }
}

static int tether_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        return os_mbuf_append(ctxt->om, last_event, last_event_len) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;

    uint8_t cmd[16];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, cmd, sizeof(cmd), &len) != 0 || len < 1) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    switch (cmd[0]) {
    case CMD_PLAY:
        if (len == 1) {
            ESP_LOGI(TAG, "APP test flash");
            led_play(PATTERN_TEST);
        } else if (len >= 12) {
            handle_play(cmd, len);
        } else {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        return 0;
    case CMD_APP_ACK:
        ESP_LOGI(TAG, "App received press seq=%u", len >= 3 ? (unsigned)(cmd[1] | (cmd[2] << 8)) : 0u);
        return 0;
    case CMD_REGISTERED:
        ESP_LOGI(TAG, "Server accepted press seq=%u -> quick tick", len >= 3 ? (unsigned)(cmd[1] | (cmd[2] << 8)) : 0u);
        led_play(PATTERN_REGISTERED);
        return 0;
    case CMD_HELLO:
        if (!app_alive) ESP_LOGI(TAG, "Companion app attached");
        app_alive = true;
        ble_npl_callout_stop(&app_check_co);
        return 0;
    case CMD_DELIVERY:
        if (len < 10) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        handle_delivery(cmd);
        return 0;
    default:
        ESP_LOGW(TAG, "Unknown app command 0x%02X", cmd[0]);
        return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
    }
}

static const struct ble_gatt_svc_def tether_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &UUID_TETHER_SVC.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &UUID_TETHER_EVT.u,
                .access_cb = tether_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &tether_evt_handle,
            },
            {
                .uuid = &UUID_TETHER_CMD.u,
                .access_cb = tether_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC,
            },
            { 0 },
        },
    },
    { 0 },
};

/* Gestures from the button task, handled in the NimBLE host task. */
static struct ble_npl_event press_event;
static struct ble_npl_event mute_event;

static void press_event_cb(struct ble_npl_event *ev)
{
    press_seq++;
    uint32_t up = (uint32_t)(esp_timer_get_time() / 1000);
    uint8_t msg[15];
    msg[0] = EVT_PRESS;
    msg[1] = (uint8_t)(press_seq & 0xFF);
    msg[2] = (uint8_t)(press_seq >> 8);
    msg[3] = (uint8_t)(up & 0xFF);
    msg[4] = (uint8_t)((up >> 8) & 0xFF);
    msg[5] = (uint8_t)((up >> 16) & 0xFF);
    msg[6] = (uint8_t)((up >> 24) & 0xFF);
    esp_fill_random(&msg[7], 8);  // the event ID: retries reuse it
    char hex[17];
    id_hex(&msg[7], hex);

    if (!s.connected || !s.encrypted || !tether_subscribed || !app_alive) {
        ESP_LOGW(TAG, "DOUBLE PRESS seq=%u id=%s NOT DELIVERED: %s -> fast flicker", press_seq, hex,
                 !s.connected ? "no phone connected" : !s.encrypted ? "link not encrypted" :
                 !tether_subscribed ? "companion app not subscribed" : "companion app not running");
        led_play(PATTERN_FAILED);
        if (s.connected && s.encrypted && !app_alive) kick_for_app("Press while the app is not attached");
        return;
    }
    if (notify_app(msg, sizeof(msg))) {
        ESP_LOGI(TAG, "DOUBLE PRESS seq=%u id=%s -> app", press_seq, hex);
    } else {
        ESP_LOGW(TAG, "DOUBLE PRESS seq=%u notify failed -> fast flicker", press_seq);
        led_play(PATTERN_FAILED);
    }
}

static void mute_event_cb(struct ble_npl_event *ev)
{
    muted = !muted;
    if (muted) led_cancel();
    ESP_LOGI(TAG, "MUTE %s", muted ? "ON (heartbeats are consumed without playing)" : "OFF");
    led_play(muted ? PATTERN_MUTE_ON : PATTERN_MUTE_OFF);
}

static const uint16_t PATTERN_HOLD_HINT[] = { 40, 0 };
static const uint16_t PATTERN_FORGET[] = { 40, 40, 40, 40, 40, 40, 40, 40, 40, 40, 40, 40, 40, 40, 40, 0 };
static struct ble_npl_event hold_hint_event;
static struct ble_npl_event forget_event;

static void hold_hint_cb(struct ble_npl_event *ev)
{
    ESP_LOGI(TAG, "Holding: release now to toggle mute, keep holding 10 s to forget the paired phone");
    led_play(PATTERN_HOLD_HINT);
}

/* Remove every stored pairing so the bracelet can be paired with a different phone.
 * The button task restarts the board two seconds later. */
static void forget_cb(struct ble_npl_event *ev)
{
    ESP_LOGW(TAG, "FORGET PHONE: deleting all pairings and restarting");
    led_cancel();
    led_play(PATTERN_FORGET);
    if (s.connected) ble_gap_terminate(s.conn, BLE_ERR_REM_USER_CONN_TERM);
    int rc = ble_store_clear();
    ESP_LOGW(TAG, "Pairings deleted (rc=%d). Also tap Forget This Device on the old phone.", rc);
}

/* Button: active-low with internal pull-up, debounced polling.
 * Two presses within DOUBLE_WINDOW_MS = heartbeat.
 * Hold past LONG_PRESS_MS (a tiny blip confirms) and release before FORGET_MS = toggle mute.
 * Hold for FORGET_MS = forget the paired phone and restart.
 * Every debounced edge is logged so wiring can be checked. */
#define DEBOUNCE_MS       30
#define DOUBLE_WINDOW_MS  600
#define LONG_PRESS_MS     1500
#define FORGET_MS         10000
#define POLL_MS           10

static void button_task(void *arg)
{
    const gpio_num_t pin = (gpio_num_t)CONFIG_TETHER_BUTTON_GPIO;
    bool stable_down = false;
    int same_ms = 0;
    bool last_raw = false;
    int64_t first_press_ms = -1;
    int64_t down_since_ms = -1;
    bool long_fired = false;
    bool second_down = false;

    for (;;) {
        bool raw = gpio_get_level(pin) == 0;
        int64_t now = esp_timer_get_time() / 1000;
        if (raw == last_raw) {
            same_ms += POLL_MS;
        } else {
            same_ms = 0;
            last_raw = raw;
        }
        if (same_ms >= DEBOUNCE_MS && raw != stable_down) {
            stable_down = raw;
            ESP_LOGI(TAG, "BUTTON %s", stable_down ? "down" : "up");
            if (stable_down) {
                down_since_ms = now;
                long_fired = false;
                if (first_press_ms >= 0 && now - first_press_ms <= DOUBLE_WINDOW_MS) {
                    first_press_ms = -1;
                    second_down = true;  // sent on release, unless it turns into a hold
                } else {
                    first_press_ms = now;
                }
            } else {
                if (long_fired && down_since_ms >= 0 && now - down_since_ms < FORGET_MS) {
                    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &mute_event);
                }
                if (second_down && !long_fired) {
                    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &press_event);
                }
                second_down = false;
                down_since_ms = -1;
                long_fired = false;
            }
        }
        if (stable_down && !long_fired && down_since_ms >= 0 && now - down_since_ms >= LONG_PRESS_MS) {
            long_fired = true;
            first_press_ms = -1;  // a hold is never the first half of a double press
            ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &hold_hint_event);
        }
        if (stable_down && long_fired && down_since_ms >= 0 && now - down_since_ms >= FORGET_MS) {
            ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &forget_event);
            vTaskDelay(pdMS_TO_TICKS(2000));
            esp_restart();
        }
        if (first_press_ms >= 0 && !stable_down && now - first_press_ms > DOUBLE_WINDOW_MS) {
            ESP_LOGI(TAG, "Single press (ignored)");
            first_press_ms = -1;
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

/* ---------- GAP ---------- */

static void log_security(uint16_t conn)
{
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn, &desc) == 0) {
        ESP_LOGI(TAG, "Link security: encrypted=%d bonded=%d authenticated=%d",
                 desc.sec_state.encrypted, desc.sec_state.bonded, desc.sec_state.authenticated);
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status != 0) {
            ESP_LOGW(TAG, "Connection attempt failed status=%d; advertising again", event->connect.status);
            advertise();
            return 0;
        }
        reset_session();
        s.conn = event->connect.conn_handle;
        s.connected = true;
        ESP_LOGI(TAG, "Connected. Requesting encryption...");
        if (ble_gap_security_initiate(s.conn) != 0) {
            ESP_LOGW(TAG, "Could not start pairing; disconnecting");
            ble_gap_terminate(s.conn, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "Disconnected reason=0x%03X. Session cleared; advertising again.",
                 event->disconnect.reason);
        led_set(false);
        tether_subscribed = false;
        app_alive = false;
        ble_npl_callout_stop(&app_check_co);
        reset_session();
        advertise();
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE:
        if (event->enc_change.status != 0) {
            struct ble_gap_conn_desc d;
            if (ble_gap_conn_find(event->enc_change.conn_handle, &d) == 0 && d.sec_state.encrypted) {
                // The iPhone already restored encryption from the bond, so the security
                // request we sent at connect simply times out 30 s later. Harmless.
                ESP_LOGI(TAG, "Security request timed out (status=%d) but the link is still "
                              "encrypted; no action needed", event->enc_change.status);
                return 0;
            }
            ESP_LOGW(TAG, "Encryption failed status=%d and the link is not encrypted. If this "
                          "repeats on every connection, forget Tether-A on the iPhone and pair again.",
                     event->enc_change.status);
            return 0;
        }
        if (s.encrypted) {
            return 0;  // repeat notification for an already-encrypted link
        }
        s.encrypted = true;
        ESP_LOGI(TAG, "Encrypted link up");
        log_security(event->enc_change.conn_handle);
        // Tell the bonded iPhone to re-read our services, in case it cached an older layout.
        ble_svc_gatt_changed(0x0001, 0xFFFF);
        start_discovery();
        return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        // The iPhone lost its bond but we still hold one: replace ours and pair again.
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        ESP_LOGI(TAG, "Re-pairing: old bond replaced");
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    case BLE_GAP_EVENT_NOTIFY_RX: {
        uint8_t buf[256];
        uint16_t len = 0;
        uint16_t h = event->notify_rx.attr_handle;
        if (ble_hs_mbuf_to_flat(event->notify_rx.om, buf, sizeof(buf), &len) != 0) {
            ESP_LOGW(TAG, "Notification too large; ignored");
            return 0;
        }
        if (h != 0 && h == s.ns_val) {
            handle_notification_source(buf, len);
        } else if (h != 0 && h == s.ds_val) {
            if (ds_len + len > sizeof(ds_buf)) {
                ESP_LOGW(TAG, "Data Source overflow; discarding response");
                ds_len = 0;
                return 0;
            }
            memcpy(&ds_buf[ds_len], buf, len);
            ds_len += len;
            try_parse_data_source();
        } else if (h != 0 && h == s.sc_val) {
            // Debounce: repeated indications just push the restart back. Until then the old
            // handles may be stale, so stop acting on ANCS events.
            ESP_LOGI(TAG, "Service Changed indication: rediscovering ANCS in 1 s");
            arm_app_kick("iPhone services changed");
            s.armed = false;
            ancs_retries = 0;
            ble_npl_callout_reset(&rediscover_co, ble_npl_time_ms_to_ticks32(1000));
        }
        return 0;
    }

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == tether_evt_handle) {
            tether_subscribed = event->subscribe.cur_notify;
            ESP_LOGI(TAG, "Companion app %s", tether_subscribed ? "SUBSCRIBED (double press is live)" :
                                                                  "unsubscribed");
        }
        return 0;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU %d", event->mtu.value);
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        return 0;

    case BLE_GAP_EVENT_PASSKEY_ACTION:
        // Just Works pairing is expected (no display or keyboard); nothing to inject.
        ESP_LOGW(TAG, "Unexpected passkey request action=%d", event->passkey.params.action);
        return 0;
    }
    return 0;
}

/* Advertising: flags + ANCS 128-bit service solicitation; name in the scan response. */
static void advertise(void)
{
    if (ble_gap_adv_active()) return;

    uint8_t adv[31];
    int i = 0;
    adv[i++] = 2; adv[i++] = BLE_HS_ADV_TYPE_FLAGS;
    adv[i++] = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    adv[i++] = 17; adv[i++] = 0x15;  // List of 128-bit Service Solicitation UUIDs
    memcpy(&adv[i], UUID_ANCS.value, 16);
    i += 16;

    int rc = ble_gap_adv_set_data(adv, i);
    if (rc != 0) { ESP_LOGE(TAG, "adv data rc=%d", rc); return; }

    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof(rsp));
    const char *name = ble_svc_gap_device_name();
    rsp.name = (uint8_t *)name;
    rsp.name_len = strlen(name);
    rsp.name_is_complete = 1;
    rsp.uuids128 = &UUID_TETHER_SVC;
    rsp.num_uuids128 = 1;
    rsp.uuids128_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) { ESP_LOGE(TAG, "scan response rc=%d", rc); return; }

    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc != 0) { ESP_LOGE(TAG, "advertise start rc=%d", rc); return; }
    ESP_LOGI(TAG, "Advertising as %s", name);
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc == 0) rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "Address setup failed rc=%d", rc);
        return;
    }
    advertise();
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "BLE host reset reason=%d", reason);
}

static void host_task(void *param)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void app_main(void)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    char sha[17] = {0};
    esp_app_get_elf_sha256(sha, sizeof(sha));
    ESP_LOGI(TAG, "Build %s | ESP-IDF %s | ELF %s", desc->version, desc->idf_ver, sha);
    ESP_LOGI(TAG, "Name %s | LED GPIO %d active-%s | Tether app id: %s",
             CONFIG_TETHER_DEVICE_NAME, CONFIG_TETHER_LED_GPIO, LED_ON_LEVEL ? "high" : "low",
             CONFIG_TETHER_APP_ID[0] ? CONFIG_TETHER_APP_ID : "(blank: calibration mode)");

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << CONFIG_TETHER_LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    led_set(false);
    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << CONFIG_TETHER_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&btn));
    const esp_timer_create_args_t targs = { .callback = led_off_cb, .name = "led" };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &led_timer));

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // The Bluetooth controller logs the board's address at startup; keep it out of the log.
    esp_log_level_set("BTDM_INIT", ESP_LOG_WARN);
    ESP_ERROR_CHECK(nimble_port_init());

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_gatts_count_cfg(tether_svcs) != 0 || ble_gatts_add_svcs(tether_svcs) != 0) {
        ESP_LOGE(TAG, "Could not register the Tether service");
    }
    ESP_ERROR_CHECK(ble_svc_gap_device_name_set(CONFIG_TETHER_DEVICE_NAME) == 0 ? ESP_OK : ESP_FAIL);
    ble_store_config_init();

    ble_npl_event_init(&press_event, press_event_cb, NULL);
    ble_npl_event_init(&mute_event, mute_event_cb, NULL);
    ble_npl_event_init(&hold_hint_event, hold_hint_cb, NULL);
    ble_npl_event_init(&forget_event, forget_cb, NULL);
    ble_npl_event_init(&playback_done_event, playback_done_cb, NULL);

    ble_npl_callout_init(&req_timeout, nimble_port_get_dflt_eventq(), req_timeout_cb, NULL);
    ble_npl_callout_init(&rediscover_co, nimble_port_get_dflt_eventq(), rediscover_cb, NULL);
    ble_npl_callout_init(&app_check_co, nimble_port_get_dflt_eventq(), app_check_cb, NULL);
    reset_session();

    nimble_port_freertos_init(host_task);
    xTaskCreate(button_task, "button", 3072, NULL, 5, NULL);
    ESP_LOGI(TAG, "Button on GPIO %d (to GND). Double press within %d ms sends a heartbeat; hold 1.5 s and release to mute; hold 10 s to forget the phone.",
             CONFIG_TETHER_BUTTON_GPIO, DOUBLE_WINDOW_MS);
}
