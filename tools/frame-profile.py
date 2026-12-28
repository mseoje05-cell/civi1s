#!/usr/bin/env python3
"""Summarize the last K154 'gpu' frame-profile dump, off-device."""
import argparse
from collections import Counter, defaultdict
import json
from math import ceil
from pathlib import Path
import re


# NativeLegacyDisplay.cpp emits nine independently logged parts per sequence.
FIELDS = (
    "parts frame_id completion status queued valid gpu_status gpu_flags",
    "composition_start_us swap_issued_us",
    "requested_presentation_us accepted_us",
    "read_fence_active_us producer_wait_us producer_ready_us",
    "dpu_submit_us display_lower_us display_upper_us",
    "dpu_frame dpu_source captured_fence first_fence last_fence",
    "submissions exact_submissions fallback_submissions stored_submissions",
    "first_submit_us last_submit_us gpu_complete_observed_us",
    "match_cache_hit match_segments match_us",
)


def capture(lines, limit):
    """Use one snapshot only. Missing or repeated parts break adjacency."""
    summary = None
    rows = defaultdict(dict)
    for line in lines:
        if "T733 frame-profile-summary:" in line:
            summary = dict(re.findall(r"(\w+)=(\w+)", line.split("T733 frame-profile-summary:", 1)[1]))
            latest = int(summary.get("latest_sequence", 0))
            rows.clear()
        elif summary and "T733 frame-profile:" in line:
            fields = dict(re.findall(r"(\w+)=(\w+)", line.split("T733 frame-profile:", 1)[1]))
            try:
                sequence, part = int(fields["sequence"]), int(fields["part"])
                if latest - limit < sequence <= latest and 0 <= part < len(FIELDS):
                    row = rows[sequence]
                    row[part] = None if part in row else {
                        k: int(fields[k], 16 if k in ("status", "gpu_status") else 10)
                        for k in FIELDS[part].split()
                    }
            except (KeyError, ValueError):
                continue
    if not summary or summary.get("clock") != "continuous" or summary.get("units") != "us":
        raise ValueError("need a K154 frame-profile-summary with clock=continuous units=us")
    count = int(summary["count"])
    if not 0 < count <= 512 or latest < count:
        raise ValueError("empty or invalid frame history")
    count = min(limit, count)
    frames = {}
    for seq in range(latest - count + 1, latest + 1):
        parts = rows[seq]
        if len(parts) == len(FIELDS) and all(parts.values()) and parts[0]["parts"] == len(FIELDS):
            frames[seq] = {k: v for part in parts.values() for k, v in part.items()}
    return count, int(summary["overwritten"]), frames


def exclusion(f):
    if f["completion"] != 1:
        return {2: "blank", 3: "fallback", 4: "dropped"}.get(f["completion"], "unknown")
    if f["status"] or not f["queued"] or not f["valid"] & 128:
        return "invalid"
    if not 0 < f["dpu_submit_us"] <= f["display_lower_us"] <= f["display_upper_us"]:
        return "invalid"
    if f["dpu_source"] != 2:
        return "polled_or_unknown"
    return None


def stages(f):
    spans = {}

    def add(label, start, end, mask):
        a, b = f[start], f[end]
        if f["valid"] & mask == mask and 0 < a <= b:
            spans[label] = b - a

    add("composition_to_swap", "composition_start_us", "swap_issued_us", 1 | 2)
    add("accepted_to_read_fence", "accepted_us", "read_fence_active_us", 8 | 16)
    add("producer_wait", "producer_wait_us", "producer_ready_us", 32)
    add("ready_to_submit", "producer_ready_us", "dpu_submit_us", 32)
    add("submit_to_observation", "dpu_submit_us", "display_upper_us", 128)
    add("observation_uncertainty", "display_lower_us", "display_upper_us", 128)
    # Only exact direct writers. The CPU observes completion after the GPU finishes.
    if (not f["gpu_status"] and not f["gpu_flags"] and
            f["submissions"] == f["exact_submissions"] > 0 and not f["fallback_submissions"]):
        add("writer_first_to_observed", "first_submit_us", "gpu_complete_observed_us", 64)
        add("writer_last_to_observed", "last_submit_us", "gpu_complete_observed_us", 64)
    return spans


def distribution(values):
    values = sorted(values)
    n = len(values)
    return {"n": n, "p50": values[ceil(n * .5) - 1], "p95": values[ceil(n * .95) - 1]}


def cadence(values):
    # Nearest number of 120 Hz periods, not a strict 8333 us threshold.
    periods = Counter(min(3, (us * 120 + 500_000) // 1_000_000) for us in values)
    return dict(distribution(values), sub_half=periods[0], one=periods[1], two=periods[2],
                three_plus=periods[3])


def analyze(lines, limit):
    count, overwritten, frames = capture(lines, limit)
    excluded = Counter(incomplete=count - len(frames))
    accepted = {}
    for seq, frame in frames.items():
        reason = exclusion(frame)
        if reason:
            excluded[reason] += 1
        else:
            accepted[seq] = frame

    gaps, spans, pairs = defaultdict(list), defaultdict(list), []
    for seq, f in accepted.items():
        prev = accepted.get(seq - 1)
        if not prev:
            continue
        if f["display_upper_us"] <= prev["display_upper_us"]:
            excluded["non_increasing_interval"] += 1
            continue
        delta = f["display_upper_us"] - prev["display_upper_us"]
        gaps["dpu_observation"].append(delta)
        for name, key, flag in (("composition", "composition_start_us", 1),
                                ("swap", "swap_issued_us", 2),
                                ("requested", "requested_presentation_us", 4)):
            if f["valid"] & prev["valid"] & flag and 0 < prev[key] < f[key]:
                gaps[name].append(f[key] - prev[key])
        durations = stages(f)
        for name, us in durations.items():
            spans[name].append(us)
        # The driver truncates continuous timestamps to whole microseconds.
        pairs.append(dict(sequence=seq, frame_id=f["frame_id"], observed_us=delta,
                          min_us=max(0, f["display_lower_us"] - prev["display_upper_us"] - 1),
                          max_us=f["display_upper_us"] - prev["display_lower_us"] + 1,
                          stages_us=durations))

    result = dict(records=count, history_overwritten=overwritten, excluded=excluded,
                  vblank_surfaces=len(accepted), adjacent_intervals=len(pairs))
    if pairs:
        result.update(
            observed_surface_fps=round(len(pairs) * 1_000_000 / sum(gaps["dpu_observation"]), 2),
            cadence_us={k: cadence(v) for k, v in gaps.items()},
            minimum_over_8_33ms=sum(p["min_us"] * 120 > 1_000_000 for p in pairs),
            minimum_over_16_67ms=sum(p["min_us"] * 60 > 1_000_000 for p in pairs),
            stages_us={k: distribution(v) for k, v in spans.items()},
            longest=sorted(pairs, key=lambda p: p["observed_us"], reverse=True)[:5])
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--last", type=int, default=512, help="last 1-512 records of the newest snapshot")
    args = parser.parse_args()
    if not 1 <= args.last <= 512:
        parser.error("--last must be between 1 and 512")
    try:
        with args.log.open(encoding="utf-8", errors="replace") as stream:
            result = analyze(stream, args.last)
    except (OSError, ValueError, KeyError) as error:
        parser.error(str(error))
    print(json.dumps(result, indent=2))
    if not result["adjacent_intervals"]:
        parser.exit(1, "no adjacent valid vblank surface observations\n")


if __name__ == "__main__":
    main()
