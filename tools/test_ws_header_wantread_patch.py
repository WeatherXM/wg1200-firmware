"""Host tests for ws_header_wantread_patch.py. Run: python3 tools/test_ws_header_wantread_patch.py"""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ws_header_wantread_patch as patcher  # noqa: E402

# The ESP-IDF 6.0.1 function, verbatim, with the include the patch anchors on.
UPSTREAM = '''#include "esp_transport_internal.h"
#include "errno.h"

static int esp_transport_read_exact_size(transport_ws_t *ws, char *buffer, int requested_len, int timeout_ms)
{
    int total_read = 0;
    int len = requested_len;

    while (len > 0) {
        int bytes_read = esp_transport_read_internal(ws, buffer, len, timeout_ms);

        if (bytes_read < 0) {
            return bytes_read; // Return error from the underlying read
        }

        if (bytes_read == 0) {
            // If we read 0 bytes, we return an error, since reading exact number of bytes resulted in a timeout operation
            ESP_LOGW(TAG, "Requested to read %d, actually read %d bytes", requested_len, total_read);
            return -1;
        }

        // Update buffer and remaining length
        buffer += bytes_read;
        len -= bytes_read;
        total_read += bytes_read;
    }
    return total_read;
}
'''


class PatchTest(unittest.TestCase):
    def test_patches_upstream(self):
        out = patcher.patch(UPSTREAM)
        self.assertIn(patcher.MARKER, out)
        self.assertIn('#include "esp_timer.h"', out)
        # A 0-byte read retries until the deadline; a real error still returns at once.
        self.assertIn("continue;", out)
        self.assertIn("return bytes_read; // Return error from the underlying read", out)
        self.assertLess(out.index("continue;"), out.index("return -1;"))

    def test_refuses_already_patched_input(self):
        with self.assertRaises(ValueError):
            patcher.patch(patcher.patch(UPSTREAM))

    def test_fails_closed_when_upstream_changes(self):
        for old, new in (
            ("if (bytes_read == 0) {", "if (bytes_read == 0 && len > 0) {"),
            ("int len = requested_len;", "int remaining = requested_len;"),
            ('#include "esp_transport_internal.h"', '#include "transport_internal.h"'),
        ):
            with self.subTest(old=old):
                self.assertIn(old, UPSTREAM)
                with self.assertRaises(ValueError):
                    patcher.patch(UPSTREAM.replace(old, new))

    def test_main_reports_failure(self):
        self.assertEqual(patcher.main(["prog", "/nonexistent/transport_ws.c", "/tmp/unused.c"]), 1)


if __name__ == "__main__":
    unittest.main()
