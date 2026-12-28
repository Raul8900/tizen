# Tizen project tasks

Updated 2026-12-28 IST

## In Progress

None (Phase 1 complete; awaiting user go for Phase 2).

## Pending deployment

None for Phase 1 (`510ae174…b7ce92d` installed on S90F at `2026-12-28 22:02:02 IST`). Hold deploying Phase 2 until the user watches a film on Phase 1 to capture the "before" `[io]` baseline.

## Open follow-ups

- [ ] **Phase 2 (awaiting go):** Small per-profile progress sidecar saved every 10 s + `WI-114` `utimensat()` 1 h throttle + `WI-038` early-Back/failed-resume-jump guard (retry jump once) + Samsung `sb_host_life(0)` background save + clear `P.marked` after sustained playback before credits.
- [ ] **Phase 3 (awaiting go):** `0.8 s` flat seek commit wait when target spot is already cached.
- [ ] **Phase 4 (awaiting go):** USB-only rolling video cache (after `WI-011`) + small internal TV resume store (`512 MB` cap, `192 MiB` free floor, one-time `24 MiB` head / `2 MiB` tail / startup blocks + `[-4, +48 MiB]` bookmark snapshot, RAM buffer only in no-USB mode with `curl_easy_pause`, count USB and internal writes separately since `/proc/self/io` combines them, `SPEC.md` R5 update; do not change torrents).
- [ ] **Phase 5 (awaiting go):** 30-day TorBox instant resume (own commit after Phase 4, raising `KEEP_SECONDS` to 30 days, background link renewal with full head/tail/bookmark verification, `SPEC.md` R5 update).
- [ ] **Phase 6 (awaiting go):** Switchable player start buffer test (`player_set_streaming_buffering_time`).
- [ ] Check WI-020 and WI-026 together. In cached mode `tap_wants()` in `mkvsubs.c` still discards unselected tracks before the revision eleven retention logic. Verify memory limits and mid-film subtitle switching.
- [ ] Investigate the playback stalls in `ARCHITECTURE.md` sections 18–19 (WI-021). For the remaining startup time, see the distinct preparation, seek, buffering and reveal intervals in section 21.
- [ ] Review image eviction scans, corner lookup, per-frame Discover chip work and subtitle decoding under lock.

## Done

- [x] **Phase 1: Storage write counter + `3ebb067` fixes, 2026-12-28 (Antigravity).** Added per-film `[io] film writes` telemetry reading Linux `/proc/self/io` `write_bytes` (graceful `n/a` fallback if blocked) alongside mutex-guarded in-app byte counters across `vcstore.c` (`vcs_bytes_written`), `store.c` (`store_bytes_written` split into `state` vs `cache` + `store_proc_write_bytes`), `seekprev.c` (`sp_bytes_written`), and `applog.c` (`applog_bytes_written`, reader thread only), logged 10 s after close (so async `vcache_close()`, `sp_close()`, and final progress writes finish) or immediately on next film start / source switch / app exit (`player.c`, `main.c`). Fixed `3ebb067` follow-ups: `vc_header()`/`vc_retry_after()` in `vcrange.{h,c}` parses `Date:` + `Retry-After:` (delta-seconds and HTTP-date, clamped 1–60 s, 5 s default) on `429`/`5xx`; `vcache.c` pauses ALL prefetch hints globally via `hintBackoffUntil` on `429`/`5xx`, keeps a 3 s per-offset cooldown on other transient hint failures, and preserves `hintLast` with a 1.5 s block when a starved playhead cancels an active hint (without clobbering active cooldowns when `hint < 0`); fixed `test_http.py` assertions and 6-spot `14 MiB` eviction loop and added `Retry-After`, `503` 5 s backoff, starved-playhead 1.5 s block, and `vcs_bytes_written` tests in `test_store.c`/`test_http.py`. Local Windows checks passed (`test_reveal`, `test_vcrange`, `test_native_resume`, `tests/tizen_startup/run.py`, `tests/seekprev/run.py`, `py_compile`, strict ARMv7 `-Werror` on all 10 modified app files + 6 `tests/vcache/` files); note `tests/vcache/run.py` was not run on Windows (Linux-only; user verified `test_http.py` 3/3 on Linux with the 6-spot fix). Installed Phase 1 baseline TPK (`510ae174…b7ce92d`, 13,913,596 bytes) in place on S90F at `2026-12-28 22:02:02 IST`.

