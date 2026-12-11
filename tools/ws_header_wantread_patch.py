"""Generate a build-local transport_ws.c that survives a slow WebSocket frame header.

Why this exists: ESP-IDF's esp_transport_read_exact_size() (used for every
WebSocket frame header) treats a 0-byte read as a fatal error. Over TLS a 0-byte
read is routine: the socket is readable, but the TLS record carrying the header
has not fully arrived yet, so mbedTLS answers WANT_READ and transport_ssl maps
that to 0 (ERR_TCP_TRANSPORT_CONNECTION_TIMEOUT). Small frames fit in one TCP
segment and never hit it. A frame large enough for the server to send in a
multi-segment TLS record (a ~40 KB display.draw_image request from the Cloud
Bridge) hits it on the very first header read, esp_websocket_client aborts the
connection and the station goes "device_offline". Upstream (master, v6.0, v5.5)
still has this behaviour.

The patched function keeps waiting for the rest of the header until the
caller's timeout has really elapsed. A genuine timeout or socket error still
fails exactly as before.

Like ws_psram_stack_patch.py, this never mutates the ESP-IDF tree. It writes a
patched copy into the build directory; CMakeLists.txt swaps it in. It fails
loudly if upstream no longer matches, so the fix cannot be dropped silently.

Usage: ws_header_wantread_patch.py <pristine transport_ws.c> <output.c>
"""
from pathlib import Path
import sys

MARKER = "WG1200_WS_HEADER_WANT_READ"

ORIG_LOOP_HEAD = (
    "    int total_read = 0;\n"
    "    int len = requested_len;\n"
    "\n"
    "    while (len > 0) {\n"
    "        int bytes_read = esp_transport_read_internal(ws, buffer, len, timeout_ms);\n"
)
NEW_LOOP_HEAD = (
    "    int total_read = 0;\n"
    "    int len = requested_len;\n"
    "    /* " + MARKER + ": deadline for the whole exact-size read. */\n"
    "    const int64_t wg1200_start_us = esp_timer_get_time();\n"
    "\n"
    "    while (len > 0) {\n"
    "        int bytes_read = esp_transport_read_internal(ws, buffer, len, timeout_ms);\n"
)

ORIG_ZERO = (
    "        if (bytes_read == 0) {\n"
    "            // If we read 0 bytes, we return an error, since reading exact number of bytes resulted in a timeout operation\n"
    "            ESP_LOGW(TAG, \"Requested to read %d, actually read %d bytes\", requested_len, total_read);\n"
    "            return -1;\n"
    "        }\n"
)
NEW_ZERO = (
    "        if (bytes_read == 0) {\n"
    "            /* " + MARKER + ": 0 means \"nothing decoded yet\" (TLS WANT_READ while a record is\n"
    "             * still arriving, or a poll timeout), not a broken connection. The parent read\n"
    "             * blocks in poll() until more bytes arrive, so this does not spin. Give up only\n"
    "             * once the caller's timeout has elapsed for the read as a whole. */\n"
    "            if (timeout_ms < 0 || (esp_timer_get_time() - wg1200_start_us) < (int64_t)timeout_ms * 1000) {\n"
    "                continue;\n"
    "            }\n"
    "            ESP_LOGW(TAG, \"Requested to read %d, actually read %d bytes\", requested_len, total_read);\n"
    "            return -1;\n"
    "        }\n"
)

ORIG_INCLUDE = '#include "esp_transport_internal.h"'
NEW_INCLUDE = ORIG_INCLUDE + '\n#include "esp_timer.h"'


def patch(source: str) -> str:
    if MARKER in source:
        raise ValueError("input is already patched; expected pristine upstream source")
    for name, old in (("exact-size loop head", ORIG_LOOP_HEAD), ("zero-read branch", ORIG_ZERO), ("include", ORIG_INCLUDE)):
        if source.count(old) != 1:
            raise ValueError(
                f"transport_ws.c {name} not found exactly once; "
                "upstream changed - re-verify the WebSocket header WANT_READ patch"
            )
    source = source.replace(ORIG_INCLUDE, NEW_INCLUDE)
    source = source.replace(ORIG_LOOP_HEAD, NEW_LOOP_HEAD)
    source = source.replace(ORIG_ZERO, NEW_ZERO)
    return source


def main(argv):
    if len(argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    src, out = Path(argv[1]), Path(argv[2])
    try:
        updated = patch(src.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        print(f"ws_header_wantread_patch: {exc}", file=sys.stderr)
        return 1
    out.parent.mkdir(parents=True, exist_ok=True)
    if not out.exists() or out.read_text(encoding="utf-8") != updated:
        out.write_text(updated, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
