// WiFi poller: joins the user's network, syncs time, and every 60 s POSTs a
// 1-token Haiku request purely to read the anthropic-ratelimit-unified-*
// response headers, which carry the same utilization data the host daemon
// forwards over BLE. Runs as its own FreeRTOS task so TLS handshakes never
// stall the LVGL loop.
#include "link/wifi/wifi_poller.h"
#include "link/wifi/provisioning.h"
#include "link/wifi/captive_portal.h"
#include "link/wifi/usage_payload.h"
#include "link/wifi/gts_roots.h"
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_heap_caps.h>
#include <mbedtls/platform.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <time.h>
#include <string.h>

static const char* API_URL   = "https://api.anthropic.com/v1/messages";
static const char* API_BODY  = "{\"model\":\"claude-haiku-4-5-20251001\",\"max_tokens\":1,\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}";
static const uint32_t POLL_MS_MIN = 60000, POLL_MS_MAX = 300000;
static const uint32_t CONNECT_TIMEOUT_MS = 20000;
static const uint32_t RECONNECT_MS_MIN = 5000, RECONNECT_MS_MAX = 60000;
static const int      CONNECT_FAILS_TO_PORTAL = 3;
static const uint32_t PORTAL_IDLE_EXIT_MS = 5 * 60 * 1000;   // unattended hotspot closes after this
static const time_t   SANE_EPOCH = 1704067200;               // 2024-01-01
static const uint32_t TASK_STACK_BYTES = 12288;

// Order matches RateLimitHeaders field order in usage_payload.h.
static const char* HDRS[] = {
    "anthropic-ratelimit-unified-5h-utilization",
    "anthropic-ratelimit-unified-5h-reset",
    "anthropic-ratelimit-unified-5h-status",
    "anthropic-ratelimit-unified-7d-utilization",
    "anthropic-ratelimit-unified-7d-reset",
    "anthropic-ratelimit-unified-status",
    "anthropic-ratelimit-unified-overage-utilization",
    "anthropic-ratelimit-unified-overage-reset",
};
static const size_t NHDRS = sizeof HDRS / sizeof HDRS[0];

static WifiConfig               s_cfg;
static volatile uint32_t        s_gen = 1;
static volatile poller_phase_t  s_phase = POLLER_IDLE;
static volatile poller_err_t    s_err = PERR_NONE;
static volatile int             s_err_code = 0;
static volatile bool            s_portal_req = false;
static volatile bool            s_success = false;
static volatile bool            s_last_ok = false;
static SemaphoreHandle_t        s_mutex;
// One hand-off slot per account, so back-to-back polls of several accounts
// never overwrite a payload the loop task has not taken yet.
static char                     s_payload[MAX_ACCOUNTS][384];
static volatile bool            s_payload_ready[MAX_ACCOUNTS] = {};

static void set_phase(poller_phase_t ph) { if (s_phase != ph) { s_phase = ph; s_gen = s_gen + 1; } }
static void set_err(poller_err_t e, int code = 0) {
    if (s_err != e || s_err_code != code) { s_err = e; s_err_code = code; s_gen = s_gen + 1; }
}

// Route big mbedTLS buffers (TLS record buffers are 16 KB each) to PSRAM so
// NimBLE and the TLS session can coexist in internal SRAM.
static void* tls_calloc(size_t n, size_t sz) {
    void* p = nullptr;
    if (n * sz >= 512) p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p)            p = heap_caps_calloc(n, sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return p;
}

// Tags `json` (an object from usage_payload_build) with the account slot and
// name — {"a":i,"n":"…",<rest>} — so the firmware can keep accounts apart.
// Names are sanitised at provisioning time (no '"' or '\\'), so no escaping.
static void publish(int i, const char* json) {
    char lb[ACCOUNT_NAME_LEN + 8];
    const char* name = prov_account_label(s_cfg, i, lb, sizeof lb);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    snprintf(s_payload[i], sizeof s_payload[i], "{\"a\":%d,\"n\":\"%s\",%s", i, name, json + 1);
    s_payload_ready[i] = true;
    xSemaphoreGive(s_mutex);
}

// Per-account failure (bad token, API error…): tell that account's screen why,
// without touching the other accounts.
static void publish_error(int i, const char* why) {
    char j[64];
    snprintf(j, sizeof j, "{\"ok\":false,\"e\":\"%s\"}", why);
    publish(i, j);
}

// One API round-trip. Returns true when a usable payload was published.

// The "UTC+0" provisioning choice means UK/Ireland: apply GMT/BST so reset
// times follow daylight saving. Other choices stay fixed offsets.
static const char* UK_POSIX_TZ = "GMT0BST,M3.5.0/1,M10.5.0";
static int effective_tz_minutes(long now_utc) {
    if (s_cfg.tz_minutes != 0) return s_cfg.tz_minutes;
    time_t t = (time_t)now_utc;
    struct tm lt; localtime_r(&t, &lt);
    return lt.tm_isdst > 0 ? 60 : 0;
}

