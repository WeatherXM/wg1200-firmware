#!/usr/bin/env python3
"""WG1200 virtual LCD + Web Server Console: run the real gateway UI and HTTP
console in Espressif's ESP32-S3 QEMU (`qemu-system-xtensa -M esp32s3`).

Builds `qemu_ui` (PlatformIO env `wg1200_qemu`, a QEMU-ONLY
firmware: production UI sources + production `web_server.cpp` over QEMU
`openeth` + QEMU board shim + mock weather data), composes a flash image, boots
it in `qemu-system-xtensa -M esp32s3` and either:

  * shows the 480x480 LCD live in an SDL window, exposes the live HTTP Web
    Server Console on `http://127.0.0.1:<port>/` when `--web-port` is passed,
    and forwards UART CLI commands on this terminal (default), or
  * drives the UART CLI to save 480x480 TFT LCD PNGs (`--views ...`) and/or
    drives headless Chrome against the live QEMU HTTP Web Server Console to save
    desktop Web Console PNGs (`--web-views ...`).

Examples
    tools/run_wg1200_qemu_ui.py --web-port 18080     # live SDL window + http://127.0.0.1:18080
    tools/run_wg1200_qemu_ui.py --views all          # headless, every LCD view
    tools/run_wg1200_qemu_ui.py --no-build --views splash,tiles,detailed,settings \
        --tft-prefix tft_ --web-port 18080 --web-views home,openclaw,history,settings \
        --out /tmp/wg1200-v091-qemu-screens
    tools/run_wg1200_qemu_ui.py --list-views
    tools/run_wg1200_qemu_ui.py --check-config

Nothing here touches hardware: no serial port, no esptool, no physical eFuse.
The QEMU process this script starts is always terminated when the script ends
(normal exit, error, Ctrl-C, SIGTERM); no other process is ever signalled.
"""
from __future__ import annotations

import argparse
import glob
import hashlib
import json
import os
import re
import select
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
FW_ROOT = REPO_ROOT
PROJECT_DIR = FW_ROOT / "qemu_ui"
PIO_ENV = "wg1200_qemu"
BUILD_DIR = PROJECT_DIR / ".pio" / "build" / PIO_ENV
RUN_DIR = PROJECT_DIR / ".pio" / "qemu_run"            # flash/efuse images + logs (git-ignored)
DEFAULT_OUT_DIR = PROJECT_DIR / ".pio" / "screenshots"  # git-ignored
RELEASE_SDKCONFIG = FW_ROOT / "sdkconfig.wg1200_release"
QEMU_SDKCONFIG = PROJECT_DIR / f"sdkconfig.{PIO_ENV}"
SDKCONFIG_DEFAULTS = PROJECT_DIR / "sdkconfig.defaults"
PARTITIONS_CSV = PROJECT_DIR / "partitions_qemu_ui.csv"

QEMU_PROG = "qemu-system-xtensa"
QEMU_MACHINE = "esp32s3"
# Emulated PSRAM size (`-m`; QEMU accepts 2/4/8/16/32 MB). 8 MB octal is what
# qemu_ui/sdkconfig.defaults assumes for the WG1200.
QEMU_PSRAM = "8M"
# 1024-byte eFuse image of an ESP32-S3 chip revision v0.3 (same as ESP-IDF's
# tools/idf_py_actions/qemu_ext.py default): all zero except byte 38.
EFUSE_SIZE = 1024
EFUSE_CHIP_REV_BYTE = (38, 0x0C)

EXIT_FAIL = 1
EXIT_ENV = 2

# ---------------------------------------------------------------------------
# TFT LCD views that can be captured. name -> (description, commands, cleanup)
# ---------------------------------------------------------------------------
SHOTS: dict[str, tuple[str, list[str], list[str]]] = {
    "splash": ("Boot splash (logo, model, version)", ["view splash"], ["view tiles"]),
    "tiles": ("Main UI, Tiles tab", ["view tiles"], []),
    "detailed": ("Main UI, Detailed tab", ["view detailed"], []),
    "crypto": ("Main UI, Rewards tab", ["view crypto"], []),
    "settings": ("Main UI, Settings tab, top", ["view settings", "scroll 0"], []),
    "settings-2": ("Settings tab scrolled to y=380", ["view settings", "scroll 380"], ["scroll 0"]),
    "settings-3": ("Settings tab scrolled to y=760", ["view settings", "scroll 760"], ["scroll 0"]),
    "settings-4": ("Settings tab scrolled to the bottom", ["view settings", "scroll 4000"], ["scroll 0"]),
    "tiles-imperial": ("Tiles tab, imperial units", ["units imperial", "view tiles"], ["units metric"]),
    "detailed-imperial": ("Detailed tab, imperial units", ["units imperial", "view detailed"], ["units metric"]),
    "tiles-nodata": ("Tiles tab, station inactive (no data)", ["data off", "view tiles"], ["data live"]),
    "detailed-nodata": ("Detailed tab, station inactive (no data)", ["data off", "view detailed"], ["data live"]),
    "alert-lowbat": ("Alert: station battery low", ["view tiles", "alert lowbat"], ["alert off"]),
    "alert-net": ("Alert: no internet connection", ["view tiles", "alert net"], ["alert off"]),
    "alert-inactive": ("Alert: no weather station signal", ["view tiles", "alert inactive"], ["alert off"]),
    "alert-abnormal": ("Alert: abnormal values", ["view tiles", "alert abnormal"], ["alert off"]),
    "alert-reception": ("Alert: low reception", ["view tiles", "alert reception"], ["alert off"]),
    "alert-sd": ("Alert: SD card ejected", ["view tiles", "alert sd"], ["alert off"]),
    "claim": ("Claiming popup, waiting", ["view settings", "claim open"], ["claim close"]),
    "claim-success": ("Claiming popup, key shown", ["view settings", "claim success"], ["claim close"]),
    # const.h TB_CLAIM_ENABLE_MAX_FAILS = 5 failed attempts end in the "Oops!" state.
    "claim-fail": ("Claiming popup after 5 failed attempts", ["view settings", "claim open"] + ["claim fail"] * 5,
                   ["claim close"]),
    "wifi": ("WiFi configuration mode screen", ["view wifi"], ["view tiles"]),
    "recovery": ("Recovery mode screen", ["view recovery"], ["view tiles"]),
}

