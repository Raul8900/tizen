# ARCHITECTURE.md — System Design & Key Technical Decisions

## 1. Repository & External Build Layout

```text
D:\stremio-origin-tizen\
├── src\
│   ├── main.c                     # Main loop, input dispatch, app_clock_draw integration
│   ├── core\                      # C11 app engine
│   │   ├── app.{h,c}              # Screen router, global clock pill (app_clock_draw), transitions
│   │   ├── stremio.{h,c}          # Stremio account, addons, sb_streams_ex (addon-ordered stream fetch)
│   │   ├── parental.{h,c}         # IMDb Parents Guide fetcher/cache for player content warnings
│   │   ├── store.{h,c}            # Persistent KV settings store (store_get / store_set)
│   │   ├── best.{h,c}             # Auto best-stream picker & TV codec capabilities
│   │   ├── vcache.{h,c}           # Shared video producer and loopback readers
│   │   ├── vcstore.{h,c}          # Internal bounded storage, checkpoints and eviction
│   │   ├── vcrange.{h,c}          # Range parsing, validators and cache policy
│   │   ├── seekprev.{h,c}         # Preview scheduling, decode, cache and matching cuts
│   │   ├── prevsrc.{h,c}          # Lighter preview candidates from configured addons
│   │   ├── mkvsubs.{h,c}          # MKV/MP4 keyframe index and range reads, subtitles and chapters
│   │   ├── net.{h,c}              # HTTP client (dlopens TV's libcurl at runtime)
│   │   └── p2p, ...               # Torrent engine bridge, Trakt, profiles
│   ├── screens\
│   │   ├── streams.{h,c}          # Right-side streams sheet (addon tabs, stream list, focus tracking)
│   │   ├── player.{h,c}           # Fullscreen video player, OSD/HUD, seekbar, trays, prompts
│   │   ├── settings.{h,c}         # Settings UI (Playback, Audio/Subtitles, Profiles, Addons, About)
│   │   ├── pstudio.{h,c}          # Player Studio live preview (uses bar_draw from player.c)
│   │   └── board, detail, lib, livehub, search, ...
│   ├── ui\                        # OpenGL ES 2 renderer, liquid glass, text/FreeType, libass, widgets
│   └── platform\tizen\            # Tizen native bridge (host_bridge.{h,c}, plat_tizen.c, video_tizen.c, exports.map)
├── tizentv\                       # .NET multi-Tizen host picker (HostA..HostD, tizen-manifest.xml)
├── assets\                        # Fonts, icons, flags, i18n JSON, guide art
├── third_party\                   # Vendored freetype, harfbuzz, fribidi, cjson, stb, qrcodegen, webp, crypto, libass
├── tools\
│   ├── build-tizen-tpk.sh         # Upstream macOS build script for libstremioorigin.so (reference for flags)
│   ├── build-tizen-deps.sh        # Upstream SDL 2.30.12 + zlib 1.3.1 static dep build script
│   ├── build-tpk.sh               # Upstream full .NET + TPK packaging & signing script
│   ├── elfstrip.py                # Strips debug/section table while writing SBBUILDID hash
│   └── tizen-libcheck.py          # Enforces Tizen 4.0+ ARMv7 softfp / GLIBC<=2.24 / DT_NEEDED / no-TLS rules
├── build\tizen\                   # Gitignored incremental build cache (deps, third-party .a, obj/*.o, libstremioorigin.so)
└── dist\                          # Gitignored output TPK (stremio-origin-tizen-1.2.0.tpk)
```

External Windows toolchain & deploy assets live outside the repo under `D:\origin-build\`:
- `D:\origin-build\tools\zig-x86_64-windows-0.17.0\zig.exe` — exact Zig 0.17.0 matching upstream (`arm-linux-gnueabi.2.24` softfp built-in libc/headers)
- `D:\origin-build\tizen-sysroot\usr\{include,lib}` — GLES2/EGL/KHR headers (from NDK), PulseAudio headers (from Debian `libpulse-dev`), curl headers (from `curl-8.11.1.tar.xz`), plus compiled stub `libGLESv2.so` (`SONAME libGLESv2.so.2`) and `libpulse.so.0`
- `D:\origin-build\tizen\build_tizen.py` — native Windows parallel build + strip + ELF check + `.tpk` repack script
- `D:\origin-build\tizen\base\stremio-origin-tizen-1.2.0.tpk` — unmodified upstream v1.2.0 `.tpk` (provides `.NET HostA–HostD`, `libsbengine.so`, `libsbdts.so`, assets, manifest)
- `D:\origin-build\tizen\cli\apps2samsung-cli.exe` — TV discovery, Samsung Public cert signing, and SDB install

## 2. Tizen Package & Runtime Architecture

```text
Samsung TV Launcher (StrOrigTV1.StremioOrigin)
   │
   ▼
tizentv .NET Host Picker (bin/StremioOrigin.HostA..D.dll)
   │  picks host for TV's Tizen generation (target S90F currently reports Tizen 10.0)
   │  opens EGL surface, forwards remote keys & lifecycle via 15 sb_host_* exports
   ▼
lib/libstremioorigin.so & res/libstremioorigin.so  (ARMv7 softfp, ~8.65 MB)
   ├── Statically linked: SDL 2.30.12 (dummy video + dynamic libpulse.so.0), zlib 1.3.1,
   │                      FreeType, HarfBuzz, FriBidi, libass, libwebp, cJSON, crypto
   ├── Dynamically linked (DT_NEEDED): libGLESv2.so.2, libc.so.6, libm.so.6, libpthread.so.0, libdl.so.2
   └── Runtime dlopen: libEGL.so.1, libcurl.so.4, libpulse.so.0, TV media/window libs,
                       res/libsbengine.so (torrents), res/libsbdts.so (FFmpeg DTS/DV converter)
