# WeatherXM Gateway Firmware (WG1200)

This repository contains the open-source firmware for the **WeatherXM WG1200 Gateway** (D1 & D2 — ESP32-S3 with 480×480 TFT LCD and SX1262 LoRa radio).

### Documentation
* **Custom / Community Firmware Guide:** [`CUSTOM_FIRMWARE.md`](CUSTOM_FIRMWARE.md) — build, customize, and flash Open Edition firmware.
* **Community Firmware Unlock Plan:** [`docs/community-firmware-unlock.md`](docs/community-firmware-unlock.md) — authenticated owner unlock, signed chainloader, and [flasher.weatherxm.com](https://flasher.weatherxm.com).
* **ESP32-S3 QEMU Virtual LCD & Web Console Simulator:** [`qemu_ui/README.md`](qemu_ui/README.md) — run the real WG1200 480×480 LVGL UI and `v0.9.3` Web Console in QEMU without hardware (`tools/run_wg1200_qemu_ui.py`).
* **Communications Architecture & Timing Flow:** [`docs/communications_flow.md`](docs/communications_flow.md)
* **SD Weather History & Aggregation:** [`docs/sd_weather_storage.md`](docs/sd_weather_storage.md)
* **Pairing Lifecycle & WS1300 Flow:** [`docs/pairing_states.md`](docs/pairing_states.md) · [`docs/ws1300_pairing_flow.md`](docs/ws1300_pairing_flow.md)
* **Meshtastic Integration:** [`docs/meshtastic_integration.md`](docs/meshtastic_integration.md)
* **Release Changelog:** [`CHANGELOG.md`](CHANGELOG.md)

---

<!-- RELEASE_SUMMARY_START -->
## What's New in `v0.9.3` (2026-12-06)

> **Latest Release:** [`v0.9.3`](https://github.com/WeatherXM/wg1200-firmware/releases/tag/v0.9.3) · **Web Flasher (signed builds):** [flasher.weatherxm.com](https://flasher.weatherxm.com) · **Full History:** [`CHANGELOG.md`](CHANGELOG.md)

Includes the experimental 0.9.2 Web Console and AI changes; the previous stable release was 0.9.1.

#### Web Console and touchscreen
- Weather-first Home, Station & Radio Hub and a unified Control Center reorganize readings, station discovery, channel scanning, wind units and device settings. TFT and Web views share Branding v1.2 weather colors; the Web Console adds light/dark themes and the active tab title. The TFT rain footer shows daily rate and maximum.
- The AI Assistants tab separates connection methods with instant toggles. The Display Testbench previews layouts, chimes the buzzer, and pushes a live AI nowcast or custom prompt to the screen.

#### AI connections
- Cloud MCP bridge protocol 2 supports OAuth onboarding, a copyable MCP URL and unpairing. Start at **Settings → Connect AI** on the touchscreen for a pairing code; the QR overlay can be dismissed and expires. The Connected AI Assistants roster shows active clients and lets you revoke one without unpairing the others.
- Cloud `display.draw_image` fetches images over HTTPS only, and the Cloud bridge device token is sent in the `Authorization` header instead of the WebSocket URL query. A gateway paired on 0.9.1 stays paired after the update.
- AI Forecast uses the FACT-selected quick action and cached location. OpenClaw routes autonomous requests by session, logs gateway acknowledgments, clears spent setup codes and avoids unnecessary reconnects on unchanged settings. Updated LAN/camera and Home Assistant setup examples.

#### Station and connectivity fixes
- Restored the five-phase station-loss fallback and automatic re-latch. The REST API now returns the correct wind direction and station battery status for WS1001/WS1300.
- Clean builds keep WebSocket task stacks in PSRAM. TLS now verifies Cloudflare's cross-signed GTS Root R4 chains, in debug builds as well as release.
- The Cloud bridge WebSocket task classifies incoming messages without building a JSON tree in internal RAM, refuses messages over 64 KB before buffering them, and a stalled pairing write now fails after 5 s instead of blocking.

#### Open Edition and Proof of Location
- ThingsBoard can declare a locked gateway Open Edition with the shared attribute `open_edition` (JSON bool). The value is stored in NVS (`tb_open_ed`), applies without a reboot and is written only when it changes. A response without the key, or with a non-bool value, leaves the stored value alone.
- `Settings::is_open_edition()` is now true for an Open build, an unlocked gateway (`EFUSE_BLK_KEY5 != 0`) or a ThingsBoard-declared one. The new `Settings::is_unlocked()` and `wxm_is_unlocked_efuse()` report the eFuse state alone. "Share data" (`/toggle_mqtt`) follows `is_open_edition()`.
- `/status` and `/api/v1/info` report `is_unlocked` next to `edition` and `is_open_edition`.
- A `pol_reason` of `UNLOCKED_OPEN_EDITION`, or any reason this firmware does not know, now shows "Location not Verified" instead of the green "Location Verified" tile.

#### Fixed — internal DMA SRAM headroom (`free_dma_bytes` 15 KB -> 92 KB, AI-enabled units 11.5 KB -> 83 KB)
- **LVGL heap moved to PSRAM (`components/lvgl/wxm_lv_mem.h`, `CONFIG_LV_MEM_CUSTOM_INCLUDE`):** LVGL allocated with plain `malloc()`, and `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=2048` serves every allocation below 2 KB from internal RAM. The whole widget tree (~76 KB, measured per caller on a bench unit) therefore sat in internal DMA-capable SRAM, and the UI added after shipped 0.9.1 (Settings -> Connect AI and the other new widgets and their draw buffers, ~2.3 KB) plus two Cloud bridge semaphores and 176 B of static data account for the ~2.8 KB lost since then. LVGL now allocates PSRAM-first with internal RAM as fallback.
- **OpenClaw WebSocket buffers moved to PSRAM (`CONFIG_ESP_OPENCLAW_NODE_TRANSPORT_BUFFER_SIZE=4096`):** at 2048 B the rx and tx buffers were both internal while the node was enabled.
- **QA gate (`tools/wg1200_qa_gate.py`, `tools/wg1200_qa_baseline.json`):** static check that the compiled `lv_mem.c` allocates PSRAM-first, floors recalibrated on two bench units (plain and AI-enabled), and the internal-SRAM watermark floor moved into the baseline file.
<!-- RELEASE_SUMMARY_END -->

---

## Local Web Console & REST API (`http://<gateway-ip>/`)

Every WG1200 gateway serves a built-in, gzip-compressed local web console (`v0.9.3`) over HTTP with mDNS discovery (`_weatherxm._tcp`), **Branding v1.2 Dark & Light themes**, real-time weather charts, microSD history management, bidirectional LCD ↔ Web unit synchronization, **AI Assistants & Cloud MCP proto-2 OAuth (Claude, ChatGPT, OpenClaw, Home Assistant, `/SKILL.md`, `/llms.txt`, Display Testbench)**, Meshtastic / MeshCore mesh configuration, radio safety guards, and live LoRa packet inspection.

### Web Console Tabs (`v0.9.3` — WeatherXM Edition)

| 1. Live Dashboard | 2. AI & Agents (Cloud MCP / OpenClaw / HA) | 3. 24h History & SD Card | 4. System Settings & OTA |
| :---: | :---: | :---: | :---: |
| <a href="docs/images/qemu/web_console_home.png"><img src="docs/images/qemu/web_console_home.png" alt="Dashboard Tab (v0.9.3)" width="220"></a> | <a href="docs/images/qemu/web_console_openclaw.png"><img src="docs/images/qemu/web_console_openclaw.png" alt="AI & Agents Tab (v0.9.3)" width="220"></a> | <a href="docs/images/qemu/web_console_history.png"><img src="docs/images/qemu/web_console_history.png" alt="History & SD Card Tab (v0.9.3)" width="220"></a> | <a href="docs/images/qemu/web_console_settings.png"><img src="docs/images/qemu/web_console_settings.png" alt="System Settings Tab (v0.9.3)" width="220"></a> |
| Weather-first Home, Live Weather hero, unified station status, daily rain accumulation, and 15-min live multi-axis trends. | Connected AI Assistants roster, Cloud MCP proto-2 OAuth, touchscreen `Settings → Connect AI` QR pairing, OpenClaw node, and Display Testbench. | 24-hour 5-min historical trends with hourly prevailing wind ribbon and microSD CSV management. | Share data with WeatherXM toggle, Wi-Fi OTA update, bidirectional Web ↔ LCD display units sync, and local storage diagnostics. |

<details>
<summary><strong>📸 Expand Full-Page Web Console Screenshots (v0.9.3)</strong></summary>
<br>

#### 1. Dashboard — Live Weather & 15-Minute Weather Trends
<p align="center">
  <img src="docs/images/qemu/web_console_home.png" alt="WG1200 Dashboard Tab (v0.9.3)" width="90%">
</p>

#### 2. AI & Agents — Connected AI Assistants, Cloud MCP, OpenClaw & Display Testbench
<p align="center">
  <img src="docs/images/qemu/web_console_openclaw.png" alt="WG1200 AI & Agents Tab (v0.9.3)" width="90%">
</p>

#### 3. History — 24-Hour Historical Weather Trends & microSD Management
<p align="center">
  <img src="docs/images/qemu/web_console_history.png" alt="WG1200 History Tab (v0.9.3)" width="90%">
</p>

#### 4. System Settings — Data Sharing, OTA, Units Sync & Local Storage
<p align="center">
  <img src="docs/images/qemu/web_console_settings.png" alt="WG1200 System Settings Tab (v0.9.3)" width="90%">
</p>

</details>

---

## ESP32-S3 QEMU Virtual LCD & Web Console Simulator (No Hardware Required)

You can build and run the real WG1200 LVGL 480×480 TFT UI and HTTP Web Console directly inside Espressif's **`qemu-system-xtensa -M esp32s3`** emulator using the standalone `qemu_ui/` target and `tools/run_wg1200_qemu_ui.py` — no physical gateway, serial port, or flashing required.

### Virtual LCD Screenshots (Rendered in ESP32-S3 QEMU)

| Tiles Tab (Metric) | Detailed Trends Tab | Rewards Tab | Settings Tab |
| :---: | :---: | :---: | :---: |
| <a href="docs/images/qemu/tiles.png"><img src="docs/images/qemu/tiles.png" alt="QEMU Tiles Tab" width="210"></a> | <a href="docs/images/qemu/detailed.png"><img src="docs/images/qemu/detailed.png" alt="QEMU Detailed Tab" width="210"></a> | <a href="docs/images/qemu/crypto.png"><img src="docs/images/qemu/crypto.png" alt="QEMU Rewards Tab" width="210"></a> | <a href="docs/images/qemu/settings.png"><img src="docs/images/qemu/settings.png" alt="QEMU Settings Tab" width="210"></a> |

<details>
<summary><strong>📸 More QEMU Virtual LCD Views (Splash, Imperial Units, Low-Battery Alert, Wi-Fi Setup)</strong></summary>
<br>

| Boot Splash | Tiles (Imperial) | Low-Battery Alert | Wi-Fi Setup Mode |
| :---: | :---: | :---: | :---: |
| <a href="docs/images/qemu/splash.png"><img src="docs/images/qemu/splash.png" alt="QEMU Boot Splash" width="210"></a> | <a href="docs/images/qemu/tiles-imperial.png"><img src="docs/images/qemu/tiles-imperial.png" alt="QEMU Tiles Imperial" width="210"></a> | <a href="docs/images/qemu/alert-lowbat.png"><img src="docs/images/qemu/alert-lowbat.png" alt="QEMU Low Battery Alert" width="210"></a> | <a href="docs/images/qemu/wifi.png"><img src="docs/images/qemu/wifi.png" alt="QEMU Wi-Fi Setup" width="210"></a> |

</details>

### Quick Start

```bash
# Live 480x480 SDL window + local HTTP Web Console on http://127.0.0.1:18080/
python3 tools/run_wg1200_qemu_ui.py --web-port 18080

# Headless screenshot capture of all virtual LCD views
python3 tools/run_wg1200_qemu_ui.py --views all --out /tmp/wg1200-qemu-screens

# List all 23 available LCD views and Web Console views
python3 tools/run_wg1200_qemu_ui.py --list-views
```

See [`qemu_ui/README.md`](qemu_ui/README.md) for prerequisites (`qemu-system-xtensa`, PlatformIO ESP-IDF 6.0.1), UART CLI commands, and how `pre_check_config.py` keeps the QEMU LVGL/LCD config locked to `sdkconfig.wg1200_release`.

---

## Custom / Community firmware: designed for AI-driven development

The D2 firmware workflow is designed around a short **build → flash → inspect → change → repeat**
loop that can be driven by a developer, a script, or an AI coding agent.

The plan is to use **[flasher.weatherxm.com](https://flasher.weatherxm.com)** as the single
owner-facing firmware control point for D2 hardware:

- **WG1200:** firmware operations over USB / Web Serial. The current
  [`WeatherXM/web-flasher`](https://github.com/WeatherXM/web-flasher) already performs guarded
  browser flashing while preserving protected credentials and the factory recovery image.
- **WS1300:** firmware operations over Bluetooth LE DFU. The web flasher will add the WS1300 BLE
  path described in the [community firmware unlock plan](docs/community-firmware-unlock.md), so the
  station does not need a USB connection.
- **WS1300 Developer TUI:** [`WeatherXM/ws1300-firmware/tools/ws1300_dev_tui.py`](https://github.com/WeatherXM/ws1300-firmware/blob/main/tools/ws1300_dev_tui.py)
  already provides BLE discovery, shell access, diagnostics, MCUboot slot inspection and dual-core
  DFU, with headless `--scan`, `--cmd` and `--flash` modes for automation.

These interfaces are deliberately scriptable and machine-readable. A local AI agent or CI runner
can keep a **WG1200 attached over USB** and a **WS1300 reachable over BLE**, then:

1. change and build gateway/station firmware;
2. flash the WG1200 over USB;
3. flash the WS1300 over BLE DFU;
4. query the station shell and diagnostics;
5. inspect WG1200 serial output, local HTTP APIs and decoded station packets;
6. verify the change and iterate again.

That makes hardware-in-the-loop **AI CI/CD** practical without repeatedly opening devices,
connecting an SWD debugger, or moving firmware files by hand. Production-locked devices use the
one-way authenticated unlock and signed-chainloader process defined in
[`docs/community-firmware-unlock.md`](docs/community-firmware-unlock.md).

---

## 1. Hardware Target

### WeatherXM WG1200 Gateway (D1 & D2)
* **MCU**: ESP32-S3 (16 MB Flash, 8 MB Octal PSRAM)
* **Display**: 480×480 RGB TFT touch display (LVGL)
* **Radio**: SPI-connected SX1262 LoRa transceiver (WS1001 & WS1300 weather stations, Meshtastic / MeshCore)
* **Storage**: microSD card slot (local CSV weather history & diagnostics)
* **Power**: Mains / USB-C powered (continuous operation)

---

## 2. Requirements for Development

1. **VS Code with PlatformIO IDE Extension** (or `pio` command-line tool).
2. **WG1200 Hardware** (ESP32-S3 gateway with TFT LCD and SX1262 LoRa module) — or use the built-in **ESP32-S3 QEMU simulator** (`qemu_ui/`) with zero hardware.

---

## 3. How to Build & Flash

### Building Open / Community Edition (Default)

The repository builds an open, safe developer edition out of the box that **does not burn hardware eFuses** and uses NVS-based virtual keys:

```bash
# Clone the repository
git clone https://github.com/WeatherXM/wg1200-firmware.git
cd wg1200-firmware

# Build Open Edition (Default)
pio run -e wg1200_open

# Upload and monitor serial console
pio run -e wg1200_open -t upload -t monitor
```

The Open Edition defaults to the public WeatherXM development MQTT configuration in
[`main/include/env.build_env.h.template`](main/include/env.build_env.h.template).
System integrators can point the gateway at their own infrastructure by providing a local
`main/include/env.release.h` (gitignored) with their MQTT broker/DNS settings, or by adapting
the uploader/backend code for their deployment.

### Alternative Environments

* **Debug Build** (same open security policy, debug logging/optimization):
  ```bash
  pio run -e wg1200_debug -t upload
  ```
* **ESP32-S3 QEMU Simulator** (virtual 480×480 LCD + live Web Console, no hardware required):
  ```bash
  python3 tools/run_wg1200_qemu_ui.py --web-port 18080
  ```

---

## 4. Key Security & Operational Notes

* **eFuse Safety**: The default `wg1200_open` profile stores device keys in NVS (`wxm_virt`) and never touches physical eFuses. It is completely safe for standard development boards.
* **Station Authentication**: Default open pre-shared keys are provided in [`main/ws/supported/ws_1300/include/ws_1300_keys.h`](main/ws/supported/ws_1300/include/ws_1300_keys.h), enabling instant pairing with [WS1300 Open Edition firmware](https://github.com/WeatherXM/ws1300-firmware).
* **Production Manufacturing**: The `wg1200_production` environment is strictly reserved for WeatherXM internal factory manufacturing and burns permanent hardware eFuses.

See [`CUSTOM_FIRMWARE.md`](CUSTOM_FIRMWARE.md) for full custom firmware and private key instructions.

---

## 5. License

WeatherXM-authored source code is licensed under the Apache License, Version 2.0. Third-party components remain subject to their respective licenses; see [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) and [`LICENSE`](LICENSE).
