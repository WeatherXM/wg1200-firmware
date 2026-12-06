"""Generate a build-local esp_websocket_client.c whose task stack lives in PSRAM.

Why this exists: PlatformIO exports IDF_COMPONENT_OVERWRITE_MANAGED_COMPONENTS=1,
so the IDF component manager restores pristine managed_components/ sources on
every CMake configure (i.e. every clean build). The former in-place patch in
pre_actions.py ran *before* CMake and was therefore silently reverted, leaving
each WebSocket client task stack (8 KB OpenClaw + 8 KB Cloud Bridge) in scarce
internal DMA SRAM and starving the ThingsBoard MQTT task.

This script never mutates managed_components/. It writes a patched copy into
the build directory; CMakeLists.txt swaps it in as the component's only source.
It fails loudly if upstream no longer matches, so the policy cannot be dropped
silently again.

Usage: ws_psram_stack_patch.py <pristine esp_websocket_client.c> <output.c>
"""
from pathlib import Path
import sys

MARKER = "WG1200_WS_PSRAM_STACK"

ORIG_CREATE = (
    '    if (xTaskCreatePinnedToCore(esp_websocket_client_task, client->config->task_name ? client->config->task_name : "websocket_task",\n'
    '                                client->config->task_stack, client, client->config->task_prio, &client->task_handle, client->config->task_core_id) != pdTRUE) {'
)

# XIP-safe only when instructions + rodata are fetched from PSRAM; otherwise
# keep the stack internal. Internal fallback preserves behaviour if PSRAM is
# exhausted. WebSocket event handlers must never write flash/NVS directly.
NEW_CREATE = (
    '#if defined(CONFIG_SPIRAM_FETCH_INSTRUCTIONS) && defined(CONFIG_SPIRAM_RODATA)\n'
    '    /* ' + MARKER + ': keep the task stack out of internal DMA SRAM. */\n'
    '    if (xTaskCreatePinnedToCoreWithCaps(esp_websocket_client_task, client->config->task_name ? client->config->task_name : "websocket_task",\n'
    '                                client->config->task_stack, client, client->config->task_prio, &client->task_handle, client->config->task_core_id,\n'
    '                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdTRUE &&\n'
    '        xTaskCreatePinnedToCoreWithCaps(esp_websocket_client_task, client->config->task_name ? client->config->task_name : "websocket_task",\n'
    '                                client->config->task_stack, client, client->config->task_prio, &client->task_handle, client->config->task_core_id,\n'
    '                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdTRUE) {\n'
    '#else\n'
    '    if (xTaskCreatePinnedToCoreWithCaps(esp_websocket_client_task, client->config->task_name ? client->config->task_name : "websocket_task",\n'
    '                                client->config->task_stack, client, client->config->task_prio, &client->task_handle, client->config->task_core_id,\n'
    '                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdTRUE) {\n'
    '#endif'
)

ORIG_INCLUDE = '#include "freertos/task.h"'
NEW_INCLUDE = ORIG_INCLUDE + '\n#include "freertos/idf_additions.h"\n#include "esp_heap_caps.h"'

# Tasks created WithCaps must be deleted WithCaps or the stack + TCB leak.
ORIG_DELETE = "    vTaskDelete(NULL);\n}\n\nesp_err_t esp_websocket_client_start"
NEW_DELETE = "    vTaskDeleteWithCaps(NULL);\n}\n\nesp_err_t esp_websocket_client_start"


def patch(source: str) -> str:
    if MARKER in source:
        raise ValueError("input is already patched; expected pristine upstream source")
    for name, old in (("task create", ORIG_CREATE), ("task self-delete", ORIG_DELETE), ("freertos include", ORIG_INCLUDE)):
        if source.count(old) != 1:
            raise ValueError(
                f"esp_websocket_client.c {name} site not found exactly once; "
                "upstream changed - re-verify the PSRAM stack patch"
            )
    if "xTaskCreate" in source.replace(ORIG_CREATE, ""):
        raise ValueError("unexpected additional task creation in esp_websocket_client.c")
    source = source.replace(ORIG_INCLUDE, NEW_INCLUDE)
    source = source.replace(ORIG_CREATE, NEW_CREATE)
    source = source.replace(ORIG_DELETE, NEW_DELETE)
    return source


def main(argv):
    if len(argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    src, out = Path(argv[1]), Path(argv[2])
    try:
        updated = patch(src.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        print(f"ws_psram_stack_patch: {exc}", file=sys.stderr)
        return 1
    out.parent.mkdir(parents=True, exist_ok=True)
    if not out.exists() or out.read_text(encoding="utf-8") != updated:
        out.write_text(updated, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