```

## 3. Key Technical Decisions & Why

1. **Windows Zig 0.17.0 cross-compilation + base-TPK repacking (`D:\origin-build\tizen\build_tizen.py`):**
   - Upstream `tools/build-tizen-tpk.sh` expects a macOS host (`zig-aarch64-macos-0.17.0`) and a webOS ARM sysroot.
   - On Windows, Zig 0.17.0 natively targets `arm-linux-gnueabi.2.24` (`-mcpu=cortex_a9 -mfloat-abi=softfp`) with built-in glibc 2.24 symbol versioning, eliminating WSL/Linux VM overhead.
   - Only GLES2/EGL/KHR/PulseAudio/curl headers plus a minimal stub `libGLESv2.so` (`-Wl,-soname,libGLESv2.so.2`) are needed in `D:\origin-build\tizen-sysroot\`.
   - `build_tizen.py` caches `libz.a`, `libSDL2.a`, `libtp.a`, `libass.a`, and `obj/*.o`, so C edits rebuild and verify in **~25–30 seconds**.
   - Repacking replaces both `lib/libstremioorigin.so` and `res/libstremioorigin.so` inside the base v1.2.0 `.tpk`, keeping upstream `.NET` hosts (`HostA`–`HostD`), `libsbengine.so`, `libsbdts.so`, and assets intact; `apps2samsung-cli.exe` re-signs the `.tpk` with the TV's cached Samsung Public certificate before installing.
   - *Note:* If `tizentv/*.cs` or `assets/` ever need changes, rebuild the `.NET` side with `dotnet` or update asset entries in `repack_tpk()`.

2. **Streams sheet top-pinning (`src/screens/streams.c`):**
   - `sb_streams_ex()` already assigns `gi = 0, 1, 2, ...` strictly in the user's Stremio addon order, and `on_part()` stores groups at `S.groups[gi + 1]` (`S.groups[0]` reserved for Resume).
   - Previously, `rebuild()` tracked `sel = S.items[S.idx]` even at `S.idx == 0`. When a later addon responded first, `S.items[0]` pointed to that addon's first stream, and each higher-priority addon arriving later pushed `S.idx` down to chase `sel`.
   - Fix: track `sel` only when `S.idx > 0`. At `S.idx == 0`, focus stays pinned at the top of the list (first addon's first stream) across async arrivals and tab switches, while still protecting an active user selection once they scroll down (`S.idx > 0`).

3. **Player controls and seeking**
   - In `src/screens/player.c`, `DOCK_BOTTOM=34`, `DOCK_H=94` and `DOCK_GAP=30` place the row at y=952..1046. `BAR_BOTTOM=922`. Bar, hit testing, title, buttons and tray geometry use the same constants.
   - `build_btns` centers Play/Pause or Channels at x=960. `focus_transport` selects it on entry or when returning from the idle timeline. The utilities are Subtitles, Audio, Sources, Episodes where applicable, Speed and Picture size. `tray_button` handles the episode source subtray too.
   - `foc_update` keeps circles during navigation and expands only the open tray's utility, preserving a 24 px gap from transport. Restart/Next hints wait two seconds. Speed/picture size show feedback on activation. Pause and scrubbing no longer add a vignette. The top overlay switches remain `playerNotice` and `playerClock`.
   - `bar_draw` and `preview_strip` are shared by the player and Player Studio. A fixed 608 × 342 center slot sits 28 px above the timeline with 304 × 171 inner and 240 × 135 outer neighbors, 14 px gaps and 84 px outer margins. Wide video retains its full width. The center carries time, jump and chapter. Subtitles move above the strip. `cached_neighbor` scans past missing or repeated slots up to 4.5 steps or 90 s per side, whichever is shorter. Keep the center within one step capped at 15 s. Use the time bubble until a real center is ready. Show the center and reveal the inner pair before the outer pair. One side may stand alone at a timeline boundary. Local and Trakt bookmarks resume silently.
   - `preview_tick` starts native reads as soon as the index allows. `prev_src_pick` considers a lighter source for high-resolution, HDR, remux or 12 GB and larger direct files. In `src/core/prevsrc.c` candidate indexing starts when all addons finish or a candidate is available after 1.5 seconds. Late options can replace untried entries. Parse sizes in labels only if the numeric size is missing, then check indexed file size, video resolution and key count before making previews. The cut must match before adoption. Keep native previews during a scrub and until the verified copy covers the available positions around playback, accounting for its timing offset.
   - `resume_position` reads the saved starting time without seeking. The same calculation feeds silent playback resume. `sp_prefetch` warms the decoded JPEG ring around the player clock before the first scrub. `tv_window` schedules the first three steps in both directions plus the center using a stable time grid. With 20 and 30 second jumps, include additional samples between coarse positions to catch uneven keyframe spacing. The slower decoder can continue to six steps on either side. A scrub refines the actual target first.
   - On Tizen, missing buffer data can be bridged by recent confirmed clock progress. Immediate background work needs a steady second of playback. Preserve metering, conversion, backoff, stall, memory and byte guards. When a known constrained link lacks a buffer reading, native background reads stay near the playhead. No network work is required to use cached frames. A new selection can unpack one throttled small center JPEG on the UI thread. Video decoding stays on the worker.
   - On the decode worker, checkpoint the first five frames then at doubled counts with 30 s minimum spacing and an 8 MiB limit for these extra snapshots. Pause and close still flush newer results. Saves for one context are serialized, with a reference held through completion. The .sp and .kt formats remain unchanged. Direct sources offer no guaranteed precomputed storyboard. A new source needs its index and real keyframes.
   - `mkv_preview_info` reads the actual size and video dimensions from MKV or MP4 at index publication. On Samsung sets under 2,500 MB a single UHD worker may decode with measured headroom (at least 1,400 MB total and 256 MB available, guard level 0, app RSS plus 128 MB below 35% of total). The worker waits and rechecks when pressure drops. Smaller Samsung sets serialize video decoding with copy verification and release the decoder after each picture. Check [seekprev] messages for UHD worker state, first picture timing and missing center at scrub release.
   - In `src/core/mkvsubs.c`, video block parsing supports up to 8 MiB for verification and enforces the caller budget for each frame. Eligible large Tizen reads use up to 6 MiB. Subtitles retain 4 MiB. A partial indexed keyframe retains its prefix and requests the missing suffix at the 64-bit file offset.

4. **Empty local keys (`build/tizen/sbkeys.h`, `build/tizen/sbxk.h`):**
   - Generated with `SBX_GEN 0` and empty Trakt/TMDB constants unless `D:\origin-build\keys.env` is supplied by the user, fully respecting `NOTICE-keys.md`.

## 4. Revision five verification reference

These cases are available for related changes. No follow-up is pending.

- `st_remote_window` in `src/core/seekprev.c` runs through `sp_selftest`. It covers both first presses, a frozen clock, buffering, intermediate samples and a distant reverse seek. The local host checks also covered 20,000 strip layouts, 53,900 cache lookups, disk write failures, close and reload, and 12 synthetic HEVC Main 10 keyframes at simulated 90 GB offsets.
- In the slow-worker simulation, a complete strip was available in 19,197 of 21,200 checks with revision five, up from 7,062 with revision four. The test sampled left and right once per second from 15 to 120 seconds across 100 resume points, with 30-second jumps, unknown link and buffer, and 2.2 seconds per frame. Actual TV timing depends on the source, network and decoder.
- If previews regress, compare cold start, resume and repeat play. The reported cases were near 51:48, 52:48, 53:18, 53:48 and 1:07:18. Check both directions and a reversal after a long jump. For HUD changes, check Down focus, six episode controls, subtitle clearance and tray expansion. Keep stream addresses and logs private.

## 5. Revision six video cache, 2026-12-16 IST

### Scope and ownership

- The Android reference was `feat/progressive-video-cache` at `340619d`. It unlinks a temporary file on open. This Tizen implementation keeps separate, bounded blocks in the app's internal data directory. The Samsung host and native player remain in charge of playback.
- `src/screens/settings.c` stores `videoCache` at device root. Values in MiB are 0, 512, 1024 (default), 2048 and 4096. The row opens a picker to prevent accidental deletion while navigating. Clear Cache is last in Playback. Off, Clear Cache and logout remove video data on a worker. Settings sync and the remote cannot opt a TV into a different disk budget.
- `src/main.c` starts the worker after networking, reports background or power state and shuts it down on exit. `src/core/vcache.c` serializes producer lifetime, resize and clear. Back cancels sockets and returns. The worker writes its last partial block and checkpoints before the next file owns the store. Session serials reject late I/O. Each loopback URL uses a fresh 128-bit token and a loopback-only ephemeral port.
- `src/screens/player.c` preserves the addon stream in `P.st` and the original playback path in `P.url`. The cache accepts eligible single-file HTTP(S) movies and episodes. Live, adaptive playlists, torrents, trailers, local relays and unsupported header overrides keep their previous paths. Local DTS/DV conversion can consume a cached original file. Its generated HLS segments stay outside the cache. The existing torrent USB setting is unrelated.

### Reading and storage

- `/vcp/` serves the player. `/vcr/` serves size, chapters, embedded subtitles and picture reads. The producer uses a reusable curl handle. Revision eight raises its 32 MiB request limit to 64 MiB and can fetch one adjacent range in parallel (section 9). The latest primary miss can redirect it. Secondary reads use cached bytes or two bounded miss lanes. An in-memory block feeds consumers as data arrives. The origin must confirm a single exact byte range, total length, identity encoding and a compatible media response. See `vcrange.c` and the `NetPipe` functions in `net.c`.
- Read-ahead targets about 70% of available capacity from the playhead. A new seek protects the current read even when the playback clock is still on the previous scene. A read-ahead pass avoids downloading its own evicted blocks repeatedly. Read-ahead pauses in the background. The limit caps bytes kept at once. Watching an entire film can still write much more over time.
- `vcstore.c` manages one private `video-cache-v1` pool, at most 32 files and 2,048 block slots. No preallocation. Blocks hold at most 2 MiB. Charge at least 16 KiB extra per slot, increase the allowance if allocation is larger and leave 2 MiB for indexes and directory overhead. Keep a separate 192 MiB free-space reserve. Shrink if needed and bypass when fewer than eight slots are available. Only remove owned cache files.
- The index contains digests of source identity, numeric metadata, committed ranges and checksums. The payload is ordinary video in private app storage. Raw URLs, tokens and header strings are absent from this index. Replace the index atomically during fills and at close. Verify restored blocks by CRC on first read. Unindexed or corrupt data is disposable. Entries older than seven days are ineligible and swept on a cold open of the store.
- Retention prioritizes the opening, tail, early metadata reads and bytes near each recent bookmark. The player updates the bookmark on the playback clock and on Back. MKV/MP4 keyframe indexes map times and offsets, with a proportional fallback. The timeline shows actual cached ranges. The subtitle and preview schedulers use contiguous headroom. The JPEG cache remains separate. Loopback readers skip network warm-up and multipart probes. The low-memory preview check now loads both timestamp lists and opens one decoder at a time.

## 6. Continue Watching and validation

- Home already calls `sb_resume_stream`. Keep `sb_remember_stream` on the original stream, including the configured addon. `resume_position` continues to handle explicit restart, local progress, episode changes and Trakt. On a restored file, `video_load_resume` consults the current position after duration is available and before the first start command. Recheck short provider notice clips. `try_resume` can correct a missed seek.
- Scope is a SHA-256 digest of account, profile, enabled addon configuration, addon name, title, episode, filename, request headers and the URL when there is no file hint. Exact request identity is separate. A strong ETag, length and 64 KiB prefix are required to reuse ranges after a URL change. Ordinary files without strong validators use session-only storage. For a recognized TorBox source without a strong ETag, require the same exact request, size, opening and end samples and any modification stamp. Recheck bytes at the retained bookmark when available. Sampling has less assurance than a strong ETag.
- Only a fresh exact hit with a resume position can return bytes while validation runs. The maximum window is five minutes. Respect shorter origin limits and mandatory revalidation. Ordinary hosts require explicit freshness. No-store responses bypass caching. Missing ranges always wait for validation. Changed files are discarded. An expired link loses immediate reuse eligibility. A new CDN target without a strong validator needs a clean restart.
- Each open resolves the original URL again. When possible retry a failed redirect once. For an expired selection request only the configured addon, accept at most one unambiguous file match and recheck the account, profile, configuration and current playback generation. Cache errors, sustained stalls or failed renewal can fall back once to the ordinary playback path at the last usable time. See [TorBox torrent links](https://api-docs.torbox.app/docs/torrents) and [HTTP partial responses](https://www.rfc-editor.org/rfc/rfc9111.html#section-3.4).

### Verification

- The native tests under `tests/vcache/` include a Linux runner and fixture instructions. On this Windows host the C components ran under an isolated x86_64 Android 34 emulator with libcurl 8.11.1. The test server generated data on localhost. No TV or real TorBox requests were involved. The Android phone repository was unchanged.
- Three storage processes covered corruption, shrink, Off, low space, disjoint ranges and recovery. The three-title load test wrote over 2 GiB with a peak of 1,065,414,656 allocated bytes under 1 GiB. All three openings, tails and bookmarks survived. Shrinking to 512 MiB reduced occupancy to 531,697,664 bytes. Clearing removed the payload and index.
- The HTTP tests used a simulated 90 GB resource with reads above 80 GB, parallel clients, a short transfer, no-store, expiry, revoked scopes, untagged changes in the middle of a file, repeated distant jumps and idle traffic. The renewal test ran real Stremio stream parsing, selection and addon request construction with fixture responses.
- With FFmpeg, two H.264/AAC and two 4K HEVC Main 10 fixtures covered MP4 and MKV. A separate process resumed at 53 s and decoded five seconds with zero new upstream payload bytes. A 34 s decode across cached and newly fetched ranges matched direct frame and audio checksums.
- Host checks covered the D-pad in eight Playback layouts, early resume and late correction, restart, wrong-file handling, preview scheduling, the low-memory copy check and 20,000 strip layouts. Strict ARM builds of all 12 affected C units passed with warnings as errors. The shared SHA-256 transform now shifts unsigned words. The test driver cross-checks a known digest of all byte values.
- AddressSanitizer and UndefinedBehaviorSanitizer exercised the HTTP and storage path. ThreadSanitizer could not run on this emulator. Its runtime also failed in a standalone program that only created and joined one thread.

### Hardware checks after the 2026-12-18 installation

The S90F accepted the revision six update and listed Stremio Origin v1.2.0. The user subsequently confirmed caching works and reported a 1–2 s delay on resume. Detailed device measurements remain pending.

Use the S90F and the same TorBox title for Off and 1 GB. Compare first play, Back to Continue Watching, reopening after a full app restart and a return after a link expires. Measure time to a moving picture, bytes fetched before the first frame, stalls, available app storage, memory and writes. Check several large forward and backward jumps, preview decoding, embedded subtitles, audio selection, conversion, profile changes and TV standby. Confirm shrinking and clearing preserve progress. Keep all stream addresses private. Neither uninterrupted service nor instant first-frame timing has been verified on Samsung hardware.

## 7. Cached resume timing investigation, 2026-12-18 IST

- Home releases OK, uses `sb_resume_stream` and calls the player directly for a remembered selection. The 550 ms long-press timer does not delay a short press. The text hold in `status_hold` only governs loading messages. Background seek previews do not gate the picture.
- On the native path, `video_tizen.c` prepares the source, reads player information, queues a restored seek ahead of start, then detects movement from the playback clock. The worker waits 250 ms between idle polls. If the clock has yet to advance it can take another poll. This can overlap native startup.
- For normal playback `player.c` then requires 350 ms steady and no pending seek. The 450 ms artwork fade is scaled by `ANIM_SPEED` (0.83) to 373.5 ms. `main.c` clears to an opaque background until `player_live()` sees artwork opacity below 0.02, about 305 ms into that curve. At 60 Hz the isolated motion test found 667–683 ms from detection to transparent clear. Both the wait and fade predate revision six.
- Replayed the actual Tizen worker and the player timing predicates with instant mocked player callbacks and no disk or network I/O. Four 60 Hz trials showed 951–968 ms from load to transparent clear. A test-only 60 ms stability wait and 120 ms nominal fade gave 433–434 ms. Simulated clock advancement delayed by 325 or 580 ms gave about 1.20 or 1.45 s with the original transition. These are lab measurements. The shorter timing is absent from the installed app.
- In the isolated emulator with a synthetic 90 GB source, 12 fresh restarts read the opening, bookmark and end with zero upstream payload. Median local time to prepare the first 64 KiB at the bookmark was 1.1–1.2 ms across the two validator groups. Matching saved frames also decoded in two H.264 and two 4K HEVC MP4/MKV fixtures with the origin blocked. Storage speed and decoder time on the S90F remain unmeasured.
- In `vcache.c`, fresh exact hits publish before validation. The maximum 300 s window begins at the file check, so it can end during playback. Required revalidation, changed links and missing ranges can delay reuse. For required revalidation with 200 ms artificial delay per origin response, median time to publish was 288 ms with a strong ETag and 793 ms with three TorBox sample checks. Keep identity checks intact.
- The diagnostic scripts and control results are in the chat workspace under `work/resume-timing/`. The test emulator was stopped and its temporary storage removed. No device playback logs were collected. The existing USB torrent switch appears in upstream `fdd1e6a` (1.1.0) and `7399ed5` (1.2.0) in `src/screens/settings.c`. It is independent of the new internal video cache.

## 8. Revision seven cached resume, 2026-12-18 IST

[Samsung's loading guidance](https://developer.samsung.com/smarttv/design/apps-screen.html) calls for feedback when loading takes 100 ms or longer. [Samsung's playback checklist](https://developer.samsung.com/smarttv/develop/development-checklist/video.html) ties the end of loading to the start of playback. [NN/g's animation guidance](https://www.nngroup.com/articles/animation-duration/) recommends a brief, perceptible transition and testing the timing in context. The polling schedule, safety checks and fade below are local design choices.

### First visible picture

- On open, `vcache.c` snapshots the retained position and contiguous bytes starting at the saved keyframe before the new download can fill gaps. `resume_reveal.h` checks for roughly one second of media using average bytes per second, plus any forward drift from the bookmark. The resume target must be less than one second behind and less than four seconds ahead of the saved timestamp. This is a coverage estimate for variable-bitrate files.
- After the native pre-start seek, `video_tizen.c` samples position and state on its existing worker. It waits 40 ms for each of the first eight polls, then 100 ms for up to fourteen more. The 250 ms cadence resumes when motion is confirmed or the budget runs out. The worker skips the download percentage query during these polls. Ordinary loads keep their existing cadence.
- Require two recent, plausible native clock samples near the seek target with the service playing. Reject a stationary clock, a failed read, a discontinuity, old samples, a pending seek or buffering. The UI's extrapolated clock and a seek callback alone cannot trigger a quick reveal. A corrective seek invalidates this path.
- `player.c` also checks for a restored file, no cache error or pending primary read and the normal native VOD path. A confirmed hit skips the 350 ms guard. The artwork fades over `0.15 × 0.83 = 0.1245 s` while the video plane is visible. Keep Home out of that blend, flush the shared logo inside the artwork opacity and stop the loading label's entrance. A cache miss, insufficient coverage or uncertain playback retains the usual startup checks. No setting changed.

### Long sessions

For a TorBox representation eligible for the full 300 s reuse window, the producer can request a new identity check after 240 s. It needs an advancing playhead, at least one 2 MiB block ahead and no outstanding player demand. A separate worker and connection check the original selection without changing the playback URL or download cursor. A seek, demand, backgrounding or the six-second check budget can cancel the work. A check uses one 64 KiB prefix with a strong ETag. Without a strong ETag it also compares the end, modification stamp and retained bookmark, up to 192 KiB total. At one check per four minutes this is about 0.94–2.81 MiB of media payload per hour.

Only a successful match refreshes the window. Time watched alone cannot extend it. A transient failure leaves the old expiration in force. A changed file, denial or stricter policy prevents the next unverified reopen. A stricter data response takes precedence over a concurrent check, and the storage serial prevents late updates to a different session. See [RFC 9111 on response directives](https://www.rfc-editor.org/rfc/rfc9111.html#section-5.2.2). No cache format migration, new data directory or change to the shared budget.

### Local verification

The chat workspace's `work/resume7/pipeline_test.py` runs the saved revision six and new Tizen worker with the same simulated player service and actual player easing and visibility conditions. The table shows medians in milliseconds at 60 Hz from the native load request. The first blend is the first tick allowing the video plane through. The final column is the first tick at or below 0.1% artwork opacity.

| Simulated delay before motion | Trials per version | Six, first blend | Seven, first blend | Seven, artwork gone |
| ---: | ---: | ---: | ---: | ---: |
| 0 | 10 | 951 | 118 | 234 |
| 100 | 3 | 951 | 168 | 284 |
| 325 | 4 | 1,200 | 467 | 584 |
| 580 | 4 | 1,451 | 668 | 784 |
| 1,200 | 2 | 1,951 | 1,284 | 1,401 |

- `timing.json` holds the raw results. `frames.py` checked 17,304 schedules with and without a shared logo at 24–120 Hz and irregular pacing. Artwork and text opacity decreased through the reveal without Home returning. Six fallback conditions kept the ordinary transition and a stalled service stayed covered.
- `work/resume7/cache_timing.py` read the production timing fields in 16 fresh processes using a synthetic 90 GB resource, eight runs per validator type. A first 64 KiB request at byte 80,000,123,456 took a median of 1.28 ms in each group. Median open to publication was 0.42 ms with an ETag and 0.49 ms without. The bookmark, head and tail were served with the origin blocked and zero upstream media bytes. See `cache_timing.json`. These are emulator measurements and the OS may cache disk pages.
- Four generated MP4/MKV files (H.264 with AAC and 4K HEVC Main 10) decoded the first five seconds from the partial cache with upstream blocked. The following 34-second test crossed the cache boundary with all checksums matching direct decoding. Three titles peaked at 1,065,410,560 bytes combined under the 1 GiB limit. Resizing and clearing passed.
- `tests/vcache/run.py` now includes the clock and coverage tests, a native command queue fixture and simulated long watches. Checked four consecutive refresh cycles, both validator kinds, delayed and refused checks, content changed only at the bookmark, shorter lifetimes, mandatory revalidation, no-store and exit during a blocked check. The native worker and cache HTTP suites also passed with address and undefined behavior sanitizers in the isolated emulator.
- The simulated decoder excludes hardware startup, video-plane presentation and remote input. On the S90F compare `[player] retained seek` for quick and normal starts. Cache ready measures from cache open to publication. First read is the duration of the first primary read. Motion and first blend are measured from the play request and overlap the previous timings. Do not sum them. No URLs, tokens or title IDs are added to this diagnostic. Record actual hardware figures separately.

### S90F deployment

The direct upgrade to revision seven completed on 2026-12-18. The TV reported a new install date of 22:13:39 IST for `StrOrigTV1.StremioOrigin` v1.2.0. The installer left the app closed. No playback session was started. `HANDOFF.md` tracks the deployed digest because local builds share the same version label. `AGENT.md` section 2 defines automatic deployment after verification and how to retry offline builds.

## 9. Revision eight high-bitrate playback, 2026-12-18 IST

### Playback path

- Revision seven wrote each 2 MiB block synchronously. Flash latency could stall the network reader and lock out cache readers. In `vcache.c`, two extra 2 MiB slots keep pending writes readable. A single writer drains them before the final checkpoint. When full, the queue applies backpressure. If setup fails, synchronous writes still work. In `vcstore.c`, a separate writer lock lets readers proceed during capacity checks, large writes and checksum work. Protect data near the actual reader when the estimated bookmark differs.
- Keep the primary demand visible during disk lookup. Recheck the active block and pending writes before sleeping. Avoid queue churn on tiny probes and unnecessary cancellation at the end of a transfer. Refill in batches when well ahead. The 1 GiB shared default, free-space reserve, per-profile reuse checks and eviction policy still apply.
- For recognized TorBox files at least 512 MiB with an asynchronous writer and at least 128 MiB effective capacity, sample 1 MiB of body throughput. Below 80 Mbps try one adjacent 3.875 MiB request alongside 4 MiB of foreground data. Consume only an already available validated prefix, in order. Resume at the next missing byte. A late helper cannot hold up the main request. Back off for 60 seconds if under half is useful or measured gain is below 10%. Limit origin activity to four cache requests including the two auxiliary readers and serialize the helper with identity renewal. See [TorBox CDN hosts](https://support.torbox.app/en/articles/12667085-torbox-is-being-blocked-by-my-anti-virus-software) and [connection guidance](https://support.torbox.app/en/articles/15315517-why-are-my-download-links-not-working).
- Prioritize playback over preview generation and embedded subtitle scans. Cached MKV reads follow the selected track and the contiguous window, including zero coverage. Keep sync available on demand. Reduce competing player requests during audio conversion. Stats for nerds reports estimated seconds ahead, incoming Mbps, average file Mbps, reads taking at least 100 ms and peak read/write times. The session log reports aggregate figures without source URLs. These are delivery metrics. A well-fed decoder can still drop frames.

### Reproduction and measurements

Run `python3 -B tests/vcache/run.py --benchmark` on Linux. See `tests/vcache/README.md`. The comparison ran in an isolated x86_64 Android emulator using the native C cache, a paced loopback source and a reader checking every word in 64 MiB of a virtual 90 GB file. The last seven records in the chat workspace's `work/perf8/local/results.jsonl` compare the saved revision seven source with revision eight. An earlier host-to-emulator test included bridge and host pacing overhead and is excluded.

| Test | Seven | Eight |
| --- | ---: | ---: |
| 96 Mbps, ordinary writes, total time | 5.764 s | 5.747 s |
| 96 Mbps, 120 ms injected per 2 MiB write, delivery gaps ≥100 ms | 30 | 0 |
| Same delayed writes, p99 gap | 124.50 ms | 11.36 ms |
| 48 Mbps per connection, body throughput | 47.59 Mbps | 85.61 Mbps |
| Same per-connection cap, total time | 11.343 s | 6.332 s |
| Same cap, modeled extra buffer needed | 4.29 s | 0 s |

The model starts with 500 ms in hand and consumes at 82.76 Mbps (90 decimal GB over 145 minutes). It excludes bitrate spikes and decoding. Both delayed-write runs had enough simulated buffer. The fastest full cached trial took 5.744 s. Even with zero overhead, 64 MiB at 96 Mbps takes 5.5924 s. The measured time is 2.7% above this payload floor with three serial requests and about 50 ms of delay per response. Direct delivery took 5.655 s.

The [public TorBox speed test](https://api-docs.torbox.app/operations/get_speedtest_files) used no account or private videos. Over a single ERTH endpoint the emulator fetched 64 MiB in 16.097 s, 19.923 s and 17.117 s in order eight, seven, eight. Throughput including connection setup was 33.35, 26.95 and 31.36 Mbps. First payload reached the reader in 221, 165 and 211 ms, so this sample shows no startup gain. Other edges saw connection failures. See `work/perf8/lab/tbbench{7,8}.jsonl`. The sample is too small and variable to guarantee a speedup.

The Windows PC measured 92.11 Mbps on one warmed connection to INDI and 95.58 Mbps on two, using 24 MiB of checked ranges. The four-connection trial timed out. A 100-fold gain from 92.11 Mbps would take 9.21 Gbps. At the observed 866.7 Mbps receive link rate the ideal 24 MiB transfer takes at least 232 ms before overhead, versus the required 21.9 ms. This bound applies only to that link rate. See `work/perf8/cdn/results.md`. Neither test establishes the S90F's ceiling, codec capability or the cause of a specific frame drop.

### Regression checks

The native and HTTP tests passed under ASan/UBSan, including a blocked writer, in-flight seek, late or refused helper, changed representation, expiry and reuse. Four generated H.264 and 4K HEVC MP4/MKV cases decoded five seconds from retained bytes with the origin gated and matched direct audio/video checksums over 34 seconds across the boundary. Three titles peaked at 1,065,410,560 bytes under the shared 1 GiB limit. Resize and eviction passed. In a separate two-track MKV test at 54 seconds with no selection, indexed requests fell from 18 to 2. The unindexed test read 69,988 bytes instead of 2,167,140. Track switching, sync, seeks, navigation and preview regressions passed.

Strict ARM compilation, ELF compliance, all 15 exports and TPK verification passed. Both library copies match and 2,360 other base entries are intact. The two new diagnostic values measured 378 and 389 px with wide sample values in the bundled Inter Medium at 19 px, within the 404 px column. Open Settings → About → Stats for nerds or toggle with Info. The panel's frames row measures app rendering and the video row shows the reported stream rate. Neither counts dropped decoded frames. See `HANDOFF.md` for installed versus local digests. Decoded frame rate and sustained throughput on the original TV stream still need observation.

## 10. Revision nine subtitle recovery and player transitions, 2026-12-19 IST

The user confirmed several streams played smoothly on revision eight. A 30 GB stream lost subtitles after fast-forwarding and showed a spinner. Some cold opens took 3–5 seconds or longer. The exact source file and TV capture were unavailable. The following failures were reproduced locally.

### Subtitle recovery

- Tizen reports no tracks drawn by the native TV player. For an embedded MKV track the app must actually recover the cues. The user-visible spinner follows `mkv_track_status`. A stale request could back off for 4–15 s after a seek. An unindexed reader could repeatedly start over when a 1.5 MiB search missed the next cluster. Clusters over 16 MiB without a relative cue offset could also silently lose the line.
- `seek_playback` commits the final snapped time to the decoder and subtitle reader together. The periodic clock does not overwrite that target during preparation or a pending jump. The native worker tags position samples and completion callbacks per seek. It rejects superseded polls and failed positions and tolerates a short delay between completion and the new position.
- `mkvsubs.c` invalidates obsolete work on a seek or track change. Short forward jumps can reuse a useful scan cursor. Prioritize current dialogue, skip expired lines and cap active cache reads at 2.5 s. Retry transient cache misses starting at 200 ms and cap the backoff at 2 s. Walk large clusters in pages, skip video payloads by size and use measured timestamps to refine variable-bitrate seeks without an index.
- `vcache_tap_set` attaches one reader per cache session. Each primary decoder connection gets a fresh parser at its actual byte offset. Deliver only successful current media reads outside the cache lock. Probes, metadata and superseded readers do not supply cues. The reader retains its own reference until the connection closes and deduplicates results with ranged reads. Skip parsing while no track is selected and avoid the relay's large replay allocation. Direct downloads and external text sources retain their own paths.

### Picture and opening time

- The old fade multiplied opacity separately into the background, artwork and radial shade. During an ordinary open the surface also remained opaque almost until the fade finished. After the existing startup checks, Tizen now draws the artwork and shared logo together, then exposes the video plane uniformly within the actual destination. Black fills cover unused margins only. The controls draw afterwards. Also fixed preview handback opacity, screensaver pan, duplicate dock logo animation and oversized centred plain subtitle lines.
- Cache-managed cold opens share the brief 40/100 ms poll schedule until the first real movement. The normal 350 ms guard remains, with the shorter two-sample reveal reserved for verified retained playback. Logs for `[player] file open` and `[player] retained seek` report cache availability, initial read duration, motion and first blend from the video start. Addon resolution can precede that measurement.
- Mock service median detection improved from 290 to 48 ms when the first sample moved, and 569 to 112 ms when the first sample was zero (three trials each). At 60 Hz the simulated cold fade first exposed the picture 16.7 ms after readiness, down from 316.7 ms. Full fade duration stayed at 366.7 ms. These are isolated timings and exclude actual service, network and hardware latency.

### Verification

- `python3 -B tests/mkvsubs/run.py` on Linux exercises a sparse 30.2 GB MKV with real timing and text. Revision eight failed five of six scenarios. All six passed after the fix, including forward and backward jumps, a late 503, large clusters, split headers and variable bitrate with no cues. Additional tests covered eight bitrate/CRC combinations. A two-track generated MKV exercised twelve checks through both the real cache and the reader with and without subtitle indexes. Exact text and ready status matched after seeks and track changes.
- Native and HTTP regressions, ASan/UBSan, blocked reads, stale callbacks, clock errors, cache ownership and four MP4/MKV media checksum comparisons passed. The host graphics harness verified 1,008 clip and matte cases across 144 geometry combinations, 24 transition timelines, logo handling and balanced drawing stacks. Navigation, preview tests, strict ARM compilation, ELF checks, 15 host exports and TPK comparison passed. The underlying TV display and original stream still need a real viewing check. The chat workspace retains the revision eight baseline and detailed results under `work/player9/`.

## 11. Revision ten: heavy films fed through the app, 2026-12-19 IST

**Symptom.** On 20 GB+ files the picture sometimes dropped to about a frame a second, usually after the controls or a tray opened.

**Diagnosis (from the code, not measured on the TV).** Since revision six the app feeds the TV's player for cached HTTP films (TLS, checksums, storage writes, loopback serving). The torrent engine and the DTS/TrueHD/DV7 converter feed it too. The drawing thread drew 60 fps throughout playback and spun on the CPU for the last ~1.5 ms of every frame (`pace.c` `sleep_until`). Opening a tray made each frame heavier. The converter and `hproxy` serving threads ran at nice 5, below the drawing. Samsung may give the app a single core (`img.c` reports the count). A 60–100 Mbps remux then gets fed slower than it plays, and the TV's player drops frames.

**Change.**
- `player_feed()` runs once a frame. It finds a heavy film (sound converted here, 1440p+/2160/4K/UHD, remux, 12 GB+ or 25 Mbps+ average) fed by the cache, torrent, converter or relay. `pace_feed()` then paces the app at half the display rate (30 fps at 60 Hz) and sleeps without spinning. Motion stays on the same clock, because `pace_period()` returns the effective period.
- The `hproxy` converter (`conv_open`), accept loop and serving threads no longer lower their priority. Linux won't let an unprivileged thread raise it back, so the accept loop must stay at normal priority for its serving threads to inherit it.
- `[feed]` log lines every 5 s while a film is fed through the app. Each gives drawing-thread and whole-app CPU, cores, heavy or light, the frame rate, whether a tray is open, cache seconds ahead with incoming vs average file Mbps and slow reads, and how many times the TV went to buffering.
- Stats for nerds `cpu` row: drawing % and app % of N cores, plus "fed: 30 fps" while capped. The player gives up to 8 rows and the card up to 20.
- `SB_FEED=0` never caps; `SB_FEED=1` always caps (development).

**Limits.** Nothing here counts the TV player's dropped frames; the "waited" count only covers buffering states. Libtorrent threads stay at nice 5. If the S90F gives the app several cores and the `[feed]` lines show cache delivery above the file's bitrate while frames still drop, look elsewhere, for example at the TV's decoder or player-service calls.

## 12. Revision eleven: subtitles picked mid-film under the cache, 2026-12-20 IST

**Symptom (S90F, revision ten).** An embedded PGS track picked mid-film (Game of Thrones S1E2 remux, about ten PGS tracks) kept its row loading for a long time.

**Cause.** Revision nine fed `mkvsubs` the cache's primary connection, but `mkv_tap_feed` skipped all bytes while no track was chosen, and `tap_block` kept only the chosen track. Picking a track bumped the generation and dropped the parser, so lines in the bytes the TV had already buffered were never seen. Readiness (`mkv_track_status`) needs every index point from 8 s behind to 20 s ahead, so all of it came from ranged reads on the reader URL (2.5 s timeout, 200 ms–2 s backoff; a miss outside the cached window becomes an uncached upstream side read). A paused film's player reads nothing new, so the tap could not help either.

**Change.** In cache mode the tap parses whenever the reader is harvesting and keeps every subtitle track. Picture tracks that aren't chosen are kept only within 30 s behind and 90 s ahead (`TAP_PIC_*`, the relay's existing limits), and `prune` keeps them in cache mode. A new generation (seek, track change) now only restarts the coverage span instead of dropping the parser. Points read from the tap are marked done, so a mid-film pick is ready at once for the stretch the TV already took.

**Not verified.** No on-TV log yet. If a pick is still slow, likely remaining costs are PGS cue points without a relative position (`fetch_cluster` walks the whole Cluster in 2 MiB pages) and reader-URL misses beyond the cached window. The app's Share logs code would show `[subs] embedded #N ready in X s` and the `[mkv]` lines.

## 13. Revision twelve: converted films reloading after a seek, 2026-12-20 IST

**Symptom (S90F).** Game of Thrones S01E03, 4K DV TrueHD Atmos 7.1 remux (30 GB, converted here). Seeking around and pressing OK sometimes dropped the picture and showed the loading screen, then played the same stream again. Embedded subtitles then misbehaved.

**Cause (from the code; no log yet).** `player_tick` failed a converted stream when `!video_live() && now - convT0 > 25`, where `convT0` was set once, when the converted stream first loaded. A conversion served as one stream (`video_load_timed`) reopens on every seek (`video_seek` → `open_url(<base>?t=s)`), and `open_url` clears `liveShown`. Any seek more than 25 s into a converted film therefore tripped the guard on the next frame. `dts_conv_failed` then unloaded the video, learned `dv81Hls = 0` (and could learn `hlsHevcOk = 0`) when the converter had kept ahead, and restarted with the sound alone from the last position. The result was the loading screen, Dolby Vision dropped for the rest of the film and for later films, and a new mkv reader state for subtitles.

**Change.**
- `seek_playback` sets `convT0 = now` while converting, so the 25 s guard counts from each seek.
- `P.dts.played` is set once the converted stream shows a picture. If such a stream later errors or shows no picture for 25 s, it is converted again from the current time with the same flags (Dolby Vision kept), at most once a minute. Otherwise it goes to `dts_conv_failed` as before.
- `dts_conv_failed` never learns a negative `dv81Hls` or `hlsHevcOk` lesson after the stream played.

**Note.** A TV that already learned `dv81Hls = 0` through this bug keeps that lesson: DV 7 films then play as HDR10 until the app's learned TV settings are reset.

## 14. Revision thirteen: "Playback error" after quick seeks on a converted film, 2026-12-20 IST

**Symptom (S90F, revision twelve).** On the converted GoT S01E03 4K DV TrueHD remux, seeking and pressing OK two or three times in quick succession ended in "Playback error · OK: try the next stream". Earlier the same action reloaded the film from the loading screen.

**Causes (from the code; no log yet).**
- A one-stream conversion (`video_load_timed`) reopens `<base>?t=s` on every seek, immediately. Each reopen also restarts the converter at that moment. Quick presses opened streams faster than any could start, and the TV's player reported an error.
- With the video cache on, `media_url()` feeds the converter from the cache, so `P.vc.url.play` is set while the TV plays the converter's stream. `cache_recover` ran before the conversion's own checks and treated any `VID_ERROR` (or 30 s of buffering) as a cache failure. It renewed the whole session: video and converter stopped, mkv reader closed, `P.dts` zeroed (so revision twelve's "already played" retry was lost), loading screen. A further error on the renewed session reached the generic `fail(fail_reason())`, "Playback error".

**Change.**
- `cache_recover` returns early while `P.dts.conv` is set, the cache session is active and it reports no error. The conversion handles its own errors (revision twelve: converted again from the moment, once a minute, Dolby Vision kept).
- `video_seek` on a one-stream conversion stops the current stream at once (`VID_LOADING`, clock at the target) and opens the new one from `video_pump` once 0.4 s pass with no further seek. `video_load*`/`video_unload` cancel a pending reopen.

**Not verified.** Whether this film converts as segments or one stream is unknown without a log; with segments, seeks go through `set_play_position` and only the first change applies.

## 15. Revision fourteen: "Playback error" from a refused resume, 2026-12-20 IST

**Symptom (S90F, revision thirteen).** Seeking, then pressing OK two or three times, still ended in "Playback error · OK: try the next stream".

**Cause (from the code; no log yet).** In the player, OK commits a pending seek; with no seek pending it toggles pause (`toggle` → `video_pause` / `play_on` → `video_play`). Repeated presses therefore pause and resume while Samsung's `set_play_position` is still completing. `video_play` queued `Q_START`; when `player_start` returned an error, the worker set `startFailGen`, and `video_pump` made that a fatal `VID_ERROR` "the player would not start". `fail_reason` maps no wording to it, hence the generic "Playback error". Without the cache or conversion, nothing retried it.

**Change.** `video_play` queues `Q_START` with j 2 (j 1 still marks a cache-managed first start for `startupPolls`). A refused resume sets `resumeFailGen`; `video_pump` shows the film paused and asks again every 0.3 s, up to 10 times, unless the viewer paused again meanwhile. Only then is it `VID_ERROR` "the player would not resume". A refused first start is fatal as before.

**Outcome: reverted.** On the S90F, revision fourteen made the play/pause icon flicker and films exit with "Playback error". The retry flipped the state between paused and playing every 0.3 s; after 10 refusals it ended the film. The TV's player was refusing the resume persistently, not for a moment, so the cause lies elsewhere. Get a Share logs code (look for `the player would not start`) before trying again.

## 16. Revision fifteen: the real cause of "Playback error", from the TV's log, 2026-12-20 IST

**Evidence (S90F applog, read over the new development log server).** Every "Playback error" of the day except one dead source had the same shape: during a seek (`set_play_position` taking 300 to 1000 ms on the worker) the viewer pressed OK twice more. The first queued `Q_PAUSE` ran when the seek returned and the TV refused it (`0xffffffda`, -38) and played on (polled state 3). The second queued `Q_START`, asked of a playing player, was refused with `0xfe6c0022`, and `startFailGen` made that fatal: `VID_ERROR` "the player would not start" -> "Playback error". Revision fourteen's retry asked again forever (the player was already playing), flipping the app's state each time: the flicker, then the exit.

**Change (`video_tizen.c`).** A refused `player_start` reads the player's state: playing means done; a refused resume of a stream that already started is left for `play_fix`; only a stream's first start is fatal. `play_fix` (in `video_pump`) compares the polled state, taken after the last command ran (`pat > ctlAt`; the worker polls only with its queue empty) and outside a seek, with the viewer's wish: paused here but playing there -> pause again; playing here but paused/ready there -> start again; at most every 0.6 s. The app's own state never changes, so nothing flickers. On the TV after a seek the pause is refused while it buffers and taken at buffering 100%.

**Verified on the S90F with injected keys:** seek + OK x3 plays on with no error; seek + OK x2 ends paused (position held, player state 4); OK resumes; OK x5 ends paused; the viewer's own rapid presses during seeks at the same time: no error.

**Review fixes in the same revision (from the Haiku sweep, each checked in the code):** torrent link trackers only while they fit (`stremio.c`); stream sheet pointers follow a realloc (`streams.c`); IMDb cut bounded by the copy (`widgets.c`); EBML readers refuse negative offsets, the head's size bounded, index copy sized by what is copied (`mkvsubs.c`); `state.json` synced before its rename, an unreadable one kept as `state.json.bad`, `read_all` checks `ftell` and `malloc` (`store.c`; the picture cache is not synced); start trace trimmed past 64 KB (`host_bridge.c`); the fallback address and the torrent-storage reload resume at the place (`player.c`); the cache's leader read gives up only after 20 s with no new bytes, or a minute (`vcache.c`); converter requests carry a generation, a stale one leaves at once (`hproxy.c`); the live playlist buffer grows, never a cut list; the torrent engine is asked 4 times a second, not every frame (`p2p.c`).

**Left as designed:** a short 206 still fails a cache session (`vc_reply_ok`, asserted by `tests/vcache/test_store.c`); `vcache_open` still skips the cache while three sessions close. Not yet done: the performance items of the sweep (image eviction scans, corner lookup, per-frame chip rebuild, lock held during subtitle decode).

## 17. Revision sixteen: Phase 1 (playback reliability), 2026-12-20 IST

**Address lookups (`video_tizen.c`).** A remote stream's first bytes are fetched on a thread to learn its final address (`rs_thread`). The answer was checked and written apart (`rsGen`, `rsDone` atomics): an older lookup finishing just as a newer open began could mark itself done, the newer lookup then saw `rsDone` set and dropped its own answer, and the film stayed loading. `rsStart` was shared too, so a late answer could start at the newer open's place. Now one mutex (`rsMu`) covers the check and the write, each lookup carries its own start time, and `rs_cancel()` (every open, every timed seek, unload) makes any running lookup's answer ignored. (The converter's own streams are local, `127.0.0.1`, and never looked up.)

**Converter connections (`hproxy.c`).** A segment's bytes went out with a blocking `send`: a TV that kept a connection without reading it held the run, and with it every later segment and the converter's close, for good. Segment sends now wait in `poll` steps of 250 ms, without a time limit (a paused TV may not read for an hour), and leave when a newer request sets `stop`, when the film is closed (`dead` sets `stop`), or when the connection errors. A request's header read gives up after 15 s (`SO_RCVTIMEO`); `accept` errors no longer spin. The pass-through proxy keeps blocking sends: a paused film legitimately blocks there.

**Audio tracks.** A negative count from `player_get_track_count` is now 0 before it sizes a copy (both in the worker and in `video_audio_tracks`). Large picture subtitles were checked: `picsubs.c` itself keeps at most `PIC_MAXR` parts, so nothing is dropped silently there (that review claim was wrong).


## 18. Revision seventeen: Phases 2 and 3, the first-seek freeze, before/after, 2026-12-20 IST

**Commits** (`develop`, `ba07d7e..a2a8612`, one per area): player, stream (proxy/cache/torrent), subtitles, store, seek previews, lists, failed allocations, logs/crash records, shared values on 32-bit, UI logic, and the development tools.

**Phase 2 (stalls).** `store_flush()` queues the write for the writer thread; `store_flush_now()` (exit, tests) writes directly; prune passes run one at a time. Seek previews: a film's kept pictures (`kept_read`, about 3 MB) are read on a `load_run` thread and merged under the lock; fetch/decode wait for that (`loadWant`) and `cache_save` is skipped until it is merged.

**First-seek freeze (found with the profiler, `/prof?on=1`).** Two of the first measured runs froze the drawing 174 ms and 515 ms at the first seek commit after a 4K film opened. The samples sat in a kernel wait inside `commit_seek`. The suspected wait is `sp_snap` taking the seek-preview lock `c->mu`, which is held by nice 10/19 workers that can be preempted with it held. Not proven: no "waited" line has caught it yet. Fix: `sp_snap` uses `trylock`, and when the lock is busy it places the seek from the keyframe times alone (`kt` is fixed once the context exists). Every other drawing-thread lock in `seekprev.c` goes through `ui_lock()`, which logs a wait of over 8 ms with its caller (`[seekprev] the drawing thread waited …`). After the fix, a run had no stall at the first commit and logged no waits.

**Phase 3.** Allocations checked in `best.c`, `tmdb.c`, `trailer.c`, `subs.c`, `logseal.c`, `applog.c` and `welcome.c` (assets at most 8 MB). Values shared between threads: disk figures in `nerds.c` under `diskMu`; `clipSinceMs` (32-bit ms) in `host_bridge.c`; crash-report addresses built with `pthread_once`. Crash handler: the unwind is bounded by `alarm(3)`, and a fault outside our code logs `[crash] a fault outside the app's code (signal, pc, lr)` plus the maps lines holding them, at most 3 a session. Logic: `gfx.c` nesting (8, refused past that as a pair), search `on_cat` with no list, `lib.c` header by `wantId`, Home spotlight answers by id (`featAsk` ring), `text.c` long keys end with `#len#fnv64`.

**The close crash, now located.** Every close (`[life] to the back`, then about 0.2 s later) logs `DotNET onSigsegv … GlViewRenderer` and our new record: `signal 11, pc e6xxxd62, lr <libc>+0xb3a70`. Only the libc line matches the maps, so the pc points at memory that is no longer mapped: libc's thread code jumping into a library already unloaded. The libc offset and the page offset `d62` are identical in every run. On the TV, SDL runs its dummy driver and loads no GL libraries, and our code never unloads a library it uses (the one `dlclose` is for a decoder without its entry point). So the unloading happens in the Samsung host's teardown. Settings are written before it (`store_flush_now` precedes `SDL_Quit`). Harmless to the viewer; left alone.

**Measurement.** `dist/dev/bench.sh` (see HANDOFF), with the development frame figures (`/stats`): film step (resume, Right×3, Left×3, scrubs that commit by themselves), then Home step (66 arrow moves). Same TV, same episode (GoT S1E4, 4K DV, about 77 Mbit/s from debrid).

| Run | Film: gaps > 37 ms | Film: worst gap | Film: our worst frame | Home: gaps > 37 ms | Home: worst gap | Home: our avg / worst frame | Home: frames > 16.7 ms |
| --- | --- | --- | --- | --- | --- | --- | --- |
| before 1 | 9 | 183.5 ms | 20.5 ms | 7 | 150.0 ms | 2.30 / 93.5 ms | 7 |
| before 2 | 11 | 176.9 ms | 36.1 ms | 0 | 33.4 ms | 2.09 / 31.1 ms | 4 |
| before 3 | 11 | 171.2 ms | 66.8 ms | 0 | 33.3 ms | 1.99 / 25.0 ms | 3 |
| after, pre-lock fix 1 | 5 | 183.3 ms | 152.9 ms | 0 | 33.3 ms | 1.93 / 17.4 ms | 1 |
| after, pre-lock fix 2 | 6 | 216.7 ms | 176.8 ms | 1 | 50.0 ms | 1.98 / 28.3 ms | 1 |
| after, final | 8 | 100.0 ms | 55.5 ms | 1 | 37.2 ms | 1.96 / 31.3 ms | 3 |

Playback: 0 hiccups in every run; the only feed waits were the three seeks, in both builds. OK to first picture was 4.6–4.75 s from a cached place. From an uncached place it was 5.3–6.25 s, because the TV's own seek read 1.1–1.4 s over the network. Each seek then rebuffers for 1.2–1.6 s on this 4K stream, in both builds: this is the "lag" seen during the runs. Not code: the TV player refills from debrid. A possible future gain: fetch bytes at the scrub target before the commit.

## 19. Revision eighteen: fetching where a seek will land, 2026-12-20 IST

**Why a seek waited.** After a seek the S90F buffers about 3 s of film before playing (buffering 25/50/75/100 %), and the debrid server takes 0.3 to 1.9 s to start sending a new range (`[range] … first byte 1904 ms`). On a 77.5 Mbit/s 4K film over a link that delivers 80 to 110 Mbit/s, a seek outside the video cache took 3 to 7 s to play again, and the TV's own `set_play_position` call blocked 0.7 to 1.2 s.

**Change (`vcache.c`, `player.c`).** While a scrub waits to commit (1.2 s after the last press), `seek_prefetch` gives `vcache_prefetch()` the cluster of the keyframe the scrub will land on (`sp_snap_quiet`, then `mkv_cache_offset_try`). The producer's focus becomes that hint (`hinting()`), at most `HINT_BYTES` (48 MiB), and it then continues there when the TV reads. Rules:
- Only readers from before the hint (`seq <= hintSeq`, the playhead being left) wait for it, 2 s at most. A new reader that misses elsewhere drops it (`[vcache] a new read at …: that fetch given up`).
- A reader landing within [hint − 16 MiB, hint + 48 MiB) takes it over (`[vcache] the seek found N MiB fetched ahead`).
- `cancel_seek` drops it.
- A new primary request clears `want`, so the old playhead's miss can't pull the producer back.
- The UI asks only once the target has been still for 0.2 s. A range asked and abandoned at each press held the connection until the server's first byte, because curl polls the abort about once a second.
- Nothing waits on the drawing thread: both locks are only tried, then retried next frame.

**Also:** seeks are sent rounded to the nearest millisecond (`video_tizen.c`), not cut short, which could land one keyframe early.

**Measured** (`dist/dev/seekbench.sh`, `/seek?t=&pf=` in one development build, on and off interleaved ABBA, places 25:00–41:00 never played before, GoT S1E4):

| | Fetch ahead off | Fetch ahead on |
| --- | --- | --- |
| Seeks | 8 | 9 |
| Commit to playing again, median | 3.92 s | 2.43 s |
| Mean | 3.98 s | 2.88 s |
| Worst / best | 6.92 / 0.73 s | 4.99 / 1.23 s |
| TV's seek call (`set_play_position`) | 296–1241 ms | 61–440 ms |

The second pass ran on a slower network and was cut short when the viewer pressed a key. Pass 3 (`pf3-dev`, the final code: 0.2 s settle, non-blocking calls) measured 8 arrow-key bursts (Right x4 at 150 ms). Each burst found 4.4–5.5 MiB fetched (pass 1's burst, before the settle: 0.2 MiB). The TV's seek call took 64–103 ms with the prefetch on and 291–1202 ms with it off. Median 2.22 s on, 3.39 s off, leaving out the first pair, which landed in read-ahead made while the film was paused. There was no slow frame in the player during any seek.

**All runs together** (places not in the cache; pass 1's pre-settle burst left out): off n=11, median 3.92 s, mean 3.85 s, worst 6.92 s, 9 of 11 over 3 s. On n=11, median 2.42 s, mean 2.68 s, worst 4.99 s, 2 of 11 over 3 s. A 1,058 ms drawing freeze at pass 1's first seek did not recur in the other 16; the player has 160–270 ms tick freezes with no seek too (pre-existing; `cache_position` takes the MKV index lock once a second, a suspect).

## 20. WI-060 — Cached seek previews (2026-12-20)

This changes how the player retrieves and prepares a row of five pictures. The same keyframe index, preview file format, network limits, playback priority and timeline layout apply. It does not change how a committed seek starts video playback.

### Scheduling and ownership

- `preview_cursor` in `src/screens/player.c` asks `sp_get_strip` for one row. With no target, memory pressure, generation or revision change, a ready row costs an atomic state check and a small metadata copy. When work changes, one try-lock covers selection, queue replacement and buffer handoff. On contention retry on the next tick. Never use a different target's cached row. Studio can sample without moving the active cursor. Release animation only reuses the matching last row.
- The worker queue carries at most seven distinct keys. Serve the center first, then each pair starting on the side of travel, then one additional scene per side. A new request replaces obsolete queued work. A sleeping JPEG thread can finish at most one already running decode. If thread creation fails, the existing video worker takes the queue. Decode and black bar sampling happen outside the lock on a short copy of the compressed bytes, so a reload or trim can release the original. Check dimensions before decode and reject stale generations before publishing.
- The drawing thread takes ownership of ready RGB buffers, reserves still-visible textures and releases the lock before uploading. A pool of 12 textures reuses recent frames. No full RGB copy or worker-side GL calls. With sparse data, show time until the center is ready, then add real contiguous pairs with an exception at a timeline boundary. Failed texture allocations back off. Memory pressure, trim, source swaps and shutdown invalidate or discard pending work.

### Verification

Run `python3 -B tests/seekprev/run.py` with a pthreads C11 compiler. On this host set `CC` to `D:/origin-build/tools/zig-x86_64-windows-0.17.0/zig.exe cc -target x86_64-windows-gnu`. The regression fixture uses real JPEGs, tagged pixels and mock GL. It exercises 500 reversals under contention, sparse rows, both ends, bad data, allocation failure, Studio, pressure, trim and teardown during decode.

Matched Windows host runs in baseline, candidate, candidate, baseline order used 321 cached 480 × 270 JPEGs and 64 disjoint targets, four polls each at 60 Hz. The 95th percentile UI call fell from 1.970–1.983 ms to 0.210–0.253 ms. UI JPEG decodes fell from 64 to zero. Both versions uploaded 320 pictures. Over 4,000 unchanged polls, UI lock attempts fell from 20,003 to zero with no new decodes, uploads or signals. With the video worker artificially delayed 120 ms, median time to all five fell from 133.34 to 16.89–16.95 ms. Normal disjoint jumps traded a synchronous center (median 1.67–1.69 ms) for one on the next poll (17.14–17.15 ms). Median complete row went from 16.67 to 17.14–17.15 ms. At one unrelated target per display frame for 40 frames the candidate skipped intermediate images and filled the last row on the first poll after motion stopped.

S90F measurements used temporary development builds of `aa11a3a` and WI-060 with progress saves and scrobbling disabled. The same 3840 × 2160 stream was paused around 46:54. Four groups of eight inputs each were cancelled without committing a seek. Inputs were spaced about 180 ms apart. One extra screenshot input per run was excluded. Times run from the first preview API poll to texture availability. They exclude physical remote and display latency.

| WI-060 on S90F | All five before next input | Center median / p95 | All five median / p95 / worst | Worst preview call |
| --- | ---: | ---: | ---: | ---: |
| Nearby moves and reversals | 32/32 | 0.1 / 2.4 ms | 0.1 / 2.4 / 18.1 ms | 2.448 ms |
| Large jumps | 32/32 | 18.8 / 34.9 ms | 33.8 / 50.7 / 62.9 ms | 7.557 ms |

The older build logged 22 drawing-thread JPEG decodes taking 90 ms in five seconds of jumps. Cache coverage differed (373 and 395 saved JPEGs before, 427 and 466 after). Only WI-060 has per-target logging. Avoid deriving a TV speedup percentage. Whole-app work exceeded 16.7 ms on 0/489 nearby frames and 2/485 jump frames after the change. The worst jump frame took 40.2 ms including a 37.0 ms draw phase. These runs do not establish its cause. Cold reads still depend on source throughput and keyframe availability.

The release was built from an isolated `aa11a3a` tree with only the two seekprev files and preview portion of player.c overlaid. ELF compliance, 15 host exports, privacy and both native library copies passed verification. Both builds retain the existing `traktwatch.c` macro warning. See `HANDOFF.md` for installation and the chat workspace's `work/wi060/bench/BENCHMARK.md` for reproduction.

## 21. WI-001 — Native startup on the S90F (2026-12-20)

### What the old timestamps meant

The earlier 2,864 ms interval ran from return of `prepare_async` through the callback wait, UI pickup, display, volume, duration, dimensions, codecs and complete audio enumeration, to UI publication. That log cannot distinguish the individual stages. Cache readiness, service time for the first read, and wall time to motion have different origins and overlap. Never subtract one from another to infer native decoder cost.

### Implementation

- Keep the single player-service worker. On a managed open without an explicit seek, arm the prepared callback to enqueue a duration query immediately. The callback makes no native calls. `pmu` protects the generation, owner and publication. Disarm before queuing destruction. The callback can queue under `pmu` then `qmu`, never the reverse. Synchronous callbacks use the UI fallback. Let the main thread validate the bookmark against duration and the selected file, then dispatch the rounded seek before start. Explicit seeks including zero take precedence.
- Ordinary opens start without waiting for duration. Resolve remaining duration and size on the worker after start, before polling can expose motion to the one-shot resume logic. Exceptions include an existing crop needing dimensions and a player held paused. Skip repeated fullscreen placement only when the newer host actually accepted the initial letterbox mode. Keep mute, reduced volume and custom placement ahead of start. The background trailer and live preview request mute at load.
- Ordinary first starts get up to six 50 ms polls. Managed starts retain their existing schedule. Account for time already spent on a query, drop streaming-progress IPC during the burst and return to the usual 250 ms interval once movement is confirmed. Defer normal volume and track enumeration to motion, with a one-second fallback after start and an immediate path for paused media. Codec names are diagnostic only. Publish complete audio lists and notify the UI once. Refresh any open tray, re-evaluate language and validate a saved audio choice on renewal.
- Development packages record `[native-open]` events with generation and millisecond timestamps relative to native handle creation. `at` for a native call is its entry time, `cost` its elapsed time. The callback timestamp is captured on arrival but printed on the UI thread. Use the numeric timestamps rather than line order. `[video-tizen] prepared:` in WI-001 is a late metadata summary. The existing `[player]` line measures motion and first loading-cover blend from media open. Neither timestamp measures physical display scanout.

### S90F comparison

Baseline WI-060 and WI-001 used temporary timing builds with saves and scrobbling disabled. Same 3840 × 2160 file, duration 9,327 s, bookmark 3,071.7 s. One first open then three warm repeats per build. The baseline ran first. All eight runs took the normal reveal path. Milliseconds below are medians of three warm repeats each, computed independently.

| Stage | WI-060 | WI-001 |
| --- | ---: | ---: |
| Prepare return to callback | 260 | 238 |
| Callback to entry of native seek | 30 | 13 |
| Native calls between callback and seek, count | 14 | 1 |
| Seek service call | 85 | 101 |
| Start service call | 4 | 4 |
| Start return to observed first motion | 220 | 218 |
| Media open to first motion | 638 | 610 |
| Media open to first blend | 1,017 | 976 |
| Logged remote OK to first blend | 1,048 | 1,014 |

Media-open to first blend was 1,017 / 1,017 / 1,029 ms before and 976 / 950 / 1,012 ms after. The range from prepared callback to seek fell from 25–34 ms to 10–16 ms. Only duration stayed ahead of the seek. Native preparation, seek and buffering also varied. The separate first opens ran 7,940 and 2,651 ms with 5,183 and 511 ms between start return and movement. The second build inherited cached data. This pair does not establish a cold-start speedup. The remaining normal reveal time of about 0.37 s after motion was left unchanged. A separate candidate run verified six native language queries and an open Audio tray with English selected. No saved progress events during testing. Baseline run four required a guarded stop after log rotation. The timing data was recovered and exit verified.

### Reproduction and release

Run `python3 -B tests/tizen_startup/run.py` with a pthreads C11 compiler (same Windows Zig command as section 20). The real worker and pump run against a fake native player. Both release and logging configurations passed on the working tree and the isolated candidate. Checks include blocked track reads, duration before a UI tick, synchronous preparation, duplicate and stale callbacks, replacement during a duration query, explicit and cached seeks, crop, quiet playback, pause before start, failed calls, optional getters and legacy hosts. The original sequence stalled with the deliberately blocked track reader.

From the chat workspace use `python3 -B work/wi001/tvtest/summary.py` to recalculate the table from the sanitized logs. The local helper `work/wi001/package/build.py` built the WI-060 baseline plus WI-001 changes only. The test and release source hashes match before diagnostic guards. The release passed ARM ELF checks (newest GLIBC 2.17), 15 exports, package privacy, both native copies, 2,360 unchanged archive entries and compiled progress-write checks. The existing `traktwatch.c` macro warning remains. See `HANDOFF.md` for the installed digest.

## 22. WI-014 + WI-015 — TorBox open/resume latency & RFC 9111 floor (2026-12-20)

### Root causes found across 24 S90F opens and live TorBox CDN probes

- **Cold TorBox opens blocked on 2 serial probes + cold TLS (`1.29–2.84 s`):** `work()` created and destroyed a fresh `NetPipe` per open (`shareH` disables cross-handle TLS sharing on newer Tizen), and `prepare()` waited for both Head and Tail 64 KiB probes before publishing the local URL even on a cache miss (`!candidate && !fast`).
- **Stale retained TorBox resumes (`> 5 min` or `no-cache`) blocked on 3 serial probes (`2.1–2.84 s`):** Head → Tail → Bookmark ran strictly sequentially on a cold TLS handle.
- **Fresh retained resumes (`fast == 1`) still took `2.6–3.3 s` to `ev prepared` when partially evicted:** `vcstore.c` only protected `b->start < 4 MiB` (~0.41 s of a 77.5 Mbps 4K remux), so AVPlay's `prepare_async` (~24 MiB prebuffer) missed at 4 MiB and stalled behind `s->verified` and network refetches.
- **RFC 9111 header parsing (`vcrange.c`):** `must-revalidate` unconditionally forced `revalidate = 1` even when explicit fresh `max-age` was present; `Age:` was not subtracted from lifetime; `Expires:`/`Date:` were ignored; unquoted/quoted directive tokens and prefix collisions (`no-store-ext`) were lax.
- **Quick reveal fell back to `normal` (`+366 ms` dwell+fade) on 13/18 S90F retained opens (and 8/8 WI-001 trials):** `resume_reveal.h` rejected `dt >= 0.25 s` and backward GOP landings `<= -4000 ms`, `video_resume_moving()` expired after `0.15 s`, and `startupPolls` exhausted while the TV buffered.

### Implementation

- **`src/core/vcrange.{h,c}`:** Added RFC 9111 §4.2/§5.2 `vc_fresh_seconds()` supporting `max-age` (including quoted values), `Age:` subtraction, `Expires:`/`Date:` (pure-C civil epoch parser for IMF-fixdate, RFC 850, and asctime), `must-revalidate` (forces revalidation only when explicit freshness is absent or expired; fresh lifetime remains capped at SPEC R5's hard 300 s), and strict directive token delimiters.
- **`src/core/net.{h,c}`:** Added `net_pipe_timing()` (`CONNECT_TIME`, `APPCONNECT_TIME`, `STARTTRANSFER_TIME`, `NUM_CONNECTS`), `CURLOPT_REDIR_PROTOCOLS = HTTP|HTTPS`, `CURLOPT_DNS_CACHE_TIMEOUT = 300L`, `CURLOPT_MAXCONNECTS = 6L`, `TCP_NODELAY`, `TCP_KEEPALIVE`, OOM guards, and pointer cleanup after `perform` across `NetPipe`, `NetRange`, `net_stream_sync`, and `net_pipe_sync_ct`.
- **`src/core/vcstore.{h,c}`:** Added `vcs_block_avail()` (in-RAM check), `vcs_seal_validator()` (safely upgrades cold `TRANSIENT` → `TORBOX` while honoring stricter mid-stream restrictions), scaled opening retention `headKeep` (`24 MiB` for `>= 512 MiB` caches, `12 MiB` for `>= 256 MiB`, `4 MiB` below so 32–132 MiB tests stay unchanged), L1/L2-hot CRC32 hashing before `write_file()`, single-pass `verify_copy()` eliminating second reads on restored blocks, and `errno == ENOENT`-only drop on `open()` errors.
- **`src/core/vcache.c`:** Persistent `G.workNet` and `G.probeNet` (with `ProbeState` host, timestamp, and measured `lastTlsMs`) owned exclusively by `work()`. Cold TorBox opens publish after Head (1 RTT, `torbox-bg-tail`) and spawn joinable `tail_bg_run` to seal `TORBOX` validator before caching tail bytes (capping `produce()` at `size - SAMPLE` and deferring `assist` while busy so concurrency stays `<= 4`). Retained TorBox candidates run `Tail || Bookmark` concurrently (`torbox-par`) iff `probeNet` is warm (`< 45 s` on same host) or `serverTtfbMs >= estTlsMs` (provably optimal `T_req >= T_tls` boundary). Keeps `recheck_file()` single-connection. Fixes `side_read()` to wait for `s->verified`, skips `plan_read()` 1 MiB chop when `hinted`, sets `TCP_NODELAY` on accepted loopback sockets, and logs R5-safe per-phase open timings.
- **`src/core/resume_reveal.h`, `src/platform/tizen/video_tizen.c`, `src/screens/player.c`:** Widened `resume_clock_sample()` `dt` to `< 0.55 s` and backward GOP margin to `> -10000 ms` (aligned with `try_resume()`), widened `video_resume_moving()` staleness to `0.35 s`, rounded `pendingSeekMs`, and added one-shot `resumeBoosted` re-arming `startupPolls = RESUME_POLL_LIMIT` when `evBuffering >= 100`.

### Measured live TorBox probes & proven floor

Live public TorBox no-ETag edges (`api.torbox.app/v1/api/speedtest`, 5 trials each, IPv4, excluding 302 redirect hop):

| Edge | Old Cold (cold TLS + 2 RTT) | New Cold (`torbox-bg-tail`, warm 1 RTT) | Old Stale (cold TLS + 3 RTT) | New Stale (`torbox-par`, warm Head + T\|\|B) |
| --- | ---: | ---: | ---: | ---: |
| Cloudflare (`nexus.erth.tb-cdn.earth`, no ETag) | 196.6 ms | **63.1 ms** (`3.12×`) | 241.3 ms | **113.4 ms** (`2.13×`) |
| BunnyCDN (`nexus.hare.tb-cdn.earth`, no ETag) | 553.9 ms | **126.6 ms** (`4.37×`) | 706.2 ms | **230.5 ms** (`3.06×`) |

**Proven S90F floor (combined WI-001 + WI-014 + WI-015):**
- **Fresh cached Continue Watching (`fast = 1`, `0..24 MiB` + tail + bookmark on flash):** `~1 ms` cache ready + `~238 ms` AVPlay `prepare_async` + `~13 ms` callback-to-seek + `~105 ms` seek/start + `~218 ms` decoder prime (`~610 ms` media open to first motion, measured on S90F in section 21) + `~40–80 ms` quick two-sample confirm = **`~650–700 ms` hard Samsung AVPlay floor** (zero network wait; 100× speedup = 47 ms is physically impossible below AVPlay's hardware decoder init).
- **Stale cached Continue Watching (`> 5 min` / `no-cache`):** `~650–700 ms` AVPlay floor + 302 redirect + 2 network RTTs (`Head` + `max(Tail, Bookmark)`), yielding **`~1.1–2.3 s`** depending on TorBox disk TTFB (down from `2.1–2.84 s` probe wait alone).
- **Cold uncached 4K TorBox open (77.5 Mbps remux):** 302 redirect + 1 probe RTT (`Head`, `Tail` overlapped) + `24 MiB` (`201 Mbit`) wire transfer for AVPlay's `prepare_async` prebuffer (`~2.0–2.5 s` Shannon/bandwidth floor on an 80–100 Mbps link) + AVPlay init = **`~3.0–4.0 s` physical bandwidth floor**.

### Verification & release

Native C unit tests (`test_reveal.c`, 15 RFC 9111 `vcrange.c` groups), combined host suites (`tests/tizen_startup/run.py`, `tests/seekprev/run.py`), `test_http.py` syntax + new `wi014_wi015` cases, strict ARMv7 `-Wall -Wextra -Werror` across all 6 modified app files and all 6 `tests/vcache/*.c` harnesses, `git diff --check`, ELF checks (newest `GLIBC_2.17`, 5 `DT_NEEDED`, zero `PT_TLS`), 15 exports, privacy check (zero `SB_TPK_NETLOG`), and identical dual `.so` copies passed. Installed combined release `dist\release-wi014-wi015.tpk` (SHA-256 `a25ffdf4…76de5c`, 13,906,164 bytes) on the S90F at 23:33:51 IST. Linux `tests/vcache/run.py` and live on-TV playback timings remain to be observed on device.

---

## 23. Storage-wear reduction, 30-day TorBox resume & streaming buffer tuning (Phases 1–6, 2026-12-28–29)

### Motivation

Continuous 4K remux playback through the previous internal rolling video cache wrote 30–90 GB per film to TV flash, and periodic `state.json` saves wrote another `~100–400 MB` per film. Simultaneously, uncached seeks on the S90F waited ~4.5 s in native AVPlay buffering even on fast links. Phases 1–6 eliminate steady-state internal TV flash writes, shorten both cached and uncached seeks, and extend TorBox instant resume to 30 days.

### Summary of phases

- **Phase 1 (`06b3be2`, `240793c`):** Added per-film `[io] film writes` telemetry (`/proc/self/io` `write_bytes` + in-app byte counters across `vcstore`, `store`, `seekprev`, and `applog`, deferred 10 s after close so async flushes complete) and `3ebb067` hint backoff fixes (`429`/`5xx` `Retry-After` global pause, 1.5 s starved-playhead hint cooldown).
- **Phase 2 (`82e311d`, `40e5112`):** Replaced periodic 10 s `state.json` rewrites with a tiny per-profile progress sidecar (`src/core/progress.{h,c}`, < 512 B, atomic latest-wins reconciliation at startup/profile switch), added `WI-114` 1-hour `utimensat()` throttle in `store.c`, and added `3a` (`WI-038` `ResumeGuard` + single retry), `3b` (Samsung `OnPause` synchronous background save), and `3c` (`MarkedGuard` clearing `P.marked` after sustained pre-credits playback). Live S90F A/B reduced `state` writes `4.5×` in ~80 s (`1.81 → 0.40 MiB`).
- **Phase 3 (`75ca220`):** Shortened Left/Right scrub commit wait from `1.2 s` to `0.8 s` flat only when the target spot is verified inside a live cached span (`>= 3 s` runway or EOF, covering `±2.0 s` preview keyframe snap via single-trylock `mkv_cache_span_try()` + `play_guard.h`). Uncached spots keep `1.2 s`, chapters `1.6 s`, failed/busy cues fall back conservatively to `1.2 s`.
- **Phase 4 (`ecb7932`):** Fixed `WI-011` (unlocked disk reads via slot reader pins `reading[]` + unlocked `checkpoint()` with 2-state `deadSlot` atomic rename safety). Moved rolling video cache exclusively to USB (`<usbMnt>/video-cache-v1`, own-cache-aware free space in `usb.c`, hotplug/unplug/UUID-swap `VC_USB_LOST` clean reload, greyed-out Settings row preserving chosen size). Kept small internal TV resume store (`<dataDir>/resume-cache-v1`, `512 MB` cap, `192 MiB` free floor, oldest-title-first eviction, one-time `24 MiB` head / `2 MiB` tail / startup + crash-safe outward `[-4, +48 MiB]` bookmark snapshots on leave/background/60 s pause), `52 MiB` shrink-first RAM buffer with `curl_easy_pause` only in no-USB mode, one-time legacy `<dataDir>/video-cache-v1` cleanup, any-mismatch `vcacheClearGen`, and split `tv` vs `usb` write counters in `[io]`.
- **Phase 5 (`137e047`):** Raised TorBox freshness (`VC_TORBOX_FRESH_MAX`) and store retention (`KEEP_SECONDS`) from 5 min / 7 days to **30 days** (`daily RECHECK_AFTER = 86400 s`), keeping `no-store`/`no-cache`/`must-revalidate`/shorter `max-age`/`Expires` and non-TorBox providers on existing rules. Exact saved TorBox matches start immediately from saved data and renew expired 3-hour links in the background (`vcache.c::renew_and_verify()` + `player.c`) without tearing down AVPlay or showing the loading screen; `s->verified = 0` prevents serving, caching, or splicing any unchecked network byte until filename, size, 64 KiB head, 64 KiB tail, and 64 KiB bookmark checks all match, then durably updates `request` hash (`vcs_s_update_request()` + `vcs_s_flush_index()`) and `sb_remember_stream()`. Mismatches purge saved data (`VC_CHANGED`) and reopen once with the new URL; failures reload once at the same position.
- **Phase 6 (live-verified & shipped):** Discovered via `Samsung/TizenFX` (`Interop.Player.cs:201-205`) and live S90F testing that `libcapi-media-player.so.0` exports `player_set_streaming_buffering_time(player_h, pre_ms, re_ms)` and `player_get_streaming_buffering_time()`, and that Samsung's hidden platform default on Tizen 10.0 is **`pre=15000 ms, re=0 ms`**. Calling `player_set_streaming_buffering_time(pl, 1000, 1000)` in `PS_IDLE` right after `set_uri` for progressive VOD streams only (preserving defaults for live broadcasts via `video_set_next_live()`, `.m3u8`, `.mpd`, `.ism/manifest`, and timed conversion; safe no-op if absent or refused) yielded massive gains with zero added stalls.

### Live S90F Phase 6 A/B measurements (59.0 GB 4K DV P8 remux `tt4154756`, 52.7 Mbps, Video Cache Off)

Each condition opened the same film, executed 5 distant uncached seeks (`1200–6600 s`, 33 s playback soak after each seek), played 20 s steadily, restored the viewer's position (`4487 s`), and closed:

| Condition | Active `get_streaming_buffering_time` | Cold Open (`load → first_pic`) | Open + Resume (`load → running`) | Uncached Seek Median (5 seeks, commit → playing) | `[film]` Total Seek Wait | Post-Seek / Steady Stalls |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| **A: Platform default** | `pre=15000 ms, re=0 ms` | `3.437 s` | `6.304 s` (wall `10.12 s`) | `4.507 s` (`4.458–5.167 s`) | `24 s` | `0` |
| **B: `1000 / 1000 ms`** | `pre=1000 ms, re=1000 ms` (`rc=0`) | **`1.589 s` (`2.16×`)** | **`3.076 s` (`2.05×`, wall `4.94 s`)** | **`1.146 s` (`1.084–1.984 s`, `3.93×`)** | **`5 s` (`4.8×`)** | **`0`** |
| **C: `1500 / 1000 ms`** | `pre=1500 ms, re=1000 ms` (`rc=0`) | `1.524 s` (`2.26×`) | `4.024 s` (wall `5.56 s`) | `1.168 s` (`0.950–2.192 s`, `3.86×`) | `5 s` (`4.8×`) | `0` |

Live boot logs also confirmed Phase 4 one-time legacy cache removal (`[vcache] removed legacy internal rolling cache`) and split `[io] film writes` (`tv 2.53–3.23 MiB` with `state 0.41 MiB` over ~205 s runs, `usb 0.00 MiB`).

### Always-on internal TV resume & live S90F no-USB RAM-resume measurements (2026-12-29)

Follow-up fix decoupled internal TV resume data (`resume-cache-v1`, `512 MB` cap, `192 MiB` free floor, shrinkable `52 MiB` RAM buffer) from `videoCache == 0` (`Off`) so internal resume runs unconditionally with or without a USB drive and even when USB **Video Cache** is `Off` (`Off` disables/wipes only USB cached video; **Clear Cache** and logout wipe both while keeping internal resume active). Live S90F testing (`videoCache="0"`, no USB, 59.0 GB 4K DV P8 remux `tt4154756`, 52.7 Mbps) also caught and fixed 4 real hardware bugs in the no-USB RAM path:
- `net.c::net_pipe_run`: reusable per-`NetPipe` `CURLM *m` with `curl_multi_wait` + `25 ms` paused wake (eliminating `curl_easy_perform`'s 1000 ms progress timer sleep during `CURL_WRITEFUNC_PAUSE` while preserving warm connections).
- `vcache.c::ram_pause_bounds_locked`: cursor-anchored pause bounds when `s->cursor` is outside `[s->mark - 4 MiB, s->mark + 64 MiB]` (eliminating a 30 s warm-resume hang on EOF MKV Cues) with `12 MiB` hysteresis and `>= cur + 6 MiB` runway.
- `vcache.c::ram_victim_locked` / `vcache_trim_memory` + `main.c::mem_guard`: hole-free eviction over `[bm, cur + 6 MiB)` plus `36 MiB` soft cap / `32 MiB` latched step-down above Samsung AVPlay's ~26 MiB internal read-ahead (shrinking `vcache` first before halting seek previews and reserving `8 MiB` for critical OOM `level 3`).
- `vcache.c::publish()`: sets `s->lastSnapMs` only when `>= 8 MiB` (or EOF) of bookmark data is actually on disk.

Live S90F proof (`videoCache="0"`, no USB, `tt4154756` at `~4490 s`):
- Close snapshot: `[vcache] resume snapshot (close): 14 blocks around 4490 s (26.7 MiB window)` (`vcache_int 26.84 MiB`, `state 0.40 MiB`, `usb 0.00 MiB`, `0` steady-state rolling writes).
- Cold app restart reopen: `[vcache] retained file verified (ram, fast, strong, ..., ready 0.8 ms)`, `first read 0.1 ms`, **`ev first picture at 4491.1 s, 0.9 s after load`** (`motion 967 ms`, `first blend 1350 ms`, `wall 2.09 s`, **`0` stalls**, `cache 14.8 s ahead`, `longest read 290 ms`, `vcache_int 0.05 MiB` on `< 10 s` close).

Final clean release `dist\release-phase6-v2.tpk` (`f1d2f455…8188ac3e`, 13,983,904 bytes, `GLIBC_2.17`, 5 `DT_NEEDED`, 15 exports, zero dev markers) installed in place on S90F.

## 24. Fast stream-open optimizations (Steps 1–5, 2026-12-29 IST)

Five targeted commits above `3b84534` cut median cold new-stream open time (OK press to `art_hidden`) on the S90F from `6150.1 ms` to `5029.3 ms` (**−1120.8 ms / −18.2%**) with zero added opening stalls or peak-memory growth:

- **Step 1 (`f68d5b4`) — Early TorBox tail index prefetch + coalesced side reads (`vcache.c`, `vcrange.{h,c}`, `net.{h,c}`):** Once the TorBox CDN redirect arrives, starts a parallel fetch of the last `2 MiB` (`TAIL_KEEP`, falling back to suffix range when size is unknown) and coalesces duplicate player/subtitle side reads (`SideFlight`) so the index is downloaded once. Clean S90F ABBA (`n=32`): `5320.1 -> 4433.4 ms` (`−886.7 ms` / `−16.7%`), `maxTW` `1080.0 -> 438.5 ms` (7/7), `prev_first` `2664.6 -> 1888.2 ms` (7/7).
- **Step 2 (`ead7535`) — Cold-open `cached_start()` (`player.c`):** Allows `cached_start()` to seek in `PS_READY` before decoding `0:00` on eligible cold `vcache` opens (`ready && !bypass && !renewing && !conv && !quiet && !adopt && startAt >= 0 && !wrong_file()`), and widens `try_resume()`'s skip window to `< t + 11` to match AVPlay's up-to-10 s forward GOP snap on 4K remuxes. The experimental `early_spot` background downloader was removed after Gemini Neon review flagged concurrency/budget/stall regressions and `tv_v3` showed only `−16 ms` net `tot − head` outside `F1`.
- **Step 3 (`4eeea17`) — Quick reveal incl. `0:00` (`resume_reveal.h`, `video_tizen.c`, `player.c`):** Adds `ResumeClock.coldStart` (two positive advancing samples in `1..14999 ms`) and `cold_can_reveal()` so qualifying cold opens and `0:00` starts skip the `0.35 s` dwell and use the `0.15 s` fade while excluding live TV, HLS, P2P, trailers, relay, converted audio, and unsettled/error states. Widens `resume_clock_sample()`'s forward GOP bound to `< 11000 ms` (`resume_covered()` keeps `drift < 4 s` independently).
- **Step 4 (`dc79660`) — Reuse source lists in `prevsrc.c` (`streams.{h,c}`, `prevsrc.{h,c}`, `player.c`):** `streams_visit_cached()` shares fresh (`< 600 s`) non-resume groups without HTTP requests; `ps_seed_begin/items/finish` ranks candidates without mutating caller arrays, avoids re-asking addons on hit or complete miss, and defers `ps_want()` until `P.live` on miss/partial-miss. Fired on 8/8 heavy titles (`F1..F8`), cutting `prev_first` `3633.3 -> 2419.0 ms` (`−1214.3 ms`).
- **Step 5 (`fe50aec`) — Faster same-file TorBox addon switch (`stream_match.{h,c}`, `vcstore.{h,c}`, `vcache.{h,c}`, `streams.c`, `player.{h,c}`):** On a Torrentio TorBox pick (skipping Resume row, remembered stream, or any stream with saved data via non-blocking pure-RAM `vcs_s_has_saved()` using `trylock` on `writer` then `io`), switches to an already-loaded StremThru (preferred) or AIOStreams match for the exact same cached TorBox file (identical non-empty filename, matching hash when both present, exact `size` equality or `<= 2%` label tolerance handling Torrentio's GiB-labeled-as-GB, non-P2P, non-Torrentio route, uncached markers excluded). Falls back to the original pick once on cache error, size mismatch, non-DTS player error, or `> 3 s` before `ready`/`video_live`, deferring `sb_remember_stream()` until verified (`alt_ok`). Dual-pair S90F proof: StremThru skipped the `torbox-api` hop and beat Torrentio 5/5 on CDN redirect (`2481.5 -> 1223.4 ms`, `−1258.1 ms` median) and 4/5 on `head_fb_ms` (`+990.6 ms` median paired gain). Live `alt_switch -> alt_ok` verified on `Hanuman Ansh` (`980 ms` 1-hop CDN) and `Speed` (`996 ms` 1-hop CDN).

Clean release `dist\release-fe50aec.tpk` (`14,002,136 bytes`, SHA-256 `35C20F18A112C9E948E4145A28BF73360FCA2042AE7E682960C3AC6B99CE1760`, `GLIBC_2.17`, 5 `DT_NEEDED`, 15 exports, zero dev/tracing/test-folder markers) installed in place on S90F.

## 25. Playback stability, buffering-split, clock-flicker, and no-USB RAM pacing fixes (`6a888ef`, 2026-12-31 IST)

### Symptoms & root causes

Viewers observed recurring playback stalls, frame skips, flickering seekbar timestamps, and loading spinners about 1 s after play, resume, or seek ahead (most severe on a `Dune` 89.9 GB remux where retained verification failed with `bypass 3` / `VC_CHANGED`, leaving the stream permanently on `remote` with a 1 s AVPlay buffer). Log analysis and live 60 Hz sensor runs on the S90F isolated six distinct issues:

1. **`1000/1000` short buffering applied to uncached `remote` streams:** `video_tizen.c` set `player_set_streaming_buffering_time(1000, 1000)` for all progressive VOD streams, including direct `remote` fallbacks after cache bypass, `/s/` proxy, and `/h/` conversion. Without the local `52 MiB` loopback buffer, any transient upstream dip caused constant stop-start stalls.
2. **Permanent cache bypass on `VC_CHANGED` (`bypass 3`):** When a retained TorBox check failed validation, `player.c` set `P.vc.bypass = 1` for the entire session instead of discarding the stale retained data and reopening once with a fresh empty cache, and `vcache.c` did not log which specific check failed.
3. **In-flight position poll splitting every buffering event + `video_time()` backward snaps:** A `get_play_position()` IPC reply arriving ~50 ms after `on_buffering(0)` falsely cleared `VID_BUFFERING` to `VID_PLAYING`, splitting every stall in two. Meanwhile `video_time()` dropped forward extrapolation to `0` at `d >= 1.0 s` and jumped backward across `VID_PLAYING <-> VID_BUFFERING`, flickering the seekbar clock and falsely tripping `player.c::stalled()`'s `backAt` spinner.
4. **Early `seekprev` contention:** `seekprev.c::may_fill()` started background preview reads 1–2 s after play/resume/seek and `decode_run()` kept decoding queued background frames even while the film was actively buffering.
5. **Subtitle-probe download fragmentation (`no-USB`):** Tiny `< 64 KiB` saved disk pieces split no-USB `64 MiB` `next_gap()` requests and triggered unnecessary `fsync()` writes in `side_read()`.
6. **Live-TV hardware bug — AVPlay loopback overrun evicting RAM bookmark:** During live 60 Hz S90F testing in no-USB mode, Samsung AVPlay pulled `50–64 MiB` ahead over loopback, evicting `s->mark` from the `52 MiB` RAM ring. That collapsed `P.vc.ahead` to `0.0 s`, froze `seekprev` for `63.97 s` on `Ballerina`, and caused both `Dune` and `Ballerina` to log `resume snapshot (close): 0 blocks (bm ... not buffered, ram 26/26)`.

### Implementation (`6a888ef`)

- **`src/platform/tizen/video_tizen.c`:** Split `want_short_buffer(u)` (`is_progressive_vod(u) && is_vcache_url(u)`) from `is_progressive_vod(u)` (`coldStart`). `set_streaming_buffering_time(pl, 1000, 1000)` now runs strictly on `/vcp/` loopback cached progressive VOD; direct `remote`, `/s/`, `/h/`, HLS/DASH, and live streams keep Samsung platform defaults (`15000/0`). In `video_pump()`, tracked `bufAt`/`bufPos`/`lastBufPct` so position polls clear `VID_BUFFERING` only when `pat > bufAt + 0.45 && s > bufPos + 0.15`, resetting `posAt` on buffering exit. In `video_time()`, clamped forward extrapolation to `0.5 s` scaled by `_Atomic int rateSent` and held monotone `timeFloor` across brief `< 2.5 s` dips (reset on open/start/unload/seek/seek-settle/`s < timeFloor - 2.5`).
- **`src/screens/player.c`:** Added `P.vc.changedRetry` (`0 -> 1 -> 2`) so retained `VC_CHANGED` (`bypass 3`) clears and reopens once with a fresh empty cache without setting `P.vc.bypass = 1`; second failure or cold `VC_CHANGED` falls back to bypass immediately. Passed `int exact = (pos >= 0 && pos < w->size)` from `mkv_cache_offset()` to `vcache_position()`. Added `microStalls`/`microWaited` (`0.05 <= d < 0.5 s`) telemetry to `[film]`.
- **`src/core/seekprev.c`:** Raised `may_fill()` hold after play/resume/seek to `15 s` (`now - c->playSince < 15`; paused and cursor scrubs unchanged) and paused queued background `decode_run()` work (`200 ms` timedwait) while `c->buffering && !c->paused && !c->focusOn` (`#ifdef SB_TPK`).
- **`src/core/vcache.{h,c}`:** Added non-PII `changedWhy` logging (`[vcache] bypass %d (%s)`). Merged `< 64 KiB` disk islands in no-USB `next_gap()` and skipped persisting `< 64 KiB` non-structural startup probes in `side_read()`. Updated `ram_pause_bounds_locked()` to keep proactive unpause runway ahead of AVPlay safely down to `capB == 4` (`8 MiB` OOM floor). Added cue-aligned (`s->markExact`) no-USB loopback pacing in `request()` (limiting active primary leader to `<= 38 MiB` ahead of advancing playhead when `ramCapBlocks >= 20`, with `2.5 s` keepalive and automatic release on pause, seek, stall `> 1.8 s`, non-cued linear VBR, or LowMemory trim).

### Verification

- **Host & cross-compile checks:** All Windows-runnable host suites passed (`tests/seekprev/run.py`, `tests/tizen_startup/run.py`, `tests/phase2/run.py`, `tests/phase3/run.py`, `tests/phase4/run.py`, `tests/phase5/run.py`, native `test_native_resume`, `test_reveal`, `test_step1_vcrange`, `test_step45`, `test_step4_prevsrc`, `py_compile`), plus strict `-Wall -Wextra -Werror -UNDEBUG` ARMv7/x86_64 cross-compiles on all modified `.c` files and `cache_driver.c`. Linux-only `tests/vcache/run.py` (`test_http.py` runtime) and `tests/mkvsubs/run.py` cannot execute on Windows (no WSL); unrelated `tests/sources/run.py` has a pre-existing link issue with Step 5 symbols.
- **Independent review:** Two-round senior code & raw TV log review (`APPROVED` after fixing 5 Round-1 blocking items and 3 polish items across `test_http.py`, `ram_pause_bounds_locked()`, `s->markExact`/`ramCapBlocks >= 20` gating, atomic `rateSent`, and `test_startup.c`).
- **Live S90F 60 Hz viewer-sensor runs (no USB, muted, `nosave=1`; temporary sensor hooks reverted before clean build):**
  - Across all 5 post-fix runs (`Ballerina` 16.0 GB cold + reopen, `Dune` 89.9 GB 4K remux cold + reopen, `The Mentalist` S2 E4 1080p): **`0` double-buffering splits**, **`0` backward clock snaps (`max 0.000 s`)**, **`0` freezes**, and **`5/5` close snapshots saved (`16–25 blocks`, `31.1–49.9 MiB`)** vs `0/2` before the RAM pacing fix.
  - `Ballerina` (`17.0 Mbps`): `pace 1.000x` across `50.9 s` steady + 3 seeks (`1.55 / 2.44 / 3.06 s`) + pause/play, `0` steady/post-seek `bufEdges`, `ahead 18.0–21.8 s`, first `seekprev` frame at `19.30 s` (down from stuck `63.97 s`); reopen `ev first picture 1.3 s` (`restored=1`), `0` stalls, `pace 1.000x`.
  - `The Mentalist` (`13.4 Mbps`): `ev first picture 0.7 s` (`restored=1`), `0` stalls across steady + 3 seeks (`1.58–2.00 s`, one `0.1 s` short buffer on back-jump), `pace 1.000x`, `ahead 20.1–27.4 s`. (Initial open hit a pre-existing AVPlay `set_play_position` + `start` wedge before playback started; retry ran cleanly.)
  - `Dune` (`89.9 GB`, `77.2 Mbps` avg / `~105 Mbps` Sandworm scene): post-seek `long_jmp` (`1.53 s`), `back_jmp` (`2.20 s`), and `post_pause` ran at `pace 1.000x`, `0` `bufEdges`, `ahead 3.8–4.2 s`; during the `105 Mbps` action scene, upstream TorBox dipped to `33.7–41.9 Mbps`, causing `1` stall (`0.63 s`) + `5` short buffers (`1.09 s`) on run 1 and `1` stall (`0.63 s`) + `3` short buffers (`1.40 s`, `pace 0.954x`) on reopen. All 5 TV runs stayed on `stage=cache` (`0` `bypass 3` events; `remote` short-buffer exclusion and `changedRetry` verified by unit tests).

Clean release `dist\release-6a888ef.tpk` (`14,009,800 bytes`, pre-signing SHA-256 `6485BFF8A854A8146A0004AC8421ABC6DC72BFAC100E0030E9766C3E631F69D1`, `GLIBC_2.17`, 5 `DT_NEEDED`, 15 exports, zero dev markers, `tools/private-check.py` OK) installed in place on S90F at `2026-12-31 12:58:42 IST`.

## 26. Stability-first simplification — removal of fast-play & no-USB RAM-ring code (2027-01-01 IST)

### Why we simplified

A 17-minute real watch of *Back to the Future* (`73.7 GB` 4K HDR10 remux, `84.7 Mbps` average, no USB) on `b9dfacf` experienced `7 stalls (16 s) + 13 short buffers (3.3 s)` and `412 slow reads >= 100 ms`. Inspecting `applog.log` proved the stalls were largely self-inflicted by the fast-play and no-USB RAM-ring stack:

1. **`64 MiB` `GET_WINDOW` HTTP chopping:** In no-USB mode, `vcache.c` sliced continuous streaming into ~155 separate HTTP range requests (~every 6.3 s). Against a TorBox edge with `1.5–3.0 s` TTFB, that wasted 15–25% of a `100–116 Mbps` link and kept an `84.7 Mbps` remux starved.
2. **`player_set_streaming_buffering_time(1000, 1000)` micro-stutter chains:** With `re=1000 ms`, every brief upstream dip or pause-resume triggered 4–7 consecutive stop-start micro-buffers instead of absorbing dips inside Samsung's native `15000 ms` buffer.
3. **Pause overrun of the `52 MiB` RAM ring:** Releasing loopback pacing while paused let Samsung AVPlay drain past the 52 MiB RAM window (`ahead = 0.0 s`, `0 blocks` saved on pause/close, 4 stalls immediately on unpause).
4. **Slow `fast`-resume verification:** Playing 0.9 s of a short saved snapshot then waiting on a 4.1 s `torbox-par` probe caused an immediate 2.2 s stall right after start.

### What was removed (~3,100+ net lines removed across `src/`)

- **Phase 6 (`bd226d3`):** Removed `player_set_streaming_buffering_time(1000, 1000)`, `want_short_buffer()`, `is_progressive_vod()`, and `video_set_next_live()` (`video_tizen.c`, `video.h`, `livepeek.c`, `player.c`). Restores Samsung's native `15000 ms` streaming buffer.
- **No-USB RAM ring & internal TV `resume-cache-v1` store:** Removed `G.resumeStore`, `RamSlot`, `ram_*`, `ram_pause_bounds_locked`, `save_bookmark_snapshot`, `save_head_tail_once`, loopback pacing, `vcache_ram_mb/only/trim_memory/paused` (`vcache.{h,c}`), `NET_SINK_PAUSE` / `CURLM` pause loop (`net.{h,c}`), snapshot/update/has_saved helpers (`vcstore.{h,c}`), `mem_guard()` vcache RAM accounting (`main.c`), and lowered `4/3 s` / `2.5 s` preview thresholds (`seekprev.c`, `player.c`).
- **Step 1 (`f68d5b4`, `53a23f8`):** Removed `EarlyTailJob`, `SideFlight`, `net_pipe_run_ex`, `vc_torbox_cdn`, `vc_parse_location`, `vc_suffix_range_ok`, `vc_trim_end_for_span`.
- **Step 2 (`ead7535`):** Restricted `cached_start()` in `player.c` back to verified USB-cached resumes (`P.vc.stats.restored == 1`).
- **Step 3 + `59990d6` (`4eeea17`, `59990d6`):** Removed `ResumeClock.coldStart`, `cold_can_reveal()`, and unconditional `0.15 s` cold fade (`resume_reveal.h`, `video_tizen.c`, `player.c`).
- **Step 5 (`fe50aec`):** Deleted `src/core/stream_match.{h,c}` and removed silent Torrentio -> StremThru/AIOStreams stream switching (`streams.c`, `player.{h,c}`).
- **Phase 5 (`137e047`, `b9dfacf`):** Removed 30-day TorBox freshness override, background in-session link renewal, and content-verified validator swap (`vcrange.{h,c}` reverted to 5 min; `vcstore.c` `KEEP_SECONDS` back to 7 days).
- **Phase 3 (`75ca220`):** Removed `0.8 s` cached seek commit wait (`play_guard.h`, `mkvsubs.{h,c}`, `player.c`) — restores flat `1.2 s` scrub wait.

### What was kept (proven zero-stall-risk improvements)

- **Zero-wear direct native AVPlay without USB:** Without a USB drive (or with Video Cache Off), `vcache_open()` returns `0` immediately. Samsung AVPlay streams directly from the resolved CDN over ONE continuous HTTP connection using Samsung's native `15000 ms` buffer in Tizen media-server RAM, writing `0.00 MiB/film` of video cache data to internal TV flash. On first run (`vcacheUsbMigrated = "2"`), `vcs_remove_legacy_dir()` cleans up both legacy `<dataDir>/video-cache-v1` and `<dataDir>/resume-cache-v1`.
- **Clean USB-only rolling cache (`vcache.c` rebuilt from `40e5112` + `GET_WINDOW = 128 MiB`):** Retains `WI-011` lock-free disk reads (`vcstore.c`), `clearGen` any-mismatch wipe on USB return, own-cache-aware USB free space (`usb.c`), `VC_USB_LOST` mid-film unplug recovery to direct playback (`player.c`), and the greyed-out Settings row (`settings.c`).
- **Phase 2 (`82e311d`):** `< 512 B` `progress.json` sidecar every 10 s, `WI-114` 1-hour `utimensat` throttle, `3a` (`ResumeGuard`), `3b` (Samsung `OnPause` synchronous save), `3c` (`MarkedGuard`).
- **Sources & Update (`3b84534`) + Step 4 (`dc79660`):** Dedicated 6-worker source queue, cancellable silent addon requests, wait-time logging, removed upstream update checks, `prevsrc` cached Sources list reuse + deferral until `P.live`.
- **Pure stability fixes (`6a888ef` safe parts) & prior baselines:** `video_tizen.c` anti-split `VID_BUFFERING` + monotone `video_time()` (`0.5 s` clamp + `timeFloor` + atomic `rateSent`), `seekprev.c` `15 s` post-play/seek hold + pause background decodes while buffering, `[film]` `microStalls` logging, `[io]` separate internal/USB write telemetry, `WI-060`, `WI-001`, `WI-012` hint backoff, and RFC 9111 `vcrange.c`.

### Verification

- **Host & cross-compile tests:** All Windows-runnable host suites passed (`tests/phase2/run.py`, `tests/phase4/run.py`, `tests/sources/run.py`, `tests/seekprev/run.py`, `tests/tizen_startup/run.py`, `test_reveal`, `test_step4_prevsrc`, `test_native_resume`, `py_compile`), plus strict ARMv7 `-Wall -Wextra -Werror -UNDEBUG` on all 14 modified app `.c` files and 3 Linux `tests/vcache/*.c` files. Obsolete tests (`tests/phase3`, `tests/phase5`, `test_step1_vcrange.c`, `test_step45.c`) removed. Linux `tests/vcache/run.py` cannot execute on Windows (no WSL).
- **Clean release build:** `dist\stremio-origin-tizen-1.2.0.tpk` (`13,936,194 bytes`, pre-signing SHA-256 `822003A225FEC3EB337B1171DAFFA2D1AB03E9FB11613A02D6EF25843CF638A9`, `GLIBC_2.17`, 5 `DT_NEEDED`, 15 exports, zero dev markers, `tools/private-check.py` OK). Pending in-place install once S90F wakes.

## 27. Restored Step 5 Torrentio -> StremThru/AIOStreams switching with direct-playback timeout fix (2027-01-01 IST)

### Rationale

Previously measured S90F paired comparisons (`F2`, `F6`, `F7`, `Hanuman Ansh`, `Speed`) showed StremThru beat Torrentio 5/5 on CDN redirect latency (`2481.5 -> 1223.4 ms`, `−1.26 s` median; 1 hop vs 2 hops) and 4/5 on first video byte (`~1.0 s` median), while AIOStreams Nightly routed through StremThru (`1.41–1.89 s`). Restoring Step 5 recovers ~1 s of open latency on Torrentio picks with zero runtime playback overhead, zero extra CPU/RAM, and zero stall risk once playback begins.

### Direct-playback timeout fix

In `fe50aec`, `alt_stream_tick()` timed out whenever `!video_live() && (!P.vc.url.play[0] || !P.vc.stats.ready)` after `3.0 s` armed at `play_stream()`. Without the no-USB cache, direct playback fills Samsung's native ~15 s buffer before `video_live()` becomes true (legitimately taking 5–8 s on 4K remuxes), and TrueHD/DTS/DV7 titles defer `load_native()` up to 4 s while probing tracks — so the old 3.0 s timer would have falsely cancelled working StremThru/AIOStreams links.

- **`src/core/video.h`, `src/platform/tizen/video_tizen.c`:** Added `video_resolving()` exposing `rsActive` under `rsMu` (`1` while `rs_thread` resolves HTTP redirects, cleared to `0` on completion for `h->gen == rsGen`, on `rs_cancel()`, or if `pthread_create` fails).
- **`src/core/stream_match.{h,c}`:** Added pure `stream_match_alt_timeout(hasCache, cacheReady, resolving, hasMedia, live, converting, elapsedSec)`:
  - Returns `NULL` when `live` is set or `elapsedSec < 0` (not armed yet).
  - USB cache mode (`hasCache == 1`): `3.0 s` timeout (`"timeout"`) until `cacheReady`.
  - Direct playback (`hasCache == 0`): `NULL` while `converting` (HLS conversion manages its own startup timeout); `4.0 s` (`"link_timeout"`) while `resolving == 1`; `12.0 s` (`"prepare_timeout"`) while `!hasMedia`; and `NULL` once `hasMedia == 1` (AVPlay prepared and filling Samsung's native buffer).
- **`src/screens/player.c`:** Arms `P.altLoadAt` only once stream fetching starts (`hasCache` or `!P.dts.deferUntil && !P.dts.conv && (vs != VID_IDLE || resolving)`), keeps immediate one-shot fallback on `cache_error`, `size_mismatch`, or pre-live `player_error` (`!video_audio_unsupported() && !P.live`), and remembers the alternate stream only after `video_live()` + size verification.
- **`src/core/vcstore.{h,c}`, `src/core/vcache.{h,c}`, `src/screens/streams.c`:** Restored non-blocking pure-RAM `vcs_s_has_saved()` / `vcache_has_saved()` (USB-only fast-path returns `0` immediately when no USB drive is attached) and the exact-file Torrentio -> StremThru/AIOStreams switch in `streams.c::play()`.

### Verification

- **Host & cross-compile tests:** Fixed `tests/sources/{run.py,test_sources.c}` to link `stream_match.c` cleanly; expanded `tests/vcache/test_step45.c` with full `stream_match_alt_timeout()` branch coverage and `tests/vcache/test_native_resume.c` with `resolving_state()` (`rs_thread` cancel race + normal redirect handoff). All Windows host suites passed (`phase2`, `phase4`, `sources`, `seekprev`, `tizen_startup`, `test_step45`, `test_step4_prevsrc`, `test_reveal`, `test_native_resume`, `py_compile`), plus strict ARMv7 `-Wall -Wextra -Werror -UNDEBUG` across all 6 modified app files and `cache_driver.c`. Linux `tests/vcache/run.py` cannot execute on Windows (no WSL).
- **Clean release build:** `dist\stremio-origin-tizen-1.2.0.tpk` (`13,945,272 bytes`, pre-signing SHA-256 `7036E56855CCB4060E12A73F302F1B360B2697A3753989B6D5A665FB00C52DE8`, `GLIBC_2.17`, 5 `DT_NEEDED`, 15 exports, zero dev markers, `tools/private-check.py` OK). Held from TV installation per user instruction.

## 28. Restored cold-open quick reveal and `0.15 s` reveal fade (2027-01-01 IST)

### Rationale & scope

Removing the loading screen ~0.5 s sooner once playback is genuinely advancing neither alters buffering nor affects playback stability (Samsung's native ~15 s streaming buffer remains untouched). Restored cleanly on top of `c7891a3`:

- **`src/core/resume_reveal.h`:** Restored `ResumeClock.coldStart` (`ms > 0 && ms < 15000` two-sample advancing motion check for `0:00` opens) and `< 11000` ms forward GOP snap window (`resume_can_reveal()` retains its `< 4 s` drift check via `resume_covered()`).
- **`src/platform/tizen/video_tizen.c`:** Added `is_progressive_vod()` (excluding live streams tracked via `video_set_live()`, `.m3u8`, `.mpd`, `.ism/manifest`, and `timedBase` conversions) to arm `resumeClock.coldStart` on fresh progressive opens and re-arm fast polling once `evBuffering >= 100`. No streaming buffer override is applied.
- **`src/screens/player.c`:** Restored `cold_can_reveal()` (without `v->waiting`) and the `0.15 s` artwork fade-out whenever the loading screen gives way to a film or episode (trailers, live channels, closing, and return-to-loading keep their existing durations).

### Verification

- **Host & cross-compile tests:** Updated `tests/vcache/test_reveal.c` (`coldStart` + `< 11000` GOP tests) and `tests/vcache/test_native_resume.c` (second `80 ms` advancing sample assertions). All Windows host suites (`tizen_startup`, `phase2`, `phase4`, `sources`, `seekprev`, `test_reveal`, `test_step45`, `test_step4_prevsrc`, `test_native_resume`) and strict ARMv7 `-Wall -Wextra -Werror -UNDEBUG` checks passed. Linux `tests/vcache/run.py` cannot execute on Windows (no WSL).
- **Clean release build:** `dist\stremio-origin-tizen-1.2.0.tpk` (`13,947,308 bytes`, pre-signing SHA-256 `0A16BD26ACD2AB7EF8FD41AA8F2AD2F0DDE6EC58528417FA2F194DA913F2B4EF`, `GLIBC_2.17`, 5 `DT_NEEDED`, 15 exports, zero dev markers, `tools/private-check.py` OK). Held from TV installation per user instruction.

## 29. Direct pre-start resume jump & seek-start recovery (2027-01-01 IST)

### Rationale & design

On direct progressive HTTP(S) playback without a USB cache, resuming a movie previously prepared at `0:00`, buffered and rendered a first frame at `0:00`, and only then called `try_resume()` to seek to the saved timestamp (discarding the `0:00` buffer and refilling at the target). Extending `video_load_resume()` to direct progressive VOD avoids that double-buffer and enables quick reveal on resumed opens while keeping 100% direct playback and Samsung's native ~15 s buffer intact:

- **`src/screens/player.c`:** `load_native()` calls `video_load_resume(play_url(), cached_start)` for both USB-cached VOD and direct progressive HTTP(S) movies/episodes (excluding trailers, live, HLS, P2P, DTS/DV7 conversions, quiet/adopt, and relays). `cached_start()` enforces `P.startAt >= 0` ("Watch from the beginning" stays at `0:00`), `wrong_file()`, and USB cache readiness when `P.vc.url.play[0]` is active. `try_resume()` accepts up to `< t + 11` forward GOP snap on 4K remuxes (matching `resume_clock_sample()` and `cold_can_reveal()`) and still falls back to `seek_playback(t)` if the pre-start seek misses.
- **`src/platform/tizen/video_tizen.c`:** Hardened pre-start seek/start sequencing on remote HTTPS streams:
  1. In `Q_SEEK`, if `P.set_play_position()` returns non-zero synchronously, `on_seek` is invoked immediately so `seekPending`/`seeking` never wedge for 10 s.
  2. In `Q_START`, if `P.start()` returns non-zero while the player is still in `PS_READY` with an in-flight pre-start seek (`(c.j & FIRST_START) && !(c.j & RETRY_START) && seekPending`), `startDeferredGen` is latched instead of failing with `VID_ERROR`; `video_pump()` retries `Q_START` once (with `RETRY_START`) as soon as `seeking` clears.

### Verification

- **Host & cross-compile tests:** Added `prestart_seek_recovery()` in `tests/vcache/test_native_resume.c` verifying both synchronous seek refusal and `0xfe6c0022` start-during-seek deferral/recovery. All Windows host suites (`tizen_startup`, `phase2`, `phase4`, `sources`, `seekprev`, `test_reveal`, `test_step45`, `test_step4_prevsrc`, `test_native_resume`) and strict ARMv7 `-Wall -Wextra -Werror -UNDEBUG` checks passed. Linux `tests/vcache/run.py` cannot execute on Windows (no WSL).
- **Clean release build:** `dist\stremio-origin-tizen-1.2.0.tpk` (`13,947,902 bytes`, pre-signing SHA-256 `33717CA3F1930FD8DCDE4887627AB62022904CEA61DD82FD7CD65F32B71BD22D`, `GLIBC_2.17`, 5 `DT_NEEDED`, 15 exports, zero dev markers, `tools/private-check.py` OK). Ready for S90F TV verification.

## 30. Conservative `3000 ms` startup prebuffer + Samsung default (`0`) rebuffer (2027-01-02 IST)

- **`src/platform/tizen/video_tizen.c`, `src/core/video.h`, `src/screens/player.c`, `src/screens/livepeek.c`:** Loaded optional `player_set_streaming_buffering_time()` and called `player_set_streaming_buffering_time(pl, 3000, 0)` in `PS_IDLE` (after `set_uri`, before `prepare_async`) for progressive VOD streams (`is_progressive_vod(u)`). Passing `rebuffer = 0` preserves Samsung's exact stock default (`0`) for all post-start stalls and seeks (preventing 1-second stutter loops) while lowering the initial startup prebuffer from `15000 ms` to `3000 ms`. Live channels (`video_set_next_live()`), `.m3u8`, `.mpd`, `.ism/manifest`, and `video_load_timed()` keep platform defaults; missing symbol or non-zero return is a safe no-op.
- **Verification:** Added `buffering_time_tests()` in `tests/tizen_startup/test_startup.c`. Passed `tests/tizen_startup/run.py`, `tests/sources/run.py`, `test_native_resume.c`, strict ARMv7 `-Wall -Wextra -Werror -UNDEBUG` checks, and clean release build (`dist\release-616a71a.tpk`, `13,947,916 bytes`, SHA-256 `A0AF0427C10E20BA8400F6140021A7BB925EABE6C852A39975E5D84926B5EEE2`, `GLIBC_2.17`, 5 `DT_NEEDED`, 15 exports, zero dev markers, `tools/private-check.py` OK).
- **Live S90F E2E verification & install (`2027-01-02 01:55:20 IST`):** Verified muted, black-screen (`SB_PLAY_NOSAVE=1`, temporary hooks reverted before clean install) across 4 real streams: legacy internal cache folders deleted on first boot; `set_streaming_buffering_time(3000, 0) -> 0` accepted, `stage=remote`, `vcache_int 0.00 MiB`, `usb 0.00 MiB`, and `quick=1` on **4/4** opens; **0 steady stalls and 0 post-pause stalls** across all 4 streams (including 84.7 Mbps *Back to the Future* 4K remux at `106 MB` RAM vs ~220 MB before, 25.4 Mbps 4K DV P8 opening in `5.45 s` with seeks landing in `0.7–1.8 s`, 24.8 Mbps 4K DTS/TrueHD `+7.7 s` GOP snap accepted with 0 double-seek, and Torrentio TB → StremThru Torz switch opening in `3.41 s` with 0 stalls). Clean release `dist\release-616a71a.tpk` installed in place (`installDate: 2027-01-02 01:55:20`, `state: up-to-date`, port `8079` refused, closed cleanly `running=False visible=False`).
- **Closed decisions (do not re-add unless explicitly requested):** Keep removed: 1 s rebuffer override, no-USB 52 MB RAM ring & internal TV flash resume cache, lowered seek-preview buffer thresholds, and USB-only extras (early tail prefetch, 30-day renewal/header fallback, 0.8 s cached seek wait, one-shot fresh-cache retry). Keep existing 200 MB LRU seek-preview cache and `3000 ms / 0` startup prebuffer as-is.

## 31. Smoothness, Subtitle Locking, Browse/Streams O(N) & GLES2 Precision (`f404aa6`..`36b54e4`, 2027-01-02 IST)

- **WI-081 — Accent tint sidecar (`f404aa6`: `src/core/app.{h,c}`, `src/main.c`):** Moved the 200-entry palette tint cache out of `state.json` (`tintMem2`) into a dedicated `<dataDir>/tintmem.json` sidecar with one-time legacy migration (leaving `tintMem2` untouched for safe rollback), O(1) entry-count eviction, a 64-entry `(id, urlHash)` negative miss cache, max 1 settle per frame, idle async flush via `store_write_latest_async()` (10 s idle / 20 s max) + synchronous `accent_tint_flush_now()` on exit, and gating `tint_tick()` off during fullscreen playback (`!player_open() || player_cover() < 0.999f`). Eliminates `cJSON_Duplicate(m, 1)` + 140 KB `state.json` rewrites while scrolling Home.
- **WI-021 — Subtitle & keyframe lock decoupling (`82c060d`: `src/core/mkvsubs.c`, `src/ui/asssubs.c`, `src/screens/player.c`):**
  - Added an independent `vkMu` lock in `MkvSession` protecting `info.vk`/`info.nvk`/`aim` (never nested with `s->mu`) and atomic acquire/release `s->dead` (`is_dead()`, lock-free `mkv_dead()`), eliminating keyframe-query stalls behind subtitle decode/prune.
  - Added single-allocation refcounted `PicRaw` via `decode_payload_ex()` (removing double 4 MiB PGS copies) so `mkv_pic_at()` copies multi-MB picture buffers strictly off `s->mu`.
  - Moved block decompression/parsing off `s->mu` via `make_line_unlocked()` + `commit_line()` across `fetch_group()`, `each_cluster()`, `scan_read()`, and `tap_block()` (re-queuing `status == 1 -> 0` if `mkv_style()` toggles `rawOn` mid-decode).
  - Updated `mkv_events_since()` to snapshot pending raw ASS events under `s->mu` and run `fn()` (`ass_process_chunk()`) strictly off `s->mu`.
  - Added `mkv_retain()`/`mkv_release()` lifecycle ownership in `asssubs.c` so `run()` can safely unlock `A->mu` before MKV queries and `libass` processing without risking a close-time UAF against `mkv_close()`.
  - Fixed `player.c::cache_position()` not to zero `P.vc.ahead` before early return on `video_settling()` and switched to `mkv_cache_offset_try()`.
- **WI-082 + WI-097 + WI-085 — Discover chips, Streams watched pill, O(N) episodes & rows (`4428baf`: `src/core/stremio.{h,c}`, `src/screens/streams.c`, `src/screens/board.c`):**
  - Exposed `sb_meta_ver()` and cached episode watched status in `streams.c::ep_watched_cached()` (keyed on `lib_version()`, `tw_ver()`/`tw_on()`, `sb_meta_ver()`), eliminating 60×/s disk/JSON/zlib/qsort rescans on the Streams sheet.
  - Replaced `ordered_ids()` and **7 × `static char ids[4096][80]`** BSS arrays in `stremio.c` with `ep_order_build()`/`ep_order_free()` (`EpOrder` returning sorted index map `ord[]`, `vptr[]`, and borrowed `id[]` with zero 79-char truncation), turning 6 O(N²) episode functions into O(N), adding `WATCH_MAX` bounds guards, raising `series_mark_all()` from 2,048 to `WATCH_MAX`, and reclaiming **`2,080,984 bytes` (`1.98 MiB`)** of permanent ELF `.bss` RAM.
  - Cached Discover filter groups (`disc_groups()`) and chip labels/widths (`FLC` in `filt_cache_ensure()`), added exponential capacity doubling (`itemlist_reserve()`) and FNV-1a open-addressed `IdSet` O(1) dedup in `disc_merge()`, `on_disc_page1()`, and `on_page()` (reserving upper bound before building `IdSet`), freed drained `DS.part[i]` buffers, and updated `disc_grid(b, appendOnly)` to preserve unchanged full leading grid rows on page appends.
- **WI-067 — GLES2 shader precision & math fixes (`36b54e4`: `src/ui/gl.h`, `src/ui/gfx.c`):** Split `SB_GLSL_VS_PREC` (`highp` on GLES2) and `SB_GLSL_FS_PREC` (`highp` when `GL_FRAGMENT_PRECISION_HIGH`, else `mediump`), renamed VS uniform `uScale` -> `uVScale` so VS and FS share zero uniforms (100% GLSL ES 1.00 link-safe on both Mali-G510 and legacy Mali-400), pre-divided `ds / sr` in `FS_LIQUID` to prevent fp16 overflow on wide pills, and fixed `FS_GLARE` rim scale from `3.0 * uScale` to `3.0 / uScale`.
- **Verification:** Passed strict ARMv7 `-Wall -Wextra -Werror` across all 9 modified `.c` files, all 6 sparse 30 GB MKV seek cases (`tests/mkvsubs/test_seek.c`), targeted `mkvsubs` lock/refcount/style-toggle & 3,001-episode stress tests, all 5 Windows host suites (`tizen_startup`, `phase2`, `phase4`, `sources`, `seekprev`), ELF/BSS comparison (`22,500,188 -> 20,419,204 bytes`, `−1.98 MiB`), and clean release build `dist\release-36b54e4.tpk` (`13,956,692 bytes`, SHA-256 `799C1A647DE56B8058605BA0C547B8834E0D915BD20241928C3E98CED813D220`, `GLIBC_2.17`, 5 `DT_NEEDED`, 15 exports, zero dev markers, `tools/private-check.py` OK).
- **Live S90F E2E verification & install (`2027-01-02 16:25:20 IST`):** Verified via temporary `SB_TPK_NETLOG` + `SB_PLAY_NOSAVE=1` diagnostic build (hooks reverted before clean release install): (1) Mali-G510 GLES2 shaders compiled/linked with 0 errors and crisp visual screenshots across Home, Discover, Streams, Home Studio, Player OSD, and PGS subtitles; (2) `tintmem.json` migrated from legacy `tintMem2` (`fromLegacy=1 count=2`), settled new palette (`count=3`), and flushed asynchronously (`bytes=266`) with `store 0.00 ms` (`720/720` frames `<= 20 ms`, `16.7 ms` avg, `0` slow frames); (3) Discover filter strip ran `252/253` frames `<= 20 ms` (`1.55 ms` avg work, `0` frames `> 16.7 ms`), deep 24-row pagination ran `2.81 ms` avg work (`73 MB` RSS); (4) 180-episode *Seinfeld* S1E1 Streams sheet (122 streams, `Mark as watched` pill visible) ran **`465/465` frames `<= 20 ms`** (`16.7 ms` avg, `1.79 ms` avg work, `8.2 ms` worst, `0` slow frames) with live watch/unwatch toggle verified and restored; (5) 65.9 Mbps 4K DV P8 Blu-ray remux MKV (40 tracks, 16 embedded subtitles) across 4 seeks + live switch to 1920×1080 `S_HDMV/PGS` track `#0` (`first picture 1.2 s`, visually verified) ran `676` frames at `16.7 ms` avg, `0.74 ms` avg work, `tick 0.22/1.9 ms`, `0` frames `> 16.7 ms`, with clean close and untouched Continue Watching. Installed clean release `dist\release-36b54e4.tpk` in place (`installDate: 2027-01-02 16:25:20`, `state: up-to-date`, fresh launch confirmed port `8079` closed, closed cleanly `running=False visible=False`).