static bool poll_once(int i) {
    const char* token = s_cfg.acct[i].token;
    WiFiClientSecure tls;
    tls.setCACert(GTS_ROOT_R4_CA);
    tls.setHandshakeTimeout(15);            // seconds; default 120 s would park the task
    HTTPClient http;
    http.setTimeout(15000);
    http.setReuse(false);
    if (!http.begin(tls, API_URL)) { set_err(PERR_TLS); return false; }
    http.addHeader("Authorization", String("Bearer ") + token);
    http.addHeader("anthropic-version", "2023-06-01");
    http.addHeader("anthropic-beta", "oauth-2025-04-20");
    http.addHeader("Content-Type", "application/json");
    http.setUserAgent("Clawdmeter-wifi/1.0");
    http.collectHeaders(HDRS, NHDRS);

    int code = http.POST((uint8_t*)API_BODY, strlen(API_BODY));
    if (code <= 0) { http.end(); set_err(code == HTTPC_ERROR_CONNECTION_REFUSED || code == HTTPC_ERROR_CONNECTION_LOST ? PERR_NO_NETWORK : PERR_TLS, code); return false; }

    String v[NHDRS];
    for (size_t i = 0; i < NHDRS; i++) v[i] = http.header(HDRS[i]);   // must read before end()
    http.end();

    // Rate-limit headers arrive on 200 *and* on 429 (limit exceeded); use both.
    if (code == 401) { set_err(PERR_BAD_TOKEN, code); publish_error(i, "Bad token (401)"); return false; }
    if (code != 200 && code != 429) {
        set_err(PERR_API, code);
        char why[24]; snprintf(why, sizeof why, "API error %d", code);
        publish_error(i, why);
        return false;
    }

    RateLimitHeaders h = { v[0].c_str(), v[1].c_str(), v[2].c_str(), v[3].c_str(),
                           v[4].c_str(), v[5].c_str(), v[6].c_str(), v[7].c_str() };
    long now = (long)time(nullptr);
    PayloadOptions o = { now, effective_tz_minutes(now), s_cfg.hour_fmt };
    char out[320];
    if (!usage_payload_build(h, o, out, sizeof out)) { set_err(PERR_NO_HEADERS, code); publish_error(i, "No usage headers"); return false; }
    publish(i, out);
    set_err(code == 429 ? PERR_RATE_LIMITED : PERR_NONE, code);
    Serial.printf("wifi: poll ok acct %d (%d) heap=%u psram=%u stack_free=%u\n", i + 1, code,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        (unsigned)uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t));
    return true;
}

// Run the hotspot until the form is saved (device restarts), the user presses
// the PWR gesture again, or it sits unattended for PORTAL_IDLE_EXIT_MS while
// WiFi credentials exist. The timeout matters after a power cut: the board
// boots before the router does, and must not stay an open AP forever.
static void run_portal() {
    set_phase(POLLER_PORTAL);
    if (WiFi.getMode() & WIFI_MODE_STA) WiFi.disconnect(false);
    portal_start(s_cfg);
    vTaskDelay(pdMS_TO_TICKS(1500));   // let setup()'s own prints finish — USB-CDC writes from two cores collide
    Serial.printf("portal: hotspot \"Clawdmeter\" up at %s\n", WiFi.softAPIP().toString().c_str());
    s_portal_req = false;
    uint32_t idle_since = millis();
    for (;;) {
        portal_tick();
        vTaskDelay(pdMS_TO_TICKS(5));
        if (WiFi.softAPgetStationNum() > 0) idle_since = millis();   // someone is on it; stay
        bool gesture = s_portal_req;
        bool timed_out = prov_has_wifi(s_cfg) && (millis() - idle_since > PORTAL_IDLE_EXIT_MS);
        if (gesture || timed_out) {
            Serial.printf("portal: closing (%s)\n", gesture ? "gesture" : "unattended");
            s_portal_req = false;
            portal_stop();
            WiFi.mode(WIFI_STA);
            return;
        }
    }
}

