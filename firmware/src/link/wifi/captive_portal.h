#pragma once
#include <stdbool.h>
struct WifiConfig;

// First-run / re-provisioning hotspot. SSID "Clawdmeter", open, 192.168.4.1.
// Any hostname resolves to the portal (DNS wildcard) and the OS captive-portal
// probe URLs redirect to "/", so phones pop the "sign in to network" sheet.
// POST /save writes NVS and restarts the device. POST /update takes a
// firmware.bin upload (app image only), writes it to the spare OTA slot and
// restarts into it — so updates need no USB cable. Only reachable while the
// hotspot is open, which takes the physical PWR gesture.
void portal_start(const WifiConfig& current);
void portal_tick(void);
void portal_stop(void);
bool portal_active(void);

// Firmware upload progress for the on-screen hint: -1 when no upload is
// running, else 0..100.
int  portal_update_pct(void);
