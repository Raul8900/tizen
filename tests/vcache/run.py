"""Compile and exercise the cache in one temporary directory on Linux."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]


def run(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--benchmark", action="store_true", help="check and time four 64 MiB transfers on loopback")
    parser.add_argument("--pool", action="store_true", help="write about 2.1 GiB, retain at most 1 GiB")
    parser.add_argument("--media", nargs="+", type=Path, help="90 second seekable MP4 and/or MKV fixtures")
    args = parser.parse_args()
    cc = shlex.split(os.environ.get("CC", "cc"))
    flags = ["-std=c11", "-O2", "-g", "-D_GNU_SOURCE", "-D_FILE_OFFSET_BITS=64",
             "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-missing-field-initializers",
             "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", "-pthread",
             "-Isrc", "-Ithird_party/crypto", "-Ithird_party/cjson", "-Itests/vcache"]
    flags.extend(shlex.split(os.environ.get("CFLAGS", "")))
    shared = ["src/core/vcstore.c", "src/core/vcrange.c"]
    with tempfile.TemporaryDirectory(prefix="tizen-vcache-") as root:
        out = Path(root).resolve()

        def build(name, *more):
            exe = out / name
            run(*cc, *flags, *shared, *more, HERE / (name + ".c"), "-o", exe, "-lz", "-ldl", "-lm", cwd=REPO)
            return exe

        store = build("test_store")
        for phase in ("save", "restore", "damaged"):
            run(store, out, phase)
        run(build("test_renew", "src/core/stremio.c", "src/core/addons.c", "third_party/cjson/cJSON.c"))
        run(build("test_reveal"))
        run(build("test_step1_vcrange"))
        run(build("test_step45", "src/core/stream_match.c"))
        run(build("test_step4_prevsrc", "src/core/prevsrc.c"))
        run(build("test_native_resume"))
        driver = build("cache_driver", "src/core/vcache.c", "third_party/crypto/sha256.c", "-Wl,--wrap=time")
        run(sys.executable, "-B", HERE / "test_http.py", driver, cwd=out)
        if args.benchmark:
            bench = build("benchmark", "src/core/vcache.c", "third_party/crypto/sha256.c", "-Wl,--wrap=write")
            for write_ms, per_connection, direct in [(0, 0, 1), (0, 0, 0), (120, 0, 0), (0, 1, 0)]:
                run(bench, out, str(write_ms), str(per_connection), str(direct))
        if args.media:
            run(sys.executable, "-B", HERE / "test_media.py", driver,
                *(f.resolve(strict=True) for f in args.media), cwd=out)
        if args.pool:
            run(build("test_pool"), out)


if __name__ == "__main__":
    main()
