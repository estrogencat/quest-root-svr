"""Collect timings from a QB_PACING build. Pass the vrserver PID and a new CSV path."""

import argparse
import csv
import ctypes
import mmap
import struct
import time
from collections import defaultdict
from statistics import median

EVENT = struct.Struct("<q16s6d")
CAPACITY = 131072
SIZE = 8 + CAPACITY * EVENT.size


def snapshot(history, start, end):
    # copy before parsing so the writers can keep going
    data = history[:]
    high, = struct.unpack_from("<q", data)
    events = []
    missed = 0
    oldest = None
    for seq in range(max(1, high - CAPACITY + 1), high + 1):
        pos = 8 + ((seq - 1) % CAPACITY) * EVENT.size
        saved, name, t, *args = EVENT.unpack_from(data, pos)
        if saved != seq:
            missed += 1
            continue
        if oldest is None:
            oldest = t
        if start <= t <= end:
            events.append((t, name.partition(b"\0")[0].decode("ascii"), *args))
    if missed or (high > CAPACITY and oldest is not None and oldest > start):
        print("history may be incomplete, try a shorter capture")
    return events


def compositor(seconds):
    import openvr
    openvr.init(openvr.VRApplication_Background)
    try:
        get = openvr.VRCompositor().function_table.getFrameTimings
        frames = (openvr.Compositor_FrameTiming * 64)()
        for frame in frames:
            frame.m_nSize = ctypes.sizeof(frame)
        seen = {}
        offset = float("inf")
        start = time.perf_counter()
        while time.perf_counter() - start < seconds:
            count = get(frames, len(frames))
            now = time.perf_counter()
            if count:
                # approximate alignment only, the newest vsync can already be old
                offset = min(offset, now - frames[count - 1].m_flSystemTimeInSeconds)
            for i in range(count):
                f = frames[i]
                if f.m_flSystemTimeInSeconds > 0:
                    seen[f.m_nFrameIndex] = (f.m_flSystemTimeInSeconds, f.m_nNumDroppedFrames,
                                            f.m_nNumMisPresented, f.m_nNumFramePresents,
                                            f.m_flCompositorRenderCpuMs, f.m_flCompositorRenderGpuMs)
            time.sleep(.05)
        end = time.perf_counter()
        if not seen:
            print("no SteamVR timing samples")
        return start, end, [(t + offset, "vsync", *args, index) for index, (t, *args) in seen.items()
                            if start <= t + offset <= end]
    finally:
        openvr.shutdown()


def analyze(events, start):
    last = {}
    picture = last_change = None
    previous_index = None
    for t, name, a, b, c, d, e, *extra in sorted(events):
        row = dict(seconds=round(t - start, 6), event=name)
        if name == "received":
            name += str(int(a))
            row["camera"] = int(a)
            if name in last:
                row["source_gap_ms"] = (b - last[name][1]) * 1000
        if name in last:
            row["gap_ms"] = (t - last[name][0]) * 1000
        last[name] = t, b
        if name in ("wait_depth", "clean", "publish", "depth", "draw", "acquire", "submit", "returned"):
            row["duration_ms"] = (t - a) * 1000
        if name in ("set", "header"):
            row["fresh_mask"] = int(a)
        if name == "set":
            stamps = (b, c, d, e)
            row["spread_ms"] = (max(stamps) - min(stamps)) * 1000
            for i, stamp in enumerate(stamps):
                row[f"age{i}_ms"] = (t - stamp) * 1000
        if name in ("wait_depth", "publish", "depth", "draw"):
            row["picture_s"] = round(b - start, 7)
            row["age_ms"] = (t - b) * 1000
        if name == "timing":
            row.update(target_ms=a * 1000, delay_ms=b * 1000)
        if name == "clean":
            row.update(delay_ms=d * 1000, valid_pose=int(e), smoothed_age_ms=(t - c) * 1000)
        if name == "depth":
            row.update(match_ms=(c - a) * 1000, surface_ms=(d - c) * 1000,
                       learn_ms=(t - d) * 1000, background=int(e))
        if name == "draw":
            if picture is not None:
                row["redraw"] = int(picture == b)
            if picture != b:
                if last_change is not None:
                    row["new_picture_gap_ms"] = (t - last_change) * 1000
                last_change = t
            picture = b
        if name in ("defer", "hold"):
            row["duration_ms"] = (t - a) * 1000
            if name == "defer":
                row["new_set"] = int(b)
            else:
                row["requested_ms"] = b * 1000
        if name == "head_gap":
            row["duration_ms"] = a * 1000
        if name == "wake":
            row["new_set"] = int(a)
        if name == "acquire":
            row["got_buffer"] = int(b)
        if name == "submit":
            row.update(pose_age_ms=(t - b) * 1000, path_error=int(c), queue_error=int(d))
        if name == "vsync":
            index, = extra
            if previous_index is not None:
                row["index_step"] = (index - previous_index) % (1 << 32)
            previous_index = index
            row.update(dropped=int(a), mispresented=int(b), presents=int(c), cpu_ms=d, gpu_ms=e)
        yield {k: round(v, 4) if k.endswith("_ms") else v for k, v in row.items()}