# ---------------------------------------------------------------------------
# Web Server Console views that can be captured over QEMU `openeth` HTTP.
# name -> (description, url_suffix, output_filename)
# ---------------------------------------------------------------------------
WEB_SHOTS: dict[str, tuple[str, str, str]] = {
    "home": ("Web Console Dashboard (live weather + uPlot live trends)", "/#dashboard", "web_console_home.png"),
    "openclaw": ("Web Console AI & Agents (OpenClaw, MCP, Home Assistant)", "/#ai", "web_console_openclaw.png"),
    "ai": ("Web Console AI & Agents (alias of openclaw)", "/#ai", "web_console_ai.png"),
    "history": ("Web Console 24h Historical Weather Trends & SD Logs", "/#history", "web_console_history.png"),
    "settings": ("Web Console System Settings, Units & Web OTA", "/#system", "web_console_settings.png"),
    "system": ("Web Console System Settings (alias of settings)", "/#system", "web_console_system.png"),
    "station": ("Web Console Station Pairing, LoRa & Mesh Telemetry", "/#station", "web_console_station.png"),
    "docs": ("Web Console Local REST & AI API Documentation", "/#docs", "web_console_docs.png"),
}
WEB_ALL_DEFAULT = ("home", "openclaw", "history", "settings")


class RunnerError(Exception):
    """A failure with a message meant for the user (no traceback)."""

    def __init__(self, message: str, code: int = EXIT_FAIL):
        super().__init__(message)
        self.code = code


def log(msg: str) -> None:
    print(f"[qemu-ui] {msg}", flush=True)


# ---------------------------------------------------------------------------
# sdkconfig helpers / drift check
# ---------------------------------------------------------------------------
_CFG_SET = re.compile(r"^(CONFIG_[A-Za-z0-9_]+)=(.*)$")
_CFG_UNSET = re.compile(r"^# (CONFIG_[A-Za-z0-9_]+) is not set$")

# Group 3 of qemu_ui/sdkconfig.defaults: every LVGL option.
_MIRROR_LVGL = re.compile(r"^CONFIG_LV_")
# Group 2: the board / LCD options of components/bsp/Kconfig.projbuild and the
# two WiFi-manager strings the WiFi-config view prints.
_MIRROR_BOARD = re.compile(
    r"^CONFIG_(LCD_BOARD_|LCD_EV_SUB_|LCD_EVB_|LCD_AVOID_TEAR$|LCD_LVGL_|LCD_TASK_|"
    r"SENSECAP_INDICATOR_|SCREENLESS$|DEFAULT_AP_SSID$|DEFAULT_AP_IP$)")


def parse_sdkconfig(path: Path) -> dict[str, str]:
    """CONFIG_X=value lines -> value, '# CONFIG_X is not set' lines -> 'n'."""
    values: dict[str, str] = {}
    for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.strip()
        m = _CFG_SET.match(line)
        if m:
            values[m.group(1)] = m.group(2)
            continue
        m = _CFG_UNSET.match(line)
        if m:
            values[m.group(1)] = "n"
    return values


def check_config(verbose: bool = True) -> None:
    """Fail if the UI-relevant options drifted from the production release config."""
    if not RELEASE_SDKCONFIG.is_file():
        raise RunnerError(f"missing {RELEASE_SDKCONFIG}")
    release = parse_sdkconfig(RELEASE_SDKCONFIG)

    def mirrored(cfg: dict[str, str]) -> dict[str, str]:
        return {k: v for k, v in cfg.items() if _MIRROR_LVGL.match(k) or _MIRROR_BOARD.match(k)}

    want = mirrored(release)
    problems: list[str] = []

    # sdkconfig.defaults only has to agree where it says something.
    defaults = mirrored(parse_sdkconfig(SDKCONFIG_DEFAULTS))
    for key, value in sorted(defaults.items()):
        if want.get(key, "n") != value:
            problems.append(f"sdkconfig.defaults: {key}={value}, release has {want.get(key, '<absent>')}")

    # The generated config (present after a build) must match exactly.
    if QEMU_SDKCONFIG.is_file():
        have = mirrored(parse_sdkconfig(QEMU_SDKCONFIG))
        for key in sorted(set(want) | set(have)):
            if want.get(key, "n") != have.get(key, "n"):
                problems.append(f"{QEMU_SDKCONFIG.name}: {key}={have.get(key, '<absent>')}, "
                                f"release has {want.get(key, '<absent>')}")
        checked = f"{len(want)} options of {QEMU_SDKCONFIG.name}"
    else:
        checked = f"{len(defaults)} options of sdkconfig.defaults (no generated sdkconfig yet)"

    if problems:
        raise RunnerError(
            "LVGL / LCD configuration drifted from sdkconfig.wg1200_release, so the virtual LCD would "
            "not render like the device:\n  " + "\n  ".join(problems) +
            f"\nFix {SDKCONFIG_DEFAULTS}, delete {QEMU_SDKCONFIG.name} and rebuild.")
    if verbose:
        log(f"config check OK: {checked} match sdkconfig.wg1200_release")


# ---------------------------------------------------------------------------
# Build + flash image
# ---------------------------------------------------------------------------
def find_pio(explicit: str | None) -> str:
    candidates = [
        explicit,
        os.environ.get("PLATFORMIO_EXE"),
        shutil.which("pio"),
        shutil.which("platformio"),
        str(Path.home() / ".platformio" / "penv" / "bin" / "pio"),
        str(Path.home() / ".platformio_wg1200" / "penv" / "bin" / "pio"),
    ]
    for cand in candidates:
        if cand and os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    raise RunnerError("PlatformIO (`pio`) not found. Install PlatformIO Core or pass --pio /path/to/pio, "
                      "or use --no-build with an existing build.", EXIT_ENV)


