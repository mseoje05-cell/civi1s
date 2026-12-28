"""Exercise the offline command with the driver's actual IOLog formats."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "UniXNU-zijin/package/ZijinDisplay/NativeLegacyDisplay.cpp"
FORMATS = re.findall(r'IOLog\("(T733 frame-profile: [^"]+)\\n"', SOURCE.read_text())


def header(count, latest):
    return (f"T733 frame-profile-summary: clock=continuous units=us capacity=512 "
            f"count={count} overwritten={max(latest - 512, 0)} latest_sequence={latest}\n")


def frame(seq, upper, **overrides):
    fields = dict(sequence=seq, frame_id=seq + 100, completion=1, queued=1, valid=255,
                  composition_start_us=upper - 12000, swap_issued_us=upper - 10000,
                  requested_presentation_us=upper - 7300, accepted_us=upper - 9000,
                  read_fence_active_us=upper - 8500, producer_wait_us=upper - 8300,
                  producer_ready_us=upper - 3000, dpu_submit_us=upper - 1500,
                  display_lower_us=upper - 1500, display_upper_us=upper, dpu_source=2,
                  submissions=1, exact_submissions=1, stored_submissions=1,
                  first_submit_us=upper - 8000, last_submit_us=upper - 7000,
                  gpu_complete_observed_us=upper - 3500)
    fields.update(overrides)

    def replace(match):
        key, kind = match.groups()
        value = fields.get(key, 0)
        return f"{key}={value:x}" if kind == "x" else f"{key}={value}"

    return "".join("kernel: " + re.sub(r"(\w+)=%(llu|u|x)", replace, fmt) + "\n" for fmt in FORMATS)


class FrameProfileTest(unittest.TestCase):
    def run_cli(self, log, *options, code=0):
        self.assertEqual(len(FORMATS), 9)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "gpu.log"
            path.write_text(log)
            proc = subprocess.run([sys.executable, ROOT / "tools/frame-profile.py", path, *options],
                                  capture_output=True, text=True)
        self.assertEqual(proc.returncode, code, proc.stderr)
        return json.loads(proc.stdout) if proc.stdout else {}

    def test_120_60_and_long_intervals(self):
        dump = header(5, 5) + "".join(frame(i, t) for i, t in
                                      enumerate([100000, 108333, 116667, 133334, 158334], 1))
        result = self.run_cli(dump)
        self.assertEqual(result["observed_surface_fps"], 68.57)
        self.assertEqual(result["cadence_us"]["dpu_observation"],
                         dict(n=4, p50=8334, p95=25000, sub_half=0, one=2, two=1, three_plus=1))
        self.assertEqual(result["minimum_over_8_33ms"], 2)
        self.assertEqual(result["minimum_over_16_67ms"], 1)
        self.assertEqual(result["stages_us"]["producer_wait"]["p50"], 5300)
        self.assertEqual(result["stages_us"]["writer_last_to_observed"]["p95"], 3500)
        self.assertEqual(result["longest"][0]["sequence"], 5)
        self.assertEqual(result["longest"][0]["min_us"], 23499)
        self.assertEqual(result["longest"][0]["max_us"], 26501)

    def test_skip_missing_and_invalid_frames_without_bridging(self):
        log = (header(11, 11) + frame(1, 100000) + frame(3, 116667) +
               frame(4, 125000, completion=3) + frame(5, 133333, status=0xe00002d5) +
               frame(6, 141667, completion=4) + frame(7, 150000, dpu_source=1) +
               frame(8, 158333, valid=127) + frame(9, 166667) * 2 +
               frame(10, 175000) + frame(11, 183333).split("part=8")[0])
        result = self.run_cli(log, code=1)
        self.assertEqual(result["adjacent_intervals"], 0)
        self.assertNotIn("observed_surface_fps", result)
        self.assertEqual(result["excluded"],
                         dict(incomplete=3, fallback=1, invalid=2, dropped=1, polled_or_unknown=1))

    def test_latest_snapshot_only_and_unreliable_metadata(self):
        dump = (header(2, 2) + frame(1, 100000) + frame(2, 108333) +
                header(3, 515) + frame(513, 200000) + frame(514, 208333) +
                frame(515, 225000, gpu_flags=128, valid=254, producer_ready_us=0))
        result = self.run_cli(dump, "--last", "2")
        self.assertEqual(result["history_overwritten"], 3)
        self.assertEqual(result["observed_surface_fps"], 60)
        self.assertNotIn("composition", result["cadence_us"])
        self.assertNotIn("producer_wait", result["stages_us"])
        self.assertNotIn("writer_last_to_observed", result["stages_us"])

    def test_timestamps_not_counter_or_nominal_hz_drive_cadence(self):
        # Command-mode panels can report the same dpu_frame throughout.
        dump = header(4, 4) + "".join(frame(i, t) for i, t in
                                      enumerate([100000, 100000, 100100, 160100], 1))
        result = self.run_cli(dump)
        self.assertEqual(result["adjacent_intervals"], 2)
        self.assertEqual(result["excluded"]["non_increasing_interval"], 1)
        self.assertEqual(result["cadence_us"]["dpu_observation"]["sub_half"], 1)
        self.assertEqual(result["cadence_us"]["dpu_observation"]["three_plus"], 1)

    def test_no_matching_snapshot(self):
        self.run_cli("T733 DPU pace: 10 pictures at 60 Hz\n", code=2)
        self.run_cli("T733 frame-profile-summary: allocation_failed=1\n", code=2)
