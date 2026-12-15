#pragma once
#include <stdbool.h>
#include "data.h"   // MAX_ACCOUNTS, ACCOUNT_NAME_LEN

// One Claude account: a long-lived `claude setup-token` plus a short label
// shown on the device. An empty token means the slot is unused.
struct WifiAccount {
    char name[ACCOUNT_NAME_LEN];
    char token[256];
};

// On-device credentials for the WiFi link. Stored in NVS via Preferences
// (namespace "wifi"). Slot 0's token keeps the original "token" key, so a
// device provisioned before multi-account support keeps working after an
// app-only flash.
struct WifiConfig {
    char ssid[33];
    char pass[65];
    WifiAccount acct[MAX_ACCOUNTS];   // used slots are packed from index 0
    int  tz_minutes;   // local offset east of UTC; default 0
    int  hour_fmt;     // 0 = clock off, 12 or 24
    bool ever_ok;      // these WiFi credentials have connected at least once
};

void prov_load(WifiConfig* out);
void prov_save(const WifiConfig& c);
void prov_clear(void);
bool prov_has_wifi(const WifiConfig& c);
bool prov_has_token(const WifiConfig& c);          // any account has a token
int  prov_account_count(const WifiConfig& c);      // used slots (packed)
// Name to show for slot i: the stored name, or "Account <i+1>" when blank.
const char* prov_account_label(const WifiConfig& c, int i, char* buf, int cap);
// Copy a user-supplied name, keeping printable ASCII except '"' and '\\' (the
// fonts are ASCII-only and the name is embedded in JSON), trimmed.
void prov_set_name(char* dst, const char* src);
// Drop empty slots so used accounts are contiguous from index 0.
void prov_compact(WifiConfig* c);

// Serial provisioning: "ssid <s>", "pass <s>", "token[N] <s>", "name[N] <s>",
// "forget<N>", "tz <mins>", "hourfmt <0|12|24>", "status", "wifi-reset".
// N is 1..MAX_ACCOUNTS (omitted = 1). Mutates and saves *cfg.
// Returns true when the line was recognised.
bool prov_handle_serial(const char* line, WifiConfig* cfg);
