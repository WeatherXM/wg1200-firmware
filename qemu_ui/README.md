# WG1200 virtual LCD & Web Server Console (QEMU only)

Runs the real WG1200 gateway 480x480 LCD UI and live `v0.9.4` HTTP Web Server
Console (`main/ws/web_server.cpp` over QEMU `openeth`) in Espressif's ESP32-S3
QEMU, in a live window/browser or as PNG screenshots, without physical hardware.

This project never produces a binary for a physical WG1200. It is a separate
PlatformIO project (env `wg1200_qemu`); `CONFIG_WXM_QEMU_TARGET` exists only in
its own Kconfig, and the firmware halts at boot unless it finds QEMU's signature
register. Nothing here touches a serial port, esptool or physical eFuses.

## Commands

Run from the repository root.

```sh
# Live 480x480 SDL window + live Web Server Console at http://127.0.0.1:18080/
python3 tools/run_wg1200_qemu_ui.py --web-port 18080

# Headless: capture both 480x480 TFT LCD views and desktop Web Server Console PNGs
python3 tools/run_wg1200_qemu_ui.py \
  --views splash,tiles,detailed,settings \
  --tft-prefix tft_ \
  --web-port 18080 \
  --web-views home,openclaw,history,settings \
  --out /tmp/wg1200-v091-qemu-screens

# Test Open Edition runtime mode (populates EFUSE_BLK_KEY5 in QEMU efuse.bin)
python3 tools/run_wg1200_qemu_ui.py --open-edition --web-port 18080

# List all capturable TFT LCD & Web Console views
python3 tools/run_wg1200_qemu_ui.py --list-views
```

The runner builds (`pio run -e wg1200_qemu`, skipped by `--no-build`), composes
a 16 MB flash image, starts QEMU, and always terminates the QEMU it started.
It fails with exit code 2 and an install hint when Espressif's
`qemu-system-xtensa` is missing (`python $IDF_PATH/tools/idf_tools.py install
qemu-xtensa`, or `--qemu PATH` / `WXM_QEMU`).

Build only: `cd qemu_ui && pio run -e wg1200_qemu` (ESP-IDF 6.0.1
through `~/.platformio_wg1200`). After editing `sdkconfig.defaults` delete the
generated `sdkconfig.wg1200_qemu` (the runner does this by itself).

Other options: `--live` (window while capturing), `--duration SEC`,
`--prefill N`, `--settle-ms MS`, `--check-config`, `-v` (build output and guest
UART log). Run files (`flash.bin`, `efuse.bin`, `uart.log`, `qemu.log`) are in
`.pio/qemu_run/`.

Views for `--views`: `splash`, `tiles`, `detailed`, `crypto`, `settings`,
`settings-2`, `settings-3`, `settings-4`, `tiles-imperial`, `detailed-imperial`,
`tiles-nodata`, `detailed-nodata`, `alert-lowbat`, `alert-net`, `alert-inactive`,
`alert-abnormal`, `alert-reception`, `alert-sd`, `claim`, `claim-success`,
`claim-fail`, `wifi`, `recovery`, or `all`.

## What is real, what is mocked

Real, compiled unmodified by path from the firmware tree:

| Source | Role |
| --- | --- |
| `../main/ui/**` | every view, the WXM theme, component types, fonts, icons |
| `../main/lv_port.c` | LVGL display / touch port, LVGL task, direct mode with two frame buffers |
| `../main/units.cpp` | unit conversion, dew point, feels-like |
| `../main/open_edition.cpp` | runtime `wxm_is_open_edition_mode()` (`EFUSE_BLK_KEY5 != 0`) |
| `../main/ws/web_server.cpp` | live `v0.9.4` HTTP Web Server Console, `dashboard_html_gz.h`, `/status`, `/history`, `/live_trends`, `/api/v1/*`, `/api/v1/ai/*`, `/llms.txt`, `/SKILL.md` |
| `../main/ws/ws_fields.cpp`, `../main/uPlot.*.S` | telemetry field packs and embedded uPlot assets |
| `../components/lvgl` | the vendored LVGL 8.3.1 |
| `../main/include`, bsp / h3 / secure-cert headers | declarations only |

The LVGL, LCD and board Kconfig options are the firmware's own symbols with the
values of `../sdkconfig.wg1200_release`; `pre_check_config.py` fails the build
(and the runner fails) if they drift.

QEMU-only, in `main/`:

