"""Regression checks for the A/V sync reference and recording analyzer."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

import av_sync


class MarkerAlignmentTest(unittest.TestCase):
    """Exercise event identity matching independently of the media decoder."""

    def setUp(self):
        _, _, frames = av_sync.make_schedule(1200, 30, 23, 812)
        self.reference = [frame / 30 for frame in frames]

    def test_crops_and_dropped_events_preserve_offset_and_drift(self):
        reference = self.reference
        video = [5 + t for index, t in enumerate(reference) if 4 <= index <= 30 and index % 4]
        audio = [5.23 + 1.0003 * t for index, t in enumerate(reference) if 6 <= index <= 35 and index % 5]
        # An unrelated flash before the crop should not shift the matched identities.
        video.insert(0, video[0] - 1.7)
        result = av_sync.measure(reference, video, audio, 5, 300, 120)
        self.assertEqual(result["events"][0]["reference_s"], reference[6])
        self.assertLess(result["shared_events"], result["reference_events_in_shared_span"])
        self.assertAlmostEqual(result["offset_at_first_marker_ms"], 230 + 0.3 * reference[6], places=6)
        self.assertAlmostEqual(result["drift_ms_per_minute"], 18, places=6)

    def test_periodic_events_have_ambiguous_identities(self):
        periodic = list(range(0, 600, 20))
        cropped = [t + 13.2 for t in periodic[4:24]]
        shifted = [t + 33.2 for t in periodic[4:24]]
        with self.assertRaisesRegex(av_sync.SyncError, "Ambiguous video event alignment"):
            av_sync.measure(periodic, cropped, shifted, 5, 300, 120)

    def test_wrong_periodic_capture_cannot_match_irregular_reference(self):
        periodic = list(range(0, 500, 20))
        with self.assertRaisesRegex(av_sync.SyncError, "No reliable video alignment"):
            av_sync.measure(self.reference, periodic, periodic, 5, 60, 120)

    def test_too_few_events_or_too_short_span_fails(self):
        with self.assertRaisesRegex(av_sync.SyncError, "Insufficient video markers"):
            av_sync.measure(self.reference, self.reference[:4], self.reference, 5, 60, 120)
        with self.assertRaisesRegex(av_sync.SyncError, "Insufficient span"):
            av_sync.measure(self.reference, self.reference[:7], self.reference[:7], 5, 300, 120)
        with self.assertRaisesRegex(av_sync.SyncError, "Insufficient shared A/V markers"):
            av_sync.measure(self.reference, self.reference[:8], self.reference[5:15], 5, 60, 120)

    def test_large_recording_jump_does_not_report_a_linear_drift(self):
        broken_audio = [t + (0.2 if index >= 8 else 0.0) for index, t in enumerate(self.reference[:16])]
        with self.assertRaisesRegex(av_sync.SyncError, "deviate from a linear drift"):
            av_sync.measure(self.reference, self.reference[:16], broken_audio, 5, 60, 60)

    def test_marker_detector_ignores_partial_start_and_isolated_flashes(self):
        first, markers = av_sync.detect_markers([
            (0.1, True), (0.17, True), (0.2, False), (0.21, True), (0.22, False),
            (0.5, True), (0.53, True), (0.56, True), (0.57, True), (0.6, False),
        ], "video")
        self.assertEqual(first, 0.1)
        self.assertEqual(markers, [0.5])

    def test_default_schedule_spans_an_hour(self):
        duration_frames, _, markers = av_sync.make_schedule(3600, 30, 30, 4270)
        self.assertEqual(duration_frames, 108000)
        self.assertEqual(len(markers), 119)
        self.assertGreater((markers[-1] - markers[0]) / 30, 3500)


@unittest.skipUnless(shutil.which("ffmpeg") and shutil.which("ffprobe"), "FFmpeg and ffprobe are required")
class RecordingTest(unittest.TestCase):
    """Decode real frames and PCM timestamps through the same CLI used on hardware."""

    def test_recording_with_different_first_pts_and_known_drift(self):
        tool = [sys.executable, str(Path(av_sync.__file__).resolve())]
        with tempfile.TemporaryDirectory() as temporary_directory:
            directory = Path(temporary_directory)
            source = directory / "reference.mp4"
            manifest = source.with_suffix(".events.json")
            recording = directory / "offset and drift.mkv"
            subprocess.run(tool + [
                "generate", str(source), "--duration", "36", "--interval", "2",
                "--width", "96", "--height", "64",
            ], check=True, capture_output=True, text=True)
            original = self.analyze(tool, source, manifest)
            self.assertAlmostEqual(original["offset_at_first_marker_ms"], 0, delta=12)
            self.assertAlmostEqual(original["drift_ms_per_minute"], 0, delta=12)

            # Omit an early run of video frames without resetting timestamps.
            # Slow the audio samples and give both tracks distinct nonzero PTS.
            subprocess.run([
                "ffmpeg", "-hide_banner", "-nostdin", "-loglevel", "error", "-copyts", "-itsoffset", "2", "-i", str(source),
                "-map", "0:v:0", "-map", "0:a:0", "-vf", "select='not(between(t,2.4,2.8))'",
                "-fps_mode:v", "passthrough", "-c:v", "libx264", "-preset", "ultrafast",
                "-af", "asetrate=47808,aresample=48000,asetpts=PTS-STARTPTS+2.240/TB",
                "-c:a", "pcm_s16le", str(recording),
            ], check=True, capture_output=True, text=True)
            result = self.analyze(tool, recording, manifest)
            self.assertAlmostEqual(result["video_first_pts_s"], 2, delta=0.002)
            self.assertAlmostEqual(result["audio_first_pts_s"], 2.24, delta=0.002)
            rate_error = 48000 / 47808 - 1
            first_reference = result["events"][0]["reference_s"]
            self.assertAlmostEqual(result["offset_at_first_marker_ms"], 240 + first_reference * rate_error * 1000, delta=12)
            self.assertAlmostEqual(result["drift_ms_per_minute"], rate_error * 60000, delta=12)
            self.assertEqual(result["shared_events"], original["shared_events"])

    def test_maximum_marker_count_encodes_and_decodes(self):
        tool = [sys.executable, str(Path(av_sync.__file__).resolve())]
        with tempfile.TemporaryDirectory() as temporary_directory:
            source = Path(temporary_directory) / "400 markers.mp4"
            subprocess.run(tool + [
                "generate", str(source), "--duration", "411", "--interval", "1", "--fps", "10",
                "--width", "64", "--height", "48",
            ], check=True, capture_output=True, text=True)
            result = self.analyze(tool, source, source.with_suffix(".events.json"))
            self.assertEqual(result["shared_events"], 400)
            self.assertGreater(result["span_s"], 400)

    def analyze(self, tool, recording, manifest):
        """Return structured CLI results for a short recording."""
        process = subprocess.run(tool + [
            "analyze", str(recording), str(manifest), "--min-span", "25", "--json",
        ], check=True, capture_output=True, text=True)
        return json.loads(process.stdout)


if __name__ == "__main__":
    unittest.main()
