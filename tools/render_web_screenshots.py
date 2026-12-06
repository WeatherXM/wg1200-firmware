#!/usr/bin/env python3
"""Render deterministic WeatherXM Edition Web Console screenshots directly from
`main/ws/include/dashboard_html_gz.h` using Playwright + Chromium/Chrome.

No physical hardware or QEMU networking is required. Intended for both local
preview and GitHub Actions release automation.
"""
from __future__ import annotations

import argparse
import gzip
import json
import math
import os
import re
import shutil
import sys
import time
from pathlib import Path
from playwright.sync_api import sync_playwright


def extract_dashboard_html(header_path: Path) -> str:
    text = header_path.read_text(encoding="utf-8")
    hex_bytes = re.findall(r"0x([0-9a-fA-F]{2})", text)
    if not hex_bytes:
        raise RuntimeError(f"No gzipped hex payload found in {header_path}")
    return gzip.decompress(bytes(int(b, 16) for b in hex_bytes)).decode("utf-8")


def build_fixtures(version: str) -> dict:
    now = int(time.time())
    live_t = [now - (29 - i) * 30 for i in range(30)]
    live_trends = {
        "time": live_t,
        "temp": [round(21.4 + 0.6 * math.sin(i / 5.0), 1) for i in range(30)],
        "hum": [round(54.0 - 2.0 * math.sin(i / 5.0), 1) for i in range(30)],
        "wind": [round(3.2 + 1.1 * math.sin(i / 3.0), 1) for i in range(30)],
        "gust": [round(4.8 + 1.5 * math.sin(i / 3.0), 1) for i in range(30)],
        "press": [round(1016.2 + 0.2 * math.cos(i / 6.0), 1) for i in range(30)],
        "precip": [0.0 for _ in range(30)],
    }
    hist_t = [now - (95 - i) * 900 for i in range(96)]
    history = {
        "time": hist_t,
        "temp": [round(17.5 + 5.2 * math.sin((i - 20) / 15.0), 1) for i in range(96)],
        "hum": [round(62.0 - 14.0 * math.sin((i - 20) / 15.0), 1) for i in range(96)],
        "wind": [round(2.5 + 2.2 * abs(math.sin(i / 10.0)), 1) for i in range(96)],
        "gust": [round(4.1 + 3.1 * abs(math.sin(i / 10.0)), 1) for i in range(96)],
        "wind_dir": [(210 + (i * 7) % 50) for i in range(96)],
        "press": [round(1015.0 + 1.8 * math.sin(i / 24.0), 1) for i in range(96)],
        "solar": [max(0, round(680 * math.sin((i - 24) / 15.0), 0)) for i in range(96)],
        "precip_rate": [
            0.0 if i < 60 or i > 68 else round(1.8 * math.sin((i - 60) / 2.5), 1)
            for i in range(96)
        ],
        "precip_accum": [
            0.0 if i < 60 else round(min(3.4, (i - 59) * 0.42), 2)
            for i in range(96)
        ],
    }

    status = {
        "fw_version": version.lstrip("v"),
        "dev_name": "Calm Amber Breeze",
        "edition": "wxm",
        "is_open_edition": False,
        "is_unlocked": False,
        "wifi_connected": True,
        "wifi_ssid": "WeatherXM-Lab",
        "wifi_rssi": -54,
        "wifi_ip": "192.168.1.100",
        "mqtt_status": "CONNECTED",
        "mqtt_disabled": False,
        "mqtt_tx_count": 1482,
        "mqtt_err_count": 0,
        "paired": True,
        "pair_mode": "cloud",
        "pairing_state": "cloud_locked",
        "station_type": 1001,
        "paired_id": 13423,
        "cloud_ws_id": 13423,
        "local_ws_id": 13423,
        "cloud_ws_match": True,
        "ws_status": 1,
        "packet_reception": 98,
        "listen_freq_hz": 868100000,
        "freq_region": 868,
        "ownership_status": "confirmed",
        "pol_reason": "VALID",
        "scan_active": False,
        "sniff_enabled": False,
        "manual_channel_slot": -1,
        "sd_mounted": True,
        "sd_total_mb": 30436,
        "sd_used_mb": 142,
        "weather": {
            "temp": 21.8,
            "feels_like": 21.5,
            "dew_point": 12.1,
            "hum": 53.0,
            "wind_speed": 3.8,
            "wind_gust": 5.6,
            "wind_dir": 225,
            "pressure": 1016.4,
            "precip_rate": 0.0,
            "precip_accum": 3.4,
            "uv": 5,
            "solar": 612,
            "battery_ok": True,
        },
        "recent_stations": [
            {
                "id": 13423,
                "type": 1001,
                "rssi": -68,
                "snr": 9.5,
                "age_sec": 8,
                "paired": True,
                "online": True,
                "battery_ok": True,
            }
        ],
        "units": {"temp": "C", "wind": "m/s", "precip": "mm", "press": "hPa"},
    }

    ai_config = {
        "config": {
            "openclaw_enabled": True,
            "cloud_bridge_enabled": True,
            "openclaw_uri": "ws://192.168.1.50:18789",
        },
        "status": {
            "openclaw_connected": True,
            "openclaw_paired": True,
            "openclaw_state_name": "connected",
            "cloud_bridge_connected": True,
            "mcp_url": "https://esp.weatherxm.com/mcp",
        },
        "cloud_clients": [
            {"id": "cl_demo_a1b2", "name": "Claude Desktop", "paired_at": now - 86400 * 3, "last_seen": now - 120},
            {"id": "cl_demo_c3d4", "name": "ChatGPT", "paired_at": now - 86400, "last_seen": now - 420},
        ],
        "cloud_clients_synced": True,
    }

    sd_status = {
        "mounted": True,
        "card_type": "SDHC",
        "filesystem": "FAT32",
        "total_mb": 30436,
        "used_mb": 142,
        "free_mb": 30294,
        "writer_running": True,
        "files_count": 14,
    }

    return {
        "status": status,
        "live_trends": live_trends,
        "history": history,
        "ai_config": ai_config,
        "sd_status": sd_status,
    }