def build(pio: str, verbose: bool) -> None:
    # A generated sdkconfig older than its inputs silently overrides them.
    if QEMU_SDKCONFIG.is_file():
        inputs = [SDKCONFIG_DEFAULTS, PROJECT_DIR / "main" / "Kconfig.projbuild"]
        if any(p.stat().st_mtime > QEMU_SDKCONFIG.stat().st_mtime for p in inputs if p.is_file()):
            log(f"{QEMU_SDKCONFIG.name} is older than sdkconfig.defaults / Kconfig.projbuild: regenerating it")
            QEMU_SDKCONFIG.unlink()

    cmd = [pio, "run", "-e", PIO_ENV]
    log(f"building: {' '.join(cmd)}  (cwd {PROJECT_DIR}; the first build takes several minutes)")
    start = time.time()
    if verbose:
        rc = subprocess.call(cmd, cwd=PROJECT_DIR)
        tail = ""
    else:
        proc = subprocess.run(cmd, cwd=PROJECT_DIR, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                              errors="replace")
        rc = proc.returncode
        tail = "\n".join(proc.stdout.splitlines()[-60:])
    if rc != 0:
        raise RunnerError(f"build failed (exit {rc}).\n{tail}\nRe-run with -v for the full build output.")
    log(f"build OK in {time.time() - start:.0f} s")


def _parse_int(text: str) -> int:
    text = text.strip()
    mult = 1
    if text[-1:] in ("K", "k"):
        mult, text = 1024, text[:-1]
    elif text[-1:] in ("M", "m"):
        mult, text = 1024 * 1024, text[:-1]
    return int(text, 0) * mult


def factory_offset() -> int:
    for raw in PARTITIONS_CSV.read_text(encoding="utf-8").splitlines():
        fields = [f.strip() for f in raw.split("#", 1)[0].split(",")]
        if len(fields) >= 5 and fields[1] == "app" and fields[2] == "factory":
            return _parse_int(fields[3])
    raise RunnerError(f"no factory app partition in {PARTITIONS_CSV}")


def _populate_open_edition_key5(efuse: bytearray) -> None:
    """Populate QEMU ESP32-S3 BLK9 (EFUSE_BLK_KEY5) with a 32-byte 'WXUL'
    marker so wxm_is_open_edition_mode() reads real emulated eFuse registers
    and returns True."""
    marker = b"WXUL\x01\x02\x00\x00" + hashlib.sha256(b"wg1200-qemu-open-edition").digest()[:24]
    try:
        sys.path.insert(0, str(REPO_ROOT / "tools"))
        import wxm_unlock_lab as lab  # type: ignore
        e = lab.Efuse.from_qemu(bytes(efuse))
        e.set_key(5, marker, purpose=lab.KEY_PURPOSE_USER)
        efuse[:] = e.to_qemu()
        return
    except Exception:
        # Fallback direct write to QEMU esp32s3 efuse BLK9 (24+24 + 7*32 = 272)
        efuse[272:272 + 32] = marker


def compose_images(open_edition: bool = False) -> tuple[Path, Path, dict[str, int]]:
    """flash.bin (0xFF filled, bootloader + partition table + app) and efuse.bin."""
    if not QEMU_SDKCONFIG.is_file():
        raise RunnerError(f"{QEMU_SDKCONFIG} not found: build first (run without --no-build).")
    cfg = parse_sdkconfig(QEMU_SDKCONFIG)
    if cfg.get("CONFIG_WXM_QEMU_TARGET") != "y" or cfg.get("CONFIG_IDF_TARGET", "").strip('"') != "esp32s3":
        raise RunnerError(f"{QEMU_SDKCONFIG.name} is not a wg1200_qemu / esp32s3 configuration.")
    flash_size = _parse_int(cfg.get("CONFIG_ESPTOOLPY_FLASHSIZE", '"16MB"').strip('"').rstrip("Bb"))
    parts = [
        ("bootloader", _parse_int(cfg.get("CONFIG_BOOTLOADER_OFFSET_IN_FLASH", "0x0")), BUILD_DIR / "bootloader.bin"),
        ("partition table", _parse_int(cfg.get("CONFIG_PARTITION_TABLE_OFFSET", "0x8000")),
         BUILD_DIR / "partitions.bin"),
        ("app", factory_offset(), BUILD_DIR / "firmware.bin"),
    ]
    flash = bytearray(b"\xff" * flash_size)
    sizes: dict[str, int] = {}
    prev_end, prev_name = 0, ""
    for name, offset, path in sorted(parts, key=lambda p: p[1]):
        if not path.is_file():
            raise RunnerError(f"{path} not found: build first (run without --no-build).")
        data = path.read_bytes()
        if offset < prev_end:
            raise RunnerError(f"{name} at {offset:#x} overlaps {prev_name} (ends at {prev_end:#x})")
        if offset + len(data) > flash_size:
            raise RunnerError(f"{name} does not fit the {flash_size >> 20} MB flash image")
        flash[offset:offset + len(data)] = data
        prev_end, prev_name = offset + len(data), name
        sizes[name] = len(data)

    RUN_DIR.mkdir(parents=True, exist_ok=True)
    flash_path = RUN_DIR / "flash.bin"
    efuse_path = RUN_DIR / "efuse.bin"
    flash_path.write_bytes(flash)
    efuse = bytearray(EFUSE_SIZE)
    efuse[EFUSE_CHIP_REV_BYTE[0]] = EFUSE_CHIP_REV_BYTE[1]
    if open_edition:
        _populate_open_edition_key5(efuse)
    efuse_path.write_bytes(efuse)
    sizes["lcd_w"] = int(cfg.get("CONFIG_LCD_EVB_SCREEN_WIDTH", "480"))
    sizes["lcd_h"] = int(cfg.get("CONFIG_LCD_EVB_SCREEN_HEIGHT", "480"))
    sizes["octal_psram"] = 1 if cfg.get("CONFIG_SPIRAM_MODE_OCT") == "y" else 0
    return flash_path, efuse_path, sizes


