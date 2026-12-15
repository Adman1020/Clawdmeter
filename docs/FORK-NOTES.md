# Fork notes

This fork adds UK GMT/BST daylight saving on top of PR #202 (standalone WiFi). See the top of the README for the summary.

## Remotes
- `origin`: this fork (Adman1020/Clawdmeter). Push here.
- `pr-author`: markmcgookin/Clawdmeter, source of `feature/wifi-link` (PR #202).
- `upstream`: HermannBjorgvin/Clawdmeter, the original project.

Branches: `feature/wifi-link` mirrors the PR branch; `local/london-tz` (default) is the PR plus this fork's commits. To pick up PR changes: `git fetch pr-author && git rebase pr-author/feature/wifi-link`, then `git push --force-with-lease origin local/london-tz`.

## Build and flash
- PlatformIO lives in a venv outside the repo (`~/.pio-venv`; needs `python3-venv`).
- `~/.pio-venv/bin/pio run -d firmware -e waveshare_amoled_216_wifi`
- Output: `firmware/.pio/build/waveshare_amoled_216_wifi/firmware.bin` (app only) and `firmware.factory.bin` (bootloader + partitions + app).
- **Updating a working device:** flash `firmware.bin` at offset **0x10000** with "Erase all flash" unticked. This keeps the WiFi, token and timezone stored in NVS.
- **First flash only:** `firmware.factory.bin` at 0x0. It is blank-padded across NVS (0x9000-0xE000), so it **wipes all saved settings** and you must re-provision. Flash from Chrome/Edge with https://espressif.github.io/esptool-js/ (WSL can't see USB without usbipd).
- If the port doesn't appear, hold BOOT while plugging in USB to enter download mode.
- **Updating over WiFi (no cable):** hold PWR 3 s, then release, to open the "Clawdmeter" hotspot. On a phone, join it, open 192.168.4.1 in the browser and use **Update firmware** at the bottom to upload `firmware.bin` (download it *before* joining the hotspot; the hotspot has no internet). The screen shows the percentage; the device restarts into the new firmware and keeps all settings. The device refuses `firmware.factory.bin`, non-ESP32-S3 images and anything that fails its checksum, and the old firmware keeps running if the upload fails. There is no automatic rollback if a new build crashes at boot. That needs a USB flash.
- **USB flash after a WiFi update:** a WiFi update installs into the second app slot (0x340000) and the bootloader remembers that. A later USB flash of `firmware.bin` at 0x10000 then looks like it did nothing. Also flash `boot_app0.bin` (from `~/.platformio/packages/framework-arduinoespressif32/tools/partitions/`) at **0xe000** in the same esptool-js session. That resets the slot choice and does not touch settings.
- Host tests: `pio test -e sim` needs SDL2. Without it, compile directly: `g++ -std=gnu++17 -Ifirmware/src firmware/test/test_usage_payload/test_main.cpp firmware/src/link/wifi/usage_payload.cpp`.
- Provisioning: join hotspot "Clawdmeter", open 192.168.4.1, enter 2.4 GHz WiFi, a `claude setup-token` token and "UK/Ireland (GMT/BST, auto DST)". Credentials live only in the device's NVS, never in this repo.

## Multiple accounts
WiFi builds hold up to 4 accounts (`MAX_ACCOUNTS` in `firmware/src/data.h`), each a name plus a token, set in the setup portal (hold PWR 3 s, then release, to reopen it) or over serial:
`token <t>` / `token2 <t>` … `token4 <t>`, `name <s>` / `name2 <s>` …, `forget2` (later accounts move up), `status` lists them, `show 2` switches the screen.
- NVS: slot 1 keeps the old `token` key; other slots use `token1..3`. Names are `name0..3`. Used slots are always packed from slot 1.
- Each account is polled every 60 s with its own backoff, so that's one tiny Haiku request per account per minute.
- Payloads gain `"a"` (slot, 0-based), `"n"` (name) and, on per-account failure, `{"ok":false,"e":"..."}`. All are optional, so the BLE daemon's single-account payloads still work as slot 0. The BLE daemon does not send multiple accounts yet. It could send one payload per `config_dirs` entry with `a`/`n` set.
- Chime fires on a session reset of any account. The splash's usage-rate animation follows the account on screen.
- Sim: `SIM_SCENARIO=sim/scenario-multi.jsonl`.

## Auto power-off
On battery (no USB), the device does a full PMU shutdown 10 minutes after the screen blanks (screen blanks after 30 min idle). Press PWR to wake it. Tune with `AUTOOFF_AFTER_SLEEP_MS` in `firmware/src/idle_cfg.h` (0 disables). Implemented via `power_hal_power_off()`; a no-op on boards without a PMU.

## Not done
- The six Copilot review findings on PR #202 (see `wifi-handoff.md`).
- Encrypting the stored token behind a PIN.

## Privacy
Commits use the GitHub noreply address. Keep it that way: `git config user.email` is set in this clone.
