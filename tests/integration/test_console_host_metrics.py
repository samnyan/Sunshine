"""Regression tests for Console host sampling. Run with Python unittest discovery."""

import io
import json
import unittest
from unittest.mock import Mock, patch

import console_host_metrics as metrics


class HostMetricsTest(unittest.TestCase):
    """@brief Verify sampling gaps, device selection and authenticated status reads."""

    @patch.object(metrics.http.client, "HTTPSConnection")
    def test_check_certificate_before_sending_login(self, https):
        """@brief A mismatched server cannot receive the request header."""
        conn = https.return_value
        conn.sock.getpeercert.return_value = b"another instance"
        with self.assertRaisesRegex(ValueError, "certificate differs"):
            metrics.video_status("localhost", 47990, b"original", "Basic abc")
        conn.request.assert_not_called()
        conn.close.assert_called_once()

    @patch.object(metrics.http.client, "HTTPSConnection")
    def test_status_or_http_error(self, https):
        """@brief Preserve zero, absent FPS and HTTP status without following redirects."""
        conn = https.return_value
        conn.sock.getpeercert.return_value = b"expected"
        response = conn.getresponse.return_value
        response.status = 200
        for fps in [None, 0, 59.94]:
            with self.subTest(fps=fps):
                status = {"actual": None, "state": "idle", "delivered_fps": fps}
                response.read.return_value = json.dumps(status).encode()
                self.assertEqual(metrics.video_status("localhost", 47990, b"expected", "Basic abc"), status)
        response.read.return_value = b"{}"
        with self.assertRaisesRegex(ValueError, "lacks Console"):
            metrics.video_status("localhost", 47990, b"expected", "Basic abc")
        for code in [307, 401]:
            response.status = code
            with self.assertRaisesRegex(ValueError, str(code)):
                metrics.video_status("localhost", 47990, b"expected", "Basic abc")

    @patch.object(metrics, "command_output")
    def test_host_counter_units_and_missing_values(self, command):
        """@brief Keep Docker units and device counters, including a driver reporting an unavailable value."""
        command.return_value = '{"CPUPerc":"112%", "MemUsage":"97MiB / 2GiB"}'
        self.assertEqual(metrics.container_stats("sunshine"), {"cpu": "112%", "memory": "97MiB / 2GiB"})
        command.return_value = "25, [N/A], 170"
        self.assertEqual(metrics.nvidia_stats("GPU-test"), {
            "gpu_percent": "25", "encoder_percent": "[N/A]", "memory_mib": "170",
        })
        self.assertIn("--id=GPU-test", command.call_args.args[0])
        command.return_value = "10, 5, 100\n20, 7, 120"
        with self.assertRaisesRegex(ValueError, "exactly one"):
            metrics.nvidia_stats("GPU-test")

    def test_missing_reading_preserves_other_probes_and_recovery(self):
        """@brief Preserve independent readings on failure and sample the end of the requested duration."""
        clock = 0

        def advance(seconds):
            nonlocal clock
            clock += seconds

        capture = Mock(side_effect=[{"state": "streaming"}, OSError("disconnected"), {"state": "streaming"}])
        output = io.StringIO()
        with patch.object(metrics.time, "monotonic", lambda: clock), patch.object(metrics.time, "sleep", advance):
            complete = metrics.record({"capture": capture, "container": lambda: "available"}, 9, 5, output)
        rows = [json.loads(row) for row in output.getvalue().splitlines()]
        self.assertFalse(complete)
        self.assertEqual([row["elapsed_s"] for row in rows], [0, 5, 9])
        self.assertEqual(rows[1]["errors"], {"capture": "disconnected"})
        self.assertIsNone(rows[1]["capture"])
        self.assertEqual(rows[1]["container"], "available")
        self.assertEqual(rows[2]["capture"]["state"], "streaming")


if __name__ == "__main__":
    unittest.main()