# ---------------------------------------------------------------------------
# QEMU
# ---------------------------------------------------------------------------
def find_qemu(explicit: str | None) -> str:
    candidates: list[str] = []
    if explicit:
        candidates.append(explicit)
    elif os.environ.get("WXM_QEMU"):
        candidates.append(os.environ["WXM_QEMU"])
    else:
        on_path = shutil.which(QEMU_PROG)
        if on_path:
            candidates.append(on_path)
        tools = os.environ.get("IDF_TOOLS_PATH", str(Path.home() / ".espressif"))
        candidates += sorted(glob.glob(os.path.join(tools, "tools", "qemu-xtensa", "*", "qemu", "bin", QEMU_PROG)),
                             reverse=True)

    install_hint = ("Install Espressif's QEMU (the upstream one has no ESP32-S3 machine):\n"
                    "    python $IDF_PATH/tools/idf_tools.py install qemu-xtensa\n"
                    "or pass --qemu /path/to/qemu-system-xtensa (or set WXM_QEMU).")
    rejected: list[str] = []
    for cand in candidates:
        if not (os.path.isfile(cand) and os.access(cand, os.X_OK)):
            rejected.append(f"{cand}: not an executable file")
            continue
        try:
            machines = subprocess.run([cand, "-M", "help"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                      text=True, timeout=20).stdout
        except (OSError, subprocess.SubprocessError) as exc:
            rejected.append(f"{cand}: cannot run ({exc})")
            continue
        if re.search(rf"^{QEMU_MACHINE}\s", machines, re.MULTILINE):
            return cand
        rejected.append(f"{cand}: no `{QEMU_MACHINE}` machine (not Espressif's fork)")
    detail = ("\n  " + "\n  ".join(rejected)) if rejected else ""
    raise RunnerError(f"QEMU is not installed: no usable `{QEMU_PROG}` found.{detail}\n{install_hint}", EXIT_ENV)


def _qopt(path: Path) -> str:
    """A path as a QEMU option value (a literal comma is written `,,`)."""
    return str(path).replace(",", ",,")


def pick_free_tcp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def qemu_command(qemu: str, flash: Path, efuse: Path, sock_dir: Path, uart_log: Path, live: bool,
                 octal_psram: bool, web_port: int | None) -> list[str]:
    cmd = [
        qemu,
        "-M", QEMU_MACHINE,
        "-m", QEMU_PSRAM,
        "-name", "WG1200 virtual LCD + Web Console",
        "-drive", f"file={_qopt(flash)},if=mtd,format=raw",
        "-drive", f"file={_qopt(efuse)},if=none,format=raw,id=efuse",
        "-global", f"driver=nvram.{QEMU_MACHINE}.efuse,property=drive,value=efuse",
        "-global", f"driver=timer.{QEMU_MACHINE}.timg,property=wdt_disable,value=true",
    ]
    if octal_psram:
        cmd += ["-global", "driver=ssi_psram,property=is_octal,value=true"]
    nic_spec = "user,model=open_eth"
    if web_port is not None:
        nic_spec += f",hostfwd=tcp:127.0.0.1:{web_port}-:80"
    cmd += [
        "-nic", nic_spec,
        "-display", "sdl" if live else "none",
        "-monitor", "none",
        # UART0 = firmware log + CLI. Everything it prints is also kept in uart.log.
        "-chardev", f"socket,id=uart0,path={_qopt(sock_dir / 'uart.sock')},server=on,wait=off,"
                    f"logfile={_qopt(uart_log)},logappend=off",
        "-serial", "chardev:uart0",
        "-qmp", f"unix:{_qopt(sock_dir / 'qmp.sock')},server=on,wait=off",
        # Start halted; the runner connects both sockets, then resumes the CPU.
        "-S",
    ]
    return cmd


# First line of an ESP-IDF panic / abort / assert report on the UART.
PANIC_RE = re.compile(r"Guru Meditation Error|abort\(\) was called|assert failed|Stack smashing protect failure|"
                      r"Stack canary watchpoint|^Rebooting\.\.\.")


class Qmp:
    """Minimal QMP client (screendump, cont, quit)."""

    def __init__(self, path: Path, timeout: float = 15.0):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(str(path))
        self.buf = b""
        greeting = self._read_message()
        if "QMP" not in greeting:
            raise RunnerError(f"unexpected QMP greeting: {greeting}")
        self.execute("qmp_capabilities")

    def _read_message(self) -> dict:
        while b"\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise RunnerError("QEMU closed the QMP connection (did QEMU exit?)")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def execute(self, command: str, arguments: dict | None = None, timeout: float = 30.0) -> dict:
        msg: dict = {"execute": command}
        if arguments:
            msg["arguments"] = arguments
        self.sock.settimeout(timeout)
        try:
            self.sock.sendall(json.dumps(msg).encode() + b"\n")
            while True:
                reply = self._read_message()
                if "return" in reply:
                    return reply["return"]
                if "error" in reply:
                    raise RunnerError(f"QMP {command} failed: {reply['error'].get('desc', reply['error'])}")
                # anything else is an asynchronous event
        except socket.timeout:
            raise RunnerError(f"QMP {command}: no answer from QEMU within {timeout:.0f} s") from None
        except OSError as exc:
            raise RunnerError(f"QMP {command}: {exc}") from None

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


class Uart:
    """UART0 of the guest over a unix socket: line reader thread + command helper."""

    def __init__(self, path: Path, echo: bool):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(15.0)
        self.sock.connect(str(path))
        self.sock.settimeout(None)
        self.echo = echo
        self.lines: list[str] = []
        self.cond = threading.Condition()
        self.closed = False
        self.panic_at: int | None = None  # index of the first line of a guest crash
        self.thread = threading.Thread(target=self._reader, name="uart-reader", daemon=True)
        self.thread.start()

    def _reader(self) -> None:
        pending = b""
        while True:
            try:
                chunk = self.sock.recv(4096)
            except OSError:
                chunk = b""
            if not chunk:
                break
            pending += chunk
            while b"\n" in pending:
                raw, pending = pending.split(b"\n", 1)
                line = raw.decode("utf-8", errors="replace").rstrip("\r")
                if self.echo:
                    print(line, flush=True)
                with self.cond:
                    if self.panic_at is None and PANIC_RE.search(line):
                        self.panic_at = len(self.lines)
                    self.lines.append(line)
                    self.cond.notify_all()
        with self.cond:
            self.closed = True
            self.cond.notify_all()

    def mark(self) -> int:
        with self.cond:
            return len(self.lines)

    def wait_for(self, predicate, timeout: float, start: int = 0, what: str = "output") -> tuple[int, str]:
        """First line at index >= start for which predicate(line) is true."""
        deadline = time.monotonic() + timeout
        idx = start
        with self.cond:
            while True:
                while idx < len(self.lines):
                    if predicate(self.lines[idx]):
                        return idx, self.lines[idx]
                    idx += 1
                if self.panic_at is not None:
                    # Give the register dump / backtrace a moment to arrive.
                    self.cond.wait(1.0)
                    report = "\n".join(self.lines[self.panic_at:self.panic_at + 30])
                    raise RunnerError(f"the firmware crashed while waiting for {what}:\n{report}")
                if self.closed:
                    raise RunnerError(f"UART closed while waiting for {what} (QEMU exited?)")
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise RunnerError(f"timeout ({timeout:.0f} s) waiting for {what}")
                self.cond.wait(remaining)

    def send_line(self, text: str) -> None:
        try:
            self.sock.sendall(text.encode() + b"\n")
        except OSError as exc:
            raise RunnerError(f"cannot write to the guest UART: {exc}") from None

    def command(self, text: str, timeout: float = 30.0) -> str:
        """Send one CLI command and wait for its `OK ...` / `ERR ...` line."""
        start = self.mark()
        self.send_line(text)
        _, line = self.wait_for(lambda l: l.startswith("OK ") or l == "OK" or l.startswith("ERR "),
                                timeout, start, what=f"the answer to `{text}`")
        if line.startswith("ERR"):
            raise RunnerError(f"firmware CLI rejected `{text}`: {line}")
        return line

    def close(self) -> None:
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        try:
            self.sock.close()
        except OSError:
            pass


# ---------------------------------------------------------------------------
# TFT LCD & Web Console Screenshots
# ---------------------------------------------------------------------------
def read_ppm(path: Path) -> tuple[int, int, bytes]:
    """Binary PPM (P6, maxval 255) as written by QEMU's screendump -> (w, h, RGB bytes)."""
    data = path.read_bytes()
    tokens: list[bytes] = []
    pos = 0
    while len(tokens) < 4:
        while pos < len(data) and data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            while pos < len(data) and data[pos:pos + 1] != b"\n":
                pos += 1
            continue
        end = pos
        while end < len(data) and not data[end:end + 1].isspace():
            end += 1
        if end == pos:
            raise RunnerError(f"{path}: truncated PPM header")
        tokens.append(data[pos:end])
        pos = end
    pos += 1  # the single whitespace byte after maxval
    if tokens[0] != b"P6" or tokens[3] != b"255":
        raise RunnerError(f"{path}: not an 8-bit binary PPM (header {tokens})")
    width, height = int(tokens[1]), int(tokens[2])
    pixels = data[pos:pos + width * height * 3]
    if len(pixels) != width * height * 3:
        raise RunnerError(f"{path}: PPM pixel data is truncated")
    return width, height, pixels


def write_png(path: Path, width: int, height: int, rgb: bytes) -> None:
    try:
        from PIL import Image  # type: ignore
    except ImportError:
        Image = None
    if Image is not None:
        Image.frombytes("RGB", (width, height), rgb).save(path, format="PNG")
        return

    def chunk(tag: bytes, payload: bytes) -> bytes:
        return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", zlib.crc32(tag + payload))

    stride = width * 3
    raw = b"".join(b"\x00" + rgb[y * stride:(y + 1) * stride] for y in range(height))
    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
           chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))
    path.write_bytes(png)


