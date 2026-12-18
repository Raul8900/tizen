# Video cache tests

The driver runs the same C producer, loopback server, disk storage, HTTP validation and curl transfer code used by the Tizen build. It redirects every fixture host, including redirect targets, to a synthetic origin on loopback. The app's real stream selection and renewal functions run separately against in-memory addon and account fixtures. No TorBox account, sign-in or TV connection is used.

## Linux host

Use Python 3.10+, a C11 compiler, pthreads, zlib and libcurl development headers and runtime. Use a local filesystem with at least 1.5 GiB free and permission to execute binaries in the temporary directory. The test runner creates its own directory and cleans it up. The production build refuses Tizen's temporary fallback directory.

```sh
python3 -B tests/vcache/run.py
```

- `test_store.c` runs in three processes. It checks range syntax, 64-bit offsets, stale handles, partial overlap, checksum failures, shrinking, Off, a damaged index and orphan removal.
- `test_renew.c` covers Continue Watching, matching a renewed URL, retaining addon configuration, stale callbacks, changed accounts and ambiguity.
- `test_reveal.c` checks bookmark coverage for a 90 GB file and rejects stationary, stale, invalid, discontinuous and off-target player clocks.
- `test_native_resume.c` runs the Tizen player queue and pump against a fake service. It holds the clock still beyond the first eight polls, injects a failed read and checks motion detection, return to ordinary polling, seek and unload.
- The HTTP suite advances only the cache wall clock to simulate a longer watch. It checks background verification with and without ETags, cancellation, server restrictions, changed content and a fresh reopen while the origin is blocked.
- `test_http.py` tests a generated 90,000,000,000-byte resource. It reads at offsets past 80 GB without allocating that file. It covers a restart with a gated origin, simultaneous reads, link expiry, identity changes, interrupted requests, cache directives, pressure and idle read-ahead. A small simulated partition forces eviction while the play clock stays behind a seek.
- `--pool` adds an actual shared-budget test. It writes about 2.1 GiB across three titles under the 1 GiB setting, measures allocated and logical bytes, verifies retained ranges, reduces the limit to 512 MiB and clears the cache.
- The scheduling cases stop the writer while the decoder reads 5 MiB, then check a second TorBox range, a refused or late helper and a conflicting validator. The store test also holds the writer while a different block is read.

### Measure delivery under load

Run `python3 -B tests/vcache/run.py --benchmark`. The client and server run on loopback and verify each 64-bit word of the first 64 MiB of a synthetic 90 GB file. No external network or account is needed. Run on a quiet host for comparable results.

The first three trials share a 96 Mbps cap with a 50 ms delay per response. They measure direct delivery, the production cache and then the cache with a 120 ms delay injected before each full block write. The last trial caps each connection independently at 48 Mbps. The JSON lines include end-to-end Mbps, body Mbps after the first 64 KiB, delivery gap percentiles and the peak number of active origin requests.

`underrun_ms` is the maximum cumulative shortfall in a simulation with 500 ms of startup buffer and constant consumption at 90 GB over 145 minutes. It measures how much more time a reader would have needed to avoid running dry. The test does not measure decoded frames, variable bitrate peaks or hardware playback. Throughput is diagnostic and varies across machines.

```sh
python3 -B tests/vcache/run.py --pool
CC=clang CFLAGS="-O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all" python3 -B tests/vcache/run.py
```

## Decode through the boundary

Use FFmpeg and FFprobe. Generate original test files in a separate empty directory. The example needs an FFmpeg build with libx264 and AAC.

```sh
ffmpeg -f lavfi -i testsrc2=size=960x540:rate=24 -f lavfi -i sine=frequency=440:sample_rate=48000 -t 90 -c:v libx264 -preset veryfast -b:v 2300k -g 48 -c:a aac sample.mp4
ffmpeg -i sample.mp4 -map 0 -c copy sample.mkv
```

From the repository root, pass the paths to the two files. Other seekable 90–92 second MKV and MP4 fixtures can be supplied too. Use files of roughly 25 MiB with a keyframe interval of a few seconds. The checks explicitly require a partial cache with gaps before and after the saved position.

```sh
python3 -B tests/vcache/run.py --media /path/to/sample.mp4 /path/to/sample.mkv
```

The first process stores the head, tail and a region around the 53-second playhead. A new process must decode five seconds before the origin can return any payload. After the gate opens, it decodes 34 seconds across the boundary. Frame and audio checksums must match a direct decode.

These are native component tests. Samsung's player service, link throughput, app storage quotas, time to first picture and device lifecycle still need verification on the TV.