- [x] **WI-012 + `test_native_resume.c` fix & flash-wear Step b study, 2026-12-23 (Antigravity).** Fixed `test_native_resume.c:139` for WI-001's 6 ordinary startup polls, added `vcs_hint()` rank-7 eviction protection in `vcstore.{h,c}`/`vcache.c`, fixed `finish_read()` body-rate pairing vs high TorBox TTFB, made speculative hint failures non-fatal to live playback, fixed `hintLast` expiry/cooldown cleanup, and added regression tests in `test_store.c`/`cache_driver.c`/`test_http.py`. Native `test_native_resume.exe`, `test_reveal.exe`, `test_vcrange.exe`, `tests/tizen_startup/run.py`, ARMv7 `-Werror` checks, and release TPK (`410eb5bc…050432`) passed (S90F offline; marked pending). Completed Step b stall-safety simulation & S90F low-memory audit (recommending USB 3.0 cache over a RAM ring for 77.5 Mbps remuxes on 1.9 GB S90F, pending user SPEC approval and USB write check on TV).

- [x] **WI-014 + WI-015, 2026-12-20 (Antigravity).** Optimized TorBox opens, retained resumes, RFC 9111 freshness, and quick reveal to the S90F hardware/network floor: persistent warm `workNet`/`probeNet` handles in `vcache.c`, 1-RTT cold TorBox open with background tail sealing, mathematically gated parallel `Tail || Bookmark` verification (`T_req >= T_tls` or warm `< 45 s`), scaled opening retention (`24 MiB` at `>= 512 MiB` cache) + single-pass CRC32 `verify_copy()` in `vcstore.c`, RFC 9111 `Age:`/`Expires:`/`Date:`/`must-revalidate` handling in `vcrange.c`, widened quick-reveal `dt`/`-10 s` GOP margins + `resumeBoosted` re-arm on `buffering 100%`, and `net.c` hardening (`TCP_NODELAY`, `DNS_CACHE_TIMEOUT=300`, `REDIR_PROTOCOLS`, `net_pipe_timing()`). Native unit tests (`test_reveal`, 15 RFC 9111 `vcrange` groups, `tests/tizen_startup/`, `tests/seekprev/`), strict ARMv7 `-Werror` checks (all 6 app + 6 `tests/vcache/` files), live TorBox CDN benchmarks (`3.12x–4.37x` cold probe speedup, `2.13x–3.06x` stale probe speedup), ELF/15-export/privacy checks passed. Installed combined release (`a25ffdf4…76de5c`) on the S90F at 23:33:51 IST. Details and floor proof in `ARCHITECTURE.md` section 22.

- [x] **WI-001, 2026-12-20 (Codex).** Shortened native startup and added per-stage diagnostic timing. On the S90F the tested 4K resume went from 14 native calls to one between the prepared callback and seek. Three warm repeats per build gave median 30 → 13 ms for that interval and 1,017 → 976 ms from media open to first blend. Verified late audio discovery and the selected track on the TV. Host tests in `tests/tizen_startup/` passed for both the working and isolated sources. Installed the verified production package at 22:41:43 IST. Details in `ARCHITECTURE.md` section 21.

- [x] **WI-060, 2026-12-20 (Codex).** Moved JPEG decode off the UI thread, batched the five previews, prioritized the center, replaced queued work on direction changes and reused textures without copying decoded frames. Added `tests/seekprev/`. Host regression and controlled timing runs passed. On the S90F, 32 nearby steps and 32 longer jumps produced complete rows on cached material. Verified and installed `dist\release-wi060.tpk` at 21:32:09 IST. See `ARCHITECTURE.md` section 20 and `HANDOFF.md`.

