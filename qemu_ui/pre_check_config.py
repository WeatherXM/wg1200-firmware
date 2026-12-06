# PlatformIO pre-build step of the QEMU-only wg1200_qemu environment.
#
# Fails the build when the LVGL / LCD options of this project (sdkconfig.defaults
# and, once generated, sdkconfig.wg1200_qemu) no longer match the production
# ../sdkconfig.wg1200_release: the virtual LCD must render what the device does.
# The check itself lives in tools/run_wg1200_qemu_ui.py (--check-config).
import subprocess
import sys
from pathlib import Path

Import("env")  # noqa: F821  (provided by PlatformIO / SCons)

_runner = Path(env["PROJECT_DIR"]).resolve().parent / "tools" / "run_wg1200_qemu_ui.py"  # noqa: F821
if subprocess.call([sys.executable, str(_runner), "--check-config"]) != 0:
    env.Exit(1)  # noqa: F821