| File | Replaces |
| --- | --- |
| `qemu_board.c` | `components/bsp` LCD / touch / backlight: frames go to QEMU's `display.esp.rgb` panel (RGB565, 480x480), touch comes from the CLI, backlight level is only recorded |
| `qemu_net.cpp` | `wifi.cpp` network bring-up: initialises QEMU `openeth` (`CONFIG_ETH_USE_OPENETH=y`, SLIRP `10.0.2.15`) and starts `WebServer::start()` on port 80 |
| `qemu_director.cpp` | `main/state_sniffer.cpp`: creates the same views with the same calls (`setup_ui`, `update_ws_content`, ...), feeds a deterministic mock station + 24h rollups, and renders 480x480 AI display cards |
| `qemu_stubs.cpp` | RAM-backed `Settings`, `WeatherLogger`, `WsHandler`, `WsData`, `AiAppliance`, `MeshTelemetry`, `Tb`, `Utils` |
| `qemu_cli.cpp`, `qemu_main.cpp` | UART0 command line; `app_main` (board shim, `lv_port_init`, WXM theme, `openeth` + Web Server, director) |

Not present on silicon hardware buses: NVS persistence, physical Wi-Fi radio,
SX1262 LoRa SPI, ThingsBoard TLS socket, real flash OTA writes, physical microSD
SPI, backlight PWM dimming, physical GPIO38 button.

## Firmware CLI (UART0)

One command per line. Each prints exactly one completion line, `OK <command>`
or `ERR <command>: <reason>`; `QEMU_UI: READY` is printed once the main UI exists.

| Command | Effect |
| --- | --- |
| `help`, `info` | command list; one-line state (`scene`, `tab`, `settings_y`, `frames`, `packets`, ...) |
| `view <splash\|settings\|tiles\|detailed\|crypto\|wifi\|recovery>` | show a view / main tab |
| `tab <next\|prev>` | step through the four main tabs |
| `scroll <y>` | scroll the Settings tab to y pixels (0..4000, clamped to the content) |
| `alert <lowbat\|net\|inactive\|abnormal\|reception\|sd\|off>` | show one alert popup / hide all |
| `claim <open\|success\|fail\|close>` | claiming popup; `fail` is one failed attempt (5 end in "Oops!") |
| `units <metric\|imperial>` | switch all four unit settings |
| `status <ws\|tb\|gps\|wifi> <ok\|warn\|err\|none>` | status bar icons |
| `data <live\|off>` | mock packets on / station inactive (values show `--`) |
| `freeze <on\|off>` | stop / resume the automatic updates (packet every 2 s, clock) |
| `prefill <n>` | feed n mock packets at once, 1..1440 (one simulated minute each) |
| `tap <x> <y>`, `drag <x0> <y0> <x1> <y1>`, `swipe <left\|right\|up\|down>` | virtual touch, screen coordinates |
| `settle [ms]` | wait until no LVGL animation or touch scroll runs (default limit 1500 ms), then draw |
| `wait <ms>`, `refresh` | pause; draw and present the current frame now |

## Known limits

- QEMU-only display path: no ST7701 init, no RGB timing, no tearing, no
  backlight. Colours are the exact RGB565 values LVGL produced.
- The frame buffers live in QEMU's VRAM window (0x20000000), not in PSRAM as on
  the device, because the virtual panel can only read VRAM or internal RAM.
  PSRAM itself is emulated (8 MB octal) and used as on the device for the view
  objects, the LVGL task stack and the heap.
- Data is mocked and time is simulated: one mock packet is one minute. The
  history charts of the Detailed tab get one point per mock packet; on the
  device they sample every 20 s of wall time.
- `qemu_director.cpp` mirrors `state_sniffer.cpp` by hand; keep it in step when
  that file changes. Flows that need the cloud or the radio (unpair, frequency
  and station type changes, OTA, SD formatting) only log a message.
- Splash, WiFi-config, recovery and claiming views are re-created from a fresh
  C++ object each time they are shown (see `fresh_view()` in `qemu_director.cpp`).
- Rendering speed and touch timing are those of the emulator, not of the device.
- Networking runs over QEMU `open_eth` (`10.0.2.15`, forwarded to `127.0.0.1:<port>` via `--web-port`), serving the real `web_server.cpp` HTTP console while cloud/LoRa/SD hardware I/O are RAM-simulated.
- Espressif's QEMU build has only the `sdl` and `none` displays (no VNC).
  Every GPIO reads 0, so there is no button input.