- [x] **Context refresh, 2026-12-20 (Codex).** Confirmed local and remote `develop` at `aa11a3a`, 30 commits ahead of upstream `7399ed5`. Both local release files match SHA-256 `7057abee…2312a6`. Recorded the user's TV confirmation separately from the package hashes and later uncommitted edits. See `HANDOFF.md` for the packaging boundary and prior measurements.

- [x] **Revision fifteen, 2026-12-20 (Claude).** Development log server (`devnet.c`, port 8079); the real Playback-error cause fixed from the TV's log and verified on the S90F with injected keys; the verified review bugs fixed (ARCHITECTURE.md section 16). Revision fourteen reverted. Installed as a development build.
- [x] **Phase 1, revision sixteen, 2026-12-20 (Claude).** Address lookup race, converter connections that never ended, audio track count (ARCHITECTURE.md section 17). Converter paths not tested on the TV.
- [x] **Phases 2–4, revision seventeen, 2026-12-20 (Claude).** Addressed stalls, crash safety, logic bugs and the first-seek freeze. The 11 commits are on the fork. See `ARCHITECTURE.md` section 18 for the results and outstanding device coverage.
- [x] **Revision eighteen, 2026-12-20 (Claude).** Prefetched the seek target before commit. The S90F median wait dropped from 3.92 to 2.42 s in the combined uncached runs. Installed `1f30486` at 14:59 IST. The following commit `aa11a3a` removed the focus sweep.
- [x] **Revision fourteen, 2026-12-20 (Claude).** Installed `d14afc72…` at 12:14:47 IST. The resume retry was reverted and replaced in revision fifteen after checking the native player logs.
- [x] **Revision thirteen, 2026-12-20 (Claude).** Isolated converter errors from cache recovery, coalesced seek bursts and disabled the 30 fps cap. Installed `3598a36c…` at 12:06:04 IST.
- [x] **Revision twelve, 2026-12-20 (Claude).** Restarted the no-picture guard on seek and preserved DV on conversion recovery. Installed `1cc1572b…` at 11:20:13 IST.
- [x] **Revision eleven, 2026-12-20 (Claude).** Added retention logic for extra subtitle tracks. Installed `fcc2d899…` at 11:05:54 IST. The outstanding filter is listed above.
- [x] **Revision ten, 2026-12-19 (Claude).** Reduced busy waiting on heavy streams, raised converter and proxy serving threads to normal priority, added CPU telemetry and tried a 30 fps drawing cap. Installed `d4460fc0…` on 2026-12-20 at 10:36:48 IST. The user reported the stutter stopped.
- [x] **Revision nine deployment, 2026-12-19 (Claude).** First attempt found the S90F not ready (`RestartRequired`). After a TV restart, verified DUID and digest `c840b4a7…`, installed in place with the saved Public certificate; the TV reported v1.2.0 installed at 17:40:04 IST. The app stayed closed. On-device playback remains untested.
- [x] **Local Git history, 2026-12-19 (Claude).** Committed revisions 1–9 as 15 commits on `develop` with stacked feature branches; `main` stays at upstream `7399ed5`. Revisions 5–8 were rebuilt from the saved per-revision sources and matched their installed packages byte for byte apart from the build ID. Every commit builds. The branches subsequently went to the fork. See `HANDOFF.md` → Git branches.

- [x] **Revision nine, 2026-12-19.** Reproduced the post-seek spinner and lost cues on a virtual 30.2 GB MKV. Fixed subtitle lookup, retry and clock handling, used media bytes already being played, corrected the side margins and artwork fade, and accelerated cold motion detection. Six seek cases, integrated playback/reader tests, native and sanitizer checks, navigation, transition simulations and TPK verification passed. See section 10 of `ARCHITECTURE.md`.
- [x] **Revision eight viewing feedback, 2026-12-19.** The user reported smooth playback on several streams. Some took 3–5 seconds or longer to open. Exact hardware frame rate and startup phases remain unmeasured.

