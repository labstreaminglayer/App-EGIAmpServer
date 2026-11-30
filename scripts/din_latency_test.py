#!/usr/bin/env python3
"""Measure a split TTL edge with the GES500 DIN outlet and a scaled MCC outlet.

Run on the host publishing both streams. Start the outlets and let the MCC clock
fit settle for 30 s. Start pulses after READY and stop before capture ends.
Use a randomized rising-edge spacing greater than twice --window-ms.
The CSV keeps unpaired events as well as paired edges, in raw LSL clock seconds.
"""
import argparse
import bisect
import csv
import socket
import statistics
import time
from concurrent.futures import ThreadPoolExecutor
from math import ceil


def din_edges(inlet, mask, end, clock):
    edges = []
    high = False
    while time.monotonic() < end:
        sample, stamp = inlet.pull_sample(timeout=0.1)
        observed = clock()
        if sample is None:
            continue
        active = bool(int(sample[0]) & mask)
        if active and not high:
            edges.append((stamp, observed))
        high = active
    return edges


def mcc_edges(inlet, channel, level, end, rate):
    edges = []
    previous = None
    gaps = []
    while time.monotonic() < end:
        samples, stamps = inlet.pull_chunk(timeout=0.02, max_samples=2048)
        for sample, stamp in zip(samples, stamps):
            voltage = sample[channel]
            if previous is not None:
                last_stamp, last_voltage = previous
                if not 0 < stamp - last_stamp < 1.5 / rate:
                    gaps.append((last_stamp, stamp))
                elif last_voltage < level <= voltage:
                    fraction = (level - last_voltage) / (voltage - last_voltage)
                    edges.append(last_stamp + fraction * (stamp - last_stamp))
            previous = stamp, voltage
    return edges, gaps


def pair_edges(reference, markers, window):
    # Only accept a pair if each edge has exactly one possible counterpart.
    reference = sorted(reference)
    markers = sorted(markers)
    candidates = [[] for _ in reference]
    counts = [0] * len(markers)
    for j, (stamp, _) in enumerate(markers):
        left = bisect.bisect_left(reference, stamp - window)
        right = bisect.bisect_right(reference, stamp + window)
        counts[j] = right - left
        for i in range(left, right):
            candidates[i].append(j)
    used = set()
    for edge, possible in zip(reference, candidates):
        if len(possible) == 1 and counts[possible[0]] == 1:
            j = possible[0]
            used.add(j)
            yield edge, *markers[j]
        else:
            yield edge, None, None
    for j, (stamp, observed) in enumerate(markers):
        if j not in used:
            yield None, stamp, observed


def main():
    import pylsl

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", help="new output file")
    parser.add_argument("--din", required=True, help="exact DIN stream name")
    parser.add_argument("--mcc", default="MCCDaq")
    parser.add_argument("--channel", required=True, type=int, help="zero-based index in MCC stream")
    parser.add_argument("--mask", type=lambda x: int(x, 0), default=0x10000)
    parser.add_argument("--level", type=float, default=1.5, help="rising threshold in volts")
    parser.add_argument("--seconds", type=float, default=120)
    parser.add_argument("--window-ms", type=float, default=50)
    args = parser.parse_args()
    streams = pylsl.resolve_streams(wait_time=2)
    selected = []
    for name in (args.din, args.mcc):
        matches = [s for s in streams if s.name() == name]
        if len(matches) != 1:
            parser.error(f"expected one {name!r} stream, saw {len(matches)}")
        stream = matches[0]
        if stream.hostname().split('.')[0].lower() != socket.gethostname().split('.')[0].lower():
            parser.error(f"{name!r} is on {stream.hostname()}. Run on the outlet host.")
        selected.append(stream)
    din, mcc = selected
    if mcc.channel_format() != pylsl.cf_float32 or not 0 <= args.channel < mcc.channel_count():
        parser.error("select a valid channel of the scaled MCC stream")
    if args.seconds <= 0 or args.window_ms <= 0 or mcc.nominal_srate() <= 0:
        parser.error("capture duration, matching window and MCC sample rate must be positive")
    with open(args.csv, 'x', newline='') as out:
        writer = csv.writer(out)
        writer.writerow(["mcc_edge_s", "din_stamp_s", "din_pull_s"])
        with ThreadPoolExecutor(max_workers=2) as pool:
            d, m = (pylsl.StreamInlet(s, recover=False) for s in selected)
            d.open_stream(timeout=5)
            m.open_stream(timeout=5)
            end = time.monotonic() + args.seconds
            din_task = pool.submit(din_edges, d, args.mask, end, pylsl.local_clock)
            mcc_task = pool.submit(mcc_edges, m, args.channel, args.level, end, mcc.nominal_srate())
            print(f"READY ({mcc.nominal_srate():g} Hz MCC, {args.seconds:g} s capture)", flush=True)
            markers = din_task.result()
            reference, gaps = mcc_task.result()
        rows = list(pair_edges(reference, markers, args.window_ms / 1000))
        writer.writerows(rows)
    pairs = [(edge, stamp, obs) for edge, stamp, obs in rows if None not in (edge, stamp, obs)]
    if gaps:
        with open(args.csv + ".gaps.csv", "x", newline="") as out:
            writer = csv.writer(out)
            writer.writerow(["previous_mcc_stamp_s", "next_mcc_stamp_s"])
            writer.writerows(gaps)
    print(f"MCC rises {len(reference)}, DIN rises {len(markers)}, paired {len(pairs)}, MCC gaps {len(gaps)}")
    for i, label in [(1, "DIN stamp minus MCC"), (2, "DIN pull minus MCC")]:
        values = sorted(1000 * (p[i] - p[0]) for p in pairs)
        if values:
            print(f"{label} (ms): median {statistics.median(values):.3f}, "
                  f"p99 {values[ceil(0.99 * len(values)) - 1]:.3f}")
    return 0 if pairs and len(pairs) == len(reference) == len(markers) and not gaps else 1


if __name__ == "__main__":
    raise SystemExit(main())