def frame_stats(width: int, height: int, rgb: bytes) -> tuple[int, float]:
    """(distinct colours, share of the most common colour) of a frame."""
    counts: dict[bytes, int] = {}
    for i in range(0, len(rgb), 3):
        px = rgb[i:i + 3]
        counts[px] = counts.get(px, 0) + 1
    return len(counts), max(counts.values()) / float(width * height)


def verify_png_file(path: Path, min_w: int = 400, min_h: int = 400) -> str:
    """Validate PNG header, dimensions, and non-blank content."""
    if not path.is_file() or path.stat().st_size < 1024:
        raise RunnerError(f"{path}: missing or empty PNG ({path.stat().st_size if path.is_file() else 0} B)")
    raw = path.read_bytes()
    if raw[:8] != b"\x89PNG\r\n\x1a\n" or raw[12:16] != b"IHDR":
        raise RunnerError(f"{path}: invalid PNG signature / IHDR")
    width, height = struct.unpack(">II", raw[16:24])
    if width < min_w or height < min_h:
        raise RunnerError(f"{path}: unexpected dimensions {width}x{height} (expected >= {min_w}x{min_h})")
    try:
        from PIL import Image  # type: ignore
        img = Image.open(path).convert("RGB")
        rgb = img.tobytes()
        colours, dominant = frame_stats(width, height, rgb)
        if colours < 16 or dominant > 0.995:
            raise RunnerError(f"{path}: blank/unrendered PNG ({colours} colours, {dominant * 100:.1f}% single colour)")
        return f"{width}x{height}, {colours} colours, {dominant * 100:.0f}% dominant, {path.stat().st_size:,} B"
    except ImportError:
        return f"{width}x{height}, {path.stat().st_size:,} B"