def report(rows):
    groups = defaultdict(list)
    for row in rows:
        groups[row["event"]].append(row)
    if not groups.get("set"):
        print("no camera sets from the main driver")
    if not groups.get("publish"):
        print("no pictures published by the processing DLL")
    print("milliseconds                 median     p95     max   peak at")
    def stats(label, samples, key):
        values = sorted((r[key], r["seconds"]) for r in samples if key in r)
        if values:
            peak, when = values[-1]
            mid = median(v for v, _ in values)
            p95 = values[(95 * len(values) - 1) // 100][0]
            print(f"{label:28} {mid:6.2f} {p95:7.2f} {peak:7.2f} {when:8.3f}s")

    for i in range(4):
        cam = [r for r in groups["received"] if r["camera"] == i]
        stats(f"camera {i} source gap", cam, "source_gap_ms")
        stats(f"camera {i} receive gap", cam, "gap_ms")
    for event in ("set", "publish", "wake", "submit", "vsync"):
        stats(event + " gap", groups[event], "gap_ms")
    for event in ("wait_depth", "clean", "depth", "publish", "acquire", "draw", "submit", "returned"):
        stats(event, groups[event], "duration_ms")
    stats("new picture draw gap", groups["draw"], "new_picture_gap_ms")
    stats("camera stamp spread", groups["set"], "spread_ms")
    stats("picture age at draw end", groups["draw"], "age_ms")
    stats("pose age at handoff", groups["submit"], "pose_age_ms")
    if groups["set"]:
        print("sets with reused cameras", sum(r["fresh_mask"] != 15 for r in groups["set"]), "/", len(groups["set"]))
    if groups["acquire"] or groups["submit"]:
        print("missing buffers", sum(not r["got_buffer"] for r in groups["acquire"]),
              "handoff errors", sum(bool(r["path_error"] or r["queue_error"]) for r in groups["submit"]))
    print("missing poses", len(groups["no_pose"]), "empty draws", len(groups["empty"]),
          "placeholders", len(groups["placeholder"]))
    if groups["vsync"]:
        print("SteamVR dropped frames", sum(r["dropped"] for r in groups["vsync"]),
              "index gaps", sum(r.get("index_step", 1) != 1 for r in groups["vsync"]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pid", type=int)
    parser.add_argument("output")
    parser.add_argument("--seconds", type=float, default=45)
    parser.add_argument("--history", action="store_true", help="read recent events without connecting to SteamVR")
    args = parser.parse_args()
    if not 0 < args.seconds <= 180:
        parser.error("choose a duration above 0 and up to 180 seconds")
    with mmap.mmap(-1, SIZE, tagname=rf"Local\QuestPacing1-{args.pid}") as history:
        if args.history:
            end = time.perf_counter()
            start, frames = end - args.seconds, []
        else:
            start, end, frames = compositor(args.seconds)
        events = snapshot(history, start, end)
    if not events:
        raise SystemExit("no passthrough events, check the PID, diagnostic build and Room View")
    rows = list(analyze(events + frames, start))
    with open(args.output, "x", newline="", encoding="utf8") as stream:
        writer = csv.DictWriter(stream, list(dict.fromkeys(k for r in rows for k in r)))
        writer.writeheader()
        writer.writerows(rows)
    report(rows)


if __name__ == "__main__":
    main()
