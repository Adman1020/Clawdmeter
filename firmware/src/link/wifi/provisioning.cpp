#include "link/wifi/provisioning.h"
#include <Arduino.h>
#include <Preferences.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static const char* NS = "wifi";

// Slot 0 keeps the pre-multi-account key names.
static void tok_key(int i, char* k, size_t cap)  { if (i == 0) snprintf(k, cap, "token"); else snprintf(k, cap, "token%d", i); }
static void name_key(int i, char* k, size_t cap) { snprintf(k, cap, "name%d", i); }

void prov_load(WifiConfig* out) {
    memset(out, 0, sizeof *out);
    Preferences p;
    if (!p.begin(NS, /*readOnly=*/true)) return;   // namespace absent on first boot
    p.getString("ssid",  out->ssid,  sizeof out->ssid);
    p.getString("pass",  out->pass,  sizeof out->pass);
    char k[12];
    for (int i = 0; i < MAX_ACCOUNTS; i++) {
        tok_key(i, k, sizeof k);
        if (p.isKey(k)) p.getString(k, out->acct[i].token, sizeof out->acct[i].token);
        name_key(i, k, sizeof k);
        if (p.isKey(k)) p.getString(k, out->acct[i].name, sizeof out->acct[i].name);
    }
    out->tz_minutes = p.getInt("tz", 0);
    out->hour_fmt   = p.getInt("tf", 0);
    out->ever_ok    = p.getBool("ok", false);
    p.end();
    prov_compact(out);
}

void prov_save(const WifiConfig& c) {
    Preferences p;
    p.begin(NS, false);
    p.putString("ssid",  c.ssid);
    p.putString("pass",  c.pass);
    char k[12];
    for (int i = 0; i < MAX_ACCOUNTS; i++) {
        tok_key(i, k, sizeof k);
        if (c.acct[i].token[0]) p.putString(k, c.acct[i].token); else if (p.isKey(k)) p.remove(k);
        name_key(i, k, sizeof k);
        if (c.acct[i].name[0])  p.putString(k, c.acct[i].name);  else if (p.isKey(k)) p.remove(k);
    }
    p.putInt("tz", c.tz_minutes);
    p.putInt("tf", c.hour_fmt);
    p.putBool("ok", c.ever_ok);
    p.end();
}

void prov_clear(void) {
    Preferences p;
    p.begin(NS, false);
    p.clear();
    p.end();
}

bool prov_has_wifi(const WifiConfig& c)  { return c.ssid[0] != '\0'; }
bool prov_has_token(const WifiConfig& c) { return c.acct[0].token[0] != '\0'; }   // packed: slot 0 used iff any

int prov_account_count(const WifiConfig& c) {
    int n = 0;
    for (int i = 0; i < MAX_ACCOUNTS; i++) if (c.acct[i].token[0]) n++;
    return n;
}

const char* prov_account_label(const WifiConfig& c, int i, char* buf, int cap) {
    if (c.acct[i].name[0]) return c.acct[i].name;
    snprintf(buf, cap, "Account %d", i + 1);
    return buf;
}

void prov_set_name(char* dst, const char* src) {
    while (*src == ' ') src++;
    size_t n = 0;
    for (; *src && n < ACCOUNT_NAME_LEN - 1; ++src) {
        char ch = *src;
        if (ch < 0x20 || ch > 0x7E || ch == '"' || ch == '\\') continue;
        dst[n++] = ch;
    }
    while (n && dst[n-1] == ' ') n--;
    dst[n] = '\0';
}

void prov_compact(WifiConfig* c) {
    int w = 0;
    for (int r = 0; r < MAX_ACCOUNTS; r++) {
        if (!c->acct[r].token[0]) continue;
        if (w != r) c->acct[w] = c->acct[r];
        w++;
    }
    for (; w < MAX_ACCOUNTS; w++) memset(&c->acct[w], 0, sizeof c->acct[w]);
}

static void copy_arg(char* dst, size_t cap, const char* src) {
    while (*src == ' ') src++;
    strncpy(dst, src, cap - 1);
    dst[cap - 1] = '\0';
    size_t n = strlen(dst);
    while (n && (dst[n-1] == ' ' || dst[n-1] == '\t')) dst[--n] = '\0';
}