def capture(qmp: Qmp, out_png: Path, lcd: tuple[int, int]) -> str:
    ppm = out_png.with_suffix(".ppm")
    if ppm.exists():
        ppm.unlink()
    qmp.execute("screendump", {"filename": str(ppm)})
    if not ppm.is_file():
        raise RunnerError(f"QEMU did not write {ppm}")
    width, height, rgb = read_ppm(ppm)
    ppm.unlink()
    if (width, height) != lcd:
        raise RunnerError(f"{out_png.name}: frame is {width}x{height}, expected the {lcd[0]}x{lcd[1]} LCD "
                          "(the firmware did not configure the virtual panel)")
    colours, dominant = frame_stats(width, height, rgb)
    write_png(out_png, width, height, rgb)
    if colours < 8:
        raise RunnerError(f"{out_png.name}: blank frame ({colours} distinct colour(s)); kept for inspection "
                          f"at {out_png}")
    return f"{width}x{height}, {colours} colours, {dominant * 100:.0f}% background"


def resolve_shots(views: str, custom: list[str]) -> list[tuple[str, list[str], list[str]]]:
    shots: list[tuple[str, list[str], list[str]]] = []
    for name in [v.strip() for v in views.split(",") if v.strip()]:
        if name == "all":
            shots += [(n, s[1], s[2]) for n, s in SHOTS.items()]
        elif name in SHOTS:
            shots.append((name, SHOTS[name][1], SHOTS[name][2]))
        else:
            raise RunnerError(f"unknown view `{name}`. Known: all, {', '.join(SHOTS)}", EXIT_ENV)
    for spec in custom:
        name, sep, cmds = spec.partition("=")
        name = name.strip()
        commands = [c.strip() for c in cmds.split(";") if c.strip()]
        if not sep or not re.fullmatch(r"[A-Za-z0-9_.-]+", name) or not commands:
            raise RunnerError(f"bad --shot `{spec}`: expected NAME=\"cmd; cmd; ...\"", EXIT_ENV)
        shots.append((name, commands, []))
    seen: set[str] = set()
    for name, _, _ in shots:
        if name in seen:
            raise RunnerError(f"view `{name}` requested twice (its PNG would be overwritten)", EXIT_ENV)
        seen.add(name)
    return shots


def resolve_web_shots(web_views: str) -> list[tuple[str, str, str]]:
    if not web_views:
        return []
    out: list[tuple[str, str, str]] = []
    seen_files: set[str] = set()
    for name in [v.strip() for v in web_views.split(",") if v.strip()]:
        if name == "all":
            names = list(WEB_ALL_DEFAULT)
        elif name in WEB_SHOTS:
            names = [name]
        else:
            raise RunnerError(f"unknown --web-views item `{name}`. Known: all, {', '.join(WEB_SHOTS)}", EXIT_ENV)
        for key in names:
            desc, suffix, fname = WEB_SHOTS[key]
            if fname in seen_files:
                continue
            seen_files.add(fname)
            out.append((key, suffix, fname))
    return out


def find_chrome(explicit: str | None) -> str:
    candidates = [
        explicit,
        os.environ.get("CHROME_BIN"),
        "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
        shutil.which("google-chrome"),
        shutil.which("chromium"),
        shutil.which("chromium-browser"),
    ]
    for cand in candidates:
        if cand and os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    raise RunnerError("Google Chrome / Chromium not found for --web-views screenshot capture.", EXIT_ENV)


def wait_for_web_console(port: int, timeout: float = 25.0) -> dict:
    """Poll `http://127.0.0.1:<port>/status` until the QEMU HTTP server answers valid JSON."""
    url = f"http://127.0.0.1:{port}/status"
    deadline = time.monotonic() + timeout
    last_err = ""
    while time.monotonic() < deadline:
        try:
            with urllib.request.urlopen(url, timeout=3.0) as resp:
                if resp.status == 200:
                    body = resp.read().decode("utf-8", errors="replace")
                    data = json.loads(body)
                    return data
        except Exception as exc:
            last_err = str(exc)
        time.sleep(0.35)
    raise RunnerError(f"QEMU HTTP Web Server Console did not respond on {url} within {timeout:.0f}s ({last_err})")


def run_web_captures(port: int, web_shots: list[tuple[str, str, str]], out_dir: Path,
                     chrome_bin: str) -> list[Path]:
    status_json = wait_for_web_console(port)
    log(f"HTTP /status OK on 127.0.0.1:{port}: fw_version={status_json.get('fw_version')} "
        f"edition={status_json.get('edition')} dev_name={status_json.get('dev_name')!r}")

    out_dir.mkdir(parents=True, exist_ok=True)
    written: list[Path] = []
    with tempfile.TemporaryDirectory(prefix="wxm-chrome-") as profile_dir:
        for name, suffix, filename in web_shots:
            url = f"http://127.0.0.1:{port}{suffix}"
            png = out_dir / filename
            if png.exists():
                png.unlink()
            cmd = [
                chrome_bin,
                "--headless=new",
                "--disable-gpu",
                "--no-first-run",
                "--no-default-browser-check",
                "--hide-scrollbars",
                f"--user-data-dir={profile_dir}",
                "--window-size=1440,1024",
                "--virtual-time-budget=5500",
                f"--screenshot={png}",
                url,
            ]
            proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=45)
            if proc.returncode != 0 or not png.is_file():
                tail = "\n".join((proc.stdout or "").splitlines()[-20:])
                raise RunnerError(f"Chrome screenshot failed for {url} (exit {proc.returncode}):\n{tail}")
            info = verify_png_file(png, min_w=1000, min_h=700)
            log(f"captured {png}  ({info})  <- {url}")
            written.append(png)
    return written


