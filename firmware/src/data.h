#pragma once
#include <Arduino.h>

// Accounts the device can hold and switch between. Payloads carry their slot
// in "a" (0-based) and a display name in "n"; both are optional, so a
// single-account daemon/transport keeps working unchanged as slot 0.
#define MAX_ACCOUNTS 4
#define ACCOUNT_NAME_LEN 16   // incl. NUL — 15 printable ASCII chars

struct UsageData {
    float session_pct;       // utilization 0-100 (5h window Pro/Max; spending % Enterprise)
    int session_reset_mins;  // minutes until reset
    float weekly_pct;        // 7-day utilization (Pro/Max only; 0 for Enterprise)
    int weekly_reset_mins;   // minutes until weekly reset (Pro/Max only)
    char status[16];         // "allowed", "limited", etc.
    bool chime;              // play the session-reset chime; false unless daemon opts in
    bool enterprise;         // true = Enterprise spending-limit account
    int time_pct;            // 0-100: fraction of billing period elapsed (Enterprise)
    int period_days;         // total billing period length in days (Enterprise)
    char reset_date[12];     // formatted reset date e.g. "Jul 1" (Enterprise)
    long clock_epoch;        // local wall-clock epoch (s) from daemon; 0 = not provided
    int  clock_fmt;          // 12 or 24 (hour format from daemon); defaults to 24
    int  account;            // slot 0..MAX_ACCOUNTS-1 ("a"); 0 when absent
    char name[ACCOUNT_NAME_LEN]; // display name ("n"); "" when absent
    char err[32];            // short reason when ok=false ("e"), e.g. "Bad token (401)"
    bool ok;                 // data parse succeeded
    bool valid;              // false until first successful parse
};