// Never prints a token itself — only its length and last 4 chars.
static void print_status(const WifiConfig& c) {
    Serial.printf("wifi: ssid=\"%s\" pass=%s tz=%+d min hourfmt=%d accounts=%d\n",
        c.ssid, c.pass[0] ? "set" : "unset", c.tz_minutes, c.hour_fmt, prov_account_count(c));
    for (int i = 0; i < MAX_ACCOUNTS; i++) {
        size_t tl = strlen(c.acct[i].token);
        if (!tl && !c.acct[i].name[0]) continue;
        char lb[ACCOUNT_NAME_LEN + 8];
        Serial.printf("  account %d: \"%s\" token=%s(%u chars%s%s)\n", i + 1,
            prov_account_label(c, i, lb, sizeof lb), tl ? "set" : "unset", (unsigned)tl,
            tl >= 4 ? ", ends " : "", tl >= 4 ? c.acct[i].token + tl - 4 : "");
    }
}

// Parses "<word>[N] <arg>" / "<word>N". Returns the 0-based slot, or -1 when
// the line does not start with `word` or N is out of range. *arg points at the
// text after the separating space ("" when none).
static int slot_cmd(const char* line, const char* word, const char** arg) {
    size_t wl = strlen(word);
    if (strncmp(line, word, wl) != 0) return -1;
    const char* p = line + wl;
    int n = 1;
    if (*p >= '1' && *p <= '9') { n = *p - '0'; p++; }
    if (*p != ' ' && *p != '\0') return -1;
    if (n < 1 || n > MAX_ACCOUNTS) return -1;
    *arg = (*p == ' ') ? p + 1 : p;
    return n - 1;
}

bool prov_handle_serial(const char* line, WifiConfig* cfg) {
    const char* arg;
    int i;
    if (strncmp(line, "ssid ", 5) == 0)    { copy_arg(cfg->ssid,  sizeof cfg->ssid,  line + 5); cfg->ever_ok = false; prov_save(*cfg); Serial.println("ssid saved — reboot to apply"); return true; }
    if (strncmp(line, "pass ", 5) == 0)    { copy_arg(cfg->pass,  sizeof cfg->pass,  line + 5); cfg->ever_ok = false; prov_save(*cfg); Serial.println("pass saved — reboot to apply"); return true; }
    if ((i = slot_cmd(line, "token", &arg)) >= 0 && *arg) {
        // Slots stay packed: a token for a slot past the used range lands in the next free one.
        int n = prov_account_count(*cfg);
        if (i > n) i = n;
        copy_arg(cfg->acct[i].token, sizeof cfg->acct[i].token, arg);
        prov_save(*cfg);
        Serial.printf("account %d token saved — reboot to apply\n", i + 1);
        return true;
    }
    if ((i = slot_cmd(line, "name", &arg)) >= 0 && *arg) {
        if (!cfg->acct[i].token[0]) { Serial.printf("account %d has no token yet — set token%d first\n", i + 1, i + 1); return true; }
        prov_set_name(cfg->acct[i].name, arg);
        prov_save(*cfg);
        Serial.printf("account %d name saved — reboot to apply\n", i + 1);
        return true;
    }
    if ((i = slot_cmd(line, "forget", &arg)) >= 0 && !*arg && line[6] != '\0') {
        memset(&cfg->acct[i], 0, sizeof cfg->acct[i]);
        prov_compact(cfg);
        prov_save(*cfg);
        Serial.printf("account %d removed (later accounts move up) — reboot to apply\n", i + 1);
        return true;
    }
    if (strncmp(line, "tz ", 3) == 0)      { cfg->tz_minutes = atoi(line + 3); prov_save(*cfg); Serial.printf("tz=%d saved\n", cfg->tz_minutes); return true; }
    if (strncmp(line, "hourfmt ", 8) == 0) { int v = atoi(line + 8); cfg->hour_fmt = (v == 12 || v == 24) ? v : 0; prov_save(*cfg); Serial.printf("hourfmt=%d saved\n", cfg->hour_fmt); return true; }
    if (strcmp(line, "status") == 0)       { print_status(*cfg); return true; }
    if (strcmp(line, "wifi-reset") == 0)   { prov_clear(); memset(cfg, 0, sizeof *cfg); Serial.println("wifi credentials cleared — rebooting"); delay(200); ESP.restart(); return true; }
    return false;
}