# ---------------------------------------------------------------------------
# Session
# ---------------------------------------------------------------------------
class Session:
    """Owns the QEMU process this script started and everything attached to it."""

    def __init__(self) -> None:
        self.proc: subprocess.Popen | None = None
        self.uart: Uart | None = None
        self.qmp: Qmp | None = None
        self.sock_dir: Path | None = None
        self.qemu_log = RUN_DIR / "qemu.log"
        self.uart_log = RUN_DIR / "uart.log"
        self._qemu_log_file = None

    def start(self, cmd: list[str], sock_dir: Path, echo_uart: bool) -> None:
        self.sock_dir = sock_dir
        self._qemu_log_file = open(self.qemu_log, "wb")
        self.proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=self._qemu_log_file,
                                     stderr=subprocess.STDOUT)
        log(f"QEMU started, pid {self.proc.pid}")
        deadline = time.monotonic() + 20
        uart_sock, qmp_sock = sock_dir / "uart.sock", sock_dir / "qmp.sock"
        while not (uart_sock.exists() and qmp_sock.exists()):
            if self.proc.poll() is not None:
                raise RunnerError(f"QEMU exited immediately (code {self.proc.returncode}):\n{self.qemu_output()}")
            if time.monotonic() > deadline:
                raise RunnerError(f"QEMU did not create its control sockets:\n{self.qemu_output()}")
            time.sleep(0.05)
        self.uart = Uart(uart_sock, echo_uart)
        self.qmp = Qmp(qmp_sock)
        self.qmp.execute("cont")

    def qemu_output(self) -> str:
        try:
            if self._qemu_log_file:
                self._qemu_log_file.flush()
            return self.qemu_log.read_text(errors="replace")[-4000:]
        except OSError:
            return ""

    def uart_tail(self, lines: int = 40) -> str:
        try:
            return "\n".join(self.uart_log.read_text(errors="replace").splitlines()[-lines:])
        except OSError:
            return ""

    def alive(self) -> bool:
        return self.proc is not None and self.proc.poll() is None

    def stop(self) -> None:
        """Terminate OUR QEMU (and only it). Safe to call more than once."""
        if self.qmp:
            self.qmp.close()
            self.qmp = None
        if self.uart:
            self.uart.close()
            self.uart = None
        proc, self.proc = self.proc, None
        if proc is not None:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
            log(f"QEMU pid {proc.pid} stopped (exit code {proc.returncode})")
        if self._qemu_log_file:
            self._qemu_log_file.close()
            self._qemu_log_file = None
        if self.sock_dir is not None:
            shutil.rmtree(self.sock_dir, ignore_errors=True)
            self.sock_dir = None


def wait_ready(session: Session, timeout: float) -> None:
    assert session.uart is not None
    try:
        session.uart.wait_for(lambda l: l.strip() == "QEMU_UI: READY", timeout, what="`QEMU_UI: READY`")
    except RunnerError as exc:
        raise RunnerError(f"{exc}. The firmware did not bring up the UI.\n--- UART (tail) ---\n"
                          f"{session.uart_tail()}\n--- QEMU ---\n{session.qemu_output()}") from None


def run_captures(session: Session, shots, out_dir: Path, lcd: tuple[int, int], prefill: int,
                 settle_ms: int, prefix: str = "") -> list[Path]:
    uart, qmp = session.uart, session.qmp
    assert uart is not None and qmp is not None
    out_dir.mkdir(parents=True, exist_ok=True)
    # Deterministic frames: stop the live feed, then advance the mock station.
    uart.command("freeze on")
    if prefill > 0:
        uart.command(f"prefill {prefill}", timeout=120)
    written: list[Path] = []
    for name, commands, cleanup in shots:
        for cmd in commands:
            uart.command(cmd)
        uart.command(f"settle {settle_ms}", timeout=settle_ms / 1000.0 + 30)
        png = out_dir / f"{prefix}{name}.png"
        info = capture(qmp, png, lcd)
        log(f"captured {png}  ({info})")
        written.append(png)
        for cmd in cleanup:
            uart.command(cmd)
    uart.command("info")
    return written