- [x] **Revision eight deployment, 2026-12-18.** Confirmed the saved S90F and verified package digest. The in-place update completed with the saved Public certificate. The TV reported v1.2.0 installed at 23:50:13 IST. The app stayed closed. On-device playback remains untested.

- [x] **Revision eight, 2026-12-18.** Decoupled storage writes from playback, reduced background competition, added adaptive TorBox range reads and expanded Stats for nerds. The delayed-write benchmark reduced gaps of 100 ms or longer from 30 to zero. At 48 Mbps per connection body throughput rose from 47.59 to 85.61 Mbps. Tested public TorBox transfers separately. Native, media, sanitizer, navigation, ARM and package checks passed. See `ARCHITECTURE.md` section 9 for limitations and results. Device frame rate remains unverified.

- [x] **Wi-Fi deployment, 2026-12-18.** Verified the S90F DUID and revision seven digest, installed in place with the saved Public certificate and confirmed the new install date on the TV. The app stayed closed. Recorded the standing authorization to deploy future verified updates when this TV is reachable.
- [x] **Revision seven, 2026-12-18.** Verified movement and coverage at the resume point, blended artwork directly into the video and added background checks for long TorBox sessions. Median first blend fell from 951 to 118 ms in the instant-decoder simulation. Native worker, cache, media, navigation, sanitizer, ARM and package checks passed. See section 8 of `ARCHITECTURE.md` and the digest in `HANDOFF.md`.

- [x] **Cached resume timing, 2026-12-18.** The user confirmed caching works and reported a 1–2 s delay. Isolated roughly 0.95 s of startup in a 60 Hz mock with instant playback. Verified fresh reads with the test origin blocked and measured required revalidation separately. Confirmed the USB torrent option in upstream 1.1.0. See section 7 of `ARCHITECTURE.md`. No production changes or new deployment.
- [x] **TV update, 2026-12-18.** Verified the revision six digest and S90F device ID. Installed in place using the saved Public certificate. The installer reported success and the TV listed Stremio Origin v1.2.0. The app was left closed.
- [x] **Revision six, 2026-12-16.** Implemented shared progressive caching and persistent Continue Watching for eligible TorBox and direct files. Added the five-choice Video Cache picker (1 GB default) and Clear Cache. Verified the local TPK, eviction, corruption recovery, link renewal, cold and warm playback, and the player controls in local tests. See `tests/vcache/` and sections 5 and 6 of `ARCHITECTURE.md`.

- [x] **Persistent resume feasibility, 2026-12-15.** Traced Home and TorBox link renewal. Tested partial file restart and handoff for four desktop clips. Now implemented in revision six.
- [x] **Progressive video cache feasibility, 2026-12-15.** Reviewed the Android feature at `340619d`. Linked the cache into a scratch Tizen library and checked synthetic byte ranges, limits and eviction. Now implemented in revision six.
- [x] **Revision five, 2026-12-15.** Preload previews around startup and resume, keep upcoming and previous scenes ready, save progress to disk and show the center followed by complete pairs. Built, verified and installed on the S90F. The user closed this topic.
- [x] **Revisions two through four.** Lowered the player controls, fixed focus and button expansion, removed the vignette, startup wait and resume toast, enlarged the filmstrip and enabled previews on the reported 90 GB stream. Revision five supersedes earlier layouts.
- [x] **Original customizations.** Pinned initial stream focus as addons arrive, added `playerNotice` and `playerClock`, and simplified the player title and transport controls.
- [x] **Setup.** Configured the Windows ARMv7 toolchain, TV Developer Mode, saved signing certificate and in-place deployment. Kept the five local project notes outside Git.

## Optional ideas

Only revisit these if requested.

- Extend the S90F measurements to more TorBox sources and cache sizes. Torrent persistence remains separate.
- Open stacked PRs upstream from `Raul8900/tizen` (branches pushed 2026-12-19, see `HANDOFF.md`).
- Port the streams focus fix to the Android phone project.
- Configure personal Trakt or TMDB keys in Settings or through `D:\origin-build\keys.env`.

See `HANDOFF.md` for the installed and pending builds and `ARCHITECTURE.md` for regression cases.