def launch_browser(p):
    chrome_bin = os.environ.get("CHROME_BIN")
    if chrome_bin and Path(chrome_bin).exists():
        return p.chromium.launch(executable_path=chrome_bin)
    for cand in [
        "/usr/bin/google-chrome",
        "/usr/bin/chromium",
        "/usr/bin/chromium-browser",
        "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
    ]:
        if Path(cand).exists():
            return p.chromium.launch(executable_path=cand)
    return p.chromium.launch()


def main() -> int:
    ap = argparse.ArgumentParser(description="Render WG1200 WeatherXM Edition Web Console PNGs")
    ap.add_argument("--version", default="0.9.3", help="Firmware version label shown in Web Console")
    ap.add_argument("--header", default="main/ws/include/dashboard_html_gz.h", help="Path to dashboard_html_gz.h")
    ap.add_argument("--out", default="docs/images/qemu", help="Output directory for PNG screenshots")
    args = ap.parse_args()

    html = extract_dashboard_html(Path(args.header))
    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    fx = build_fixtures(args.version)

    with sync_playwright() as p:
        browser = launch_browser(p)
        ctx = browser.new_context(viewport={"width": 1440, "height": 900}, device_scale_factor=2)
        page = ctx.new_page()

        def handle_route(route):
            url = route.request.url
            if url.endswith("/status"):
                route.fulfill(status=200, content_type="application/json", body=json.dumps(fx["status"]))
            elif "/live_trends" in url:
                route.fulfill(status=200, content_type="application/json", body=json.dumps(fx["live_trends"]))
            elif "/history" in url:
                route.fulfill(status=200, content_type="application/json", body=json.dumps(fx["history"]))
            elif "/api/v1/ai/config" in url:
                route.fulfill(status=200, content_type="application/json", body=json.dumps(fx["ai_config"]))
            elif "/sd/status" in url:
                route.fulfill(status=200, content_type="application/json", body=json.dumps(fx["sd_status"]))
            elif "/api/v1/info" in url:
                route.fulfill(
                    status=200,
                    content_type="application/json",
                    body=json.dumps({
                        "fw_version": args.version.lstrip("v"),
                        "edition": "wxm",
                        "is_open_edition": False,
                        "is_unlocked": False,
                        "freq_region": "868",
                        "wifi": {"ip": "192.168.1.100"},
                    }),
                )
            elif url == "http://192.168.1.100/":
                route.fulfill(status=200, content_type="text/html; charset=utf-8", body=html)
            else:
                route.fulfill(status=200, content_type="application/json", body="{}")

        page.route("**/*", handle_route)
        page.goto("http://192.168.1.100/", wait_until="networkidle")
        page.wait_for_timeout(1200)

        tabs = [
            ("dashboard", "web_console_home.png"),
            ("ai", "web_console_openclaw.png"),
            ("history", "web_console_history.png"),
            ("system", "web_console_settings.png"),
        ]
        for tab, fname in tabs:
            if tab != "dashboard":
                page.evaluate(f"switchTab('{tab}')")
                page.wait_for_timeout(900)
            target = out_dir / fname
            page.screenshot(path=str(target), full_page=False)
            print(f"[render_web_screenshots] Captured {target} ({target.stat().st_size} bytes)")

        browser.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