def interactive(session: Session, duration: float | None, web_port: int | None) -> None:
    """Live mode: forward terminal lines to the firmware CLI until QEMU exits."""
    assert session.uart is not None
    web_msg = f" | Web Console: http://127.0.0.1:{web_port}/" if web_port else ""
    log(f"live window is up{web_msg}. Type firmware CLI commands here (`help`), Ctrl-C or close the window to quit.")
    deadline = time.monotonic() + duration if duration else None
    stdin_open = True
    while session.alive():
        if deadline is not None and time.monotonic() >= deadline:
            log(f"--duration {duration:g} s elapsed")
            return
        if not stdin_open:
            time.sleep(0.2)
            continue
        try:
            ready, _, _ = select.select([sys.stdin], [], [], 0.2)
        except (OSError, ValueError):
            stdin_open = False
            continue
        if not ready:
            continue
        line = sys.stdin.readline()
        if line == "":
            stdin_open = False  # EOF: keep the window until it is closed
            continue
        if line.strip():
            session.uart.send_line(line.strip())
    log("QEMU exited (window closed)")


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Run the real WG1200 LCD UI and v0.9.1 Web Server Console in Espressif's ESP32-S3 QEMU: "
                    "live SDL window + HTTP port forwarding (default) or headless PNG capture (--views / --web-views).",
        epilog="LCD Views: all, " + ", ".join(SHOTS) + ". Web Views: all, " + ", ".join(WEB_SHOTS) + ".")
    ap.add_argument("--views", metavar="LIST",
                    help="comma-separated 480x480 TFT LCD views to capture as PNG, or `all`.")
    ap.add_argument("--tft-prefix", default="", metavar="PREFIX",
                    help="filename prefix for TFT LCD PNGs (e.g. `tft_` -> `tft_tiles.png`)")
    ap.add_argument("--shot", action="append", default=[], metavar='NAME="cmd; cmd"',
                    help="extra TFT LCD capture defined by firmware CLI commands (repeatable)")
    ap.add_argument("--web-port", type=int, default=None, metavar="PORT",
                    help="forward host TCP 127.0.0.1:PORT to guest HTTP port 80 over QEMU openeth (e.g. 18080)")
    ap.add_argument("--web-views", metavar="LIST",
                    help="comma-separated Web Console views to capture as PNG via headless Chrome "
                         "(home, openclaw, history, settings, station, docs, or `all`)")
    ap.add_argument("--chrome", metavar="PATH",
                    help="Google Chrome / Chromium binary for --web-views")
    ap.add_argument("--open-edition", action="store_true",
                    help="populate EFUSE_BLK_KEY5 in efuse.bin so wxm_is_open_edition_mode() runs in Open Edition mode")
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT_DIR, metavar="DIR",
                    help=f"PNG output directory (default: {DEFAULT_OUT_DIR})")
    ap.add_argument("--live", action="store_true",
                    help="open the SDL window (default when no --views/--shot/--web-views is given)")
    ap.add_argument("--duration", type=float, metavar="SEC", help="live mode: quit after SEC seconds")
    ap.add_argument("--no-build", action="store_true", help="skip `pio run`, use the existing build")
    ap.add_argument("--prefill", type=int, default=150, metavar="N",
                    help="mock packets (simulated minutes) fed before capturing (default 150, 0 = none)")
    ap.add_argument("--settle-ms", type=int, default=1500, metavar="MS",
                    help="max wait for LVGL animations before each capture (default 1500)")
    ap.add_argument("--boot-timeout", type=float, default=120.0, metavar="SEC",
                    help="max wait for the firmware to report the UI ready (default 120)")
    ap.add_argument("--qemu", metavar="PATH", help="qemu-system-xtensa to use (default: WXM_QEMU, PATH, ~/.espressif)")
    ap.add_argument("--pio", metavar="PATH", help="PlatformIO executable (default: PATH, ~/.platformio/penv/bin/pio)")
    ap.add_argument("--check-config", action="store_true",
                    help="only check that the LVGL/LCD options match sdkconfig.wg1200_release, then exit")
    ap.add_argument("--list-views", action="store_true", help="list the capturable TFT & Web views and exit")
    ap.add_argument("-v", "--verbose", action="store_true", help="show the build output and the guest UART log")
    args = ap.parse_args()

    if args.list_views:
        print("=== TFT LCD Views (--views) ===")
        for name, (desc, commands, _) in SHOTS.items():
            print(f"{name:18s} {desc:42s} [{'; '.join(commands)}]")
        print("\n=== Web Server Console Views (--web-views) ===")
        for name, (desc, suffix, fname) in WEB_SHOTS.items():
            print(f"{name:18s} {desc:52s} [{suffix} -> {fname}]")
        return 0

    session = Session()

    def on_signal(signum, _frame):
        raise KeyboardInterrupt(f"signal {signum}")

    for sig in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, on_signal)

    try:
        if args.check_config:
            check_config()
            return 0

        shots = resolve_shots(args.views or "", args.shot)
        web_shots = resolve_web_shots(args.web_views or "")
        capturing = bool(shots or web_shots)
        live = args.live or not capturing
        if args.prefill < 0 or args.prefill > 1440:
            raise RunnerError("--prefill must be 0..1440", EXIT_ENV)
        if args.settle_ms < 0 or args.settle_ms > 60000:
            raise RunnerError("--settle-ms must be 0..60000", EXIT_ENV)
        if args.web_port is not None and not (1 <= args.web_port <= 65535):
            raise RunnerError("--web-port must be 1..65535", EXIT_ENV)

        web_port = args.web_port
        if web_shots and web_port is None:
            web_port = pick_free_tcp_port()
        chrome_bin = find_chrome(args.chrome) if web_shots else ""

        # Environment first: no point in a several-minute build without QEMU.
        qemu = find_qemu(args.qemu)
        check_config(verbose=False)
        if not args.no_build:
            build(find_pio(args.pio), args.verbose)
        check_config()
        flash, efuse, meta = compose_images(open_edition=args.open_edition)
        log(f"flash image {flash} (bootloader {meta['bootloader']} B, app {meta['app']} B"
            f"{', Open Edition KEY5 set' if args.open_edition else ''})")

        sock_dir = Path(tempfile.mkdtemp(prefix="wxmq-", dir="/tmp" if os.path.isdir("/tmp") else None))
        cmd = qemu_command(qemu, flash, efuse, sock_dir, session.uart_log, live,
                           bool(meta["octal_psram"]), web_port)
        log("QEMU command: " + " ".join(shlex.quote(c) for c in cmd))
        session.start(cmd, sock_dir, echo_uart=args.verbose or (live and not capturing))
        wait_ready(session, args.boot_timeout)
        log("firmware UI is ready" + (f" (HTTP Web Console forwarded on http://127.0.0.1:{web_port}/)" if web_port else ""))

        total_pngs: list[Path] = []
        if shots:
            total_pngs += run_captures(session, shots, args.out, (meta["lcd_w"], meta["lcd_h"]),
                                       args.prefill, args.settle_ms, prefix=args.tft_prefix)
        elif web_shots and args.prefill > 0:
            session.uart.command("freeze on")
            session.uart.command(f"prefill {args.prefill}", timeout=120)

        if web_shots:
            assert web_port is not None
            total_pngs += run_web_captures(web_port, web_shots, args.out, chrome_bin)

        if capturing:
            log(f"{len(total_pngs)} screenshot(s) saved in {args.out}")
        if live:
            if capturing:
                session.uart.echo = True
                session.uart.command("freeze off")
            interactive(session, args.duration, web_port)
        return 0
    except RunnerError as exc:
        print(f"[qemu-ui] ERROR: {exc}", file=sys.stderr, flush=True)
        return exc.code
    except KeyboardInterrupt as exc:
        print(f"\n[qemu-ui] interrupted ({exc or 'Ctrl-C'})", file=sys.stderr, flush=True)
        return 130
    finally:
        session.stop()


if __name__ == "__main__":
    sys.exit(main())
