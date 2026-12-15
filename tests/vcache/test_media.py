"""Optional decoding checks with generated, seekable 90 second MKV/MP4 files."""
import json
import pathlib
import subprocess
import time
import sys
import tempfile
import os
import threading

import test_http as http


def decode(source, length):
    proc = subprocess.run(["ffmpeg", "-nostdin", "-hide_banner", "-v", "error", "-xerror",
                           "-threads", "3", "-ss", "53", "-i", str(source), "-t", str(length),
                           "-map", "0:v:0", "-map", "0:a?", "-vf", "scale=320:180", "-threads", "1",
                           "-f", "framemd5", "pipe:1"], capture_output=True, timeout=40)
    assert proc.returncode == 0, proc.stderr
    rows = [x for x in proc.stdout.splitlines() if x and not x.startswith(b"#")]
    assert rows
    return rows


def media(o, root, clip):
    o.reset()
    o.data = clip.read_bytes()
    o.size = len(o.data)
    o.mode = "mp4" if clip.suffix == ".mp4" else "mkv"
    o.speed = .004
    print(f"{clip.name}, {o.size} bytes", flush=True)
    index = json.loads(subprocess.check_output(["ffprobe", "-v", "error", "-show_packets",
                       "-select_streams", "v:0", "-show_entries", "packet=pts_time,pos,flags",
                       "-of", "json", str(clip)]))["packets"]
    keys = [(float(row["pts_time"]), int(row["pos"])) for row in index if "K" in row["flags"]]
    def key(t):
        return max((pos for time, pos in keys if time <= t), default=0)
    # Keep the entire last keyframe. A decoder may read packets well
    # beyond its output time on a sparse, low-frame-rate HEVC track.
    start, mark, stop = key(46), key(53), key(72) + http.MB
    assert 4*http.MB < start <= mark < stop < o.size
    expected = {t: decode(clip, t) for t in (5, 34)}
    with http.session(o, root) as d:
        d.clear()
        play, side = d.open(opts=o.mode)
        assert http.read(play, f"0-{4*http.MB-1}")[0] == o.data[:4*http.MB]
        assert http.read(side, f"-{http.MB}")[0] == o.data[-http.MB:]
        d.cmd(f"mark 53 {mark}")
        assert http.read(play, f"{start}-{stop-1}")[0] == o.data[start:stop]
        d.cmd("bg 1")
        print("partial warmup", d.stats(), flush=True)
        assert d.stats()["cached"] < o.size
        d.cmd("close")
    o.bytes = 0
    o.log = []
    o.gate = threading.Event()
    with http.session(o, root) as d:
        play, _ = d.open(resume=53, opts=o.mode)
        t = time.monotonic()
        rows = decode(play, 5)
        elapsed = time.monotonic() - t
        assert rows == expected[5] and d.stats()["hit"] and o.bytes == 0, (len(rows), d.stats(), o.bytes)
        print(f"first 5 s from disk, {len(rows)} checksums, 0 remote payload bytes ({elapsed:.2f} s incl. decode)", flush=True)
        o.gate.set()
        rows = decode(play, 34)
        assert rows == expected[34] and not d.stats()["error"]
        assert o.bytes > 65536, (o.bytes, o.log)
        print(f"matched {len(rows)} checksums over 34 s across cache boundary, {o.bytes} bytes fetched", flush=True)
        d.clear()


def run(clips):
    o = http.Origin()
    try:
        with tempfile.TemporaryDirectory(dir=os.getcwd()) as root:
            for clip in clips:
                media(o, root, pathlib.Path(clip))
    finally:
        o.finish()


if __name__ == "__main__":
    run(sys.argv[2:])