static void task(void*) {
    if (!prov_has_wifi(s_cfg)) run_portal();   // first boot: nothing to connect to

    WiFi.mode(WIFI_STA);
    WiFi.setHostname("clawdmeter");
    // Each account polls on its own schedule and backs off on its own, so one
    // revoked token never slows the others down.
    uint32_t interval[MAX_ACCOUNTS];
    uint32_t due[MAX_ACCOUNTS];
    bool     acct_ok[MAX_ACCOUNTS];
    for (int i = 0; i < MAX_ACCOUNTS; i++) { interval[i] = POLL_MS_MIN; due[i] = 0; acct_ok[i] = false; }
    uint32_t reconnect_wait = RECONNECT_MS_MIN;
    int conn_fails = 0;

    for (;;) {
        if (s_portal_req) { run_portal(); conn_fails = 0; reconnect_wait = RECONNECT_MS_MIN; }

        if (WiFi.status() != WL_CONNECTED) {
            set_phase(POLLER_CONNECTING);
            WiFi.begin(s_cfg.ssid, s_cfg.pass);
            uint32_t t0 = millis();
            while (WiFi.status() != WL_CONNECTED && millis() - t0 < CONNECT_TIMEOUT_MS && !s_portal_req)
                vTaskDelay(pdMS_TO_TICKS(100));
            if (WiFi.status() != WL_CONNECTED) {
                set_err(PERR_NO_NETWORK);
                conn_fails++;
                Serial.printf("wifi: connect failed (status %d, attempt %d)\n", (int)WiFi.status(), conn_fails);
                // Only credentials that have NEVER worked send us back to the
                // portal (wrong password / typo). Known-good credentials just
                // keep retrying — the router is probably rebooting.
                if (!s_cfg.ever_ok && conn_fails >= CONNECT_FAILS_TO_PORTAL) { run_portal(); conn_fails = 0; continue; }
                vTaskDelay(pdMS_TO_TICKS(reconnect_wait));
                reconnect_wait = reconnect_wait * 2 > RECONNECT_MS_MAX ? RECONNECT_MS_MAX : reconnect_wait * 2;
                continue;
            }
            conn_fails = 0;
            reconnect_wait = RECONNECT_MS_MIN;
            Serial.printf("wifi: connected to %s ip=%s\n", s_cfg.ssid, WiFi.localIP().toString().c_str());
            if (!s_cfg.ever_ok) { s_cfg.ever_ok = true; prov_save(s_cfg); }
            configTime(0, 0, "pool.ntp.org", "time.google.com");
            setenv("TZ", UK_POSIX_TZ, 1);   // for effective_tz_minutes(); SNTP itself stays UTC
            tzset();
        }

        if (time(nullptr) < SANE_EPOCH) {
            set_phase(POLLER_WAIT_TIME);
            set_err(PERR_WAIT_TIME);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        set_phase(POLLER_POLLING);
        if (!prov_has_token(s_cfg)) {
            set_err(PERR_NO_TOKEN);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        const int n = prov_account_count(s_cfg);
        const uint32_t now = millis();
        bool polled = false;
        for (int i = 0; i < n && !s_portal_req; i++) {
            if ((int32_t)(now - due[i]) < 0 && due[i] != 0) continue;
            bool ok = poll_once(i);
            polled = true;
            acct_ok[i] = ok;
            if (ok) { s_success = true; interval[i] = POLL_MS_MIN; }
            else {
                interval[i] = interval[i] * 2 > POLL_MS_MAX ? POLL_MS_MAX : interval[i] * 2;
                Serial.printf("wifi: poll failed acct %d (err %d code %d), next in %lus heap=%u largest=%u min=%u\n",
                              i + 1, (int)s_err, (int)s_err_code, (unsigned long)(interval[i] / 1000),
                              (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                              (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
            }
            due[i] = millis() + interval[i];
            if (due[i] == 0) due[i] = 1;   // 0 means "poll now"
        }
        if (polled) {
            // The link counts as up while any account is getting data; per-account
            // failures are shown on that account's own screen instead.
            bool any_ok = false;
            for (int i = 0; i < n; i++) any_ok |= acct_ok[i];
            s_last_ok = any_ok;
            if (any_ok && s_err != PERR_RATE_LIMITED) set_err(PERR_NONE);
            s_gen = s_gen + 1;
        }

        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

void poller_start(const WifiConfig& cfg) {
    s_cfg = cfg;
    s_mutex = xSemaphoreCreateMutex();
    mbedtls_platform_set_calloc_free(tls_calloc, free);
    // Stack stays in internal SRAM: WiFi init and NVS writes run flash
    // operations with the cache disabled, which a PSRAM-resident stack cannot
    // survive (the task silently stalled on hardware with a PSRAM stack). The
    // big TLS buffers still land in PSRAM via tls_calloc above.
    BaseType_t ok = xTaskCreatePinnedToCore(task, "wifi_poll", TASK_STACK_BYTES, nullptr, 1, nullptr, 0);
    if (ok != pdPASS) { set_err(PERR_TASK); Serial.println("wifi: poller task create failed"); }
}

void poller_request_portal(void)      { s_portal_req = true; }
uint32_t       poller_gen(void)       { return s_gen; }
poller_phase_t poller_phase(void)     { return s_phase; }
poller_err_t   poller_error(void)     { return s_err; }
int            poller_error_code(void){ return s_err_code; }
bool  poller_had_success(void)        { return s_success; }
bool  poller_last_poll_ok(void)       { return s_last_ok; }
bool poller_has_payload(void) {
    for (int i = 0; i < MAX_ACCOUNTS; i++) if (s_payload_ready[i]) return true;
    return false;
}

bool poller_take_payload(char* dst, size_t cap) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool had = false;
    for (int i = 0; i < MAX_ACCOUNTS && !had; i++) {
        if (!s_payload_ready[i]) continue;
        strncpy(dst, s_payload[i], cap - 1); dst[cap - 1] = '\0';
        s_payload_ready[i] = false;
        had = true;
    }
    xSemaphoreGive(s_mutex);
    return had;
}
