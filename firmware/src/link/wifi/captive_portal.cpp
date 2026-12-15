#include "link/wifi/captive_portal.h"
#include "link/wifi/provisioning.h"
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Update.h>

static WebServer* s_http = nullptr;
static DNSServer* s_dns  = nullptr;
static bool       s_active = false;
static WifiConfig s_cfg;
static IPAddress  s_ip(192, 168, 4, 1);
static volatile int s_update_pct = -1;   // -1 = no firmware upload in progress
static String     s_update_err;          // why the last upload was refused ("" = ok)

static const char PAGE_HEAD[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Clawdmeter setup</title>
<style>body{font-family:system-ui,sans-serif;background:#141413;color:#faf9f5;margin:0;padding:24px}
h1{font-size:22px;margin:0 0 4px}p{color:#b0aea5;margin:0 0 20px}label{display:block;margin:14px 0 6px}
input,select{width:100%;box-sizing:border-box;padding:12px;border-radius:8px;border:1px solid #444;background:#1f1e1d;color:#faf9f5;font-size:16px}
button{margin-top:22px;width:100%;padding:14px;border:0;border-radius:8px;background:#d97757;color:#141413;font-size:17px;font-weight:600}
small{color:#8a877f}code{color:#faf9f5}
fieldset{border:1px solid #333;border-radius:10px;margin:18px 0 0;padding:4px 14px 14px}legend{color:#b0aea5;padding:0 6px}
.rm{display:flex;align-items:center;gap:8px;margin-top:10px;color:#b0aea5}.rm input{width:auto}</style></head><body><h1>Clawdmeter</h1><p>Standalone WiFi setup</p><form method="POST" action="/save">)HTML";

static const char PAGE_TAIL[] PROGMEM = R"HTML(<button type="submit">Save &amp; connect</button>
<p style="margin-top:18px"><small>Token: run <code>claude setup-token</code> on a machine with Claude Code, signed in to that account, and paste the result (starts with sk-ant-oat01-). Tokens are stored on this device (plain flash) and sent only to api.anthropic.com. With more than one account, swipe left or right on the Usage screen to switch; the name shows at the top.</small></p>
</form>
<h1 style="margin-top:34px">Update firmware</h1>
<p>Upload <code>firmware.bin</code> (not firmware.factory.bin). Settings and accounts are kept. Takes about a minute; keep this page open until it says done.</p>
<form method="POST" action="/update" enctype="multipart/form-data">
<input type="file" name="fw" accept=".bin" required>
<button type="submit">Upload &amp; install</button></form>
</body></html>)HTML";

struct TzOpt { int mins; const char* label; };
static const TzOpt TZ_OPTS[] = {
    {-720,"UTC-12"},{-600,"UTC-10 Hawaii"},{-540,"UTC-9 Alaska"},{-480,"UTC-8 Pacific"},
    {-420,"UTC-7 Mountain"},{-360,"UTC-6 Central"},{-300,"UTC-5 Eastern"},{-240,"UTC-4 Atlantic"},
    {-180,"UTC-3"},{-120,"UTC-2"},{-60,"UTC-1"},{0,"UK/Ireland (GMT/BST, auto DST)"},{60,"UTC+1 Central Europe"},
    {120,"UTC+2"},{180,"UTC+3"},{240,"UTC+4"},{300,"UTC+5"},{330,"UTC+5:30 India"},{345,"UTC+5:45 Nepal"},
    {360,"UTC+6"},{420,"UTC+7"},{480,"UTC+8 China/Singapore"},{540,"UTC+9 Japan"},{570,"UTC+9:30 Adelaide"},
    {600,"UTC+10 Sydney"},{660,"UTC+11"},{720,"UTC+12 NZ"},{780,"UTC+13"},
};

// <select>s pre-select the stored values so re-provisioning for a new network
// does not silently reset the clock settings.
static void append_selects(String& page, int tz, int tf) {
    page += "<label>Timezone offset</label><select name=\"tz\">";
    bool matched = false;
    for (const TzOpt& o : TZ_OPTS) if (o.mins == tz) matched = true;
    for (const TzOpt& o : TZ_OPTS) {
        page += "<option value=\""; page += o.mins; page += "\"";
        if (o.mins == tz || (!matched && o.mins == 0)) page += " selected";
        page += ">"; page += o.label; page += "</option>";
    }
    page += "</select><label>Clock on usage screen</label><select name=\"tf\">";
    page += tf == 0  ? "<option value=\"0\" selected>Off</option>"      : "<option value=\"0\">Off</option>";
    page += tf == 24 ? "<option value=\"24\" selected>24-hour</option>" : "<option value=\"24\">24-hour</option>";
    page += tf == 12 ? "<option value=\"12\" selected>12-hour</option>" : "<option value=\"12\">12-hour</option>";
    page += "</select>";
}

static void html_escape(const char* in, String& out) {
    for (; *in; ++in) {
        switch (*in) {
            case '&': out += "&amp;"; break; case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;  case '"': out += "&quot;"; break;
            default: out += *in;
        }
    }
}

static void log_req();
static void handle_root() {
    log_req();
    String page; page.reserve(7168);
    page += FPSTR(PAGE_HEAD);
    page += "<label>WiFi network</label><input name=\"ssid\" required maxlength=\"32\" value=\"";
    html_escape(s_cfg.ssid, page);
    // Never echo the stored password: this is an open AP. Empty = keep current.
    page += "\"><label>WiFi password</label><input name=\"pass\" type=\"password\" maxlength=\"64\" placeholder=\"";
    page += s_cfg.pass[0] ? "(keep current password)" : "";
    page += "\">";
    // One block per account slot. Used slots are packed from 0, so showing the
    // used ones plus one empty slot is enough; the rest appear after saving.
    const int used = prov_account_count(s_cfg);
    const int shown = used < MAX_ACCOUNTS ? used + 1 : MAX_ACCOUNTS;
    for (int i = 0; i < shown; i++) {
        const WifiAccount& a = s_cfg.acct[i];
        char idx[4]; snprintf(idx, sizeof idx, "%d", i);
        page += "<fieldset><legend>Account "; page += (i + 1);
        page += (i >= used) ? (used ? " (add another)" : "") : "";
        page += "</legend><label>Name shown on the device</label><input name=\"n"; page += idx;
        page += "\" maxlength=\""; page += (ACCOUNT_NAME_LEN - 1); page += "\" placeholder=\"e.g. Work\" value=\"";
        html_escape(a.name, page);
        page += "\"><label>Anthropic token</label><input name=\"t"; page += idx;
        page += "\" maxlength=\"255\" autocomplete=\"off\" placeholder=\"";
        page += a.token[0] ? "(keep current token)" : "sk-ant-oat01-…";
        page += "\">";
        if (a.token[0]) {
            page += "<label class=\"rm\"><input type=\"checkbox\" name=\"x"; page += idx;
            page += "\" value=\"1\">Remove this account</label>";
        }
        page += "</fieldset>";
    }
    append_selects(page, s_cfg.tz_minutes, s_cfg.hour_fmt);
    page += FPSTR(PAGE_TAIL);
    uint32_t t0 = millis();
    s_http->send(200, "text/html", page);
    Serial.printf("portal: root sent %u bytes in %lu ms, client %s, heap=%u\n",
        (unsigned)page.length(), (unsigned long)(millis() - t0),
        s_http->client().connected() ? "open" : "closed", (unsigned)ESP.getFreeHeap());
}

static void copy_field(char* dst, size_t cap, const String& v) {
    strncpy(dst, v.c_str(), cap - 1);
    dst[cap - 1] = '\0';
}

static void handle_save() {
    log_req();
    // WebServer::arg() URL-decodes form bodies, so &, +, % and quotes in a
    // password arrive verbatim.
    String ssid = s_http->arg("ssid"); ssid.trim();
    if (!ssid.length()) { s_http->send(400, "text/plain", "WiFi network name is required"); return; }
    WifiConfig c = s_cfg;
    String pass = s_http->arg("pass");
    bool creds_changed = (ssid != s_cfg.ssid) || (pass.length() > 0);
    copy_field(c.ssid, sizeof c.ssid, ssid);
    if (pass.length()) copy_field(c.pass, sizeof c.pass, pass);     // empty = keep existing
    for (int i = 0; i < MAX_ACCOUNTS; i++) {
        char k[4];
        snprintf(k, sizeof k, "x%d", i);
        if (s_http->arg(k) == "1") { memset(&c.acct[i], 0, sizeof c.acct[i]); continue; }
        snprintf(k, sizeof k, "t%d", i);
        String tok = s_http->arg(k); tok.trim();
        if (tok.length()) copy_field(c.acct[i].token, sizeof c.acct[i].token, tok);   // empty = keep existing
        snprintf(k, sizeof k, "n%d", i);
        if (s_http->hasArg(k)) prov_set_name(c.acct[i].name, s_http->arg(k).c_str());
        if (!c.acct[i].token[0]) c.acct[i].name[0] = '\0';   // a name alone is not an account
    }
    prov_compact(&c);
    c.tz_minutes = s_http->arg("tz").toInt();
    int tf = s_http->arg("tf").toInt(); c.hour_fmt = (tf == 12 || tf == 24) ? tf : 0;
    if (creds_changed) c.ever_ok = false;   // new credentials must prove themselves again
    prov_save(c);
    s_http->send(200, "text/html",
        "<!doctype html><body style=\"font-family:system-ui;background:#141413;color:#faf9f5;padding:24px\">"
        "<h1>Saved</h1><p>Clawdmeter is rebooting and joining your WiFi. You can close this page.</p></body>");
    delay(800);
    ESP.restart();
}

// ---- Firmware upload (OTA) ----
// Header checks on the first chunk, so a wrong file is refused before anything
// is written: ESP image magic, ESP32-S3 chip id, and the app descriptor that
// only application images carry (rejects firmware.factory.bin, whose first
// image is the bootloader).
static bool fw_header_ok(const uint8_t* b, size_t n) {
    if (n < 40) { s_update_err = "File too small"; return false; }
    if (b[0] != 0xE9) { s_update_err = "Not an ESP32 firmware image"; return false; }
    uint16_t chip = (uint16_t)b[12] | ((uint16_t)b[13] << 8);
    if (chip != 9 /* ESP_CHIP_ID_ESP32S3 */) { s_update_err = "Firmware is for a different chip (need ESP32-S3)"; return false; }
    uint32_t magic = (uint32_t)b[32] | ((uint32_t)b[33] << 8) | ((uint32_t)b[34] << 16) | ((uint32_t)b[35] << 24);
    if (magic != 0xABCD5432) { s_update_err = "Not an app image - upload firmware.bin, not firmware.factory.bin"; return false; }
    return true;
}

static void handle_update_upload() {
    HTTPUpload& up = s_http->upload();
    switch (up.status) {
        case UPLOAD_FILE_START:
            Serial.printf("portal: firmware upload \"%s\" started\n", up.filename.c_str());
            s_update_err = "";
            s_update_pct = 0;
            break;
        case UPLOAD_FILE_WRITE:
            if (s_update_err.length()) break;                 // already refused; drain the rest
            if (!Update.isRunning()) {
                if (!fw_header_ok(up.buf, up.currentSize)) { Serial.printf("portal: upload refused: %s\n", s_update_err.c_str()); break; }
                if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) { s_update_err = Update.errorString(); break; }
            }
            if (Update.write(up.buf, up.currentSize) != up.currentSize) { s_update_err = Update.errorString(); Update.abort(); break; }
            {
                int total = s_http->clientContentLength();
                if (total > 0) {
                    int pct = (int)((uint64_t)up.totalSize * 100 / (uint32_t)total);
                    s_update_pct = pct > 99 ? 99 : pct;
                }
            }
            break;
        case UPLOAD_FILE_END:
            if (s_update_err.length()) break;
            if (!Update.isRunning()) { s_update_err = "Empty file"; break; }
            // end(true) verifies the image (incl. its SHA-256) and only then
            // points the bootloader at the new slot.
            if (!Update.end(true)) s_update_err = Update.errorString();
            else Serial.printf("portal: firmware written (%u bytes)\n", (unsigned)up.totalSize);
            break;
        case UPLOAD_FILE_ABORTED:
            if (Update.isRunning()) Update.abort();
            s_update_err = "Upload interrupted";
            break;
    }
}

static void handle_update_done() {
    log_req();
    const bool ok = s_update_err.length() == 0 && !Update.hasError() && Update.isFinished();
    String page = "<!doctype html><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                  "<body style=\"font-family:system-ui;background:#141413;color:#faf9f5;padding:24px\">";
    if (ok) {
        page += "<h1>Done</h1><p>Firmware installed. Clawdmeter is restarting into it and will rejoin your WiFi. You can close this page.</p></body>";
        s_http->send(200, "text/html", page);
        s_update_pct = 100;
        delay(800);
        ESP.restart();
        return;
    }
    s_update_pct = -1;
    page += "<h1>Update failed</h1><p>";
    html_escape(s_update_err.length() ? s_update_err.c_str() : "Unknown error", page);
    page += "</p><p>Nothing was changed; the current firmware keeps running.</p><p><a style=\"color:#d97757\" href=\"/\">Back</a></p></body>";
    s_http->send(400, "text/html", page);
}

int portal_update_pct(void) { return s_update_pct; }

static void log_req() {
    Serial.printf("portal: %s %s from %s\n",
        s_http->method() == HTTP_POST ? "POST" : "GET",
        s_http->uri().c_str(), s_http->client().remoteIP().toString().c_str());
}

static void on_ap_event(WiFiEvent_t ev, WiFiEventInfo_t info) {
    if (ev == ARDUINO_EVENT_WIFI_AP_STACONNECTED)
        Serial.println("portal: station joined");
    else if (ev == ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED)
        Serial.printf("portal: station got IP %s\n", IPAddress(info.wifi_ap_staipassigned.ip.addr).toString().c_str());
    else if (ev == ARDUINO_EVENT_WIFI_AP_STADISCONNECTED)
        Serial.println("portal: station left");
}

static void handle_redirect() {
    log_req();
    s_http->sendHeader("Location", "http://192.168.4.1/", true);
    s_http->send(302, "text/plain", "");
}

void portal_start(const WifiConfig& current) {
    if (s_active) return;
    s_cfg = current;
    static bool ev_hooked = false;
    if (!ev_hooked) { WiFi.onEvent(on_ap_event); ev_hooked = true; }
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAPConfig(s_ip, s_ip, IPAddress(255, 255, 255, 0));
    WiFi.softAP("Clawdmeter");
    s_dns = new DNSServer();
    s_dns->setErrorReplyCode(DNSReplyCode::NoError);
    s_dns->start(53, "*", s_ip);
    s_http = new WebServer(80);
    s_http->on("/", HTTP_GET, handle_root);
    s_http->on("/save", HTTP_POST, handle_save);
    s_http->on("/update", HTTP_POST, handle_update_done, handle_update_upload);
    // OS captive-portal probes → redirect so the "sign in" sheet appears
    s_http->on("/generate_204", handle_redirect);        // Android
    s_http->on("/gen_204", handle_redirect);
    s_http->on("/hotspot-detect.html", handle_redirect); // iOS / macOS
    s_http->on("/library/test/success.html", handle_redirect);
    s_http->on("/connecttest.txt", handle_redirect);     // Windows
    s_http->on("/ncsi.txt", handle_redirect);
    s_http->on("/redirect", handle_redirect);
    s_http->onNotFound(handle_redirect);
    s_http->begin();
    s_active = true;
}

void portal_tick(void) {
    if (!s_active) return;
    s_dns->processNextRequest();
    s_http->handleClient();
}

void portal_stop(void) {
    if (!s_active) return;
    s_http->stop(); delete s_http; s_http = nullptr;
    s_dns->stop();  delete s_dns;  s_dns  = nullptr;
    WiFi.softAPdisconnect(true);
    s_active = false;
}

bool portal_active(void) { return s_active; }
