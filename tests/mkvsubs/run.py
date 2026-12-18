"""Run python3 -B tests/mkvsubs/run.py on Linux with pthreads and zlib installed.

A sparse MKV carries real subtitle blocks and timing/index metadata. No video
decoder, network, account or multi-gigabyte file is needed.
"""

import os
from pathlib import Path
import shlex
import struct
import subprocess
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[2]
CASES = ("indexed", "cluster", "video", "none", "split", "vbr")


def uint(value):
    return value.to_bytes(max(1, (value.bit_length() + 7) // 8), "big")


def header(tag, size):
    width = ((size + 1).bit_length() + 6) // 7
    return uint(tag) + (size | (1 << (7 * width))).to_bytes(width, "big")


def element(tag, data):
    if isinstance(data, int):
        data = uint(data)
    return header(tag, len(data)) + data


def track(number, kind, codec):
    return element(0xAE, element(0xD7, number) + element(0x83, kind) + element(0x86, codec))


def fixture(path, case):
    # Two hours, four seconds per cluster. Variable lengths make the average
    # byte rate an unreliable locator after a seek to a distant frame.
    info = element(0x1549A966, element(0x4489, struct.pack(">d", 7200000)))
    tracks = element(0x1654AE6B, track(1, 1, b"V_VP9") + track(2, 17, b"S_TEXT/UTF8"))
    offset = len(info + tracks)
    chunks, points = [], []
    for index in range(1800):
        ms = index * 4000
        size = (8, 20, 24, 12)[index % 4] << 20
        if case == "vbr":
            # Unindexed file with a threefold bitrate jump halfway through.
            size = (8 if index < 900 else 24) << 20
        if case == "split" and index == 0:
            # Leave only A0, size and A1 at the end of the 2 MiB scan page.
            size = (2 << 20) - 18
        stamp = element(0xE7, ms)
        # The sparse server fills the video payload with zeroes.
        video = header(0xA3, size) + b"\x81\0\0\x80"
        block = element(0xA1, b"\x82\0\0\x00" + f"At {ms // 1000}".encode())
        sub = element(0xA0, block + element(0x9B, 3900))
        rel = len(stamp + video) + size - 4
        prefix = header(0x1F43B675, rel + len(sub)) + stamp + video
        if case == "split" and index == 0:
            assert len(prefix) + size - 4 == (2 << 20) - 3
        chunks.extend(((offset, prefix), (offset + len(prefix) + size - 4, sub)))
        loc = element(0xF1, offset)
        cue = element(0xB3, ms) + element(0xB7, element(0xF7, 1) + loc + element(0xF0, len(stamp)))
        if case in ("indexed", "cluster"):
            # Some muxers give only the cluster, omitting CueRelativePosition.
            extra = element(0xF0, rel) if case == "indexed" else b""
            cue += element(0xB7, element(0xF7, 2) + loc + extra)
        points.append(element(0xBB, cue))
        offset += len(prefix + sub) + size - 4

    cues = b"" if case in ("none", "vbr") else element(0x1C53BB6B, b"".join(points))
    start = element(0x1A45DFA3, b"") + header(0x18538067, offset + len(cues))
    with path.open("wb") as f:
        # Each record maps a real byte interval to its virtual 64-bit offset.
        def write(at, data):
            f.write(struct.pack("<QI", at, len(data)) + data)

        write(0, start + info + tracks)
        for at, data in chunks:
            write(len(start) + at, data)
        if cues:
            write(len(start) + offset, cues)


def main():
    cc = shlex.split(os.environ.get("CC", "cc"))
    flags = shlex.split(os.environ.get("CFLAGS", "-O1"))
    with TemporaryDirectory() as tmp:
        driver = Path(tmp) / "test_seek"
        subprocess.run([*cc, *flags, "-std=gnu11", "-I", "src", "tests/mkvsubs/test_seek.c",
                        "-pthread", "-lz", "-lm", "-o", driver], check=True, cwd=ROOT)
        for case in CASES:
            data = Path(tmp) / case
            fixture(data, case)
            subprocess.run([driver, data, case], check=True, timeout=30)


if __name__ == "__main__":
    main()
