#!/usr/bin/env python3
"""Summarize frame-time CSV data. Required column: frame_time_ms."""
import argparse
import csv
import math
import statistics
import sys
from pathlib import Path


def percentile(values, p):
    if not values:
        return float('nan')
    s = sorted(values)
    if len(s) == 1:
        return s[0]
    pos = (len(s) - 1) * p
    lo = math.floor(pos)
    hi = math.ceil(pos)
    if lo == hi:
        return s[lo]
    return s[lo] + (s[hi] - s[lo]) * (pos - lo)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('csv_file', type=Path)
    ap.add_argument('--column', default='frame_time_ms')
    args = ap.parse_args()
    if not args.csv_file.is_file():
        ap.error(f"file not found: {args.csv_file}")
    vals = []
    try:
        with args.csv_file.open(newline='', encoding='utf-8-sig') as f:
            reader = csv.DictReader(f)
            if not reader.fieldnames or args.column not in reader.fieldnames:
                ap.error(f"CSV must contain column {args.column!r}; found {reader.fieldnames}")
            for rownum, row in enumerate(reader, 2):
                try:
                    v = float(row[args.column])
                except (TypeError, ValueError):
                    raise ValueError(f"row {rownum}: invalid {args.column}={row.get(args.column)!r}")
                if not math.isfinite(v) or v <= 0:
                    raise ValueError(f"row {rownum}: frame time must be finite and >0, got {v}")
                vals.append(v)
    except (OSError, UnicodeError, ValueError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 2
    if len(vals) < 100:
        print(f"warning: only {len(vals)} frames; use a longer capture for acceptance", file=sys.stderr)
    if not vals:
        print("error: no frame times", file=sys.stderr)
        return 2
    avg_fps = 1000.0 / statistics.mean(vals)
    # 1% low: reciprocal of the mean frame time among the slowest 1% frames.
    slow_n = max(1, math.ceil(len(vals) * 0.01))
    one_pct_low = 1000.0 / statistics.mean(sorted(vals, reverse=True)[:slow_n])
    print(f"frames: {len(vals)}")
    print(f"duration_s: {sum(vals) / 1000.0:.3f}")
    print(f"average_fps: {avg_fps:.3f}")
    for p, label in [(0.50,'p50'),(0.90,'p90'),(0.95,'p95'),(0.99,'p99')]:
        ms = percentile(vals, p)
        print(f"{label}_frame_time_ms: {ms:.3f}")
        print(f"{label}_equivalent_fps: {1000.0/ms:.3f}")
    print(f"one_percent_low_fps: {one_pct_low:.3f}")
    print(f"max_frame_time_ms: {max(vals):.3f}")
    print(f"min_frame_time_ms: {min(vals):.3f}")
    print(f"strict_average_gt_40: {'PASS' if avg_fps > 40.0 else 'FAIL'}")
    print(f"p95_le_25ms: {'PASS' if percentile(vals,0.95) <= 25.0 else 'FAIL'}")
    return 0

if __name__ == '__main__':
    raise SystemExit(main())
