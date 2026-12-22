# Stremio Origin (Tizen) — Master Optimization & Quality-of-Life Backlog

**Repository:** `Raul8900/tizen` (`develop` branch) (upstream `v1.2.0` `7399ed5` + 30 custom commits through `aa11a3a`, Revisions 1–18)  
**Target Hardware:** Samsung 55" OLED S90F (`QA55S90FAULXL`, Tizen 10.0, `1920×1080` canvas, Samsung remote) while preserving full Tizen 4.0+ ARMv7 softfp compatibility (`GLIBC <= 2.24`, no `PT_TLS`, 7 allowed `DT_NEEDED` libs, 15 `sb_host_*` exports).  
**Audit Methodology:** 10 specialized read-only **Gemini Helium (XHigh)** subagents covering 100% of `src/` (`core/`, `ui/`, `screens/`, `platform/tizen/`, `main.c`), `tests/`, `tools/`, `assets/i18n/`, and external the external Windows Tizen builder (`build_tizen.py`), followed by coordinator deduplication, direct source spot-verification of critical P0 claims, and a full 117-file Zig 0.17.0 ARMv7 `-Wall -Wextra` compiler warning audit.

> [!IMPORTANT]
> **Guardrails Enforced Across Every Work Item**
> - **ABI & Toolchain:** C11, `-target arm-linux-gnueabi.2.24 -mcpu=cortex_a9 -mfloat-abi=softfp`, zero `_Thread_local`/`__thread` (`PT_TLS`), zero new `DT_NEEDED`, zero compiler warnings.
> - **SPEC Compliance:** Strictly preserves `SPEC.md` R1 (Streams top-pinning), R2 (`playerNotice`/`playerClock` + top gradient suppression), R3 (minimal player HUD — no stream chips, no `PAUSED` label, no side vignette, stationary icons), R4 (immediate playback, 5-frame preview strip, silent resume), and R5 (exact 5-choice Video Cache picker `Off / 512 MB / 1 GB / 2 GB / 4 GB`, `Clear Cache` last, no raw URLs/tokens in cache index).
> - **Build Scope Tagging:** the external Windows Tizen builder (`build_tizen.py`) repacks **only** `lib/libstremioorigin.so` & `res/libstremioorigin.so` into the base v1.2.0 `.tpk`. Items marked **`C-only`** ship immediately in ~25–30 s builds; items marked **`C + Assets/Build`** require also updating `repack_tpk()` / `assets/` / `libsbdts.so`.


> [!NOTE]
> **Implementation Status (updated 2026-12-23 on `develop`)**
> - **Completed & pushed on `develop`:**
>   - **WI-060:** Off-UI-thread JPEG decode, batched 5-frame seek preview strip, center-first scheduling, texture pool reuse (`tests/seekprev/`).
>   - **WI-001:** Deferred native Tizen startup metadata/tracks behind first motion, early duration probe, single native call between prepared callback and seek (`tests/tizen_startup/`).
>   - **WI-014 + WI-015:** Persistent warm `NetPipe` handles, 1-RTT cold TorBox open with background tail sealing, mathematically gated parallel `Tail || Bookmark` verification (`warm < 45 s` or `T_req >= T_tls`), 24 MiB opening retention on `>= 512 MiB` caches, single-pass CRC32 `verify_copy()`, RFC 9111 `Age:`/`Expires:`/`Date:`/`must-revalidate` freshness, widened quick-reveal margins + `resumeBoosted`, and `net.c` hardening (`tests/vcache/`).
> - **New Follow-up Identified (eMMC Flash Wear):** Rolling `video-cache-v1` writes every streamed byte (~30–60 GB per 4K remux) to soldered internal TV eMMC regardless of the `512 MB`–`4 GB` retention cap. Heavy daily 4K remux viewing can wear internal TV flash significantly; recommended next mitigation is a **Hybrid RAM-Ring (128–256 MiB rolling buffer in RAM) + On-Exit Bookmark Snapshot (~48 MiB written once per session for instant Continue Watching)** or an external USB cache target.

---

## 1. Executive Dashboard & Known-Lead Resolution

### Backlog Summary — 133 Deduplicated Work Items across 11 Domains

| Priority | Count | What Lives Here |
| :--- | ---: | :--- |
| **P0 — Critical / High-Impact** | **29** | Live crash/UAF/data-race/OOM/data-loss bugs, Rev 11 silent bypass (`tap_wants`), confirmed 160–270 ms player freeze & 31–93 ms Home spike root causes, 4.6 s startup IPC waterfall, 60×/s Streams stall, 15 s converter close freeze, `prev/` cache wipe under 1 GB `vcache` |
| **P1 — High Impact** | **67** | Major latency/FPS/memory/I/O wins, `vcstore`/`vcache`/`NetPipe` Rev 8 & 18 fixes, Samsung S90F `best.c` HDR10+/DV P5/AV1 fixes, GLES2/text/img/resample ARMv7 optimizations, high-value QoL (`K_INFO`, CW switch source, cache usage, `tvCaps2` reset, OLED safety), monotonic condvars, `build_tizen.py` warning/speed fixes |
| **P2 — Medium Impact** | **31** | Targeted performance/RAM/flash cleanups, parser/subsync/Live TV/Search/OSK/Player QoL polish, `libsbdts.so` improvements, header/state/devnet hygiene |
| **P3 — Nice-to-Have / Polish** | **6** | Subtle OLED browse pixel-shift, minor diagnostics, dead-code removal, welcome guide parity, doc reconciliation |

*Breakdown by Scope:* **127 `C-only`** · **5 `C + Assets/Build`** (WI-037 optional fonts, WI-057 `libsbdts.so`, WI-124 i18n, WI-125 optional guide assets, WI-129 `build_tizen.py`) · **1 `Docs`** (WI-133).  
*Breakdown by Category:* **42 `Reliability/Concurrency`** · **34 `Performance`** · **19 `Latency`** · **18 `QoL / UX`** · **11 `Memory/I/O`** · **5 `Code Hygiene`** · **4 `DevEx/Testing`**.  
*Breakdown by Effort:* **70 `S` (<2 h)** · **59 `M` (2–8 h)** · **4 `L` (1–2 d)** · **0 `XL`**.

### Resolution of Every Previously Open Lead (`TASKS.md` & `ARCHITECTURE.md`)

| Previously Open Lead | Verified Root Cause(s) Found by Helium Swarm | Work Item(s) |
| :--- | :--- | :--- |
| **ARCHITECTURE.md §19:** 160–270 ms player tick freezes with no seek (`cache_position` suspected) | **Confirmed & worse:** `player.c:2440-2458` takes up to **65 blocking `mkv->mu` locks in 1 tick** (1 `mkv_cache_offset` + up to 64 `mkv_cache_time` calls) + `cache_recover` takes blocking `vcache::mu` every frame, while `mkvsubs.c` holds `s->mu` across zlib inflate, 4 MiB PGS copies, O(N) scans, `memmove`s, and nested `ass_process_chunk()`. | **WI-021, WI-017** |
| **ARCHITECTURE.md §12 (Rev 11):** Slow mid-film PGS picks under cache | **P0 Rev 11 regression found:** `mkvsubs.c:1225` `tap_wants()` STILL checks `s->cached ? s->sel == num : ts_of(...)`, silently dropping all unselected tracks before `tap_block()` ever runs! Plus `CueCtx.p[8]` drops tracks 9+, and `fetch_cluster()` re-parses blocks up to 96× and discards other tracks. | **WI-020, WI-024, WI-026, WI-030** |
| **ARCHITECTURE.md §18:** Home 31–93 ms frame spikes | **Root cause found:** `app.c:229-231` `tint_settle()` deep-clones the entire 200-entry `tintMem2` cJSON object on the UI thread, triggering synchronous main-thread `cJSON_PrintUnformatted(R.j)` of `state.json` 1.5 s later in `store_pump()`. | **WI-081, WI-114** |
| **ARCHITECTURE.md §18:** 4.6–4.75 s OK-to-first-picture even from cached resume | **Traced end-to-end:** `video_tizen.c` serially runs `Q_READY` (redundant `place_on` + potentially multi-second `set_volume`) + `Q_INFO` (up to 18 synchronous audio-track IPC calls) *before* `Q_SEEK`/`Q_START`; `resume_reveal.h` `dt < 0.25` fails after poll 22 or any 150 ms IPC; `vcrange.c` forces revalidation on `Age:`/`Expires:`/`must-revalidate`; TorBox cold probes run 3× sequentially. | **WI-001, WI-011, WI-013, WI-014, WI-015** |
| **ARCHITECTURE.md §13:** Sticky pre-rev12 `dv81Hls = 0` / `hlsHevcOk = 0` | **Confirmed + extra bugs:** No migration or Settings reset exists; `dts_conv_tick()` misses `"DV"`, can wrongly learn `dv5Hls = 0` on `"none"` at 3 s, and `dtsRetried[600]` truncates long URLs. | **WI-042, WI-118** |
| **TASKS.md:** "image eviction scan" | **Confirmed + races:** `img_release_unused()` runs up to 16 full walks over 1,024 buckets + never-freed zombie `Img` nodes + 1 Hz hashing storm in `img_frame()`. | **WI-068, WI-069** |
| **TASKS.md:** "corner lookup" | **Confirmed:** `gfx.c:284-316` `corner_get()` does O(256) linear scan + rasterizes full `N×N` squares despite diagonal symmetry. | **WI-071** |
| **TASKS.md:** "Discover chips per frame" | **Confirmed & worse:** `board.c:1420-1451` `filt_draw()` rebuilds `dgrp[]` and walks all addons/catalogs/genres **twice per frame** + `text_width()` every frame. | **WI-082** |
| **TASKS.md:** "subtitle decode under lock" | **Confirmed:** `mkvsubs.c` decodes/decompresses/parses/copies under `s->mu`, plus `asssubs.c` nests `A->mu -> s->mu`. | **WI-021** |
| **Empirical Zig 0.17.0 Audit:** Compiler warnings hidden by `build_tizen.py` | **Confirmed:** `build_tizen.py:55-57` swallows all stderr (`pass`). Compiling all 117 C files revealed **1 hidden warning** (`src/core/traktwatch.c:2` `_DEFAULT_SOURCE` redefined) masked on every build. | **WI-129** |

### Top 12 Highest-Leverage "Start Here" Work Items

1. **WI-020 + WI-026 (`P0/P1`, `S`)** — Fix the 1-line Rev 11 bug in `mkvsubs.c:1225` (`tap_wants()`) + add a total PGS byte budget in `prune()` so mid-film PGS switching actually works under Video Cache without OOM risk.
2. **WI-021 (`P0`, `M`)** — Fix the 65×/s blocking `mkv->mu` storm in `player.c:cache_position()` + move `mkvsubs` decode/zlib/copies off `s->mu` (kills 160–270 ms playback freezes).
3. **WI-001 (`P0`, `M`)** — Eliminate serial `Q_READY`/`Q_INFO`/`tracks_read` IPC waterfall before `Q_START` in `video_tizen.c` (direct attack on 4.6 s cached open latency).
4. **WI-038 (`P0`, `S`)** — Guard `player.c:save_progress()` with `P.live` so pressing Back during load never wipes Continue Watching to `0:00`.
5. **WI-002 + WI-051 + WI-052 (`P0`, `S`)** — Fix `video_pause_now()` UAF on backgrounding, `hproxy` 15 s main-thread `conv_unref()` freeze, and `rd_read()` short forward-hop `-1` error.
6. **WI-081 + WI-082 (`P0`, `M`)** — Eliminate `app.c:tint_settle()` deep-clone + `state.json` stall and `board.c:filt_draw()` 2×/frame Discover rebuild (kills 31–93 ms Home spikes).
7. **WI-097 + WI-098 (`P0`, `S–M`)** — Stop 60×/s `lib_is_marked_watched()` + O(N²) episode scan in `streams.c`, and add `sb_streams_cancel()` + smart `best_choose()` early-pick (cuts Auto-Play waits from 10.1 s to ~1–3 s).
8. **WI-058 + WI-059 (`P0`, `M`)** — Fix `seekprev.c:cache_trim()` collapsing thumbnail cache to ~20 MB whenever 1 GB `vcache` fills TV storage, and refcount JPEGs in `cache_save()`.
9. **WI-012 (`P1`, `S`)** — Fix Rev 8/18 `vcache.c` bugs: stop truncating seek-prefetch GETs to 1 MiB, fix TorBox dual-range TTFB skew, and protect `hint` blocks from self-eviction (`rank = 1`).
10. **WI-101 (`P1`, `M`)** — Fix Samsung S90F `best.c` scoring: HDR10+ bonus, DV Profile 5 exclusion (stops green/purple picks), `"hdrip"` false HDR match, `s->size` usage, `AC-3`/`EAC-3` audio fallback fix, AV1 detection.
11. **WI-067 (`P0`, `S`)** — Stop forcing `precision mediump float;` on GLES2 vertex shaders (`gfx.c:120`) and fix `FS_LIQUID` fp16 overflow on wide pills (sharper 1080p OLED UI).
12. **WI-129 (`P1`, `M`)** — Fix `build_tizen.py` warning swallowing, separate `obj-dev`, `-MMD -MF` incremental builds, fast zip repack, and `private-check.py` false positive (accelerates every future wave!).

---

## 2. Recommended Phased Execution Roadmap

| Wave | Theme | Work Items | Goal & Measurable Outcome |
| :--- | :--- | :--- | :--- |
| **Wave 1** | **Critical Bug Fixes, Crash Safety & Rev 11/18 Repairs** | WI-002, WI-003, WI-010, WI-020, WI-022, WI-023, WI-024, WI-025, WI-026, WI-038, WI-039, WI-040, WI-043, WI-051, WI-052, WI-068, WI-083, WI-084, WI-096, WI-110, WI-111, WI-112, WI-113, WI-129 | Zero known UAFs, data races, OOM NULL derefs, progress wipes, cross-profile leaks, or fork-clobbering update prompts; honest compiler warnings restored. |
| **Wave 2** | **Latency & 60 fps Butter (Playback, Startup, Seek, Home, Streams)** | WI-001, WI-004, WI-005, WI-006, WI-011, WI-012, WI-013, WI-014, WI-015, WI-021, WI-029, WI-030, WI-031, WI-032, WI-046, WI-058, WI-059, WI-060, WI-061, WI-067, WI-069, WI-070, WI-071, WI-081, WI-082, WI-085, WI-087, WI-088, WI-097, WI-098, WI-099, WI-100, WI-114, WI-115, WI-116 | Eliminate 160–270 ms player tick freezes & 31–93 ms Home spikes; slash cached/cold open, seek-prefetch, Auto-Play, and mid-film PGS switch latency; fix `prev/` vs `vcache` storage clash. |
| **Wave 3** | **Samsung S90F OLED Quality of Life & Remote Mastery** | WI-007, WI-041, WI-042, WI-044, WI-049, WI-050, WI-066, WI-079, WI-091, WI-092, WI-093, WI-101, WI-102, WI-106, WI-107, WI-117, WI-118, WI-123 | Native `K_INFO`, `CH+/-` chapter & row paging, CW Switch Source, HDR10+/DV P5 smart auto-pick, Video Cache usage & `tvCaps2` reset in Settings, OLED pause/saver safety, full OSK URL symbols, Discover/Library loading states. |
| **Wave 4** | **Deep ARMv7 Softfp, GPU, RAM, Teardown & Flash Longevity** | WI-008, WI-009, WI-016, WI-017, WI-018, WI-027, WI-028, WI-033, WI-034, WI-035, WI-036, WI-045, WI-047, WI-048, WI-053, WI-054, WI-055, WI-056, WI-062, WI-063, WI-064, WI-065, WI-072, WI-073, WI-074, WI-075, WI-076, WI-077, WI-078, WI-086, WI-089, WI-090, WI-094, WI-103, WI-104, WI-105, WI-108, WI-109, WI-119, WI-120, WI-121, WI-122, WI-126, WI-127, WI-128 | Reclaim tens of MiB RAM/VRAM & ~250+ MiB 32-bit VA; eliminate ARMv7 softfp division/shaping/TLS/eMMC churn; monotonic condvars across all 9 sites; complete shutdown/background/profile teardown hygiene. |
| **Wave 5** | **DevEx, Automated Regression Suite, Polish & Asset/Converter Builds** | WI-019, WI-037, WI-057, WI-080, WI-095, WI-124, WI-125, WI-130, WI-131, WI-132, WI-133 | Windows Zig smoke runner + Rev 11–18 automated tests, working Tizen profiler stacks, optional `libsbdts.so` + i18n/fallback-font repack, dead-code & doc reconciliation. |

---

## 3. Master Work-Item Catalog (By Domain)

---

### Section A — Tizen Platform, Native Player Bridge & Frame Pacing
*Files: `src/platform/tizen/{video_tizen.c,host_bridge.c,host_bridge.h,plat_tizen.c,mem_tizen.c,elfload.c}`, `src/core/pace.{c,h}`, `src/main.c`*

#### WI-001 — Eliminate serial player-service IPC waterfall (`Q_READY`/`Q_INFO`/`tracks_read`) before `Q_START`
- **Priority:** `P0` · **Category:** `Latency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [video_tizen.c](src/platform/tizen/video_tizen.c#L64), [video_tizen.c](src/platform/tizen/video_tizen.c#L172-L177), [video_tizen.c](src/platform/tizen/video_tizen.c#L191), [video_tizen.c](src/platform/tizen/video_tizen.c#L227-L230), [video_tizen.c](src/platform/tizen/video_tizen.c#L296-L298), [video_tizen.c](src/platform/tizen/video_tizen.c#L398), [video_tizen.c](src/platform/tizen/video_tizen.c#L407-L429) (`start_player`, `q_run`, `tracks_read`, `video_pump`)
- **Verified Evidence:** On `evPrepared` (`407-410`), `video_pump()` queues `Q_READY` (redundant `place_on(h)` + `set_volume(vol, vol)` even at 100%, where line 64 warns Samsung's `set_volume` can block 1.35–4.9 s!) and full `Q_INFO` (`get_duration`, `get_video_size`, `get_codec_info`, plus `tracks_read` doing up to **18 synchronous IPC calls** across 16 audio tracks), then waits an extra frame for `infoWait` (`411-429`) before finally queuing `Q_SEEK` and `Q_START`. Also lines `398` and `421` still truncate `(int)(t * 1000)` instead of rounding `(int)(t * 1000 + 0.5)` (landing 1 ms early can snap AVPlay to the previous uncached keyframe!), and non-managed loads (`managed == 0`) wait 250 ms for the first position poll instead of 40–50 ms.
- **Proposed Change:** Skip `Q_READY`'s duplicate `place_on(h)` when fullscreen uncropped (`!cropOn && !cropFull && full`), and defer `set_volume` until after `Q_START` when `vol == 100` (keep pre-start mute only when `vol < 100`/`startSilent`; verify fresh `player_h` volume defaults to 1.0 on S90F). Split `Q_INFO` so only `Q_DUR` (`get_duration`) runs ahead of `Q_SEEK`/`Q_START` (skipping `Q_DUR` entirely when `!initialPosition` or `pendingSeekMs > 0` is already known), running size/codec/`tracks_read` *after* `Q_START`. Round `pendingSeekMs = (int)(t * 1000 + 0.5)` at lines `398` and `421`, and enable a short 4–6 poll burst at 50 ms on ordinary cold opens.
- **Impact & Verification:** Removes ~18–22 synchronous IPC calls + potential multi-second `set_volume` stall + 1 frame RTT from OK-to-first-picture. Add phase timing logs (`prep_ms`, `dur_ms`, `seek_ms`, `start_ms`, `first_move_ms`, source kind `cache`/`conv`/`p2p`/`remote`) and measure on S90F (`bench.sh`).

#### WI-002 — Fix `video_pause_now()` cross-thread UAF and torn 64-bit `double ctlAt`
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [video_tizen.c](src/platform/tizen/video_tizen.c#L41-L48), [video_tizen.c](src/platform/tizen/video_tizen.c#L234), [video_tizen.c](src/platform/tizen/video_tizen.c#L477); [host_bridge.c](src/platform/tizen/host_bridge.c#L347-L351), [host_bridge.c](src/platform/tizen/host_bridge.c#L375) (`video_pause_now`, `drop`, `sb_host_life`, `sb_host_playing`)
- **Verified Evidence:** `sb_host_life(0)` calls `video_pause_now()` directly from the .NET host thread, which reads/writes non-atomic `pl`, `prepared`, `st`, `wantPause`, and 64-bit `double ctlAt` (non-atomic on 32-bit ARMv7) with zero locking. If the main thread runs `drop()` (`234`) concurrently, `video_pause_now()` can enqueue `Q_PAUSE` *after* `Q_DROP`, calling `P.pause(freed_h)` on the worker thread. `sb_host_playing()` (`host_bridge.c:375`) also reads `st` unlocked.
- **Proposed Change:** Track `livePl` and `livePrepared` under `qmu`: clear `livePl = NULL` inside the same `qmu` lock that enqueues `Q_DROP`. Have `video_pause_now()` lock `qmu`, verify `livePl && livePrepared`, enqueue `Q_PAUSE` atomically, and set an atomic `bgPauseFlag` consumed by `video_pump()` to update `st`, `wantPause`, and `ctlAt` strictly on the main thread. Access `st` via 32-bit `__atomic_load_n`/`__atomic_store_n`.
- **Impact & Verification:** Eliminates UAF/SIGSEGV and torn 64-bit writes when backgrounding during close/source switch. Test rapid stream switches interleaved with Home button / `sb_host_life(0)` and under TSan.

#### WI-003 — Purge stale queued commands on `Q_DROP` and never drop `Q_DROP` on full queue
- **Priority:** `P0` · **Category:** `Latency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [video_tizen.c](src/platform/tizen/video_tizen.c#L85-L92), [video_tizen.c](src/platform/tizen/video_tizen.c#L234) (`q_put`, `drop`)
- **Verified Evidence:** `drop()` appends `Q_DROP` at the tail behind dead `Q_INFO`/`Q_TRACKS`/`Q_VOL`/`Q_SEEK`/`Q_START` commands for the closing handle (blocking `deferOn` for the next stream). If `qn >= 64` (`89`), `q_put` silently drops `Q_DROP` while `drop()` nulls `pl`, permanently leaking the TV's single hardware video decoder. Also `q_put:87` sets `qStarted = 1` even if `pthread_create` fails.
- **Proposed Change:** In `q_put` under `qmu`, when `op == Q_DROP`, compact out all queued non-`Q_DROP` ops for the same `h` before inserting `Q_DROP`, and reserve slot 63 exclusively for `Q_DROP`. Only set `qStarted = 1` when `pthread_create` returns `0`.
- **Impact & Verification:** Cuts stream-switch teardown latency and guarantees the single HW decoder is never leaked. Test with rapid source switches while track queries are queued.

#### WI-004 — Fix `video_tizen.c` queue-jumping, event-flag loss, `rateSent`/`place_on` races, and `evBuffering` flip
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [video_tizen.c](src/platform/tizen/video_tizen.c#L73-L91), [video_tizen.c](src/platform/tizen/video_tizen.c#L125-L132), [video_tizen.c](src/platform/tizen/video_tizen.c#L161-L171), [video_tizen.c](src/platform/tizen/video_tizen.c#L214-L222), [video_tizen.c](src/platform/tizen/video_tizen.c#L327-L331), [video_tizen.c](src/platform/tizen/video_tizen.c#L364-L465)
- **Verified Evidence:**
  1. `q_put:90`: `Q_START` scans from index 0 to insert before any `Q_VOL`, jumping ahead of intervening `Q_SEEK`/`Q_PAUSE`/`Q_TRACK` commands.
  2. `evError`/`evPrepared`/`evCompleted`/`evBuffering` (`393, 407, 437, 442, 465`) use non-atomic read-then-clear on plain `volatile int` (callbacks arriving between read and `= 0` are lost).
  3. `q_run:222` mutates non-atomic `rateSent`/`rateWant` from the worker thread; `place_on()` (`161-171`) reads `wx..vH`/`cropOn` without `pmu` while main thread writes them (`366, 375, 377`).
  4. `queue_seek:129-131` leaves `seekPending` stuck nonzero if `q_put` fails; `video_pump:442` flips `VID_LOADING -> VID_PLAYING` on `evBuffering >= 100` while `startWait == 1`; pausing during `timedSeekWant`'s 0.4 s coalesce window (`327-331, 386`) sets `wantPause = 1` without `st = VID_PAUSED`, and `t=%.0f` diverges from `timedFrom = s`.
- **Proposed Change:** Only hoist `Q_START` ahead of trailing `Q_VOL` entries (scan backwards from `qn - 1`); use `__atomic_exchange_n(..., __ATOMIC_ACQ_REL)` for event flags and `__atomic` for `rateWant`/`rateRefused`/`refusedSaid`/`startFailGen` (updating `rateSent` only on main thread); guard `place_on` geometry with `pmu`; clear `seekPending` on `q_put` failure; guard line `442` with `&& !startWait`; send `t=%.3f` (or align `timedFrom`) and sync `st = VID_PAUSED` during `timedSeekWant`.
- **Impact & Verification:** Eliminates lost player callbacks, out-of-order start/seek races, torn crop geometry, and rate/pause glitches. Test rapid seek+pause+speed sequences and TSan on host mock.

#### WI-005 — Fix `rs_thread` cancellation, redirect parsing, loopback check, and loopback/paused polling overhead
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [video_tizen.c](src/platform/tizen/video_tizen.c#L74), [video_tizen.c](src/platform/tizen/video_tizen.c#L183-L203), [video_tizen.c](src/platform/tizen/video_tizen.c#L240-L278), [video_tizen.c](src/platform/tizen/video_tizen.c#L340)
- **Verified Evidence:**
  1. `rs_sink:257` never checks `__atomic_load_n(&rsGen)` against `h->gen`, so cancelled remote opens hang up to 10 s; `rs_hdr:243-253` follows `Location:` on non-3xx responses, misses `\t` and `//host/...` redirects, and `strrchr(h->cur, '/')` matches inside `?query=`; `open_url:272` uses `strstr(u, "://127.0.0.1")` (spoofable by query params).
  2. `q_run:198-203` polls `get_streaming_download_progress` every 250 ms even on `127.0.0.1` loopback streams (`vcache`, `hproxy`, `p2p`), where line 199 warns remote progress queries can block; paused playback also keeps polling 3 IPCs every 250 ms indefinitely.
- **Proposed Change:** Abort `rs_sink` when `rsGen != h->gen`; follow `Location:` only on 3xx with full relative/`//` handling stopping before `?#`; check loopback strictly on scheme+authority prefix. Track `polLocal`, skip `get_streaming_download_progress` on loopback or during seeks (1 Hz on remote), and slow paused non-seeking poll cadence to 750–1000 ms.
- **Impact & Verification:** Cuts steady-state player IPC by 33% on cached/converter/P2P streams (75%+ paused), eliminates zombie 10 s redirect lookups, and fixes malformed redirects. Verify `video_buffered_end()` on remote URLs and `play_fix` on S90F.

#### WI-006 — Fix `main.c` bogus `hzState` detector on `SB_TPK`, replace `pace.c` busy-spin & add smart quiet-playback throttling
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [main.c](src/main.c#L456-L514), [pace.c](src/core/pace.c#L11-L15), [pace.c](src/core/pace.c#L54-L60), [pace.c](src/core/pace.c#L75-L104); [host_bridge.h](src/platform/tizen/host_bridge.h#L44)
- **Verified Evidence:**
  1. `host_bridge.h:44` makes `SDL_GL_SetSwapInterval()` a no-op on Tizen, yet `main.c:487` runs `hzState` on `SB_TPK`, risking locking a 60 Hz S90F down to 48/50 Hz on timer jitter (and retrying 30× every 20 s).
  2. `pace.c:57-58` tight-spins `while (now_ms() < t) {}` for ~1.5–3.5 ms/frame when `feed == 0` (burning 10–21% of a core on browsing & light playback!), and when `feed == 1` (`56`) `SDL_Delay((Uint32)(d + 0.5))` rounds *up*, systematically overshooting 16.67 ms deadlines now that `FEED_HALF == 0`.
  3. Even when video HUD is completely hidden or menus are static, `main.c` renders & swaps 60 full 1080p frames/sec (240 `eglMakeCurrent`/s + 120 condvar ping-pongs/s).
- **Proposed Change:** Guard `hzState` with `#if !defined(SB_MAC) && !defined(SB_TPK)`. Replace `sleep_until()` on Linux with `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL)` (zero spin when `feed == 1` or idle; ≤0.25 ms tail spin only during active UI animations; fix `pace_report:104` to log `eff()`). Split `pace_feed()` so controls/trays/scrubs stay buttery **60 fps** (fixing Rev 10's 30 fps control stutter!), while quiet fullscreen video with hidden HUD drops to 15–20 fps (and auto-enables 30 fps fallback on 1-core older TVs). Separately test `sb_host_frame() == 0` zero-swap idle on HostD.
- **Impact & Verification:** Reclaims 10–20% CPU + GPU/SoC heat during 2-hour movies and menus while keeping 60 fps controls and preventing 48/50 Hz mis-lock. Measure `[feed]` CPU % and `/stats` `p50`/`p95` on S90F.

#### WI-007 — Map Samsung TV `K_INFO` (Stats for nerds) & media/color key aliases in `host_bridge.c` / `plat_tizen.c`
- **Priority:** `P1` · **Category:** `QoL / UX` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [host_bridge.c](src/platform/tizen/host_bridge.c#L303-L332), [plat_tizen.c](src/platform/tizen/plat_tizen.c#L96-L121), [keys.h](src/core/keys.h#L12)
- **Verified Evidence:** `keys.h:12` defines `K_INFO` and `ARCHITECTURE.md:227` instructs toggling Stats for nerds with `Info`, yet **neither** `host_bridge.c:KEYS[]` nor `plat_tizen.c:plat_map_key()` maps `"Info"`/`"XF86Info"` (or `"ColorF0Red"`–`"ColorF3Blue"`, `"MediaTrackNext"`/`"MediaTrackPrevious"`, `"XF86AudioNext"`/`"Prev"`).
- **Proposed Change:** Map `SDLK_F6` (or `SDLK_HELP`) → `K_INFO` in `plat_tizen.c`, and add `"Info"`, `"XF86Info"`, `"ColorF0Red"`–`"ColorF3Blue"`, and `"MediaTrackNext"`/`"MediaTrackPrevious"` to `host_bridge.c:KEYS[]` (confirming forwarded key names via `[keys] not used:` in TV logs). Also track held keys in `sb_host_key` to populate `e.key.repeat` accurately.
- **Impact & Verification:** Enables one-press Stats for nerds and wider Samsung remote compatibility across Tizen 4.0–10.0. Verify via `/key?k=Info` and physical remote.

#### WI-008 — Fix `elfload.c` thread safety, double-load race, `fail:` leaks & ELF bounds checks (Tizen 4.0–5.5)
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [elfload.c](src/platform/tizen/elfload.c#L44-L70), [elfload.c](src/platform/tizen/elfload.c#L86-L117), [elfload.c](src/platform/tizen/elfload.c#L171-L202)
- **Verified Evidence:** `mods` is walked lock-free in `my_tls_get_addr`/`my_iterate`/`my_find_exidx`/`resolve_sym`/`ours` without acquire/release atomics while `load()` mutates it (`171`); `tpk_dlopen()` drops `mu` before `setup()`/`load()`, permitting concurrent `p2p.c` + `hproxy.c` calls to double-load and double-run `.init_array`; `lastErr` is a shared global buffer; `fail:` leaks `tlsInit`/`tlsKey` and misses 4 NULL checks + ELF file-size bounds validation.
- **Proposed Change:** Use `__atomic_load_n(..., __ATOMIC_ACQUIRE)` / `__atomic_store_n(..., __ATOMIC_RELEASE)` on `mods`, `pthread_once` for `setup()`, a dedicated `loadMu` around `load(path)` (never taken inside unwinders), `pthread_key_t` for per-thread `lastErr` (no `PT_TLS`), and full bounds/NULL checks + cleanup in `fail:`.
- **Impact & Verification:** Makes Tizen 4.0–5.5 fallback loading of `libsbengine.so` and `libsbdts.so` race- and leak-free. Verify `tizen-libcheck.py` (no `PT_TLS`).

#### WI-009 — Remove release `stat()` polling (`sb_hang_now`), 120×/s `getenv()`, uncached `/proc/meminfo`, 2 s LMK lag & `waitMs` overflow
- **Priority:** `P2` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [main.c](src/main.c#L239-L257), [main.c](src/main.c#L419), [main.c](src/main.c#L470-L472), [main.c](src/main.c#L544-L552); [plat_tizen.c](src/platform/tizen/plat_tizen.c#L31-L59), [plat_tizen.c](src/platform/tizen/plat_tizen.c#L127-L137); [mem_tizen.c](src/platform/tizen/mem_tizen.c#L17-L28); [host_bridge.c](src/platform/tizen/host_bridge.c#L259), [host_bridge.c](src/platform/tizen/host_bridge.c#L290-L293), [host_bridge.c](src/platform/tizen/host_bridge.c#L356-L373)
- **Verified Evidence:**
  - `main.c:549-552` runs 4 `stat()`s/s including `sb_hang_now` (`SDL_Delay(20000)`!) in **release** builds; lines `470, 472` call `getenv("SB_FONTCARD")` and `getenv("SB_STATS")` 60×/s; `sbh_low_take()` is only checked every 2 s (`246`); `plat_mem_total_mb()` re-parses `/proc/meminfo` every 2 s (and `seekprev.c` calls it repeatedly); `main.c:544,546` calls `plat_mem_free_mb()` twice; `mem_tizen.c:23` reads the whole `/proc/self/status` without breaking early; `gfx_pool_clear()` runs every 2 s unconditionally during films.
  - `host_bridge.c:291` `long ns = tv.tv_usec * 1000L + (long)B.waitMs * 1000000L;` overflows 32-bit `long` if `waitMs >= 2147`; `B.waitMs` written unlocked at `259`; `clipOpen`/`clipSinceMs` (`356-357`) lack release/acquire ordering; `sbh_tv_model()` (`365`) and `plat_tizen.c:38` leak one-shot `dlopen` handles; `power_watch()` (`plat_tizen.c:53-58`) calls `crashrep_power` even when unchanged.
- **Proposed Change:** Gate lines `549-552` under `#ifdef SB_TPK_NETLOG`, cache `SB_FONTCARD`/`SB_STATS`, check `sbh_low_take()` every frame, cache `MemTotal` in `plat_mem_total_mb()`, break early in `mem_tizen.c`, only clear `gfx_pool` on transition/non-empty, increase `app_behind()` wait to 250–500 ms, use `long long` in `host_bridge.c:291`, add acquire/release on `clipOpen`, deduplicate `power_watch()`, and `dlclose` one-shot handles.
- **Impact & Verification:** Removes release-build `sb_hang_now` hazard, cuts 120 `getenv()`/s + redundant procfs syscalls, and drops LMK reaction time from 2 s to ≤16.7 ms.

---

### Section B — Progressive Video Cache, Disk Block Store & NetPipe HTTP Streaming
*Files: `src/core/{vcache.c,vcache.h,vcstore.c,vcstore.h,vcrange.c,vcrange.h,net.c,net.h,resume_reveal.h}`*

#### WI-010 — Guard unchecked heap allocations, integer overflow & unbounded buffering in `net.c` (plus core OOM guards)
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [net.c](src/core/net.c#L94-L99), [net.c](src/core/net.c#L232), [net.c](src/core/net.c#L301-L323), [net.c](src/core/net.c#L355), [net.c](src/core/net.c#L568-L577); [hproxy.c](src/core/hproxy.c#L309-L315); [store.c](src/core/store.c#L68); [stremio.c](src/core/stremio.c#L1040-L1094) (`on_data`, `range_once`, `net_range_new`, `net_file`, `net_send`, `tfind`)
- **Verified Evidence:**
  - `net.c:97`: `r->cap = (r->len + add + 1) * 2; r->body = realloc(r->body, r->cap);` has no overflow check, no max-size cap, and no NULL check before `memcpy` (`98`), leaking `r->body` and segfaulting on OOM.
  - `net.c:577`: `range_once()` calls `malloc(len)` unchecked before `range_data()` (`568`) writes up to 6–8 MiB video reads. `net_range_new()` (`572`), `net_file()` (`232`), `net_get_first()` (`301`), `enqueue_x()` (`304`), `net_send()` (`322-323`), `net_json_free()` (`355`), `hproxy.c:309`, `store.c:68` (`tfind` `malloc` before `memset`), and `stremio.c:1040,1047,1094` also dereference unchecked allocations.
- **Proposed Change:** Cap `on_data()` at `MAX_NET_BODY = 32 MiB`, check addition/doubling overflow, assign `realloc` to a temp pointer, and return `0` on failure. Check every allocation above (returning `NR_NET` / `0` / HTTP 503 / falling back to linear lookup in `store.c:tfind` or synchronous `cJSON_Delete` in `net_json_free`).
- **Impact & Verification:** Eliminates deterministic segfaults under TV memory pressure or oversized responses. Verify with fault-injected `malloc`/`realloc` and a >32 MiB mock HTTP body.

#### WI-011 — Release `vcstore.c` `io` lock during disk I/O & CRC32, copy-through in `verify()`, cache open fds & stop dropping blocks on `EMFILE`
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [vcstore.c](src/core/vcstore.c#L180-L192), [vcstore.c](src/core/vcstore.c#L423-L424), [vcstore.c](src/core/vcstore.c#L442-L471) (`drop`, `vcs_put`, `verify`, `vcs_read`)
- **Verified Evidence:**
  1. `vcs_read()` holds global `io` across `open()`, full 2 MiB `verify()` CRC32 (64 × 32 KiB reads on ARMv7 softfp with no HW CRC32), `lseek()`, `read_all()`, and `close()` — then `verify()` discards all 2 MiB and `vcs_read()` re-reads the requested slice! All other readers, `vcs_gap`, `vcs_focus`, `vcs_mark`, `vcs_window`, and `vcs_put` index insertion stall behind it.
  2. Every `SEND_SIZE` (128 KiB) chunk executes a full `open()` + `lseek()` + `read()` + `close()` (**16 open/close pairs per 2 MiB block**, ~96/s at 96 Mbps).
  3. `else drop(k)` (`465`) unlinks a valid cached block on *any* error (even transient `EMFILE`/`ENOMEM`/`EINTR`), and if `unlink` fails sets `D.blocked = 1`, disabling the cache for the session.
  4. `vcs_put()` (`423-424`) computes `checksum()` *after* `write_file()` + `lstat()` evicts the 2 MiB buffer from Cortex-A9 L1/L2 cache.
- **Proposed Change:** Add per-slot `uint16_t pin[MAX_BLOCKS]` + deferred `evict[]` under `io` so `vcs_read()` unlocks `io` across `open`/`verify`/`pread`/`close`. Copy overlapping `[skip, skip + take)` bytes directly into `p` inside `verify()` (using 128 KiB chunks). Add a tiny 4-slot session fd LRU using `pread()`. Only `drop(k)` on `ENOENT`/CRC failure/corrupt EOF — never on `EMFILE`/`ENOMEM`/`EINTR`/`EAGAIN`. Compute `checksum()` *before* `write_file()`.
- **Impact & Verification:** Halves cold restored-block read latency, cuts `open`/`close` syscalls by ~94%, removes cross-reader stalls, and stops transient `EMFILE` from wiping the cache. Benchmark via `tests/vcache/run.py --benchmark` + `EMFILE` fault test.

#### WI-012 — Fix Rev 8/18 `vcache.c` bugs: 1 MiB seek-prefetch truncation, TorBox TTFB skew, speculative hint failure & `victim()` self-eviction
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [vcache.c](src/core/vcache.c#L190-L196), [vcache.c](src/core/vcache.c#L403-L458), [vcache.c](src/core/vcache.c#L710), [vcache.c](src/core/vcache.c#L756-L773), [vcache.c](src/core/vcache.c#L890-L927), [vcache.c](src/core/vcache.c#L1282-L1297); [vcstore.c](src/core/vcstore.c#L201-L230) (`snapshot`, `plan_read`, `finish_read`, `produce`, `read_at`, `vcache_prefetch`, `victim`)
- **Verified Evidence:**
  1. `plan_read()` (`408-411`) runs during `hinted == 1`: when `!a->solo`, it truncates the critical first seek-prefetch GET from 48 MiB down to **`RATE_SAMPLE` (1 MiB)**, injecting an extra round-trip during a seek!
  2. `finish_read()` compares TTFB-excluded solo rate (`441`) against TTFB-included paired rate (`436-438`), falsely tripping the 60 s backoff (`442`) on high-TTFB (0.3–1.9 s) TorBox edges even when dual-range doubles body throughput; `produce()` also spawns `read_ahead` (`756`) *before* resetting `sampleAt` (`758`).
  3. On a speculative `hinted` transfer (`768`), transient HTTP errors call `fail_locked()`, killing the whole cache session even if the user cancels the scrub.
  4. `snapshot()` (`194`) passes `s->cursor` (old playhead), never `s->hint`, into `vcs_focus()`, so `victim()` (`vcstore.c:217-222`) assigns newly prefetched hint blocks **`rank = 1`** — evicting them *before* cold read-ahead on a full cache (self-eviction loop!).
  5. `s->hintLast` (`1289`) isn't cleared when a hint expires or yields on miss, silently dropping a repeat scrub back to the same cluster.
- **Proposed Change:** Skip `!a->solo` 1 MiB truncation when `hinted == 1`; compare paired vs solo body throughput fairly; reset `sampleAt` before `plan_read()`; on non-`VC_CHANGED` hint failures drop `s->hint = -1` instead of calling `fail_locked()`; pass `hinting(s) ? s->hint : s->cursor` (or dedicated `vcs_hint` range ranked `7` in `victim()`) from `snapshot()`; clear `s->hintLast = -1` on hint expiry/miss-drop.
- **Impact & Verification:** Restores real dual-range throughput on slow-TTFB TorBox edges, removes the extra 1 MiB seek-prefetch RTT, and stops hint self-eviction loops on full 512 MB/1 GB caches. Verify with `tests/vcache/` (600 ms TTFB + full 512 MiB store + 503 hint offset).

#### WI-013 — Switch `NetPipe` to `curl_multi` + wakeup pipe for instant aborts & reuse warm TLS handles across `work()`/`recheck_file()`
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `L` · **Scope:** `C-only`
- **Location:** [net.c](src/core/net.c#L40-L44), [net.c](src/core/net.c#L186), [net.c](src/core/net.c#L462-L548); [vcache.c](src/core/vcache.c#L618-L626), [vcache.c](src/core/vcache.c#L677), [vcache.c](src/core/vcache.c#L798), [vcache.c](src/core/vcache.c#L1134-L1160)
- **Verified Evidence:**
  - `net_pipe_run()` blocks in `curl_easy_perform()`, so cancellations (`s->change++`, `vcache_prefetch(-1)`, `assist.cancel`, `vcache_close()`) wait ~1 s for libcurl's `CURLOPT_XFERINFOFUNCTION` poll (documented in `ARCHITECTURE.md §19`).
  - On `sbh_newer()` TVs (S90F / Tizen 10), `share_start()` (`net.c:41`) disables `CURL_LOCK_DATA_SSL_SESSION`, so `recheck_file()` and `produce()` creating/destroying fresh `NetPipe` handles pay a full ~0.5–1.0 s TCP+TLS handshake on every episode switch, reopen, and 240 s identity refresh. `net_pipe_new()` also omits `CURLOPT_DNS_CACHE_TIMEOUT = 300L` (default 60 s expires before 240 s recheck).
- **Proposed Change:** Add optional `dlsym`'d `CURLM *` + `pipe()` wakeup fd (or `curl_multi_wakeup()`) + `net_pipe_cancel()` to `NetPipe` (falling back to `curl_easy_perform()` if symbols are missing on older TVs). Set `CURLOPT_DNS_CACHE_TIMEOUT = 300L` in `net_pipe_new()`. Keep one warm `NetPipe` on `Session` for `recheck_file()` and one in `work()` reused across `produce()` calls (zero cookies; `MAXCONNECTS = 4`; still validates every open fresh).
- **Impact & Verification:** Shrinks seek-pivot/cancel latency from ~1 s to milliseconds, speeds up `vcache_close()`, and saves ~0.5–1.0 s TLS handshakes on S90F. Verify via `seekbench.sh` and Tizen 4.0 fallback check.

#### WI-014 — Parallelize TorBox `prepare()` identity probes & attach `shareH`/`TCP_NODELAY`/`DNS_CACHE_TIMEOUT` to `NetRange` & sync helpers
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [vcache.c](src/core/vcache.c#L489-L599); [net.c](src/core/net.c#L418-L457), [net.c](src/core/net.c#L572-L633) (`check_bookmark`, `identify`, `prepare`, `net_range_new`, `net_stream_sync`, `net_pipe_sync_ct`, `range_once`, `net_range_multi`)
- **Verified Evidence:** Cold/stale TorBox opens (`fast == 0`) run **3 sequential 64 KiB GETs** (head → tail → bookmark) on one `NetPipe` = **0.9–5.7 s** at measured 0.3–1.9 s TTFB. Meanwhile `net_range_new()`, `net_stream_sync()`, and `net_pipe_sync_ct()` omit `CURLOPT_SHARE` (`shareH`), `CURLOPT_TCP_NODELAY`, `CURLOPT_DNS_CACHE_TIMEOUT`, and `CURLOPT_REDIR_PROTOCOLS`; `net_range_multi()` (`629`) pins `url` instead of `h->eff` when `direct`; and `range_once()`/`net_range_multi()` leave dangling stack pointers in curl callbacks after return.
- **Proposed Change:** After head confirms `s->direct` + `size`, run tail + bookmark probes concurrently on `lane[0]`/`lane[1]` (still ≤4 total origin connections and waiting for all checks before serving misses). Attach `shareH`, `TCP_NODELAY`, `DNS_CACHE_TIMEOUT = 300L`, and `REDIR_PROTOCOLS = HTTP|HTTPS` to `net_range_new()`, `net_stream_sync()`, and `net_pipe_sync_ct()` (also speeding up `video_tizen.c:rs_thread`!). Fix `ts_pin()` arg and clear curl callbacks after `perform()`.
- **Impact & Verification:** Shaves 1 full TTFB (0.3–1.9 s) off stale/cold TorBox opens without weakening R5 identity validation, and speeds up `mkvsubs`/`seekprev`/`rs_thread` fetches. Verify with mock 300 ms TTFB server + ASan.

#### WI-015 — Fix `vcrange.c` over-revalidation (`Age:`/`Expires:`/`must-revalidate`) & `resume_reveal.h` `dt < 0.25` poll-window bug
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [vcrange.c](src/core/vcrange.c#L88-L96), [vcrange.c](src/core/vcrange.c#L145); [resume_reveal.h](src/core/resume_reveal.h#L7-L29) (`policy`, `vc_header`, `resume_clock_sample`)
- **Verified Evidence:**
  1. `vcrange.c:89, 145` unconditionally sets `r->revalidate = 1` on **any** `Age:`, `Expires:`, or `must-revalidate` header — zeroing `freshUntil` and disabling both `fast` Continue Watching opens and 240 s `recheck_file()`, even on `Age: 5, Cache-Control: max-age=3600`. Also `no-store`/`no-cache` lack token-delimiter checks.
  2. `resume_reveal.h:25` enforces `dt < 0.25`, which becomes **permanently FALSE** once `RESUME_POLL_LIMIT` (22 polls ≈ 1.72 s) expires into 250 ms polling or on any single 150 ms Samsung player IPC spike; line `24` also rejects GOP landings >4 s before `targetMs` (common on 5–10 s 4K remux GOPs).
- **Proposed Change:** Parse `Age:` and subtract from `maxAge`; ignore `Expires:` when `max-age` is present (else compute remaining seconds vs `Date`/local time); let `must-revalidate` keep `freshUntil` within the hard 300 s R5 cap; add delimiter checks (update matching `tests/vcache/` assertions). In `resume_reveal.h`, raise `dt` ceiling to `0.55` (preserving speed sanity bound `delta <= 2000 * dt + 100`) and widen lower `near` margin to `-10000` ms.
- **Impact & Verification:** Restores fast cached-resume opens & fast blend reveals on CDNs emitting `Age:`/`Expires:`/`must-revalidate` and slow-starting 4K remuxes. Test with `tests/vcache/` + S90F `[player] retained seek` logs.

#### WI-016 — Add HTTP/1.1 keep-alive, `TCP_NODELAY`, `writev()`, `SO_SNDBUF` & shrink sticky 2 MiB `side_read` buffers in `vcache.c`
- **Priority:** `P2` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [vcache.c](src/core/vcache.c#L32-L34), [vcache.c](src/core/vcache.c#L811-L836), [vcache.c](src/core/vcache.c#L981-L1055), [vcache.c](src/core/vcache.c#L1082-L1120) (`status`, `send_headers`, `request`, `serve`, `listener_open`)
- **Verified Evidence:** Every loopback response forces `Connection: close`, paying TCP handshake + `accept` + `pthread_create` + 128 KiB `malloc` + teardown on every range request from AVPlay and `mkvsubs` (`/vcr/`). `serve()` omits `TCP_NODELAY` and `SO_SNDBUF`; `request()` sends headers and body in two separate `send()` calls; and `request()` (`1028-1033`) grows `p` up to `VCS_BLOCK` (2 MiB) on `side_read()` and **never shrinks it** (up to 24 MiB sticky RSS across 12 clients).
- **Proposed Change:** Set `TCP_NODELAY = 1` (and `SO_SNDBUF = 512 KiB` for `/vcp/`), coalesce header + first chunk via `writev()`, support HTTP/1.1 keep-alive (respecting `SO_RCVTIMEO` & `s->stopped`), and use a temporary buffer / shrink `p` back to `SEND_SIZE` after `side_read()`. Send quick `503` if all `CLIENTS` slots are busy.
- **Impact & Verification:** Cuts thread-spawn & connect latency on every `/vcr/` & `/vcp/` range read and caps per-client RSS. Verify with `tests/vcache/` keep-alive + parallel client suites.

#### WI-017 — Split global `vcache.c` `cv`, trylock UI stats/position, unlock `vcstore::io` on `checkpoint(0)`/`unlink()` & throttle `statvfs()`
- **Priority:** `P2` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [vcache.c](src/core/vcache.c#L101-L103), [vcache.c](src/core/vcache.c#L185-L201), [vcache.c](src/core/vcache.c#L268-L271), [vcache.c](src/core/vcache.c#L706), [vcache.c](src/core/vcache.c#L1300-L1318); [vcstore.c](src/core/vcstore.c#L98-L107), [vcstore.c](src/core/vcstore.c#L180-L192), [vcstore.c](src/core/vcstore.c#L233-L263), [vcstore.c](src/core/vcstore.c#L415-L438), [vcstore.c](src/core/vcstore.c#L485-L502)
- **Verified Evidence:** One global `cv` causes thundering-herd `pthread_cond_broadcast` on every curl chunk in `append()` and every `vcache_position()`; `vcache_stats()`/`vcache_position()` take blocking `mu` from the UI thread while workers `memcpy` 128–256 KiB under `mu`; `vcstore.c:438` holds `io` across 55 KiB `checkpoint(0)` write+rename and `drop()` `unlink()`; `vcs_put()` calls `statvfs()` on every 2 MiB block; `snapshot()` rescans up to 2,048 blocks every 500 ms idle tick.
- **Proposed Change:** Split `cv` into `writerCv`, `prodCv`, `readCv`; add `vcache_stats_try()` / trylock `vcache_position()` for the UI thread; snapshot the 55 KiB `D.idx` before releasing `io` during `checkpoint(0)` (preserving `D.dirty -= snapDirty`) and unlock `io` around `unlink()`; throttle `statvfs()` to every 16 writes when headroom is plentiful; gate `vcs_window()` in `snapshot()` on a dirty generation counter.
- **Impact & Verification:** Eliminates periodic `checkpoint`/`unlink` stalls on `vcs_read()`, removes thundering herds at 80–100 Mbps, and keeps the UI thread lock-free. Benchmark p99 gaps in `tests/vcache/run.py --benchmark`.

#### WI-018 — Skip drain/fsync on Clear Cache/Off, decouple short-block accounting & fix `lastAdvance`/bookmark/NTP skew races
- **Priority:** `P2` · **Category:** `Memory/I/O` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [vcache.c](src/core/vcache.c#L740-L796), [vcache.c](src/core/vcache.c#L1043), [vcache.c](src/core/vcache.c#L1114-L1118), [vcache.c](src/core/vcache.c#L1245-L1252), [vcache.c](src/core/vcache.c#L1304); [vcstore.c](src/core/vcstore.c#L25), [vcstore.c](src/core/vcstore.c#L118-L119), [vcstore.c](src/core/vcstore.c#L246-L251), [vcstore.c](src/core/vcstore.c#L292), [vcstore.c](src/core/vcstore.c#L380-L386)
- **Verified Evidence:**
  - On Clear Cache / Off (`G.purge = 1`), `produce()` still drains up to 4 MiB to flash + `fsync`s `index` right before `work()` unlinks everything.
  - Every 64 KiB head/tail/metadata/partial block charges a full `2.016 MiB` slot (`BLOCK_CHARGE`), shrinking usable 512 MB/1 GB capacity.
  - `vcstore.c:118, 292` permanently deletes cached titles if NTP steps backward by even 1 second (`f->used > now`).
  - `vcache_position:1304` zeroes `lastAdvance` whenever called twice with the same `ms`, accidentally cancelling 240 s `recheck_file()`; superseded primary readers stream up to `32 MiB` (`1043`); `vcs_mark()` doesn't bump `D.dirty`; `vcache_open()` reads `G.limit`/`G.serial` outside `mu`; `listener_open()` omits `SOCK_CLOEXEC` and clobbers `F_GETFL`.
- **Proposed Change:** Short-circuit flush/fsync when `G.purge` is set; track actual `D.bytes` alongside `MAX_BLOCKS` (2,048); tolerate small backward NTP skew (`f->used > now + 300`, keeping `fast` open strict); leave `lastAdvance` intact when `ms == s->ms`; cut superseded leader cap from 32 MiB to 2 MiB; bump `D.dirty` when bookmark moves ≥ 1 block; lock `G.limit`/`G.serial` and use `SOCK_CLOEXEC` + `F_GETFL | O_NONBLOCK`.
- **Impact & Verification:** Cuts Clear Cache flash wear, reclaims effective 512 MB/1 GB cache capacity, stops small NTP steps from wiping cached titles, and prevents spurious TorBox recheck cancels.

#### WI-019 — Enrich R5-safe `[vcache]` telemetry, cap auxiliary `side_read`, reserve tail slots & fix `net.c` hygiene
- **Priority:** `P3` · **Category:** `QoL / UX` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [vcache.c](src/core/vcache.c#L596-L597), [vcache.c](src/core/vcache.c#L960-L975), [vcache.c](src/core/vcache.c#L1028-L1049); [net.c](src/core/net.c#L50), [net.c](src/core/net.c#L151-L153), [net.c](src/core/net.c#L210), [net.c](src/core/net.c#L338), [net.c](src/core/net.c#L517), [net.c](src/core/net.c#L640)
- **Verified Evidence:** `prepare()` omits open mode/validator kind/probe ms/`retainedAhead` from `[vcache]` logs; non-primary `side_read()` reads up to 2 MiB per miss; 12 early probes can starve container tail retention; `tap.feed()` lacks slow-call logging. In `net.c`, `ts_pin()` has 49.7-day wrap & unclamped TTL; `net_pending()` reads `npending` non-atomically; `net_pipe_run()` appends empty header lines on `\n\n`; `parse_body()` skips BOM into `b` then parses unskipped `r->body`; `share_start()` logs TLS sharing even when disabled on `sbh_newer()`.
- **Proposed Change:** Log aggregate R5-safe open stats (zero URLs/tokens), cap non-primary `side_read` to 512 KiB, reserve 2 of 12 `startupBlocks` for head/tail, log `tap.feed()` >20 ms, and apply the 5 tiny `net.c` one-line fixes.
- **Impact & Verification:** Faster field triage on S90F logs, guaranteed tail retention, and BOM-safe JSON parsing.

---

### Section C — Subtitles & Chapters Pipeline
*Files: `src/core/{mkvsubs.c,mkvsubs.h,subs.c,subs.h,subsync.c,picsubs.c,forcedsubs.c,textenc.c,mp4chap.c}`, `src/ui/{asssubs.c,subfonts.c}`*

#### WI-020 — Fix Rev 11 cache-tap filter (`mkvsubs.c:1225` `tap_wants()`) dropping all unselected subtitle tracks
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [mkvsubs.c](src/core/mkvsubs.c#L1224-L1240), [mkvsubs.c](src/core/mkvsubs.c#L1308-L1314) (`tap_wants`, `tap_block`, `mkv_tap_feed`)
- **Verified Evidence:** **Directly verified in live source.** Revision 11 (`ARCHITECTURE.md §12`, comment at `mkvsubs.c:1233-1236`) updated `tap_block()` and `prune()` to retain *every* subtitle track from the cache's primary bytes for instant mid-film PGS switching. However, `tap_wants()` at line `1225` STILL reads:
  ```c
  int want = s->listed && s->state != MKV_FALLBACK && (s->cached ? s->sel == num : ts_of(s, num) != NULL);
  ```
  So `mkv_tap_feed()` (`1310`) skips the element body (`mode = 2`) for every unselected track (and ALL tracks when `s->sel < 0`) — silently disabling the entire Revision 11 fix!
- **Proposed Change:** Change `tap_wants()` to check `ts_of(s, num) != NULL` in both cached and relay modes. For unselected picture tracks (`kind == 3 && num != s->sel`), peek the relative timestamp in `mkv_tap_feed()` via `block_head()` (`802-806`) and skip allocating/collecting packets outside `[now - TAP_PIC_BEHIND_S, now + TAP_PIC_AHEAD_S]`. **Must ship paired with WI-026's byte budget cap.**
- **Impact & Verification:** Actually activates Revision 11's instant mid-film PGS/SRT/ASS track switching under Video Cache without wasted 4 MiB allocations for distant pictures. Verify in `tests/mkvsubs/run.py` with `s->sel == -1` followed by mid-film PGS pick asserting `s->tapLines > 0` and immediate `mkv_track_status() == 1`.

#### WI-021 — Eliminate UI/relay blocking `s->mu` & `vcache::mu` lock storms (confirms ARCHITECTURE.md §19 freeze & TASKS.md lead)
- **Priority:** `P0` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [player.c](src/screens/player.c#L2440-L2458), [player.c](src/screens/player.c#L2484), [player.c](src/screens/player.c#L3127-L3132); [mkvsubs.c](src/core/mkvsubs.c#L714-L783), [mkvsubs.c](src/core/mkvsubs.c#L934-L938), [mkvsubs.c](src/core/mkvsubs.c#L1085-L1097), [mkvsubs.c](src/core/mkvsubs.c#L1232-L1253), [mkvsubs.c](src/core/mkvsubs.c#L1406-L1410), [mkvsubs.c](src/core/mkvsubs.c#L1662-L1711); [asssubs.c](src/ui/asssubs.c#L155-L163)
- **Verified Evidence:** **Independently confirmed by 3 Helium agents + spot-verified.**
  1. `player.c:2440-2458` (`cache_position()`, 1 Hz + Back) calls blocking `mkv_cache_offset()` (even though `mkv_cache_offset_try()` exists!) PLUS up to `2 × VCS_MAX_RANGES (32) = 64` blocking `mkv_cache_time()` calls = **up to 65 blocking `s->mu` acquisitions in a single UI tick**! It also zeroes `P.vc.ahead = 0` *before* its early return on `video_settling()`, tricking `preview_tick()` into thinking playback is buffering.
  2. `player.c:2484` (`cache_recover()`) calls blocking `vcache_stats()` **every frame** (60 Hz) while workers hold `vcache::mu` across 128 KiB `memcpy`s.
  3. Meanwhile, `mkvsubs.c` holds `s->mu` across zlib `uncompress()`, 4 MiB PGS `malloc`+`memcpy`, `ass_line()`/`text_line()`, O(N) `seen_has()`, 20k-element `memmove`s, up to 32-packet `mkv_pic_at()` copies, and `asssubs.c:155-163` nests `A->mu -> s->mu` across `ass_process_chunk()`. A preempted nice-5 worker holding `s->mu` causes the exact 160–270 ms tick freezes observed in `ARCHITECTURE.md §19`.
- **Proposed Change:**
  1. Snapshot immutable `Track` metadata and run `decode_payload()` + `make_line()` strictly *outside* `s->mu` in `tap_block`, `fetch_group`, `each_cluster`, and `scan_read`.
  2. Put `s->info.vk` (`t`, `cl`, `nvk` — immutable once published) behind a separate tiny `vkMu` (or immutable pointer) so `mkv_cache_offset`/`mkv_cache_time`/`mkv_key_*` never contend with `s->mu`.
  3. Store picture packets in refcounted immutable `PicBuf` allocations so `mkv_pic_at()` only copies pointers + refcounts under `s->mu`.
  4. In `asssubs.c`, use `mkv_retain()`/`mkv_release()` instead of holding `A->mu` across MKV calls; copy events out of `s->mu` and run `ass_process_chunk()` lock-free.
  5. In `player.c:cache_position()`, use `mkv_cache_offset_try()`, only recompute `P.vc.range[]` when `w->cached`/`w->count`/`ranges`/`mkv_key_count` changed, don't zero `P.vc.ahead` before early return, and use `vcache_stats_try()` (throttled to 4 Hz during `VID_PLAYING`) in `cache_recover()`.
- **Impact & Verification:** Directly resolves `ARCHITECTURE.md §19` 160–270 ms freezes and `TASKS.md` "subtitle decode under lock". Measure on S90F with `/stats` + `/prof?on=1` during 4K PGS/ASS playback.

#### WI-022 — Fix `read_block_limit()` / `find_block()` matching wrong-track truncated blocks
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [mkvsubs.c](src/core/mkvsubs.c#L525-L535), [mkvsubs.c](src/core/mkvsubs.c#L701-L706), [mkvsubs.c](src/core/mkvsubs.c#L1619-L1620) (`read_block_limit`, `find_block`, `mkv_key_from`)
- **Verified Evidence:** `read_block_limit()` line `530` returns `1` (`out->len = -1`) *before* verifying `trackNum` (`534`). When `find_block()`/`mkv_key_from()` probes candidate Cluster header lengths `h = 5..12`, any random `0xA0`/`0xA3` byte with a large VINT size is falsely matched, poisoning `s->hdrLen[h]`, firing wasted 4–6 MiB suffix reads, and permanently dropping cues or preview keyframes.
- **Proposed Change:** Inside `read_block_limit()`, verify `block_track()` matches `trackNum` whenever header bytes fit in `b` even when `end > n`; prefer complete matches (`blk.len > 0`) over truncated ones and only bump `s->hdrLen[h]` on verified track match.
- **Impact & Verification:** Eliminates wasted multi-MiB suffix reads, poisoned header learning, and lost cues/previews. Add a `0xA3 0x40 0xFF` slack-byte regression case to `tests/mkvsubs/`.

#### WI-023 — Guard unchecked subtitle allocations & bound 32-bit `decode_payload()` zlib growth + double 4 MiB copy
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [mkvsubs.c](src/core/mkvsubs.c#L221-L361), [mkvsubs.c](src/core/mkvsubs.c#L455-L595), [mkvsubs.c](src/core/mkvsubs.c#L794), [mkvsubs.c](src/core/mkvsubs.c#L1075-L1094), [mkvsubs.c](src/core/mkvsubs.c#L1322); [asssubs.c](src/ui/asssubs.c#L201-L202), [asssubs.c](src/ui/asssubs.c#L292); [subs.c](src/core/subs.c#L338)
- **Verified Evidence:**
  1. `mkvsubs.c:514` (`decode_payload`) escalates `uLongf cap = n * 8 + 1024; cap *= 4` (4× loop): on 32-bit ARMv7, a 4 MiB block reaches 2 GiB (instant OOM) and an 8 MiB video block wraps 32-bit `uLongf` to ~64 KB!
  2. Uncompressed picture packets (`kind == 3 && !hasComp`, up to 4 MiB) are allocated and `memcpy`'d **twice** (`decode_payload` then `make_line:568`).
  3. 18+ `malloc`/`calloc`/`realloc`/`strdup` sites across `mkvsubs.c` (`each_comp`, `each_track`, `parse_chapters` 57 KB, `each_cues`, `ass_line`, `text_line`, `ts_add`, `seen_add`, `scanned_add`, `session_main`, `open_as`), `asssubs.c`, and `subs.c:tt_text` are unchecked before immediate dereference, and `ID_CODECPRIV`/`ID_COMPSETTINGS` lack size caps.
- **Proposed Change:** Pass `long maxOut` (`PIC_MAX_BYTES` / `VIDEO_BLOCK_MAX`) into `decode_payload()`, clamp `cap <= maxOut` safely, and write uncompressed picture payloads straight into a single `PicBuf` (bypassing `decode_payload`). Add NULL checks + temp-pointer `realloc` + `CodecPrivate` (2 MiB) / `compSet` (64 KiB) caps across all listed sites.
- **Impact & Verification:** Closes zlib-bomb 32-bit wrap & OOM crashes and halves peak allocation/copy cost for every PGS/VobSub packet. Verify with fault-injected `malloc` + synthetic zlib bomb.

#### WI-024 — Raise `CueCtx.p[8]` limit (10-PGS remuxes) & fix `each_tracks()` ignoring `LanguageBCP47`
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [mkvsubs.c](src/core/mkvsubs.c#L268-L271), [mkvsubs.c](src/core/mkvsubs.c#L339-L347) (`each_tracks`, `CueCtx`, `each_cp`)
- **Verified Evidence:**
  1. `CueCtx` caps `p[8]` (`q->np < 8`): Blu-ray remuxes with >8 tracks sharing a `CuePoint` (e.g., GoT S1E2's ~10 PGS tracks + video/audio) silently drop tracks 9+, forcing slow `fetch_cluster()` or scan mode (or dropping video keyframes).
  2. `each_tracks:268` defaults `t->lang = "eng"` before parsing, and line `270` only copies `LanguageBCP47` (`0x22B59D`) if `!t->lang[0] || !strcmp(t->lang, "und")`. Modern `mkvmerge` v58+ omits legacy `Language` and writes only `LanguageBCP47`, mislabeling **every non-English track as `"eng"`**! Also line `270` strips regional subtags (`pt-BR` → `pt`, `es-419` → `es`).
- **Proposed Change:** Raise `CueCtx.p` to `64` (matching `Info.tr[64]`). Track explicit `int hasLang = 0` in `each_track()`, prefer `t->bcp` whenever `!hasLang || !t->lang[0] || !strcmp(t->lang, "und")`, and map regional tags (`pt-BR` → `pob`, `es-419`/`es-MX` → `spl`, `zh-Hant` → `zht`).
- **Impact & Verification:** Restores full cue-index coverage on multi-PGS remuxes and fixes broken language labels/auto-selection on modern MKVs. Add 12-track `CuePoint` & BCP-47-only track unit tests.

#### WI-025 — Fix `mp4chap.c` heap OOB reads & 32-bit `unsigned long` overflow on ARMv7
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [mp4chap.c](src/core/mp4chap.c#L74), [mp4chap.c](src/core/mp4chap.c#L82-L85), [mp4chap.c](src/core/mp4chap.c#L111) (`read_chap_track`, `read_file`)
- **Verified Evidence:** Line `84` reads `stts`/`stsz`/`stsc`/`stco` headers before checking `lens[1..4]`; line `85` uses `(long)(8 + nts * 8ul)` which wraps 32-bit `unsigned long` on ARMv7 into negative `long`, bypassing bounds checks (unlike `mkvsubs.c:1021-1024`); line `111` reads 24 bytes from `tkhd` without checking `xe - xb >= 24`; line `74` omits 64-bit `sz == 1` / `sz == 0` boxes.
- **Proposed Change:** Check `lens[]` before reading counts, compute bounds in `uint64_t`, validate `tkhd` length for v0/v1, and handle `sz == 1` / `sz == 0`.
- **Impact & Verification:** Closes heap-OOB crashes on malformed MP4 files on 32-bit ARMv7. Test truncated/overflowing MP4 boxes under ASan/UBSan.

#### WI-026 — Enforce total byte budget on retained picture subtitle packets in `mkvsubs.c:prune()`
- **Priority:** `P1` · **Category:** `Memory/I/O` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [mkvsubs.c](src/core/mkvsubs.c#L43-L54), [mkvsubs.c](src/core/mkvsubs.c#L596-L611) (`prune`)
- **Verified Evidence:** Retained picture packets (`ts[k].raw`) are bounded only by time (`180 s` selected, `120 s` per unselected track). Once **WI-020** restores multi-track cache tapping, a 10-PGS remux with animated signs could retain 10 × 24 MiB = **240 MiB** of raw packets — OOMing lower-RAM TVs.
- **Proposed Change:** Track `picBytes` per `TState` and cap selected picture retention at ~16 MiB and all unselected picture tracks combined at ~8 MiB (scaling with `plat_mem_free_mb()`), evicting packets farthest from `now` first.
- **Impact & Verification:** Makes WI-020 completely OOM-safe on multi-PGS Blu-ray/anime remuxes. Test with 10 tracks × 20 MiB synthetic PGS packets in `tests/mkvsubs/`.

#### WI-027 — Fix `picsubs.c` dropped end-only updates, `apiKnown` race, stale `lastT`, missing `nice 5`, 32× VobSub copy & O(N²) PGS re-decode
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [picsubs.c](src/core/picsubs.c#L37-L41), [picsubs.c](src/core/picsubs.c#L68-L92), [picsubs.c](src/core/picsubs.c#L109-L116) (`load_bg`, `run_thread`, `start_run`, `picsubs_close`)
- **Verified Evidence:**
  1. Line `82` replaces an unconsumed whole `r->pend` frame (`n >= 0`) with an end-only patch (`n = -1`), permanently losing that subtitle cue.
  2. Line `40` sets plain `volatile int apiKnown = 1` with no ARMv7 release/acquire fence (and leaks `dlopen` handle on error); `picsubs_close:116` never resets `lastT = -1` (Episode 2 starts querying at Episode 1's timestamp!); `run_thread:69` omits `plat_thread_background(5)` (competing with UI/`hproxy`!); `bad >= 3` spins every 250 ms forever.
  3. Line `68` always requests `CHAIN = 32` packets even for `K_VOB` (discarding 31/32!), and lines `89-92` flush + re-decode the entire epoch `from..k-1` on every incremental PGS/DVB packet (O(N²) RLE CPU).
- **Proposed Change:** Patch `r->pend->e` in place when `id` matches; use release/acquire atomics on `apiKnown` + `dlclose` on failure; reset `lastT = -1` in `picsubs_close()`; add `plat_thread_background(5)` and park when `bad >= 3`; request `1` packet for `K_VOB` and incrementally feed `pk[k-1]` on sequential same-epoch PGS/DVB updates without flushing.
- **Impact & Verification:** Stops lost PGS cues, cuts VobSub copies 32×, and turns animated PGS epochs from O(N²) to O(N) CPU. Verify bit-exact RGBA output in `tests/picsubs`.

#### WI-028 — Fix `asssubs.c` shared-atlas fragmentation, color-only `\fad` re-uploads, pinned 32 MiB `FC`, torn 64-bit doubles & attachment parser
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [asssubs.c](src/ui/asssubs.c#L35-L39), [asssubs.c](src/ui/asssubs.c#L60-L118), [asssubs.c](src/ui/asssubs.c#L200-L269) (`TILE`, `assLine`, `assRenderMs`, `ebml_size`, `font_fetch`, `fonts_want`, `upload`, `asssubs_close`)
- **Verified Evidence:**
  1. `1000 px` ASS tiles (`TILE = 1000` + 2 px border) consume whole `1024×1024` shared UI atlas pages (`preferPage = -1`), thrashing HUD text/icons; `\fad()` color-only frames (`changed == 2`) re-copy and re-upload identical bitmaps at 24–30 fps; `FC` pins up to **32 MiB** (64 MiB doubled inside libass) permanently after `asssubs_close()`; pieces >2000 px clip silently (`245`).
  2. `assLine`/`assRenderMs` are unlocked `volatile double` (torn 64-bit reads on ARMv7, and `assRenderMs` never resets); `ebml_size()` misses unknown `-1` size; `font_fetch()` stops at `FileData` (skipping fonts when `FileName`/`Mime` follow it) and ignores `FC.gen` during 24 MiB downloads; `fonts_want()` leaves `FC.state = 1` stuck on alloc/thread failure and `font_fetch()` caches `FC.state = 2` (0 fonts) on transient network drop.
- **Proposed Change:** Add color-only fast path skipping GPU upload when bitmaps are unchanged; give ASS a dedicated reusable texture/page instead of fragmenting UI atlas; add `asssubs_release_fonts()` on player close/low memory; guard `assLine`/`assRenderMs` with `statMu` and reset on close; fix `ebml_size()` unknown `-1`, parse past `FileData`, check `FC.gen`, and reset `FC.state = 0` on transient failures.
- **Impact & Verification:** Eliminates 24 fps `\fad` GLES2 upload stalls, prevents HUD atlas thrash, reclaims 32 MiB RAM, and fixes torn ARMv7 doubles & non-standard MKV font muxes.

#### WI-029 — Replace O(N) linear scans under lock in `mkvsubs.c` & fix `strtok`/`dead`/`listed`/`err` races
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [mkvsubs.c](src/core/mkvsubs.c#L176), [mkvsubs.c](src/core/mkvsubs.c#L417), [mkvsubs.c](src/core/mkvsubs.c#L594-L595), [mkvsubs.c](src/core/mkvsubs.c#L793-L794), [mkvsubs.c](src/core/mkvsubs.c#L936), [mkvsubs.c](src/core/mkvsubs.c#L1204-L1282), [mkvsubs.c](src/core/mkvsubs.c#L1337), [mkvsubs.c](src/core/mkvsubs.c#L1406-L1427)
- **Verified Evidence:** `seen_has()` (20k entries), `scanned_has()` (3k clusters), `mkv_events_since()` (20k events every 20–250 ms even when 0 arrived!), and `mkv_track_status()` all run O(N) linear scans under `s->mu` (and `skey` left-shifts a signed value). `parse_ass_header:417` uses thread-unsafe `strtok()`; `s->dead`, `s->listed`, and `s->err` are read unlocked across threads on weak-ordered ARMv7.
- **Proposed Change:** Use power-of-2 open-addressed `uint64_t` hash sets for `seen`/`scanned` (unsigned shifts); short-circuit `mkv_events_since()` in O(1) when `t->nser <= *cursor`; binary search `mkv_track_status()` (tracking `maxDur` per `TState`); switch `strtok()` → `strtok_r()`; use acquire/release atomics on `s->dead`/`s->listed` and guard `mkv_error()`.
- **Impact & Verification:** Drops lock-held CPU from O(N²)/O(N) to O(1)/O(log N) and fixes real ARMv7 races. Benchmark at 15,000 cues + TSan.

#### WI-030 — Cut wasted multi-MiB reads & repeated block parses in `mkvsubs.c:fetch_cluster()`
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [mkvsubs.c](src/core/mkvsubs.c#L687-L765) (`group`, `each_cluster`, `fetch_cluster`)
- **Verified Evidence:** Flagged in `ARCHITECTURE.md §12`: `each_cluster()` calls `read_block()` up to `c->ng` (96) times *per video/audio block*; `c->clTs` initializes to `0` instead of `-1`; `fetch_cluster()` keeps downloading 2 MiB pages up to 128 MiB even after block timestamps pass `maxTarget + 10.0`; and it discards every other subtitle track's blocks in that Cluster, forcing full re-downloads on track switches.
- **Proposed Change:** Extract `block_track()` once in `each_cluster()` to skip video/audio immediately; init `clTs = -1`; stop paging early once past `maxTarget + 10.0`; opportunistically feed *all* subtitle tracks passing through `fetch_cluster()` via `tap_keep()` (off-lock decode per WI-021, respecting WI-026 byte cap); include all pending `rel < 0` points in the same Cluster in `group()`.
- **Impact & Verification:** Slashes bytes read and latency on remuxes lacking `CueRelativePosition`. Verify in `tests/mkvsubs/run.py` on a multi-track 4K Cluster with `rel = -1`.

#### WI-031 — Speed up `subsync.c:by_timing()` (84M `double` ops on ARMv7 softfp), add per-offset cancel & drop 3.36 MiB `cl[]`
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [subsync.c](src/core/subsync.c#L91-L101), [subsync.c](src/core/subsync.c#L109-L174) (`by_text`, `cover`, `by_timing`)
- **Verified Evidence:** `by_timing()` runs `7 × 3,001 × 4,000 ≈ 84 million` `double` iterations (`fmin`/`fmax`/div) per reference (up to 12×) with **no `j->cancel` check inside the `k` loop**; `by_text:91` allocates up to **3.36 MiB** (`cl[]`) solely to find the 2nd-best cluster; `cover:111` truncates instead of rounding at `0.05 s` bins.
- **Proposed Change:** Use a coarse `0.2 s` integer prefix-sum table (~72 KB, pre-converted `int` bins + sliding start index) for the sweep, refining only the top `PEAKS = 6` on the fine `0.05 s` table; check `j->cancel` every 64 iterations; replace `cl[]` with a tiny second pass over sorted `ds[]`.
- **Impact & Verification:** **10–30× faster Auto-sync on ARMv7**, instant cancellation, and 3.36 MiB lower peak RAM. Verify identical `d`/`f`/`score` on shifted & PAL-speedup fixtures.

#### WI-032 — Fix `subs.c:find_main()` permanent OOM hang, parallelize `subs_os_hash()`, support short 206 & prioritize hash/forced subs
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [subs.c](src/core/subs.c#L210-L224), [subs.c](src/core/subs.c#L249-L281), [subs.c](src/core/subs.c#L308-L321) (`subs_load_lang`, `subs_os_hash`, `on_list`, `subs_list`, `list_parse`, `find_main`)
- **Verified Evidence:**
  1. `find_main:310` runs `subs_os_hash()` synchronously (two 8 s timeouts = **up to 16 s blocking**) before dispatching *any* subtitle addon request, and fails silently on any short HTTP 206 (`ga == 65536`).
  2. `find_main:317-318` leaks `FindQ` and hangs forever (`f->pending` never hits 0) on OOM; `subs_load_lang`/`subs_list` drop callbacks on OOM.
  3. `on_list`/`list_parse` apply `per[li] > 12` in raw arrival order **before** checking `e->hm` (hash match) or `e->forced` — silently discarding exact release matches and forced tracks past index 12!
- **Proposed Change:** Cap `subs_os_hash()` timeout at 3–4 s (or run in parallel with ID/filename addons) and loop on short 206s; guarantee completion callbacks on OOM; rank `hm` first then `forced` before applying the 12-per-language cap (and parse `"fps"` alongside `"fpsMilli"`).
- **Impact & Verification:** Cuts worst-case external subtitle startup from 16 s to ≤3 s, prevents OOM hangs, and keeps exact hash/forced subtitles from being silently dropped.

#### WI-033 — Fix `mkvsubs.c` `BlockGroup` child order, `mkv_style`/`mkv_select` stale state, `find_cues` 4 MiB P2P tail & `CUES_FIRST` waste
- **Priority:** `P2` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [mkvsubs.c](src/core/mkvsubs.c#L370-L391), [mkvsubs.c](src/core/mkvsubs.c#L795-L806), [mkvsubs.c](src/core/mkvsubs.c#L976-L984), [mkvsubs.c](src/core/mkvsubs.c#L1350-L1405)
- **Verified Evidence:** `block_track()`/`block_head()` check only the very first child of `BlockGroup` (dropping valid MKVs where `BlockDuration`/`ReferenceBlock` precedes `Block`); `mkv_style()` zeroes global `nseen`/`nscanned` causing duplicates on other unindexed tracks; `mkv_select()` skips clearing `nscanned` on non-cached picture tracks; `find_cues()` downloads 4 MiB tail even on P2P; `load_cues()` discards its 256 KB `CUES_FIRST` buffer instead of fetching only the suffix; `read_chapters()` truncates at 64 KB; `seek2Pos` is never followed for Chapters/Attachments when Cues are in SeekHead 1.
- **Proposed Change:** Loop over `BlockGroup` children until `ID_BLOCK`; make `seen` per-`TState` (or re-seed in `mkv_style()`); reset scan for unindexed picture tracks regardless of `s->cached`; probe 512 KB before 4 MiB (skip 4 MiB on P2P); suffix-extend `load_cues()` and `read_chapters()` (up to 2 MiB) and follow `seek2Pos` when `chapPos < 0 || attachPos < 0`.
- **Impact & Verification:** Recovers valid subtitles/chapters/fonts on more MKV muxes, saves 256 KB + 1 RTT on remux open, and avoids P2P tail stalls.

#### WI-034 — Eliminate `subs.c` 3× RAM `to_text()`, off-thread `on_list()`, cancelable `subs_load_lang()`, SRT/VTT/TTML parser fixes & unified language names
- **Priority:** `P2` · **Category:** `QoL / UX` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [subs.c](src/core/subs.c#L54-L173), [subs.c](src/core/subs.c#L189-L192), [subs.c](src/core/subs.c#L246-L300), [subs.c](src/core/subs.c#L337-L377)
- **Verified Evidence:**
  - `to_text()` runs twice (allocating `3×n` up to 48 MiB each even on valid UTF-8); `on_list()` parses OpenSubtitles JSON on the main thread; `subs_load_lang()` cannot be cancelled; `find_deliver()` copies/qsorts 2.4 KB `SubEntry` structs by value on every addon arrival.
  - `subs_parse()` misidentifies SRTs containing `"[Events]"` as ASS (0 cues!), deletes the rest of a cue on a literal `<` or `{`, merges whitespace-only blank lines, turns WebVTT `NOTE` blocks into cues, leaves `&nbsp;`/`&amp;` raw, and `subs_parse_timedtext()` requires strict attribute ordering.
  - `subs_lang_name()` misses ~35 languages in `SUBNAMES` (`hrv`, `bul`, `srp`, `slo`, `tam`, `tel`, `urd`...) and `subs_sub_name()` skips `ALIAS` (failing on 2-letter `"hr"`, `"bg"`, `"sr"`, `"fil"`...).
- **Proposed Change:** Add `subs_parse_any_utf8()` (`n + 8` alloc on valid UTF-8), parse `on_list()` off-thread, add cancel token, deduplicate/sort by index; fix SRT/VTT/TTML parser rules; route `subs_lang_name()`/`subs_sub_name()`/`code_of_name()` through `SUBNAMES` + `LANGS` + `ALIAS` and drop duplicate `ALIAS` rows.
- **Impact & Verification:** Cuts external subtitle RAM 3–4×, eliminates blank/truncated/entity-broken SRTs, and fixes raw/missing language names.

#### WI-035 — Fix `subsync.c` long-film window truncation, runaway duplicate downloads, Korean/Indic/Thai voting, O(N²) `rank()` & log privacy leaks
- **Priority:** `P2` · **Category:** `QoL / UX` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [subsync.c](src/core/subsync.c#L50-L60), [subsync.c](src/core/subsync.c#L208-L213), [subsync.c](src/core/subsync.c#L290-L355)
- **Verified Evidence:** `load_x()`/`ref_main()` keep only the *first* 4,000/3,000 cues (dropping the end of 3 h movies so `REF_LOCAL` has 0 lines near playhead!); `ref_main:349` loops `tried--` with no download cap on duplicate-timing refs; `word_cp()` omits Hangul & Indic/Devanagari/Thai; `rank()` runs O(nc²) ~131k `name_words()` calls; and lines `312, 340` log `q->hash`, `c->r.rel`, and raw `c->r.url` (violating Share-logs privacy!).
- **Proposed Change:** Window/subsample around `j->center`, cap total downloads (`dl <= 12`), add Hangul & `0x0900..0x0EFF` to `word_cp()`, pre-tokenize candidate names in `rank()`, and scrub hash/filename/URL from `fprintf` logs.
- **Impact & Verification:** Fixes late-movie Auto-sync failures, stops runaway downloads, enables Korean/Hindi/Thai word voting, and closes a log-privacy leak.

#### WI-036 — Fix `textenc.c` markup bias, `forcedsubs.c` NUL/Unicode/tags, `ChapLanguage` preference & reuse `mp4_load()` `moov`
- **Priority:** `P2` · **Category:** `QoL / UX` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [textenc.c](src/core/textenc.c#L96-L136); [forcedsubs.c](src/core/forcedsubs.c#L16-L76); [mkvsubs.c](src/core/mkvsubs.c#L277), [mkvsubs.c](src/core/mkvsubs.c#L1048-L1061); [mp4chap.c](src/core/mp4chap.c#L21-L116)
- **Verified Evidence:** `textenc_pick()` counts ASCII inside `<font>`/`<i>`/`{\an8}` toward `lo`, misdecoding legacy Cyrillic/Arabic/Greek/Hebrew SRTs as CP1252; `forcedsubs.c` truncates on overlong UTF-8 NUL, misses Hungarian/Czech/Ukrainian letters & `"songs and signs"`/`"forcedsub"`; `each_chdisplay()` ignores `ChapLanguage`; and `mp4chap.c` re-fetches `moov` over HTTP (rejecting leading `mdat`, truncating past 40 reads, copying 2 MiB `mdia`) even though `mkvsubs.c:mp4_load()` already downloaded `moov`.
- **Proposed Change:** Skip closed `<...>`/`{...}` tags in `textenc_pick()`; fix `forcedsubs.c` control-char folding, letters & phrases; prefer `eng`/UI language in `each_chdisplay()`; accept `mdat`, walk `moov` once, take buffer ownership, and reuse `mp4_load()`'s `moov` buffer for MP4 chapters.
- **Impact & Verification:** Fixes mojibake on styled legacy subs, improves forced-sub & chapter-title accuracy, and eliminates redundant MP4 HTTP fetches.

#### WI-037 — Raise picture `BLOCK_BYTES` slack, scale libass cache by RAM, optional extra fallback fonts & subtitle hygiene sweep
- **Priority:** `P3` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C + Assets/Build` *(core changes are `C-only`; extra Hebrew/Devanagari/Thai/CJK fallback fonts require `assets/` + `repack_tpk()`)*
- **Location:** [mkvsubs.c](src/core/mkvsubs.c#L23), [mkvsubs.c](src/core/mkvsubs.c#L771), [mkvsubs.c](src/core/mkvsubs.c#L1415), [mkvsubs.c](src/core/mkvsubs.c#L1717); [asssubs.c](src/ui/asssubs.c#L126-L149)
- **Verified Evidence:** `BLOCK_BYTES = 512` forces 2 RTTs on almost every PGS/VobSub cue fetch (4–100 KB); `ass_set_cache_limits(rd, 800, 12)` stays capped at 12 MB on 2.5 GB TVs, `next_change()` calls `strstr` 6×/event at 30 Hz, and `strncasecmp(lang, "ar", 2)`/`"fa"` matches `"arm"`/`"fao"`; minor hygiene items (`v->len`/`p->len` uninit, `mkv_has_index()` checking `cuesPos >= 0`, `{\an0}`, lone UTF-16 surrogates, `subsync.c:307` BOM, `now_pos()` playback speed).
- **Proposed Change:** Read `16–32 KiB` initial slack for `kind == 3` cues; scale libass cache to `1600 / 24 MB` when free RAM ≥ 512 MB; cache `next_change()` `anim` classification; fix `"ar"`/`"fa"` match; clean minor one-liners. Optionally bundle subset fallback fonts if `repack_tpk()` adds `assets/`.
- **Impact & Verification:** Nearly halves PGS cue RTTs and reduces anime ASS plain-text fallbacks.

---

### Section D — Player Screen, HUD, Trays, Player Studio, Stats for Nerds, Screensaver & Scrobbling
*Files: `src/screens/{player.c,player.h,pstudio.c,saver.c}`, `src/ui/nerds.c`, `src/core/{credits.c,parental.c,scrobble.c}`*

#### WI-038 — Prevent `save_progress()` from wiping Continue Watching to `0:00` on early Back
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [player.c](src/screens/player.c#L595-L605), [player.c](src/screens/player.c#L2862) (`save_progress`, `close_player`)
- **Verified Evidence:** **Directly verified in live source.** `save_progress(int push)` never checks `P.live` or `P.didResume`. If a user opens a title saved at 42:00, duration arrives during prepare (`P.live == 0`), and the user presses Back to cancel loading, `close_player()` (`2862`) calls `save_progress(1)` with `video_time() == 0` — pushing `timeOffset = 0` to local storage and Stremio cloud and permanently erasing the saved position.
- **Proposed Change:** Add `if (!P.live) return;` at the top of `save_progress()` (normal closes after playback started retain `P.live == 1`, since `close_player()` only sets `P.closing = 1`).
- **Impact & Verification:** Eliminates catastrophic silent Continue Watching progress resets on cancelled loads. Test by opening a half-watched title, pressing Back during loading after duration is reported, and confirming Continue Watching keeps the original position.

#### WI-039 — Fix `scrobble.c` cross-profile queue leak, `on_token` race, stuck async flags & non-fsynced `trakt.auth` writes
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [scrobble.c](src/core/scrobble.c#L38-L39), [scrobble.c](src/core/scrobble.c#L85-L90), [scrobble.c](src/core/scrobble.c#L100-L104), [scrobble.c](src/core/scrobble.c#L126), [scrobble.c](src/core/scrobble.c#L136-L162), [scrobble.c](src/core/scrobble.c#L186-L226) (`auth_save`, `refresh_to_file`, `refresh_now`, `scrobble_reload`, `on_token`, `on_sent`, `scrobble_tick`)
- **Verified Evidence:** **Independently confirmed by 2 Helium agents.**
  1. `scrobble_reload()` (`126`) bumps `AG` and clears `A`/`L`/`PR`, but **does not drain `Q`, reset `inFlight`, or free/zero `C`**, and `on_sent()` (`195-203`) passes `ud = NULL` (no `AG` check). Switching between two Trakt-linked profiles posts Profile 1's queued watch history using Profile 2's Trakt token!
  2. `on_token()` (`146-147`) clears `L.busy = 0` *before* checking `L.tok`; `scrobble_link_start:137` derives `L.tok` from ms clock (collision risk); `refresh_now`/`scrobble_link_*` ignore `net_post_hdr_t()` failures (leaving `A.refreshing = 1` / `L.busy = 1` stuck until restart); `on_sent:199` retries `refresh_now()` again when `j->tries > 0`.
  3. `auth_save()` (`38-39`) and `refresh_to_file()` (`89-90`) rename without `fflush` + `fsync`, risking a 0-byte `trakt.auth` and lost single-use refresh tokens on TV power loss. `buf[2048]`/`h[512]` are tight for long JWT tokens.
- **Proposed Change:** Drain `Q`, reset `inFlight = 0`, free/zero `C` in `scrobble_reload()`, and pass `(void *)(uintptr_t)AG` into `on_sent()`. Move `L.busy = 0` past token check; use monotonic `static unsigned lTok`; check `net_post_hdr_t()` return; guard 401/403 refresh to `j->tries == 0`; `fflush` + `fsync` before `rename`; widen `buf` to 4096 / `h` to 1024.
- **Impact & Verification:** Prevents cross-profile Trakt contamination, lost Trakt tokens on power loss, and stuck refresh/link flags. Verify with `tests/scrobble` + two-profile switch test.

#### WI-040 — Pause the 10-second Next Episode countdown when paused during credits
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [player.c](src/screens/player.c#L1696), [player.c](src/screens/player.c#L3217), [player.c](src/screens/player.c#L3244-L3245), [player.c](src/screens/player.c#L3761) (`check_prompt`, `player_tick`, `draw_osd`)
- **Verified Evidence:** Line `3244` pauses intro/recap auto-skip (`&& !paused()`), and `3217` disarms `P.prompt.autoN` on pause for `k == 1 || k == 2`, but **line `3245` omits `&& !paused()` for `k == 3` (Next Episode)** and `check_prompt:1696` arms `autoN = 1` even if already paused — so pausing on the credits card still silently launches the next episode 10 s later.
- **Proposed Change:** Add `&& !paused()` at `1696` and disarm `P.prompt.autoN` on pause for `k == 3` at `3217` (and check `&& !paused()` at `3245`), keeping the Next Episode card ready for OK without auto-advancing.
- **Impact & Verification:** Matches expected TV UX during credits. Test pausing during credits and waiting 15 s.

#### WI-041 — Fix `player_nerd_lines()` `P.curAud` indexing bug, `"off"` subtitle label, 30 fps `late %` bug & `nerds.c` `diskBusy` race
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [player.c](src/screens/player.c#L4329-L4351) (`player_nerd_lines`); [nerds.c](src/ui/nerds.c#L29-L54), [nerds.c](src/ui/nerds.c#L87-L91)
- **Verified Evidence:** **Independently confirmed by 2 Helium agents.**
  1. `player.c:4332` indexes `a[P.curAud]` treating track ID `P.curAud` (`-1` by default, non-contiguous) as an array index instead of matching `a[i].idx == sel` (compare `play_av:2890`), printing `"not reported yet"` or the wrong audio codec/channels.
  2. `player.c:4350` prints `"subtitles  plain"` when `P.curSub` is `"off"` (truthy string!) or picture subtitles; `4329` prints `"125:42"` instead of using `fmt_time()`.
  3. `nerds.c:39` hardcodes `s[i] > 25.0f` for late frames, reporting **`100.0 % late`** whenever 30 fps `pace_feed()` runs! `nerds.c:29,54,87` writes `volatile int diskBusy` outside `diskMu` (data race); `frLast` (`36`) isn't reset across standby (injecting multi-hour worst spikes).
- **Proposed Change:** Resolve `sel` via `a[i].idx == sel`, report `"off"`/`"pictures"`/`"TV-drawn"`/`"plain"`/`"styled"`, use `fmt_time()`, and append compact cache-cap & `P.dts.conv`/DV mode info (within Stats for nerds only — zero HUD chrome). In `nerds.c`, threshold `late` at `1.5f * pace_period() * 1000.0f`, ignore `dt > 5000 ms`, move `diskBusy` inside `diskMu` (pair with **WI-117** zero-I/O `vcs_usage()`).
- **Impact & Verification:** Accurate Stats for nerds telemetry on S90F and race-free disk worker handoff.

#### WI-042 — Fix sticky pre-rev12 `dv81Hls = 0` / `hlsHevcOk = 0` lessons & DV/DTS conversion bugs (ARCHITECTURE.md §13 lead)
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [player.c](src/screens/player.c#L1160-L1294), [player.c](src/screens/player.c#L2142), [player.c](src/screens/player.c#L2776), [player.c](src/screens/player.c#L3161-L3166)
- **Verified Evidence:**
  1. TVs poisoned with `dv81Hls = 0` or `hlsHevcOk = 0` before Rev 12 permanently lose DV 7→8.1 and DTS conversion with no migration or reset.
  2. `dts_conv_tick:1266` checks `strcasestr(h, "dolby")` only — missing `"DV"` (contrast `play_av:2888`), and line `1267` can learn `dv5Hls = 0` on transient `"none"` after 3 s; line `1251` resets `convT0` *before* line `1257` logs `now - convT0` (`0.0 s` always).
  3. `dts_conv_failed:1283-1286`, `choose:2142`, and `player_cast_track:2776` restart conversion without clearing `P.dts.played = 0` (leaving `3151` retrying once a minute forever on broken sound-only fallback, and `2142`/`2776` omit `hls_conv_stop()` + `P.lastPos` fallback).
  4. `player.c:3161-3166` keeps `static char dtsRetried[600]` across the whole session (truncating long signed URLs & blocking retry across replays/settings changes) and sets `deferUntil` even when `P.isHls` or `!hls_conv_available()`.
- **Proposed Change:** Add a one-time migration clearing pre-rev12 `dv81Hls == 0` / `hlsHevcOk == 0` (pair with Settings UI reset in **WI-118**) and clear `dv81Hls`/`dv5Hls` on toggling `dv7Convert` off→on. Share `hdr_is_dv(h)`, wait up to 15 s if `video_hdr()` is `"none"` before learning `dv5Hls = 0`, log `opened in` before resetting `convT0`, clear `P.dts.played = 0` on fallback/track switch, move `dtsRetried` into `P.dts` (`SB_URL_MAX`), and guard `3162` on `!P.isHls && mkv_state(mkv) != MKV_FALLBACK`.
- **Impact & Verification:** Restores DV7/DTS conversion on previously poisoned TVs and stops silent DV5/long-URL retry failures.

#### WI-043 — Fix 6 verified AI-revision seam bugs in `player.c` (`P.skOn` typo, `cache_restart`, `restoreAudio`, `seek_prefetch` statics, chapter snap, Delay Back)
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [player.c](src/screens/player.c#L1441), [player.c](src/screens/player.c#L1580-L1605), [player.c](src/screens/player.c#L2235-L2261), [player.c](src/screens/player.c#L2469), [player.c](src/screens/player.c#L2506-L2515), [player.c](src/screens/player.c#L3198), [player.c](src/screens/player.c#L4300)
- **Verified Evidence:** **Directly spot-verified (`1441`!).**
  1. **`player.c:1441` typo:** `memset(&P.skOn, 0, sizeof P.skOn);` zeroes `P.skOn` (hiding the seek pill!) instead of `P.sk`.
  2. **`cache_restart:2469`:** drops `P.st.rhdrs` and skips `!strncmp(P.st.url, "http", 4)` (contrast `play_stream:2648`).
  3. **`cache_recover:2506, 2513-2515, 3198`:** leaves stale `P.httpSt`; selects `restoreAudio - 1` without setting `P.curAud` / `P.autoAudDone = 1` (so `auto_audio()` immediately overrides the user's audio track!) or waiting for `video_audio_tracks() > 0`.
  4. **`seek_prefetch:1580, 1595`:** static `pfByte`/`pfAt`/`pfDrop` and `at`/`since` persist across `prepare()`/`finish_close()` (can cancel/suppress prefetch on the next stream).
  5. **`commit_seek:1604` & `player_ptr:4300`:** `commit_seek` snaps via `sp_snap()` even when `seek_by()` aligned to a chapter start; `player_ptr` doesn't clamp `hvP * d` to `d - 1` (can trigger `VID_ENDED`).
  6. **`back:2261` (Delay card):** calls `open_tray(4)` without `show_osd(1)`, violating `style_back:2235`'s invariant ("a tray never floats alone").
- **Proposed Change:** Fix all six surgically: `memset(&P.sk, ...)`, unify `cache_restart` proxy call, clear `P.httpSt` & wait for tracks + set `P.curAud`/`P.autoAudDone = 1` on `restoreAudio`, move prefetch statics into `P.vc`, skip `sp_snap` within `0.05 s` of chapter start, clamp `player_ptr` to `d - 1`, and add `show_osd(1)` at `2261`.
- **Impact & Verification:** Closes 6 concrete cross-revision bugs in one clean patch.

#### WI-044 — Close S90F OLED burn-in gaps, 449 KB stack bloat & retry loop in `saver.c` + gentle paused-OSD dimming
- **Priority:** `P1` · **Category:** `QoL / UX` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [saver.c](src/screens/saver.c#L105-L109), [saver.c](src/screens/saver.c#L141-L161), [saver.c](src/screens/saver.c#L186-L194); [player.c](src/screens/player.c#L246), [player.c](src/screens/player.c#L3222-L3236), [player.c](src/screens/player.c#L3656-L3662)
- **Verified Evidence:**
  1. `saver_tv_hold = 1` blocks Samsung's native screensaver, yet `player_paused()` returns `0` when `!P.live || P.failed` — so stuck loading or failed error screens **never trigger our screensaver**, and an empty Continue Watching/Home list (`!n` at `saver.c:109`) returns silently with zero dim while re-querying every 10 s!
  2. `saver.c:106-108` puts `Item all[64]; Item more[64];` (**~449 KB**) on the stack; `saver.c:161` loops every frame if `sb_bg_mid()` still contains `"/background/large/"`; `saver.c:186` caps dim at 22% (78% brightness); `saver.c:194` misaligns single-digit 12-hour hours (`"9"`).
  3. While paused, `player.c:3236` keeps bright white controls + top-right clock (`playerClock`) at 100% brightness indefinitely until screensaver triggers.
- **Proposed Change:** Add `player_active_playing()` for `saver.c:144`; fall back to `dimOn = 1` when `!n` in `start()` (ramping gently to `0.45` over 10 min); add `triedMid` guard; move `all`/`more` off stack; right-align single-digit 12 h hours. In `player.c`, gently dim paused OSD/clock to ~0.35 after 60 s idle with no key press (waking instantly on any key — preserving SPEC R2/R3).
- **Impact & Verification:** Protects the 55" S90F OLED on paused, failed, loading, and offline screens and removes 449 KB stack risk.

#### WI-045 — Fix `pics_tex_drop()` GPU leak, `extAss` RAM retention, O(N²) `col_add()`/tray churn & redundant `creditsOff` flash writes
- **Priority:** `P1` · **Category:** `Memory/I/O` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [player.c](src/screens/player.c#L691-L797), [player.c](src/screens/player.c#L1378-L1380), [player.c](src/screens/player.c#L1794), [player.c](src/screens/player.c#L1992-L2012), [player.c](src/screens/player.c#L2571-L2573), [player.c](src/screens/player.c#L2802)
- **Verified Evidence:** `finish_close()` (`2802`) and `prepare()` (`2571`) omit `pics_tex_drop()` (leaking PGS/VobSub VRAM textures after exiting a film); `extAss` (multi-MB styled anime script) stays pinned after `subs_off()`/`set_emb_sub()`/`prepare()`; `col_add()` (`1794`) reallocates `TItem` (~1.9 KB) by `+1` unchecked per row (O(N²) tens-of-MB copies on 200-subtitle trays); `tray_data()` (`1992, 2012`) runs O(N²) `subs_lang_canon()` scans on every arrow key; `sk_finish()` (`1378-1380`) calls `store_set("creditsOff_...")` even when unchanged, bumping `store_serial()` and forcing a `state.json` write every episode.
- **Proposed Change:** Call `pics_tex_drop()` in `prepare()`/`finish_close()`; free `extAss` in `subs_off`/`set_ext_sub`/`set_emb_sub`/`prepare`; add doubling `cap` + NULL check to `TCol`/`col_add()`; precompute canonical language counts in 1 pass; guard `store_set(lk, v)` with `strcmp`.
- **Impact & Verification:** Reclaims MBs of GPU/RAM, makes huge subtitle trays instant, and cuts redundant flash writes on episode opens.

#### WI-046 — Remove per-frame `player.c` CPU hotspots (`info_update` R3 dead tech chips, `getenv`, `store_get`, `text_width`, paused `mkv_lines_at`)
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [player.c](src/screens/player.c#L371-L378), [player.c](src/screens/player.c#L841-L857), [player.c](src/screens/player.c#L2904-L2932), [player.c](src/screens/player.c#L3092-L3121), [player.c](src/screens/player.c#L3248), [player.c](src/screens/player.c#L3366-L3426), [player.c](src/screens/player.c#L3726-L4424)
- **Verified Evidence:** **Independently confirmed by 2 Helium agents.** `info_update()` (`3248`) runs every frame and calls `play_av()` at 2 Hz (locking `mkv->mu` via `aud_list()` + `text_width()`) rebuilding `P.chip[8]` **even though SPEC R3 removed stream tech chips from the OSD** (only phone cast `player_cast_chips()` reads them); `getenv("SB_PREV_LOG")` (`3092`) + `np_tick`/`coll_next_check` run every frame (even when `!P.open`); `scrobble_player()` runs every frame even when `!P.live`; `film_heavy()` formats 2 KB at 10 Hz; ~8 `store_get()` calls run every frame; `draw_subs_lines()` locks `mkv->mu` every frame even while paused and `draw_mkv_line()` re-measures `text_width()` every frame; tray/style labels re-measure every frame; `draw_tray:3963` keeps a private wall clock instead of `app_dt()`.
- **Proposed Change:** Build `P.chip` lazily only inside `player_cast_chips()` (zero 2 Hz TV work!); cache `SB_PREV_LOG`; gate `np_tick`/`coll_next_check` behind `P.open`; throttle `scrobble_player()` to 2 Hz + transitions; memoize `film_heavy()` and player settings by `store_serial()`; skip `mkv_lines_at()` lock when paused at unchanged `(t, subDelay, generation)` and memoize `draw_mkv_line()` + tray/style widths; use `app_dt()`.
- **Impact & Verification:** Lowers steady-state UI CPU load and removes 2 Hz + 60 Hz `mkv->mu` contention. Measure `[feed]` `drawing %` on `GoT S1E4`.

#### WI-047 — Fix `pstudio.c` live `store_preview()` bleed from Settings demo, stale glass key & greyed-row parity
- **Priority:** `P2` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [pstudio.c](src/screens/pstudio.c#L121-L122), [pstudio.c](src/screens/pstudio.c#L260-L382), [pstudio.c](src/screens/pstudio.c#L438-L440)
- **Verified Evidence:** `pstudio_demo_draw()` (`438-440`) temporarily flips `PS.on = 1`, writing cycling overrides into **global `store_preview()`** without clearing them afterward — leaking flickering fake preference values into live Settings! On `C_SUBS`, `PS.layFix` only greys `Styled subtitles` (leaving inapplicable Size/Position/Color/Outline/Font interactive, unlike `player.c:2031-2033`); `glass_tex()` (`292`) keys only on `GLuint bt` (stale blur if GL reuses ID); `st_item_draw()` (`326`) recomputes `choices()`/`fit_px()` every frame; `next_draw:382` uses `"S1 E2"` vs `"S1 · E2"`.
- **Proposed Change:** Suppress/sandbox `store_preview()` during `PS.demo`, expose `player_sub_scope()` for full greyed-row parity, check `PS.art` string in `glass_tex()`, cache stepper layout in `SItem`, and align `"S1 · E2"`.
- **Impact & Verification:** Eliminates Settings preference bleed from the Player Studio preview tile and aligns Player Studio controls with real playback.

#### WI-048 — Stop `credits.c` caching 500 KB+ raw TMDB JSON & fix `parental.c` reveal-frame I/O / bad-200 cache poisoning
- **Priority:** `P2` · **Category:** `Memory/I/O` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [credits.c](src/core/credits.c#L34), [credits.c](src/core/credits.c#L55-L58); [parental.c](src/core/parental.c#L21-L28), [parental.c](src/core/parental.c#L50-L57)
- **Verified Evidence:** `credits.c` saves & synchronously main-thread parses entire raw 500 KB–1 MB TMDB `aggregate_credits` JSONs even though only `<= 60` `Credit` structs are used (and doesn't strip `:season:ep` suffixes). `parental.c:57` runs synchronous `fopen`/`fscanf` right on the video-reveal frame, writes non-atomically (`27-28`), caches corrupt/HTML HTTP 200 responses (`j == NULL`) for 3 days (`50`), and doesn't restrict filename chars after `"tt"` to digits.
- **Proposed Change:** Cache only the compact `<= 60` extracted `Credit` entries (stripping `':'` suffixes); in `parental.c`, require `j != NULL`, validate digits after `"tt"`, write `.tmp` + `rename`, and read off the reveal frame (pre-warm on Detail open or async helper).
- **Impact & Verification:** ~50× smaller credits disk cache, zero reveal-frame disk I/O, and no 3-day cache poisoning.

#### WI-049 — Tighten `player.c` modal key routing, `np_tick` gating, `MAXROW` 64-ep cap, UTF-8 truncation & `src_choose` resume
- **Priority:** `P2` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [player.c](src/screens/player.c#L119), [player.c](src/screens/player.c#L335), [player.c](src/screens/player.c#L1756), [player.c](src/screens/player.c#L1915), [player.c](src/screens/player.c#L1961), [player.c](src/screens/player.c#L2063-L2067), [player.c](src/screens/player.c#L2283-L2287), [player.c](src/screens/player.c#L2338-L2344)
- **Verified Evidence:** `K_REW`/`K_FF` seek behind open trays/Delay/Style/Live Hub (`2287`); `K_PLAY`/`K_PAUSE` leak behind Live Hub (`2283-2285`); `np_tick()` starts background `mkv_open_keys()` at 80% even while buffering or converting (`1756`); `src_choose()` passes `video_time()` (0 while buffering/erroring) instead of `P.lastPos` (`1961`); `src_tabs()` `%.36s` can slice UTF-8 addon names (`1915`); `MAXROW = 64` drops episodes 65+ in long anime seasons (`2063-2067`); Season 0 Specials treat S1E1 as Next Episode (`2338`); `fed_by_app()` stays stuck at 30 fps after relay fallback because it omits `!P.relayOff` (`335`).
- **Proposed Change:** Restrict `K_REW`/`K_FF` to modes `0/1/3` and `K_PLAY*` to `mode != 6`; require `VID_PLAYING && !P.dts.conv && ahead >= 20` in `np_tick()`; use `video_time() > 0 ? video_time() : P.lastPos` in `src_choose()`; UTF-8-safe truncation; dynamically grow/window `P.tray.row` past 64 episodes; require `P.season > 0` for cross-season `nxt`; check `P.relay[0] && !P.relayOff`.
- **Impact & Verification:** Cleaner modal remote control, zero competing prefetch during stalls, intact long anime episode trays, and reliable source-switch resume.

#### WI-050 — High-leverage Samsung remote Player QoL bundle (strictly faithful to SPEC R2–R5) + dead-code cleanup
- **Priority:** `P2` · **Category:** `QoL / UX` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [player.c](src/screens/player.c#L126-L182), [player.c](src/screens/player.c#L356), [player.c](src/screens/player.c#L2023-L2145), [player.c](src/screens/player.c#L2212-L2318), [player.c](src/screens/player.c#L3222-L3238), [player.c](src/screens/player.c#L3658), [player.c](src/screens/player.c#L4303-L4497); [nerds.c](src/ui/nerds.c#L91)
- **Verified Evidence & High-Value QoL Improvements:**
  1. **VOD `CH+`/`CH-` chapter skip (`2305-2318`):** Currently unused outside Live TV — bind to `chap_jump(+1/-1)` when `!live_title() && chapters_on()` (zero HUD clutter!).
  2. **Speed-aware `ENDS AT` (`3658`):** Divide `(d - video_time()) / plRate` (and include `plRate` in `sMin` cache check).
  3. **Live Delay card acceleration + inline Reset (`2212-2226, 4470-4497`):** Ramp 0.25 s → 0.5 s → 1.0 s on hold and expose inline `Reset (0.00 s)` when `P.subDelay != 0`.
  4. **Accidental credits-scrub guard (`3238`):** Require ~3 s of continuous playback inside credits before `mark_watched()` so accidental scrubs past 95% don't wipe Continue Watching; save local progress on paused seek commit.
  5. **Inspect paused frame cleanly (`2269`):** 1st `Back` while paused with OSD visible hides OSD (letting you view frame/subtitles); 2nd `Back` exits film.
  6. **60 fps UI when paused or in Player Studio (`356`),** don't stick `subTab` on Player Studio (`2107`), close Audio tray with toast when restarting DTS conversion (`2140-2145`), fix Style card pointer/RTL parity (`2246, 4303`), shift Stats for nerds clear of top-left pills (`nerds.c:91`), and prune ~20 verified dead fields/branches (`P.ssOn`, `ss_exit`, `P.focFadeAt`, `P.aspRefreshAt`, `P.tray.armed`, `P.next_`, `PPrompt.nmk`, `cv`, duplicate decls in `player.h:38-39`, `stalled()` `seenOpen` reset).
- **Proposed Change:** Implement each surgical improvement preserving SPEC R2/R3/R4/R5 layout and aesthetics identically.
- **Impact & Verification:** Noticeably sharper S90F remote ergonomics and a leaner, cleaner `player.c`.

---

### Section E — Local Proxy, DTS/DV Converter, P2P Torrents & USB
*Files: `src/core/{hproxy.c,hproxy.h,p2p.c,p2p.h,usb.c,usb.h}`, `tools/dts/sbdts.c`*

#### WI-051 — Move `hproxy.c:conv_unref()` cleanup (`lanes_join` 15 s timeout + `D->close`) off the drawing thread
- **Priority:** `P0` · **Category:** `Latency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [hproxy.c](src/core/hproxy.c#L150-L154), [hproxy.c](src/core/hproxy.c#L236-L239), [hproxy.c](src/core/hproxy.c#L261-L262), [hproxy.c](src/core/hproxy.c#L279-L282) (`conv_unref`, `lanes_join`, `hls_conv_start`, `hls_conv_stop`)
- **Verified Evidence:** `hls_conv_stop()` runs on the main drawing thread and calls `conv_unref(c)` directly. When `refs` drops to 0, it synchronously calls `D->close(c->src)` and `lanes_join(&c->rd)` — joining `lane_warm` threads with **15 s HTTP timeouts** right on the UI thread, capable of tripping the freeze watchdog!
- **Proposed Change:** Set `c->dead = 1` atomically before unref, and when `last == 1` spawn a detached small-stack cleanup thread to run `D->close`, `lanes_join`, `net_range_free`, `free(ring)`, `pthread_mutex_destroy`, and `free(c)`.
- **Impact & Verification:** Eliminates multi-second/15 s UI freezes on pressing Back or switching away from DTS/TrueHD/DV7 conversions on slow/dead hosts.

#### WI-052 — Fix `hproxy.c:rd_read()` hard `-1` failure on short forward hops (`512 KiB .. 1 MiB`)
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [hproxy.c](src/core/hproxy.c#L172-L197) (`rd_read`)
- **Verified Evidence:** **Directly spot-verified in live source.** When `r->len > 0` and `pos - end < 1 MiB` (`174`), `rd_read` sets `at = end`. On initial/post-seek reads (`contig <= 2`), `want` is only `512 KiB` (`175`), or a server returns a short read. If `pos >= end + g`, line `196` immediately returns **`-1` (hard I/O error)** to FFmpeg on a completely healthy stream!
- **Proposed Change:** Only bridge from `end` when `pos - end < want && want <= r->cap / 2` (or loop reading until `pos` falls inside `[r->start, r->start + r->len)` respecting `r->stop`).
- **Impact & Verification:** Eliminates spurious converter open/seek failures on 512 KiB–1 MiB forward skips. Unit-test `rd_read` with a 700 KiB forward skip after offset 0.

#### WI-053 — Fix `hproxy.c` `lanes_read()` cancellation, `conv_serve` overflow/`-1.ts`/uninit `st`, `EINTR`, `start()` lock & `NENT = 8` active-tap eviction
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [hproxy.c](src/core/hproxy.c#L28), [hproxy.c](src/core/hproxy.c#L36), [hproxy.c](src/core/hproxy.c#L80-L86), [hproxy.c](src/core/hproxy.c#L146-L169), [hproxy.c](src/core/hproxy.c#L291), [hproxy.c](src/core/hproxy.c#L308-L360), [hproxy.c](src/core/hproxy.c#L395-L430)
- **Verified Evidence:** *(Note: our direct source check confirmed `mkv_tap_open` DOES take a ref under `mu` at `hproxy.c:64`/`mkvsubs.c:1201`, so `tap->open` is NOT a UAF — these are the verified real bugs in `hproxy.c`:)*
  1. `lanes_read()` spawns up to 3 × 4 MiB transfers (15 s timeout each) ignoring `r->stop` and discards lanes 1–2 if lane 0 returns short (`166`).
  2. `send_all:36` and `serve:353` don't retry `EINTR` (a `SIGPROF` profiler tick kills active streams!); `conv_serve:311-313`, `on_hdr:84`, `serve:360` accumulate `k += snprintf(...)` without clamping (heap overflow if truncated); `conv_serve:317-318` lets `/h/1/-1.ts` enter `all.ts` mode; `conv_serve:335` leaves `sbd_stats st` uninitialized; `on_hdr:80` omits `viaFin` retry on `status == 0`.
  3. `hproxy_url:424` advances `entAt % NENT (8)` and unconditionally calls `ent_untap(e)` — silently evicting an active `own == 1` tapped film slot after 8 auxiliary URL registrations (causing 404s on subsequent seeks!). `start()` (`395-404`) reads/writes `lsock`/`port` without `mu`. `send_watch()` (`291`) uses 250 ms poll steps (lowering to 50 ms speeds up seek cancellation).
- **Proposed Change:** Check `r->stop` in `lanes_read()` (use cancellable fetch); retry `EINTR` in `send_all`/`recv`; clamp all `snprintf` offsets; reject `seg < 0` unless `"all.ts"`; zero-init `st = {0}`; retry `viaFin` on `status == 0`; bump `NENT` to 16 and skip evicting active `own == 1` / most-recently-served slots; guard `start()` with `mu`; shrink `send_watch` poll to 50 ms (and shrink `RING_BIG` on low memory if idle).
- **Impact & Verification:** Prevents signal-killed streams, heap overflows, seek 404s after 8 URL registrations, and 15 s wasted lane downloads.

#### WI-054 — Fix `p2p.c` `rm_later` `cacheDir` race (can delete active cache!) & remote torrent stale-callback mixup
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [p2p.c](src/core/p2p.c#L282), [p2p.c](src/core/p2p.c#L306-L317), [p2p.c](src/core/p2p.c#L386-L422) (`rm_later`, `watch_usb`, `remote_ask_stats`, `on_remote_stats`, `on_remote_create`, `remote_pump`)
- **Verified Evidence:** `rm_later()` (`306-307`) reads `cacheDir` unlocked on a detached thread 5 s later while `engine_start()`/`watch_usb()` overwrite it via `snprintf` — a torn read fails `strcmp` and deletes the *live* cache directory! `remote_ask_stats()` (`386`) uses non-standard `void*` arithmetic and neither `on_remote_stats` nor `on_remote_create` checks a generation token (switching remote torrents A → B within 6 s mixes A's file index into B's `RM.ih`), and `remote_pump` fires overlapping polls.
- **Proposed Change:** Guard `cacheDir` with a mutex; add monotonic `RM.gen` checked by `on_remote_stats`/`on_remote_create`; track `RM.liveInflight`.
- **Impact & Verification:** Stops live torrent cache deletion during USB relocation and eliminates cross-torrent URL mixups.

#### WI-055 — Fix `p2p.c` double `E->stats()`, `A.rate` bias, `usable_dir` flash wear, 532 KB `.bss`, `p2p_resolve` parsing & `nice 5`
- **Priority:** `P2` · **Category:** `Memory/I/O` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [p2p.c](src/core/p2p.c#L153-L171), [p2p.c](src/core/p2p.c#L280), [p2p.c](src/core/p2p.c#L390), [p2p.c](src/core/p2p.c#L409-L436), [p2p.c](src/core/p2p.c#L485-L508), [p2p.c](src/core/p2p.c#L584-L596)
- **Verified Evidence:** `p2p_pump` calls `E->stats()` twice + `statvfs()` on the drawing thread (`584-585, 487-490`); `A.rate` starts at 0 so the first EMA sample under-reports by 60% (false `"Slow source"` warnings); `usable_dir()` writes+unlinks 64 KB to flash on every engine restart; two `static sbe_file files[512]` pin **532 KB of `.bss`** even if P2P is unused; `p2p_resolve()` skips `"p2p://"` check, matches `&str=` as `tr=`, and skips `isxdigit` before `hexval`; `engine_start:280` sets libtorrent to `nice 5` (same priority inversion Rev 10 fixed in `hproxy.c`).
- **Proposed Change:** Reuse `st` between `584` and `watch_room`; seed `A.rate = r` on first sample; cache flash probe once per process; heap-allocate `files` transiently during resolve; validate `p2p://`, query delimiter, and `isxdigit`; keep libtorrent network I/O at `nice 0` on `cpus <= 2`.
- **Impact & Verification:** Saves 532 KB permanent `.bss`, cuts flash writes & duplicate engine locks, and stops false `"Slow source"` notices.

#### WI-056 — Fix `usb.c` 3 s `/proc/mounts` polling, `seen = serial` race, `,ro` check & 10 s main-thread `p2p_storage_ctx()`
- **Priority:** `P2` · **Category:** `Memory/I/O` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [usb.c](src/core/usb.c#L46), [usb.c](src/core/usb.c#L117), [usb.c](src/core/usb.c#L288-L292)
- **Verified Evidence:** `usb_pump:292` sets `seen = serial`, masking a concurrent drive plug/unplug; calls `store_get("", "false")` every 1 s when no drive is attached (`291`) and `p2p_storage_ctx()` every 10 s on the drawing thread (`288`); watcher wakes every `LOOK_S = 3 s` forever parsing `/proc/mounts` even during 4K movies; `from_mounts:117` misses `,ro` / `,ro,`.
- **Proposed Change:** Keep `seen = s`; gate `store_get` on `h != 0` and `p2p_storage_ctx()` on `s != seen`; raise `LOOK_S` to 10–15 s during playback; properly detect `,ro`.
- **Impact & Verification:** Cuts background `/proc/mounts` + Tizen storage IPC 3–5× and fixes unplug-masking race.

#### WI-057 — (`C + Assets/Build` — `libsbdts.so`) Fix `sbdts.c` 1-byte OOB in `find_cluster()`, `LOOK = 4` B-pyramid DTS risk & soft-float HDR preview loop
- **Priority:** `P2` *(P1 for heavy DV7/TrueHD/DTS remux users)* · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C + Assets/Build` *(requires rebuilding `libsbdts.so` and adding `res/libsbdts.so` to `repack_tpk()`)*
- **Location:** [sbdts.c](tools/dts/sbdts.c#L43), [sbdts.c](tools/dts/sbdts.c#L104-L107), [sbdts.c](tools/dts/sbdts.c#L141-L181), [sbdts.c](tools/dts/sbdts.c#L261-L268), [sbdts.c](tools/dts/sbdts.c#L308), [sbdts.c](tools/dts/sbdts.c#L364-L405), [sbdts.c](tools/dts/sbdts.c#L472), [sbdts.c](tools/dts/sbdts.c#L546-L582)
- **Verified Evidence:** `find_cluster:399` reads `b[o + 1]` 1 byte OOB when `o == got - 1`, reads a full 1 MiB upfront without checking `s->stop`; `LOOK = 4` overflows on B-pyramid HEVC remuxes (`DTS > PTS` stutter/desync); `prev_frame:546-552` runs soft-float matrix math + divides per pixel for HDR thumbnails; `next_sc` scans 10 MB/s HEVC byte-by-byte instead of `memchr`; 32 KB `avio` emits ~400 `poll+send`/s at 100 Mbps and flushes on `EPIPE`; `pmt_fix:141` skips `(t[3] & 0x30) == 0x30`; `av_log_set_level` mutated unsynchronized.
- **Proposed Change:** Bounds-check `o + 1 < got`, read 64–128 KB chunks checking `s->stop`, bump `LOOK` to `8`, convert HDR `prev_frame` to Q12/Q14 integer math, use `memchr` in `next_sc`, bump `avio` to 64–128 KB, skip flush on `EPIPE`, accept `t[3] & 0x10` in `pmt_fix`, and `pthread_once` `av_log_set_level`.
- **Impact & Verification:** Fixes OOB read, B-pyramid remux DTS glitches, slow unindexed seek cancel, and cuts ARMv7 HDR preview & converter syscall overhead.

---

### Section F — Seek Previews & Lighter-Source Verification
*Files: `src/core/{seekprev.c,seekprev.h,prevsrc.c,prevsrc.h,prevspike.c,prevspike.h}`, `src/ui/strip.h`*

#### WI-058 — Eliminate `c->mu` holds during `cache_save()` (8–96 MiB JPEG clone + `mkdir`) & `sp_reload()` (full `.sp` flash read)
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [seekprev.c](src/core/seekprev.c#L586-L591), [seekprev.c](src/core/seekprev.c#L637-L644), [seekprev.c](src/core/seekprev.c#L689-L734), [seekprev.c](src/core/seekprev.c#L820), [seekprev.c](src/core/seekprev.c#L856), [seekprev.c](src/core/seekprev.c#L1076) (`cache_save`, `sp_cache_write`, `sp_reload`)
- **Verified Evidence:** `cache_save()` holds `c->mu` while calling `mkdir()`, walking `0..nk` twice, and `malloc`+`memcpy`-ing **every cached JPEG (8 MiB on nice-10 checkpoints; 16–96 MiB on pause/close/stop)** + `pthread_create()` — blocking `ui_lock()`, running synchronously on the UI thread on pause/close, and doubling peak RAM! `sp_reload()` holds **both `gmu` and `c->mu`** across reading the entire multi-MB `.sp` file from flash (`kept_read`) + `utime()`.
- **Proposed Change:** Store JPEGs in tiny immutable refcounted `PicBuf` objects so `cache_save()` only bumps refcounts in microseconds under `c->mu` (zero `malloc`/`memcpy`, zero RAM doubling), cache `cache_dir()` off-lock, check `!spMemLvl` before retrying `saveAgain`, and unlock `gmu`/`c->mu` during `sp_reload()`'s flash I/O.
- **Impact & Verification:** Eliminates `ui_lock()` stalls on pause/checkpoint/close/cast-reload and cuts peak RAM during saves by 16–96 MiB. Verify zero `[seekprev] the drawing thread waited` warnings.

#### WI-059 — Fix `prev/` disk cache collapsing to ~20 MB whenever 1 GB `vcache` fills TV storage (`40 MiB` vs `192 MiB` clash)
- **Priority:** `P0` · **Category:** `Memory/I/O` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [seekprev.c](src/core/seekprev.c#L609-L616), [seekprev.c](src/core/seekprev.c#L645-L652), [seekprev.c](src/core/seekprev.c#L690-L694); cross-ref [vcstore.c](src/core/vcstore.c#L24) (`CACHE_FREE_MIN`, `cache_trim`, `sp_import`, `SPACE_FLOOR`)
- **Verified Evidence:** **Directly spot-verified in live source (`seekprev.c:649`).** `cache_trim()` computes `cap = free_bytes / 10` from **remaining** free space (not `fr + prevTotal`) with a `40 MiB` TV floor against `vcache`'s `192 MiB` `SPACE_FLOOR`! When the default 1 GB `vcache` fills flash down to ~200 MB free, `prev/`'s cap shrinks to **~20 MB**, wiping almost every film's cached thumbnails while eating into `vcache`'s 192 MiB OS reserve! Furthermore, `cache_trim()` runs up to **64 full `opendir`/`readdir`/`stat` passes**, matches `.sp.tmp`, misses `.kt`/`.ref` sizes/orphans, and `sp_import()` skips `cache_free()`/`cache_trim()`.
- **Proposed Change:** Align TV `CACHE_FREE_MIN` with `vcache`'s 192 MiB floor; compute `cap` from `fr + prevTotal` (holding a modest retention minimum like `min(CACHE_MAX, 64 MiB)` unless `fr < CACHE_FREE_MIN` itself is breached); rewrite `cache_trim()` as a single `opendir` pass + `qsort` by `st_mtime` cleaning stale `.tmp`/orphaned `.ref` and accounting for `.kt`; gate `sp_import()` on `cache_free()` + `cache_trim()`.
- **Impact & Verification:** Stops 1 GB `vcache` from silently wiping thumbnail history, protects TV free space, and replaces 64 directory scans with 1.

#### WI-060 — Fix LIFO `wantRgb[]` priority inversion, 5×/frame lock+broadcast spam (300×/s), 389 KB RGB copies & UI-thread JPEG decode/bar scan
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [seekprev.c](src/core/seekprev.c#L546-L549), [seekprev.c](src/core/seekprev.c#L925-L952), [seekprev.c](src/core/seekprev.c#L982-L1044); [player.c](src/screens/player.c#L455-L493) (`decode_run`, `want_add`, `tex_out`, `preview_frames`)
- **Verified Evidence:** `decode_run` pops `wantRgb[]` LIFO (`546`), yet `preview_frames()` (`player.c:492`) requests `mid → inner → outer` *after* `sp_prefetch()`, **inverting priority so outer tiles unpack first and the center target last!** While any tile waits (even when `spMemLvl >= 2` pauses `decode_run`), `preview_frames()` takes `ui_lock(c)` 5×/frame and calls `pthread_cond_broadcast` up to **300×/s**. Both `tex_out:943` and `decode_run:548` do a redundant **389 KB `malloc`+`memcpy`+`stbi_image_free`** after `stbi_load_from_memory()`; `draw_unpack_ok()` lets an ~8 ms UI-thread JPEG decode run every `12 ms` (every single 60 fps frame!); and `bars_learn()` scans 130K pixels on the UI thread with a pointer-keyed `seen[16]` ABA bug.
- **Proposed Change:** Pass `px` directly into `ring_put()` (zero 389 KB copy); add single-lock `sp_get_strip()` pushing `outer → inner → mid` only when unqueued and `!spMemLvl >= 2`; widen `draw_unpack_ok()` cooldown (or unpack JPEGs on a lightweight worker so 4K FFmpeg decodes don't block neighbor unpacks); move `bars_learn()` into `decode_run` with `barSeen` inside `Ctx`.
- **Impact & Verification:** Restores center-first preview arrival, removes 8–10 ms UI scrub hitches, cuts `c->mu` locks 5×, and halves JPEG unpack heap churn.

#### WI-061 — Move `/proc/meminfo` × 4, `fprintf()`, nested `mkv_dead()` & O(K·N) `mem_thin()` out from under `c->mu`
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [seekprev.c](src/core/seekprev.c#L155-L161), [seekprev.c](src/core/seekprev.c#L368-L480), [seekprev.c](src/core/seekprev.c#L503-L543), [seekprev.c](src/core/seekprev.c#L578-L596) (`tv_frame_room`, `mem_thin`, `decode_run`, `fetch_run`)
- **Verified Evidence:** `decode_run` holds `c->mu` across `tv_frame_room()` (3–4 uncached `/proc/meminfo` + `/proc/self/status` reads), O(evicted × nk) `mem_thin()` (up to 360K iterations at nice 10), and >12 `fprintf(stderr)` calls (hitting `applog` locks); `fetch_run` calls `mkv_key_where()`/`mkv_dead()` inside `c->mu`, nesting `MkvSession->mu` inside `c->mu`.
- **Proposed Change:** Evaluate `tv_frame_room()` off-lock throttled to 0.5–1 s (pairing with WI-009 cached `MemTotal`); single-pass sort in `mem_thin()`; copy log values out before `fprintf`; call `mkv_dead()` before locking `c->mu`.
- **Impact & Verification:** Eliminates procfs/logging/nested-lock `ui_lock()` stalls under 4K remux playback.

#### WI-062 — Enforce `c->jpgMax` on disk load/reuse, fix `c->got` double-counting & allocate `W×H` (not square `W×W`) preview textures
- **Priority:** `P1` · **Category:** `Memory/I/O` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [seekprev.c](src/core/seekprev.c#L48), [seekprev.c](src/core/seekprev.c#L564), [seekprev.c](src/core/seekprev.c#L657-L669), [seekprev.c](src/core/seekprev.c#L902-L908), [seekprev.c](src/core/seekprev.c#L944-L945), [seekprev.c](src/core/seekprev.c#L984-L985), [seekprev.c](src/core/seekprev.c#L1263-L1267)
- **Verified Evidence:** **Independently confirmed by 2 Helium agents.** `tex_out:944` allocates square `480×480` RGB textures (~13.8 MiB GPU RGBA across 15 slots), wasting **44–58% VRAM (~6 MiB)**, and on portrait videos (`H > 480`) recreates textures every single frame (`texH < H` loop!); Tizen also leaves slots `0..2` unused. Meanwhile `kept_read`/`cache_merge`/`reuse_check` load all JPEGs before enforcing `c->jpgMax`, and `mem_thin()` + `sp_focus()` revival double-counts `c->got`.
- **Proposed Change:** Allocate exact `W × H` textures (clamping `h2 <= 1024`), reuse slots `0..NTEX-1` on Tizen, enforce `maxBytes` inside `kept_read()`/`reuse_check()` before allocating, and track `liveGot` (or decrement `c->got` on revival).
- **Impact & Verification:** Reclaims ~6 MiB VRAM, fixes portrait texture thrash, caps `.sp` load RSS on 1.5–2 GB TVs, and keeps save counters accurate.

#### WI-063 — Guard `vfy_run()` against dual 4K decoders/96 MB bursts, fix `sp_verify_*` UAF & stop `sp_player_tick()` corrupting `.kt` on disk
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [seekprev.c](src/core/seekprev.c#L839-L847), [seekprev.c](src/core/seekprev.c#L1073-L1100), [seekprev.c](src/core/seekprev.c#L1159-L1209), [seekprev.c](src/core/seekprev.c#L1277-L1280) (`sp_player_tick`, `sp_source_*`, `vfy_run`, `sp_verify_*`)
- **Verified Evidence:**
  1. `sp_verify_start()` assigns `vf = v` *after* `pthread_create` without `vfMu`; `sp_verify_state()` reads `vf` unlocked and `v->off` *after* unlocking `vfMu` (**UAF** if `sp_verify_reset()` frees `v`!).
  2. `vfy_run()` (`1203`) opens **two simultaneous 4K decoders** on TVs ≥ 2.5 GB ignoring `spMemLvl` and downloads up to 96 MB unthrottled without checking `spHold`/`sp_metered()`/buffering/`v->gone` between pairs; a single transient `tv_frame_room() == 0` permanently rejects a valid lighter copy.
  3. On promotion (`840`), `a->kt[i] += srcOff` mutates `a->kt[]` in place, so later `cache_save(a)` writes film-shifted (even negative!) timestamps into the copy's `.kt` file on disk, while leaving `a->anchor` unshifted; `sp_source_ready()` can stall forever on 1 missing keyframe; `sp_source_made`/`source_window` bypass `ui_lock()`; `sp_source_stop` omits `!c->loadWant`.
- **Proposed Change:** Guard all `vf` accesses + `v->off` copy under `vfMu`; decode film/copy sequentially under memory pressure & pause/check `v->gone` between pairs; store `double ktOff` and subtract it in `cache_save()`, re-anchoring `a->anchor` on promotion; relax `sp_source_ready()` to center + inner pair; use `ui_lock()` and `!c->loadWant`.
- **Impact & Verification:** Eliminates `sp_verify_*` UAF, prevents OOM/stalls during copy verification, and stops corrupting `.kt` disk caches.

#### WI-064 — Fix `prevsrc.c` start-then-cancel waste, rounded-size dedup & edition scoring; stop `fetch_run` idle 200 ms `pick()` storms
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [prevsrc.c](src/core/prevsrc.c#L20-L34), [prevsrc.c](src/core/prevsrc.c#L51-L95); [seekprev.c](src/core/seekprev.c#L367-L395), [seekprev.c](src/core/seekprev.c#L443-L492)
- **Verified Evidence:**
  - `prevsrc.c:67-68` starts `sp_source_start()` (5+ threads!) *before* checking `filmUrl`/2.5× ratio, then immediately cancels it; `on_part:55` deduplicates on rounded display size (`"1.5 GB"` drops H.264/correct-cut alternatives!); `PS.filmSize` stays `0` if unknown on open; `light()` fails to reject `vp9`/`vp8`/`hi10`/`sample` or prefer matching edition (`extended`/`director`/`imax`) & 8-bit H.264 over 10-bit HEVC.
  - `seekprev.c:394`: all 4 `fetch_run` threads wake every 200 ms running `pick()` under `c->mu` even when parked/exhausted/held; `multi`/`aimRounds` loops ignore `c->stop` (running up to 60 s after `sp_source_stop()`); `NR_OK && got == 0` trips `went_busy()` and permanently latches `c->deferFill = 1`.
- **Proposed Change:** Reorder `ps_want()` checks, dedup by URL/filename, add `ps_film_size()`, filter unsupported codecs & score editions; gate `pick()` behind lane/backoff/hold checks and sleep indefinitely when parked, check `c->stop` in `aim`/`multi`, don't trip `went_busy` on `NR_OK`, and add a 60 s retry for `deferFill`.
- **Impact & Verification:** Faster lighter-copy adoption, zero idle 20/s `pick()` lock storms, prompt stop, and recovery from transient network blips.

#### WI-065 — Cut checkpoint write amplification, fix `warm_start()`/`lowTv` 1080p churn, deduplicate `libsbdts.so` loader & kill 4,500 locks/s in `reuse_check()`
- **Priority:** `P2` · **Category:** `Memory/I/O` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [seekprev.c](src/core/seekprev.c#L80-L97), [seekprev.c](src/core/seekprev.c#L512-L591), [seekprev.c](src/core/seekprev.c#L694-L736), [seekprev.c](src/core/seekprev.c#L829-L834), [seekprev.c](src/core/seekprev.c#L1243-L1262); [prevspike.c](src/core/prevspike.c#L48-L87)
- **Verified Evidence:** Checkpoints rewrite immutable `.kt`/`.ref` and `.sp` at 5/10/20/40/80/160... (~2.6× flash write amplification); `warm_start()` opens 3 TLS connections even when fully disk-cached and `sp_close()` never drains `pool[]`; `lowTv` closes/reopens decoder per frame even on 720p/1080p SDR; `jw()` starts `cap = 0` and stores truncated JPEGs on OOM; cropped widescreen decodes frame 0 twice; `decode_run` runs at `nice 0` even on 1-core TVs; `seekprev.c` & `prevspike.c` duplicate `dlopen("libsbdts.so")` with non-atomic `apiKnown` fences; `reuse_check()` takes **4,500 `c->mu` locks/s** (and falsely rejects `480×200` CinemaScope when `hSet == 0` + unlocked `c->stop`).
- **Proposed Change:** Save `.kt`/`.ref` once; drain `pool[]` in `sp_close()`; only close per-frame decoder when `srcPx > SP_BIG_PX`; prealloc `jw` 24 KiB with OOM flag; `nice 5` on 1-core TVs; unify `prev_api()` with acquire/release atomics; take `c->mu` once/sec in `reuse_check()` and adopt `H` when `!hSet`.
- **Impact & Verification:** >50% fewer thumbnail flash writes, 4,000× fewer cross-release poll locks, cleaner `libsbdts.so` loading, and fixed CinemaScope cache reuse.

#### WI-066 — Seek-Preview QoL: pre-warm chapters, follow `3×`/`6×` scrub stride, cue approximate placeholders & throttle `ahead < 0` bursts
- **Priority:** `P2` · **Category:** `QoL / UX` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [seekprev.c](src/core/seekprev.c#L229-L253), [seekprev.c](src/core/seekprev.c#L316-L321), [seekprev.c](src/core/seekprev.c#L386-L437), [seekprev.c](src/core/seekprev.c#L892), [seekprev.c](src/core/seekprev.c#L1009); [player.c](src/screens/player.c#L1559-L1576), [player.c](src/screens/player.c#L3512-L3526)
- **Verified Evidence:** Chapter starts (`chap_jump`) are never pre-warmed; `seek_by()`'s `3×`/`6×` hold acceleration doesn't steer `sp_focus()` stride; approximate placeholders up to 15 s off show no subtle visual cue or smooth crossfade when upgraded to exact; `cached_neighbor()` caps at 90 s (tight for outer pair at `seekStep = 30`); and when Tizen reports `ahead < 0`, `fetch_run` opens 3 concurrent 5-keyframe batches (up to 12 MiB) with no drain guard.
- **Proposed Change:** Add `sp_chapters()` warmed after the local 7-frame window; pass scrub stride hint to `sp_focus()`; add a subtle 0.15 s crossfade/cue when `!mid->exact && |mid->t - t| > 3 s` (strictly faithful to SPEC R4); widen `cached_neighbor()` cap to 150 s; cap `ahead < 0` background fills to `rcap = 1` / `2 MiB` batch (plus tiny hygiene fixes in `sp_made`, `kt_load`, `ref_write`).
- **Impact & Verification:** Instant chapter-skip thumbnails, fewer fast-scrub misses, smoother cold-jump feedback, and fewer speculative stall bursts.

---

### Section G — OpenGL ES 2 Renderer, Liquid Glass, Text, Image Cache, Resampling & UI Primitives
*Files: `src/ui/{gfx.c,gfx.h,gl.h,glass.c,text.c,img.c,atlas.c,widgets.c,shared.c,resample.c,icon.c,palette.c,orbs.c,livewall.c,spoil.c,sound.c,xline.c,osk.c,prompts.c,face.c,qr.c,qrcard.c,support.c}`*

#### WI-067 — Stop forcing `precision mediump float;` on GLES2 vertex shaders & fix `FS_LIQUID` fp16 overflow + `FS_GLARE` rim scale
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [gl.h](src/ui/gl.h#L11), [gfx.c](src/ui/gfx.c#L87), [gfx.c](src/ui/gfx.c#L102-L103), [gfx.c](src/ui/gfx.c#L120)
- **Verified Evidence:** **Directly spot-verified in live source.**
  1. `gfx.c:120` prepends `SB_GLSL_PRECISION` (`"precision mediump float;\n"`) to **both** vertex and fragment shaders, overriding GLSL ES's default `highp` in vertex shaders! On fp16-strict GPUs, `mediump` quantizes to ~1.0 unit steps past `x = 1024` (the right half of 1920×1080!) and `0.5–1.0/1024` across 1024×1024 atlas UVs.
  2. `FS_LIQUID:102-103` computes `dot(ds, ds)` which exceeds **90,000** on wide pills (e.g., top-bar tabs capsule `w ≈ 480`), overflowing IEEE fp16 max (`65,504`) to `+inf` before dividing by `sr * sr`!
  3. `FS_GLARE:87` uses `3.0 * uScale` instead of `3.0 / uScale` (wrong rim thickness whenever `uScale != 1.0`).
- **Proposed Change:** Stop prepending `mediump` to `GL_VERTEX_SHADER`; use `highp` (guarded by `GL_FRAGMENT_PRECISION_HIGH`) for `vUv`/`vPos`/`vRect` varyings; in `FS_LIQUID:103` compute `vec2 dsn = ds / sr; float q = clamp(1.0 - dot(dsn, dsn) * 0.25, 0.0, 1.0);`; fix `FS_GLARE:87` to `3.0 / uScale`.
- **Impact & Verification:** Pixel-exact text/icon/SDF precision across the entire 1080p OLED and zero fp16 overflow artifacts on wide liquid-glass pills. Verify shader compilation on GLES2 + Mac and inspect top-bar capsule & right-side clock pill on S90F.

#### WI-068 — Fix `img.c` cross-thread data races (`state`/`lastUse`/`palReady`), dropped `urg`, wedged `upCur` & unchecked `gfx_tex_create`
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [img.c](src/ui/img.c#L90), [img.c](src/ui/img.c#L183), [img.c](src/ui/img.c#L242-L348), [img.c](src/ui/img.c#L367-L451), [img.c](src/ui/img.c#L480-L508)
- **Verified Evidence:** Unlocked cross-thread accesses on `frameNo`, `im->lastUse`, `im->state`, `im->failAt` (64-bit `double`!), `im->fails`, and `im->pal`/`im->palReady` (no ARMv7 release/acquire fence — torn accent palettes!); `img_palette()` re-queues an already-textured `Img` without resetting `state = 0`, racing worker writes of `pw`/`ph` against `img_get()`/`img_release_unused()`; failed items still push onto `doneHead` (`348`); `img_urgent()` (`426`) drops previous `urg` permanently at `state == 0` when `qn == 1024`; cancelling `upCur` (`480`) sets `state = 0` instead of `2` (permanently wedging that image key!); `up_done()` (`490`) accounts bytes even when `gfx_tex_create()` returns `0`.
- **Proposed Change:** Synchronize shared `Img` fields via `mu` / acquire-release atomics (`pal` written before release-store of `palReady`); skip `done_push` on `state == 3`; preserve `urg` if `qn == 1024`; set `upCur->state = 2` on cancel (`480`); check `im->upTex != 0` before `up_done()`.
- **Impact & Verification:** Eliminates sporadic missing posters/backdrops, wedged image keys, and torn dynamic palettes on ARMv7. Verify under TSan during rapid scrolling + dynamic accent.

#### WI-069 — Replace O(N) `img_release_unused()` 16-pass eviction scan, zombie `Img` leaks & 1 Hz `img_frame()` hashing storm (TASKS.md lead)
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [img.c](src/ui/img.c#L367-L394), [img.c](src/ui/img.c#L419), [img.c](src/ui/img.c#L436-L437), [img.c](src/ui/img.c#L495-L510)
- **Verified Evidence:** `img_release_unused()` runs up to **16 full walks over 1,024 buckets + every `Img` ever loaded in the session** (zombie `Img` nodes are never freed!); `img_frame()` scans all 1,024 buckets every 60 frames recomputing `snprintf` + `cache_basename()` twice per live/pinned image even when unchanged; `img_src_of()` walks all 1,024 buckets linearly; shrinking `pinned[]` leaks `pin = 1` on slots `cap..31`.
- **Proposed Change:** Maintain an O(1) intrusive doubly-linked live-textured LRU list for `img_release_unused()` and `img_src_of()`; cache `baseImg`/`baseSm` per `Img` and only update `cache_protect_set()` when `protectDirty`; periodically reap old evicted/failed non-pinned `Img` zombies; clear `pinned[cap..31]` on shrink.
- **Impact & Verification:** Directly closes TASKS.md "image eviction scan", turning eviction from O(session history) to O(evicted) and removing 1 Hz hashing spikes. Measure `evict` ms in `/stats`.

#### WI-070 — Eliminate redundant GL state calls, double 10× `glVertexAttribPointer` & 3.66 MiB unused VBOs on Tizen
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [gfx.c](src/ui/gfx.c#L132), [gfx.c](src/ui/gfx.c#L159-L210), [gfx.c](src/ui/gfx.c#L436), [gfx.c](src/ui/gfx.c#L492) (`gfx_init`, `use`, `gfx_flush`, `gfx_begin`)
- **Verified Evidence:** On Tizen (`clientVtx == 1`), `gfx_init()` allocates **3.66 MiB** of unused VBOs; `gfx_flush()` unconditionally calls `glUseProgram`, uniforms, 5× `glEnableVertexAttribArray`, and **10× `glVertexAttribPointer`** (5 wasted VBO-offset calls + 5 client-pointer calls!) plus 2× `SDL_GetTicks()` on *every* flush; `glPixelStorei(GL_UNPACK_ALIGNMENT, 1)` is resent on every texture upload.
- **Proposed Change:** Allocate VBOs lazily only when `!clientVtx`; track `boundProg`/`lastScale`/`lastView` so GL state calls fire only on change; never emit dummy VBO `glVertexAttribPointer` calls in `clientVtx` mode; set `UNPACK_ALIGNMENT = 1` once in `gfx_init()`; gate per-flush `SDL_GetTicks()`.
- **Impact & Verification:** Cuts GL driver overhead per flush >50% and frees 3.66 MiB GPU memory on Tizen. Verify `flush` ms in `/stats` and `[mem]` before/after.

#### WI-071 — Replace O(256) `corner_get()` linear scan with hash lookup & halve rasterization via diagonal symmetry (TASKS.md lead)
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [gfx.c](src/ui/gfx.c#L280-L352) (`corner_get`)
- **Verified Evidence:** `corner_get()` linearly scans up to 256 entries on every rounded rect, ring, shadow, circle, and hole (and calls `atlas_page_of(curTex)` before checking); rasterizes full `N×N` squares (up to 12,996 pixels of `sqrtf` + float divides on softfp!) even though corners are diagonally symmetric; has an unchecked `malloc(N*N)` at `298` and wastes slots when `atlas_put()` fails (`313`).
- **Proposed Change:** Add 1-slot MRU + 512-entry open-addressed hash table + cached `curAtlasPage`; rasterize upper triangle only and mirror `bmp[x*N+y] = bmp[y*N+x]` using precomputed `inv2Soft` + static scratch buffer; check `malloc` & don't consume slot on `atlas_put()` failure.
- **Impact & Verification:** Directly closes TASKS.md "corner lookup", making rounded-shape lookup O(1) and halving first-frame corner rasterization CPU on ARMv7 softfp.

#### WI-072 — Eliminate per-run `hb_buffer_t`/7× heap churn, skip FriBidi on pure LTR & hoist `pthread_getspecific` in `text.c`
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [text.c](src/ui/text.c#L53-L86), [text.c](src/ui/text.c#L346-L493), [text.c](src/ui/text.c#L618-L631) (`shape_run`, `shape_line`, `to_cps`, `fit_ellipsis`)
- **Verified Evidence:** `shape_run()` creates/destroys an `hb_buffer_t` per run; `shape_line()` executes **7 `malloc`/`free` pairs** + 4 full FriBidi passes even for pure ASCII/LTR strings (repeated O(log n) times inside `fit_ellipsis()`); on `SB_TPK`, macros `FS`/`shapeRtl` invoke `pthread_once()` + `pthread_getspecific()` on every single field access inside tight shaping loops!
- **Proposed Change:** Keep one reusable `hb_buffer_t` per `FontSet` (`hb_buffer_clear_contents`); use stack scratch arrays for `n <= 256`; detect `hasBidi` during `to_cps()` and bypass all 4 FriBidi passes for pure LTR strings; hoist `FontSet *fs` and `rtl` into locals.
- **Impact & Verification:** Sharply reduces cold screen-open and subtitle shaping latency on ARMv7. Verify `[frame] text:` shaping timings + Arabic/Hebrew/mixed bidi rendering.

#### WI-073 — Bound `text_take()` per frame, fix `wcache`/`wrcache` thrash & leaks, remove double lookup & fix `\n\n` uninit `cand[0]` UB
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [text.c](src/ui/text.c#L102-L105), [text.c](src/ui/text.c#L239-L243), [text.c](src/ui/text.c#L535), [text.c](src/ui/text.c#L579-L597), [text.c](src/ui/text.c#L669-L677), [text.c](src/ui/text.c#L720-L731), [text.c](src/ui/text.c#L801-L864), [text.c](src/ui/text.c#L893)
- **Verified Evidence:**
  - `text_take()` drains up to 256 bitmaps synchronously in 1 frame (screen-open stutter); direct-mapped `wcache`/`wrcache` thrash on collisions and are never pruned by `text_gc()` (multi-MB growth); `text_draw_wrapped()` looks up every line twice.
  - Real UB/races: `wrap_lines:817` reads **uninitialized `cand[0]`** on blank `\n\n` lines; `read_file()` doesn't check `n <= 0` or `malloc`; `fontData`/`fontLen` publication lacks acquire/release fencing on ARMv7; `raster_bitmap()` omits `calloc`/`pixel_mode`/`pitch >= 0` checks and scans padded empty rows; `text_upper()` omits `malloc` check.
- **Proposed Change:** Cap `text_take()` to ~24 lines or 2.5 ms/frame via ring buffer; upgrade `wcache`/`wrcache` to 2/4-way associative + prune in `text_gc()`; draw directly from resolved `SbLine*` in `text_draw_wrapped()`; handle `stop == at` in `wrap_lines()`, add release/acquire on `fontData`, guard `read_file`/`raster_bitmap`/`text_upper`, and track `minY`/`maxY` during glyph blit.
- **Impact & Verification:** Eliminates screen-open upload bursts, wrap/width cache thrash, and `\n\n` UB crashes. Test with ASan/UBSan on `"\n\n"` and rapid screen switches.

#### WI-074 — Eliminate ARMv7 softfp integer & 64-bit divisions in `resample.c` & `img.c:box_pass()`
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [resample.c](src/ui/resample.c#L10-L19), [resample.c](src/ui/resample.c#L109-L136); [img.c](src/ui/img.c#L36-L48) (`area_average`, `sb_resample_rgba`, `box_pass`)
- **Verified Evidence:** Cortex-A9 has no HW integer divider (`__aeabi_uidiv`/`__aeabi_uldivmod` run in software). `area_average()` executes 2 float divides + 4 software integer divides *per output pixel* (~3.7M divides per 720p backdrop!); `sb_resample_rgba()` runs 64-bit `uint64_t` software divides even when 32-bit fits; `box_pass()` runs 18 software divides/pixel for spoiler blurs.
- **Proposed Change:** Precompute `x0[nw]`/`x1[nw]` outside the `y` loop and use an exact 24-bit fixed-point reciprocal table `rec[257]` (`* rec[n] >> 24`) in `area_average()` and `box_pass()`; add a `uint32_t` fast path in `sb_resample_rgba()` for `xup && yup && !opaque`.
- **Impact & Verification:** Significantly accelerates poster/backdrop downscaling on ARMv7 TVs with byte-for-byte identical output. Verify exact byte equality in a unit test.

#### WI-075 — Fix `img.c` `SMALL_LATER` multi-worker CPU storm, 5 MB idle single-shot upload stalls, `file://` disk-cache waste & per-JPEG `tjInit`
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [img.c](src/ui/img.c#L168-L186), [img.c](src/ui/img.c#L244-L289), [img.c](src/ui/img.c#L305-L334), [img.c](src/ui/img.c#L479-L493)
- **Verified Evidence:** All 5 workers can run `SMALL_LATER` JPEG/PNG encodes (~230 ms each) simultaneously outside `dec_enter()`; `img_pump()` allows a **5.0 MB single-shot `glTexImage2D`** when idle (~22 ms GPU stall > 16.67 ms budget!); bundled `file://` assets miss `small_load()` then write duplicate copies into the disk cache; `tjInitDecompress`/`tjDestroy` runs on every single JPEG; scrolled-past failed Metahub loads still spend up to 30 s on TMDB fallback.
- **Proposed Change:** Limit `SMALL_LATER` to 1 worker (paused while playing/scrolling); cap single-shot upload at 1.5 MB even when idle; bypass disk cache for `file://`; keep one `tjhandle` per worker; skip TMDB fallback if scrolled off-screen (`frameNo - lastUse > 60`).
- **Impact & Verification:** Eliminates 20+ ms upload hitches, multi-worker encode spikes, and pointless `file://` flash writes. Check `SB_UPLOG=1` and `[slow]` logs.

#### WI-076 — Fix `gfx.c:clipped_out()` RTL mirror bug, optimize `sglass_bake()` grain (`GL_REPEAT`), `lglass_shell()` batching & free leaked FBOs (~5 MB)
- **Priority:** `P2` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [gfx.c](src/ui/gfx.c#L268-L272), [gfx.c](src/ui/gfx.c#L531-L557); [glass.c](src/ui/glass.c#L23-L150); [qrcard.c](src/ui/qrcard.c#L46-L49), [qrcard.c](src/ui/qrcard.c#L108); [livewall.c](src/ui/livewall.c#L30-L70)
- **Verified Evidence:** `clipped_out:268-272` forgets `mir(&x0, &x1)` under `gfx_mirror_push()` (wrong culling in mirrored RTL); `sglass_bake()` draws 80 grain quads instead of using `GL_REPEAT`; `lglass_shell()` switches `P_ALPHA -> P_GLARE` twice per pill/switch and runs `FS_GLARE` math even when `pos == -2.0f`; `qrcard.c` (~560 KB), `livewall.c` (**4 MB** `2048×512` `wt`!), and `glass.c:s[3]` (~778 KB) leak/pin FBOs permanently even under low memory; `gfx_target_begin`/`end` run 10 unconditional `memcpy`s + redundant `gfx_flush()` + uncached `getenv("SB_MIDLOG")`.
- **Proposed Change:** Add `mir(&x0, &x1)` in `clipped_out()`; add `GL_REPEAT` for `grain_tex()` (2 quads instead of 80); short-circuit `FS_GLARE` when `vPar.z < -1.0` & drop dead `lglass_rim(..., 0)`; free `qrcard` glass in `finish()` and release `livewall`/`sglass` pools on low memory / playback; copy only active stack depth in `gfx_target_*`.
- **Impact & Verification:** Fixes mirrored RTL clipping, frees ~5 MB VRAM on low-RAM TVs, and reduces `sglass_bake`/Settings batch switches.

#### WI-077 — Use indexed 4-vertex quads (−33% vertex work), opaque `P_PLAINIMG` blend skip, `atlas.c` scratch buffers & unified radial disc
- **Priority:** `P2` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [gfx.c](src/ui/gfx.c#L174), [gfx.c](src/ui/gfx.c#L218-L253), [gfx.c](src/ui/gfx.c#L584-L599); [atlas.c](src/ui/atlas.c#L30-L66); [livewall.c](src/ui/livewall.c#L83-L85)
- **Verified Evidence:** `quad()` emits 6 vertices (312 B) + 4× `to_abgr()` per quad instead of 4 indexed vertices (208 B) with solid-color reuse; opaque full-screen `P_PLAINIMG` backdrops (`bg_baked_draw`) run with `GL_BLEND` enabled (~16.6 MB/frame wasted RMW bandwidth); `atlas.c:new_page()` zero-allocates & uploads 1 MB unnecessarily, `atlas_put()` `calloc`s+`free`s on every glyph/corner, `atlas_release()` eagerly resets pages wiping cached corners; 3 duplicate radial disc textures break `P_ALPHA` batching.
- **Proposed Change:** Draw quads with static `uint16_t` index buffer (`glDrawElements`) and reuse `to_abgr()` for solid quads; disable `GL_BLEND` for opaque `P_PLAINIMG` (`gfx_image_opaque()`); pass `NULL` in `new_page()`, reuse scratch buffer in `atlas_put()`, avoid eager resets unless pages are scarce, and put the shared radial disc onto an atlas page.
- **Impact & Verification:** −33% vertex traffic/VS work, zero full-screen backdrop blend RMW, less allocator churn, and fewer batch breaks.

#### WI-078 — Fix `spoil_text()` 8× loop, `shared.c` dead 7.3 KB/frame `memcpy`, `live_mark()` 39-circle storm, `icon.c` scans & `sound.c` idle wakeup/unused WAVs
- **Priority:** `P2` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [spoil.c](src/ui/spoil.c#L20-L69); [shared.c](src/ui/shared.c#L20-L31), [shared.c](src/ui/shared.c#L101-L111); [widgets.c](src/ui/widgets.c#L118-L250), [widgets.c](src/ui/widgets.c#L535-L540); [icon.c](src/ui/icon.c#L65-L179); [sound.c](src/ui/sound.c#L19-L107)
- **Verified Evidence:** `spoil_text()` calls `text_draw_wrapped()` 8×/frame (and `spoil_reveal()` clamps at 31); `shared.c` runs a dead ~7.3 KB/frame `memcpy(last, cur)` and leaks `t->s` in `flush_text()`; `live_mark()` emits 39 `gfx_circle()` dots (~156 quads/frame!); `icon.c` linearly scans 256 defs + 192 cache entries per icon with unchecked allocs & eager `sqrtf`; `sound.c` wakes at 1 Hz idle forever, `malloc`/`free`s per tap, opens PulseAudio even at 0% volume, and loads 5 unused WAVs (2× buffers each).
- **Proposed Change:** Reuse resolved `SbLine*` in `spoil_text()` + ring buffer for `spoil_reveal`; delete dead `last`/`lateM` and free `t->s` in `shared.c`; draw `live_mark` strike/spinner via rotated quad/icon; hash-index `icon.c` + skip `sqrtf` outside bbox; block indefinitely in `sound.c` when closed, reuse one `mixBuf`, short-circuit `lv == 0`, and skip loading the 5 unused WAVs.
- **Impact & Verification:** Eliminates 1 Hz background sound wakeups, dead 7.3 KB/frame copies, and ~156-quad live badge storms.

#### WI-079 — Upgrade `osk.c` with URL/email/password symbols (`:`, `/`, `?`, `=`, `&`, `+`, `#`), horizontal wrap-around & clearer `Done`/Caps UX
- **Priority:** `P2` · **Category:** `QoL / UX` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [osk.c](src/ui/osk.c#L11), [osk.c](src/ui/osk.c#L24-L35), [osk.c](src/ui/osk.c#L46-L52)
- **Verified Evidence:** `ROWS` only has `a-z`, `0-9`, and `@._-` — missing `:`, `/`, `?`, `=`, `&`, `+`, `#`, `!`, `%`, `*`, `(`, `)`, making it **literally impossible to type `http://192.168.1.5:11470` (Torrent server), `+` Gmail aliases, or complex passwords with the TV remote!** Also lacks Left/Right wrap-around, rounds `K_UP` column via truncation, renders `Done` identically to `Space`, and has no Caps Lock.
- **Proposed Change:** Add a `?123` symbol toggle on row 4 covering full URL/email/password symbols; wrap Left↔Right at row ends; round `K_UP` to nearest key center; accent-tint `Done` and add Caps Lock indicator; cast `(unsigned char)buf[n]` at `31,33`.
- **Impact & Verification:** Unlocks full remote-only URL/account entry and much faster D-pad typing.

#### WI-080 — Polish `text_draw_hfade()`, `face.c` phase stability + calm player avatar, `qr.c` >511 B 60 fps thrash & `xline`/`palette` softfp math
- **Priority:** `P3` · **Category:** `Code Hygiene` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [text.c](src/ui/text.c#L747-L761); [face.c](src/ui/face.c#L62-L75), [face.c](src/ui/face.c#L277-L294); [qr.c](src/ui/qr.c#L35-L47); [qrcard.c](src/ui/qrcard.c#L34-L92); [xline.c](src/ui/xline.c#L41); [palette.c](src/ui/palette.c#L5-L33); [prompts.c](src/ui/prompts.c#L55); [support.c](src/ui/support.c#L26-L38); [livewall.c](src/ui/livewall.c#L94)
- **Verified Evidence:** `text_draw_hfade()` emits up to 74 3 px quads/line; `face.c` seeds blink/breathing from screen `(cx, cy)` (jumping on scroll) and draws 40+ SDF quads/frame for the tiny player-clock avatar; `qr.c` truncates URLs >511 B causing **60 fps QR re-encode + texture recreate** (and omits `malloc` check & 4-module quiet zone); `xline.c` calls `localtime_r()` every frame; `palette.c` uses `double` & `fmodf()` on softfp; `qrcard.c` uses `powf()` & wrong error copy; `prompts.c`/`support.c`/`livewall.c` re-measure strings per frame.
- **Proposed Change:** 4-quad interpolated `text_draw_hfade`; seed `face.c` from `seed` and calm/simplify `d <= 72` avatar during playback; fix `qr.c` key length/NULL/quiet zone; cache `xline.c` time for 10 s; use `uint32_t` in `palette.c` & multiplies in `qrcard.c`; memoize label widths.
- **Impact & Verification:** Stops 60 fps QR thrash on long URLs, calms player-clock avatar on OLED, and trims softfp overhead.

---

### Section H — Home, Discover, Library, Detail, Search, CW Menu, Reviews & App Router
*Files: `src/screens/{board.c,board.h,detail.c,lib.c,search.c,similar.c,cwmenu.c,btrailer.c,revpanel.c}`, `src/core/{app.c,app.h,bgtrailer.c,homeslots.c}`*

#### WI-081 — Eliminate `app.c:tint_settle()` 200-entry `cJSON_Duplicate` & `state.json` re-serialization spikes (31–93 ms Home spike root cause)
- **Priority:** `P0` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [app.c](src/core/app.c#L215-L255), [app.c](src/core/app.c#L1161-L1169); cross-ref [store.c](src/core/store.c#L94), [store.c](src/core/store.c#L135-L144) (`tint_mem`, `tint_settle`, `tint_tick`, `app_tick`)
- **Verified Evidence:** **Directly spot-verified in live source (`app.c:229-231`).** On every newly sampled title while scrolling Home, `tint_settle()` executes `store_set_node("tintMem2", cJSON_Duplicate(m, 1))` — deep-cloning ~200 entries (~2,000 `cJSON` nodes malloc'd/freed on the drawing thread!), marking `R.stale = 1` & `R.dirty = 1`, which triggers synchronous `cJSON_PrintUnformatted(R.j)` of the entire `state.json` 1.5 s later in `store_pump()` — directly producing the periodic 31–93 ms worst-frame spikes in `ARCHITECTURE.md §18`. Also `230` calls O(N) `cJSON_GetArraySize(m)` per loop iteration; `252` fails to cache misses; and `tint_tick()` runs up to 16 `img_palette()` calls/frame even behind opaque 4K playback (`1161` precedes `1169`).
- **Proposed Change:** Immediately pass `m` directly (`store_set_node("tintMem2", m)` — `store.c:94` already handles in-place touch), and better yet move `tintMem2` into its own small sidecar JSON file flushed lazily on idle/exit so palette learning never dirties `state.json`. Add negative miss caching, throttle `tint_tick()` to 1 job/frame when idle, and skip behind `player_open() && player_cover() >= 0.999f`.
- **Impact & Verification:** Eliminates the primary cause of 31–93 ms Home frame spikes. Re-run `dist/dev/bench.sh` Home 66-arrow benchmark with `accent=logo`.

#### WI-082 — Cache Discover filter chips & stop rebuilding `dgrp[]` twice per frame (`board.c:filt_draw`, TASKS.md lead)
- **Priority:** `P0` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [board.c](src/screens/board.c#L374-L404), [board.c](src/screens/board.c#L1390-L1399), [board.c](src/screens/board.c#L1420-L1451) (`disc_groups`, `disc_cats`, `disc_cat_genres`, `chip_txt`, `filt_chips`, `filt_draw`)
- **Verified Evidence:** Every single Discover frame, `filt_draw()` calls `filt_chips()` (which walks all enabled addons, types, catalogs, and genres with O(N²) dedup + URL-encoding via `disc_groups()`) AND `chip_txt(1)` (which runs `disc_groups()` a **second full time** under `All`!) PLUS 3× `text_width()`.
- **Proposed Change:** Cache `dgrp[]`, `chipN`, `chipLbl[3]`, `chipW[3]`, and catalog titles in `FL`, invalidated only via a `flDirty` flag (bumped on filter changes, `board_addons_changed()`, `store_serial()`, or `i18n_gen()` — never call `sb_addons_sig()` per frame!).
- **Impact & Verification:** Directly resolves TASKS.md "Discover chips per frame", cutting Discover steady-state chip draw cost to near zero.

#### WI-083 — Fix stale `M.it` race in `cwmenu.c:on_meta_toggle()` (marks wrong series watched!)
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [cwmenu.c](src/screens/cwmenu.c#L48), [cwmenu.c](src/screens/cwmenu.c#L149), [cwmenu.c](src/screens/cwmenu.c#L260) (`on_meta_toggle`, `act`, `cwmenu_show`)
- **Verified Evidence:** For an uncached series, `act(A_WATCHED)` passes `ud = NULL` to `sb_meta()` and immediately shows `"Marked as watched"`. `on_meta_toggle()` (`48`) reads global `M.it`: opening the menu on Series B while Series A's `sb_meta` is in flight marks **Series B** using **Series A's episode list** (corrupting Series B's watched bitfield!). Offline failures also show a false success toast.
- **Proposed Change:** Heap-copy `Item` and pass as `ud` (freeing inside `on_meta_toggle()`), check `if (!m)` with an error toast, and trigger `fx_start()`/`card_mark_pop()` only after `lib_toggle_watched()` completes.
- **Impact & Verification:** Eliminates cross-series watched-state corruption and false success chips offline.

#### WI-084 — Fix Discover spotlight staying permanently empty after addon or profile change
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [board.c](src/screens/board.c#L448-L466), [board.c](src/screens/board.c#L724-L729), [board.c](src/screens/board.c#L1201), [board.c](src/screens/board.c#L2140), [board.c](src/screens/board.c#L2199) (`feat_done`, `feat_fill`, `board_enter_k`, `board_addons_changed`, `board_refresh_quiet`)
- **Verified Evidence:** `feat_fill()` (`725`) sets `b->featLoad = 1` and returns early if `b->nfeat || b->featLoad`; `feat_done()` only clears `featLoad` on failure. All three reset sites (`1201, 2140, 2199`) set `b->nfeat = 0` **without resetting `b->featLoad`/`featGotM`/`featGotS`**, leaving Discover's spotlight permanently blank after toggling any addon or switching profiles!
- **Proposed Change:** Add `feat_reset(Board *b)` clearing `nfeat`, `featLoad`, `featGotM`, `featGotS`, `featM`, `featS` + bumping `featGen` (checked in `on_feat()`), and call it at all three reset sites.
- **Impact & Verification:** Restores Discover spotlight after profile switches or Settings → Addons changes.

#### WI-085 — Fix O(N²) dedup, 1-item `realloc()` storms & full `Row.cp` resets in Discover/Home paging
- **Priority:** `P0` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [board.c](src/screens/board.c#L303-L361), [board.c](src/screens/board.c#L414), [board.c](src/screens/board.c#L1226-L1228) (`disc_grid`, `on_disc_page1`, `disc_merge`, `on_page`)
- **Verified Evidence:** `disc_merge()` linearly scans all `DS.all.n` items with `strcmp` (O(N²), >500k compares at cap) and calls `realloc(..., (n + 1) * sizeof(Item))` growing **~3.5 KB `Item`s one element at a time** on the main thread; `disc_grid()` (`316-318`) then wipes and reallocates **every** grid row (~3.5 MB duplicated from `DS.all`), destroying `Row.cp`/`pf`/`locAt` caches for unchanged rows! `on_disc_page1` and `on_page` also do O(N × page) dedup.
- **Proposed Change:** Use exponential `cap` doubling + small FNV-1a open-addressed hash table for O(1) dedup; preserve unchanged full rows' `Row.cp`/`pf`/`locAt` in `disc_grid()`; free finished `DS.part[i]` arrays once drained.
- **Impact & Verification:** Eliminates Discover/Home page-append frame hitches and cuts duplicate Discover RAM by several MB.

#### WI-086 — Fix double-mirrored RTL horizontal navigation across 4 modules
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [app.c](src/core/app.c#L1034), [app.c](src/core/app.c#L1087); [board.c](src/screens/board.c#L1508-L1520), [board.c](src/screens/board.c#L2464); [cwmenu.c](src/screens/cwmenu.c#L169); [revpanel.c](src/screens/revpanel.c#L150-L157)
- **Verified Evidence:** `app.c:1087` already calls `k = app_mirror_key(k)` before dispatch, yet `revpanel.c:150,157`, `cwmenu.c:169`, `board.c:1508,1520,2464`, and `app.c:1034` (`app_pointer_wheel`, sending mismatched down/up!) mirror a **second time**, inverting Left/Right in Arabic/Hebrew UI.
- **Proposed Change:** Treat `k` as logical (`k == K_RIGHT ? 1 : -1`) at all five screen sites and remove double mirror in `app.c:1034` (leave `board.c:2526` intact).
- **Impact & Verification:** Restores natural RTL D-pad navigation across Discover filters, Arrange rows, taste marks, and Reviews.

#### WI-087 — Unblock Search catalog results when IMDb suggest stalls & fire immediately on suggestion/phone submit
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [search.c](src/screens/search.c#L134-L147), [search.c](src/screens/search.c#L156), [search.c](src/screens/search.c#L179-L201), [search.c](src/screens/search.c#L250), [search.c](src/screens/search.c#L280)
- **Verified Evidence:** `merge:138` and `tick:280` gate catalog display on `S.topDone`, hiding fast Cinemeta/addon results until timeout if `v3.sg.media-imdb.com` stalls/blocks; `live:181` adds a 500 ms wait even on explicit suggestion clicks (`250`) and phone submits (`201`); `on_coll:156` checks live `S.q` instead of the sent query.
- **Proposed Change:** Drop `S.topDone` requirement once 0.9 s elapses after `S.firstAt` (merging late `on_sug` cleanly); run `cat_go()` immediately on suggestion click/phone submit (keeping ~0.35 s debounce only for typing); snapshot `sentQ` for `on_coll()`.
- **Impact & Verification:** Prevents blank search hangs when IMDb autocomplete lags and cuts 500 ms latency on suggestion/phone searches.

#### WI-088 — Fix O(N²) loops (`fits_below`, `first_unwatched`), per-episode `realloc()` & per-frame `timegm()` in `board.c` & `detail.c`
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [board.c](src/screens/board.c#L1323), [board.c](src/screens/board.c#L2049); [detail.c](src/screens/detail.c#L47), [detail.c](src/screens/detail.c#L84-L109), [detail.c](src/screens/detail.c#L681-L688)
- **Verified Evidence:** `board_tick:1323` calls O(N) `fits_below()` inside an O(N) row loop (~4,950 `row_h()` calls/frame at 100 rows); `detail.c:104` calls `realloc(..., (neps + 1) * ...)` once per episode (1,100+ times on long anime); `ep_watched()` walks `meta.videos` linearly inside `first_unwatched()` (O(N²) ~600k steps); `ep_hidden:683` runs `time(NULL)` + 2× `sscanf` + 2× `timegm()` *every frame per visible episode card* even though `DC.ep[i].unrel` already caches it!
- **Proposed Change:** Accumulate `yBelow` incrementally in `board_tick()`; store `int vIdx` + doubling `cap` in `Season` (making `ep_watched()` O(1) and `first_unwatched()` O(N)); read cached `DC.ep[i].unrel` in `ep_hidden()`.
- **Impact & Verification:** ~50× faster Home row tick with many addons, instant Detail open on 1,000+ episode shows, zero per-frame `timegm()`.

#### WI-089 — Fix `detail_trailer()` token race, `btrailer.c` `steadyAt` leak/double-IPC, late `on_meta` season reset & `ep_label`/`waited` bugs
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [detail.c](src/screens/detail.c#L135-L152), [detail.c](src/screens/detail.c#L412-L448), [detail.c](src/screens/detail.c#L477), [detail.c](src/screens/detail.c#L565); [btrailer.c](src/screens/btrailer.c#L55-L62), [btrailer.c](src/screens/btrailer.c#L86), [btrailer.c](src/screens/btrailer.c#L115-L118)
- **Verified Evidence:** `detail_trailer()` always passes `(void *)1` so a late uncached trailer callback for Title A can launch Title A's trailer on Title B; `btrailer.c:115` never clears `static double steadyAt` and `h_hide:60-62` fires `video_set_volume`/`video_pause` twice in `card_mode()`; late `on_meta` (`412-448`) resets `D.seasonIdx = 0; D.epIdx = 0` while browsing Season 5; `ep_label:477` searches only the current season; `detail.c:565` `static int waited` fails to reset if open stalls >100 ms.
- **Proposed Change:** Add monotonic `TR.metaGen`; move `steadyAt` into `B` (cleared on load/hide/release) and fix `else` at `btrailer.c:60`; preserve `(seasonNum, epVid)` on non-snap `render0()` refresh; search all seasons in `ep_label()`; move `waited` into `D`.
- **Impact & Verification:** Fixes wrong-trailer launches, double Tizen IPC, season jump-backs, and missing cast fallbacks.

#### WI-090 — Stop `amb_bake()` during 4K playback from Search/Settings, avoid `lg_bake()` double-bake & fix `seenOv[8]` overlay overflow
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [app.c](src/core/app.c#L54-L57), [app.c](src/core/app.c#L1161-L1176), [app.c](src/core/app.c#L1207-L1273); [cwmenu.c](src/screens/cwmenu.c#L176-L179)
- **Verified Evidence:** `amb_bake()` runs before the `player_open()` early return and `amb_glass_on()` doesn't check `!player_open()`, baking a `384×216` FBO every 4th frame behind 4K playback launched from Search/Settings (and never frees `ambT`); `lg_tick()` double-bakes 3 FBOs + 2 blurs on backdrop arrival and bakes every frame during `bgFade`; `seenOv[8]` overflows because the app has 10+ overlays (snapping overlays #9+ shut with no animation); `cwmenu.c:176` lacks an early exit when closed.
- **Proposed Change:** Guard `amb_glass_on()` with `!player_open()` and free `ambT` when inactive; throttle `lg_bake()` during `bgFade` to every 2nd frame and skip redundant `tex -> bakedOk` re-bake; grow `seenOv` to `16`; add `if (!M.open && !M.closing) return;` in `cwmenu.c:176`.
- **Impact & Verification:** Stops wasted GPU FBO work during playback, halves Home crossfade blur cost, and fixes dropped overlay exit animations.

#### WI-091 — QoL: Add direct **Switch source / Streams** action to Continue Watching card menu
- **Priority:** `P1` · **Category:** `QoL / UX` · **Effort:** `S` · **Scope:** `C-only` *(reuses existing `"Streams"` i18n key)*
- **Location:** [cwmenu.c](src/screens/cwmenu.c#L39), [cwmenu.c](src/screens/cwmenu.c#L145-L154), [cwmenu.c](src/screens/cwmenu.c#L272-L275)
- **Verified Evidence:** Holding OK on a Continue Watching movie/series card offers `Resume`, `Watch from the beginning`, `Library`, `Details`, `Mark as watched`, etc. — **with no `Streams` option**, forcing a multi-step detour through `Details` whenever a remembered stream is broken or has the wrong audio/subs.
- **Proposed Change:** When `it->cw && !it->ep && it->videoId[0]`, insert `Streams` right after `Resume` (preserving normal-OK silent resume per SPEC R4/R5), passing `p.it.videoId` for non-live items so series open the exact Continue Watching episode's streams pinned at index 0 (R1).
- **Impact & Verification:** One-step source switching directly from Home's Continue Watching row.

#### WI-092 — QoL: Add loading, empty & error states to Discover grid and Library Collections
- **Priority:** `P1` · **Category:** `QoL / UX` · **Effort:** `M` · **Scope:** `C-only` *(reuses existing keys; optional i18n for new strings)*
- **Location:** [board.c](src/screens/board.c#L251-L252), [board.c](src/screens/board.c#L324-L348), [board.c](src/screens/board.c#L414-L415), [board.c](src/screens/board.c#L2050-L2075); [lib.c](src/screens/lib.c#L95-L110), [lib.c](src/screens/lib.c#L367-L369)
- **Verified Evidence:** Changing a Discover filter leaves the lower half of the 55" OLED completely black while loading, when empty, or when all catalog addons fail; Library → `Collections` shows `"Nothing here yet"` while TMDB `coll_cards()` requests are still pending (`asks > 0`).
- **Proposed Change:** Track `DS.state` (`idle`/`loading`/`empty`/`failed`) and draw a subtle loading bar, `"Nothing found."`, or retryable `"Could not load catalog"` below the filter strip; show loading state in Library Collections while `collPending > 0`.
- **Impact & Verification:** Eliminates dead-black confusion on Discover and false empty state in Library Collections.

#### WI-093 — QoL: Add `K_CH_UP`/`K_CH_DOWN` fast paging, season mark-watched & fix Search/Library/Reviews nav dead-ends
- **Priority:** `P1` · **Category:** `QoL / UX` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [board.c](src/screens/board.c#L1253-L1277); [detail.c](src/screens/detail.c#L531-L548); [lib.c](src/screens/lib.c#L270-L276); [search.c](src/screens/search.c#L257); [revpanel.c](src/screens/revpanel.c#L160)
- **Verified Evidence:** The Samsung remote's `CH+/-` rocker is unused on Home, Discover, Detail, and Library; Detail seasons lack a mark-season-watched shortcut (`K_YELLOW`/`K_BLUE` works only on single episodes); `lib.c:275` jumps straight to top nav on Back from row 10 instead of row 0/rail; `search.c:257` dead-ends `K_UP` from row 0 when `S.nsug == 0`; `revpanel.c:160` skips the season switch on `K_UP` from the Trakt card.
- **Proposed Change:** Wire `CH+/-` to ±5 rows (Discover) / ±3 rows (Home, Library) / ±5 episodes or ±3 seasons (Detail); wire `K_YELLOW`/`K_BLUE` on Detail season pills to mark/unmark the season's aired episodes; make Library Back return to row 0/rail first; fix `search.c:257` `topnav_focus()` and `revpanel.c:160` season focus.
- **Impact & Verification:** Huge navigation speed boost across large libraries/catalogs/long-running shows and removes two nav dead-ends.

#### WI-094 — Trim Home/Reviews per-frame measuring, stagger startup catalog disk bursts, unify Library `520×175` logos, fix `LD[256]`/60 KB stack & upgrade Search QoL
- **Priority:** `P2` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [board.c](src/screens/board.c#L623-L626), [board.c](src/screens/board.c#L704), [board.c](src/screens/board.c#L1047), [board.c](src/screens/board.c#L1315), [board.c](src/screens/board.c#L1556-L1650), [board.c](src/screens/board.c#L2835); [app.c](src/core/app.c#L382-L411), [app.c](src/core/app.c#L602-L603); [lib.c](src/screens/lib.c#L97-L102), [lib.c](src/screens/lib.c#L189-L220); [search.c](src/screens/search.c#L67-L382); [revpanel.c](src/screens/revpanel.c#L296-L433); [stremio.c](src/core/stremio.c#L393-L403); [similar.c](src/screens/similar.c#L56-L84)
- **Verified Evidence:**
  - `board.c`: `fy_unit` thrashes 4-slot `desc_fit_w` cache during crossfades; `hero_chan:1047` copies 3.5 KB `Item` every frame; `row_draw0:1647,1650` double-draws `card_at` when closing trailer; `ufF[24]` stays allocated after leaving Discover; `homeedit_demo_draw:2835` puts **50–60 KB `ED` copy on the ARMv7 stack**. `app_clock_draw`/`topnav_draw` re-measure unchanged strings every frame; `revpanel.c` draws ~720 circles/frame for 6 score arcs and re-measures up to 41 season chips every frame.
  - `stremio.c:396-400` executes 30–80 synchronous `cache_read` + JSON parses in 1 frame on `board_warm()`; `lib.c` decodes logos at `520×140` instead of `520×175` (duplicating VRAM + ignoring `tmdb_loc`) and silently drops collections past `LD[256]`; `similar.c` retains ~250 KB after leaving.
  - `search.c`: blank right pane when empty (no recent searches), no `All / Movies / Series` filter pill, sluggish 2.0 s phone poll (`198`), byte-40 truncation slicing mid-UTF-8 (`67,212,223`), zero vertical culling across 24 results (`356-382`), and `caretX` snap glitch on raster-budget miss (`307-311`).
- **Proposed Change:** Cache `fy_unit`/clock/revpanel widths, remove duplicate `card_at`, `static keep` in `homeedit_demo_draw`, free `ufF`/similar on leave, stagger/async `sb_catalog` cached reads, unify `lib.c` to `sb_logo_of()` at `520×175` + dynamic `LD`; add local recent searches (6–8, never logged), `All/Movies/Series` filter, 0.5 s phone poll, UTF-8-safe truncation, row culling, and `caretX` guard in `search.c`.
- **Impact & Verification:** Smoother Home/Discover/Reviews/Search frames, less VRAM duplication & stack risk, and much faster Search workflow.

#### WI-095 — Fix misc browse state/index bugs, subtle OLED chrome pixel shift & dead-code cleanup
- **Priority:** `P3` · **Category:** `Code Hygiene` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [app.c](src/core/app.c#L76-L77), [app.c](src/core/app.c#L378-L412), [app.c](src/core/app.c#L587-L656), [app.c](src/core/app.c#L929-L935), [app.c](src/core/app.c#L1042-L1045), [app.c](src/core/app.c#L1226-L1230); [board.c](src/screens/board.c#L237-L258), [board.c](src/screens/board.c#L1107-L1160), [board.c](src/screens/board.c#L1677), [board.c](src/screens/board.c#L2360-L2464), [board.c](src/screens/board.c#L2588); [lib.c](src/screens/lib.c#L128), [lib.c](src/screens/lib.c#L358-L389); [detail.c](src/screens/detail.c#L225), [detail.c](src/screens/detail.c#L700-L703); [revpanel.c](src/screens/revpanel.c#L47), [revpanel.c](src/screens/revpanel.c#L183); [search.c](src/screens/search.c#L177)
- **Verified Evidence:** `app_ok_plays` truncates `kid[264]` & omits `store_serial`/`lib_version`; `K_INFO` toggles Stats behind active screensaver (`app.c:1042`); `ED.dT`/`hidAt` index mismatch in Arrange rows (`board.c:2395 vs 2419`); `lib.c:358` triggers `tween_to` inside `draw()` and tracks trailer mark by index instead of ID; `detail.c:703` `hk[256]` collides past 256 episodes; `revpanel.c` caps `MAXSW` at 41 vs `MAXSEASON 64` and uses `localtime()`; static browse clock/top-bar chrome sits at fixed OLED pixels; dead `FL.decade`/`r->shelved`/`lg_layer` duplicate check/`search.c:177` 3.5 KB empty alloc.
- **Proposed Change:** Apply surgical fixes for each bug/dead block and optionally add a gentle ±2–3 px slow elliptical OLED pixel shift on static browse clock/top-bar chrome (synchronized with `hit_add_nav`, preserving R2).
- **Impact & Verification:** Cleaner code, fewer edge-case UI glitches, and extra OLED burn-in safety on browse screens.

---

### Section I — Streams Sheet, Best-Stream Auto-Picker, Stremio Addons, Trakt, TMDB, Taste & Trailers
*Files: `src/screens/streams.c`, `src/core/{best.c,best.h,stremio.c,stremio.h,addons.c,tmdb.c,trakt.c,traktrows.c,traktwatch.c,taste.c,tastegraph.c,tastectx.c,coll.c,rating.c,reviews.c,trailer.c,audorig.c}`*

#### WI-096 — Fix global `static Df *dft` UAF/SIGSEGV race & missing `gmu` lock in Taste engine
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [tastegraph.c](src/core/tastegraph.c#L148-L157); [taste.c](src/core/taste.c#L182), [taste.c](src/core/taste.c#L228-L238), [taste.c](src/core/taste.c#L467-L475) (`make_df`, `df_of`, `worker`, `sim_worker`, `running`)
- **Verified Evidence:** **Directly spot-verified in live source (`tastegraph.c:149-157`).** File-scope mutable `static Df *dft; static int ndf;` is freed and replaced inside `make_df()` while `worker()` (`tg_build`) and up to 4 `sim_worker()` (`tg_similar`) threads run concurrently with **zero synchronization → UAF / SIGSEGV!** Also `worker()` reads/writes `taste:graph:v2` without `gmu` (racing `sim_worker()`), and `running` is non-atomic.
- **Proposed Change:** Move `Df *dft; int ndf;` into a local `TgDf` struct passed down and freed before return; lock `gmu` around `worker()`'s graph cache I/O; use `__atomic` for `running`.
- **Impact & Verification:** Eliminates crash when opening any Detail page ("More like this") while the daily Taste graph builds. Verify under TSan running `tg_build()` + 4× `tg_similar()`.

#### WI-097 — Stop 60×/s uncached `lib_is_marked_watched()` + O(N²) episode bitfield walks & reclaim 2.3 MB BSS
- **Priority:** `P0` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [streams.c](src/screens/streams.c#L349); [stremio.c](src/core/stremio.c#L723-L817), [stremio.c](src/core/stremio.c#L880-L914) (`ordered_ids`, `ep_watched_raw`, `ep_encode`, `lib_is_marked_watched`, `series_mark_all`)
- **Verified Evidence:** **Directly spot-verified in live source (`streams.c:349`).** `streams.c:draw()` calls `lib_is_marked_watched(&it)` **every single frame (60×/s)** on episode sheets! With no memo, if meta isn't in `metaMem` it performs flash `cache_read` + `cJSON_Parse` + `ordered_ids()` (3 `malloc`s + `qsort`) + `b64dec` + zlib `uncompress` + O(N²) `strcmp` **every frame**. Six episode-bitfield helpers in `stremio.c` also do O(N²) walks (up to 16M iterations for 4,096-ep anime), allocate **7 × `static char ids[4096][80]` = 2.3 MB static BSS**, truncate IDs >79 chars, and `series_mark_all:905` hardcodes `2048` instead of `4096`.
- **Proposed Change:** Cache `S.epWatched` in `streams.c` (refresh only on open, toggle, `lib_version()`, or `tw_ver()`). Refactor `ordered_ids()` to return `int *ord` + `const char **idPtr` borrowing `v->valuestring`, turning all 6 helpers O(N), reclaiming 2.3 MB BSS, fixing 79-char truncation, and using `WATCH_MAX`.
- **Impact & Verification:** Drops Streams-sheet episode frame cost from tens/hundreds of ms to <0.01 ms and reclaims ~2.3 MB RAM.

#### WI-098 — Add `sb_streams_cancel()` to stop 60 s zombie requests starving `SLOW0` workers & add smart `best_choose()` early-pick
- **Priority:** `P0` · **Category:** `Latency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [stremio.h](src/core/stremio.h#L126-L135); [stremio.c](src/core/stremio.c#L1082-L1151); [best.c](src/core/best.c#L599-L649); [streams.c](src/screens/streams.c#L128-L145)
- **Verified Evidence:** `stremio.c:1147` fires every stream addon GET with a **60 s timeout** onto `net.c`'s 6 `SLOW0` workers, yet `StreamReq.cancelled` (`1082`) is **never set anywhere** (no `sb_streams_cancel()` exists!). Closing the Streams sheet, switching episodes, or finishing `best_choose()` leaks dead 60 s requests onto all 6 `SLOW0` workers. Meanwhile `best_choose()` stalls **10.1 s** on a single slow/dead addon even when addon #1 returned a cached 4K Direct stream in 0.4 s!
- **Proposed Change:** Implement `sb_streams_cancel(unsigned tok)` calling `net_cancel(netId)` per pending part (aborting promptly via curl progress callback) and invoke it in `streams_show()`, `streams_close()`, and `best.c:flow_end()`. In `best_choose()`, once a high-priority addon returns a cached Direct stream matching panel resolution + language + playable audio, cut the grace wait from `10 s` to `2.5–3 s` (keeping 10 s when only P2P/suboptimal arrived).
- **Impact & Verification:** Stops `SLOW0` starvation across rapid zapping and cuts typical Auto-Play startup from 10.1 s to **~1–3 s** when one addon is slow/down.

#### WI-099 — Fix `traktwatch.c` main-thread `to_disk()` 60k-node cJSON freeze & O(N²) `hide_set()` explosion
- **Priority:** `P0` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [traktwatch.c](src/core/traktwatch.c#L57-L60), [traktwatch.c](src/core/traktwatch.c#L77-L107), [traktwatch.c](src/core/traktwatch.c#L175-L201) (`build_shows`, `to_disk`, `finish`, `hide_set`, `tw_mark_eps`)
- **Verified Evidence:** `finish:107` calls `to_disk(D)` **on the main thread**, building and stringifying 60,000+ `cJSON` nodes on a large Trakt history (multi-hundred-ms stutter + multi-MB spike). `tw_mark_eps:200-201` calls `hide_set()` per episode inside a loop — each call duplicates up to 2,000 `twHide` entries (**~1M `cJSON` allocs on the main thread** when unmarking a 500-ep anime!). `build_shows:60` uses O(E²) insertion sort.
- **Proposed Change:** Serialize `TwData` directly to a growing `char*` buffer inside worker `job_run()` kind 3 (zero `cJSON` nodes, zero main-thread work); batch `twHide` updates in `hide_set_many()` (1 duplicate, 1 `store_set_node`); use `qsort` in `build_shows()`.
- **Impact & Verification:** Eliminates multi-hundred-ms Trakt sync freezes and multi-second unmark stalls.

#### WI-100 — Replace O(N²) library sync diff in `stremio.c:on_pull_meta()` / `on_pull_get()`
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [stremio.c](src/core/stremio.c#L986-L1024) (`on_pull_get`, `on_pull_meta`)
- **Verified Evidence:** `on_pull_meta()` calls linear `cJSON_GetObjectItemCaseSensitive()` in both directions across local `lib` and `remote` (**O(N²)** — 18M `strcmp`s + 6,000 `timegm()`s on a 3,000-title library, on the main thread!), lacks a `cJSON_IsString()` guard at `1007`, and `on_pull_get:988` deletes linearly per item.
- **Proposed Change:** Build sorted `{ id, mt, it }` arrays and run a single **O(N log N)** two-pointer merge (or tiny hash map), guarding `cJSON_IsString(idItem)`.
- **Impact & Verification:** Drops large-library startup sync from hundreds of ms to <3 ms.

#### WI-101 — Fix Samsung S90F capability detection & HDR10+/DV Profile 5/AV1/`"hdrip"`/refusal-TTL scoring in `best.c`
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [best.c](src/core/best.c#L72-L78), [best.c](src/core/best.c#L229-L241), [best.c](src/core/best.c#L432-L458), [best.c](src/core/best.c#L658-L677) (`best_hdr_of`, `rate`, `caps_worker`, `best_fmt_*`)
- **Verified Evidence:** **Directly spot-verified in live source (`best.c:229-241, 453`).**
  1. `caps_worker:453` hardcodes `c.av1 = 0` on all Samsung TVs (blocking 4K AV1 on 2020–2025+ sets like S90F).
  2. `rate:229-230` gives **zero bonus to HDR10+** (Samsung's native dynamic HDR!), matches `"hdrip"` as `"hdr"` via raw `strstr(l, "hdr")`, misses `"dolbyvision"`, and only docks **Dolby Vision Profile 5 (no HDR fallback → green/purple video on Samsung!)** by `-30` (still loses to remux/audio bonuses!). Meanwhile `DV HDR10+` scores `+7` — worse than plain static `HDR10` (`+12`).
  3. `best_hdr_of:76` drops `"HDR"` whenever `dv` is true; `best_fmt_refused:675-676` permanently kills **all HEVC 10-bit** after just 2 unrelated failures with no decay/TTL.
- **Proposed Change:** Parse Samsung model-year letter (`T/A/B/C/D/F` = 2020–2025+) for `c.av1 = 1` (verify on S90F test clip; keep `best_fmt_refused` safety net); unify word-boundary HDR/HDR10+/DV detection; strongly penalize/soft-exclude DV-only P5 (`-180` / `badColor`) when `!c->dv`; give `+8` HDR10+ dynamic-metadata bonus when `c->hdr && !c->dv`; add 7-day decay/distinct-host guard to `ref*` counters.
- **Impact & Verification:** Stops green/purple DV P5 auto-picks, prioritizes native HDR10+ on S90F, unlocks AV1, and protects HEVC 10-bit. Add unit tests under `SB_BEST_PURE`.

#### WI-102 — Fix `best.c` parsing (`s->size`, `AC-3`/`EAC-3`, `CAM[]`, ISO 639-2/T & 2-letter langs, `ytid:`, `SP.piece` race) & `streams.c` `best_set_langs()`/`durMin`
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [best.c](src/core/best.c#L100-L246), [best.c](src/core/best.c#L321-L330), [best.c](src/core/best.c#L540-L556), [best.c](src/core/best.c#L612-L622); [streams.c](src/screens/streams.c#L130)
- **Verified Evidence:** **Directly spot-verified (`best.c:216-243`).** `rate()` ignores `s->size` (`behaviorHints.videoSize`), rejects valid `.ts` files via `CAM[]` (`"ts"`, `"tc"`, `"scr"`), blanks `'-'` breaking `other_audio()` for `"AC-3"`/`"EAC-3"`/`"E-AC-3"` (falsely flagging dual-track TrueHD/DTS files as `mute = 1`!), misses ISO 639-2/T (`fra`/`deu`/`nld`) and 2-letter codes (and `streams.c` never calls `best_set_langs()`!), parses `"v2.0"` as `"AAC 2.0"`, matches `"Seed"` in titles, misses `"not cached"`/`"downloading"`, ranks `ytid:` as Direct (+40!), adds `+6` Atmos to unplayable TrueHD, and `SP.piece /= 2` (`555`) races across 6 threads (plus OOM deref/leak at `612, 622`). `streams.c:130` hardcodes `durMin = 100` on Resume row.
- **Proposed Change:** Prefer `s->size` in `rate()`; align `CAM[]` with `best_facts()`; match `"ac 3"`/`"eac 3"`/`"e ac 3"` in `other_audio()`; accept 639-2/B, 639-2/T, 639-1 and call `best_set_langs()` in `streams_show()`; scan channels after codec token; exclude `ytid:` from Direct; pass `best_dur(...)` at `streams.c:130`; use `__atomic` for `SP.*` and guard OOM at `612, 622`.
- **Impact & Verification:** Dramatically better stream ranking accuracy across Torrentio/Comet/MediaFusion/TorBox/anime and full `best_pick` ↔ `best_facts` parity.

#### WI-103 — Fix `tmdb.c` key data race, 16-thread TMDB storm, `origLangs` retry loop & deduplicate 5–6× `/find/<imdbId>` requests
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [tmdb.c](src/core/tmdb.c#L88-L92), [tmdb.c](src/core/tmdb.c#L136-L173), [tmdb.c](src/core/tmdb.c#L253-L295), [tmdb.c](src/core/tmdb.c#L360-L377); [coll.c](src/core/coll.c#L215); [rating.c](src/core/rating.c#L91); [reviews.c](src/core/reviews.c#L132); [taste.c](src/core/taste.c#L471); [stremio.c](src/core/stremio.c#L583-L595)
- **Verified Evidence:** `tmdb_call_any:293` reads `key[]` without `mu` (racing `drain`/`tmdb_key_clear`); `fetch:168-171` spawns up to **16 concurrent TMDB threads** with zero 429 backoff; failed `origLangs` retry continuously offline and hits rewrite `state.json`. Worse, opening a single Detail page fires **5–6 identical `/find/<imdbId>` HTTPS calls** independently from `tmdb`, `coll`, `rating`, `reviews`, `taste`, and `tmdb_orig_lang()`, and `sb_meta()` doesn't coalesce concurrent callers.
- **Proposed Change:** Copy `key[]` under `mu`; cap global concurrent TMDB calls at 4 with one 429 retry; add 5-min failure backoff & move `origLangs` out of `state.json`; build a shared thread-safe IMDb → `{tmdbId, mediaType, origLang}` cache + in-flight coalescing helper in `tmdb.c` used by all 5 modules (plus coalesce concurrent `sb_meta()` callbacks).
- **Impact & Verification:** Fixes key race, eliminates 4–5 redundant HTTPS calls per Detail page open, and prevents TMDB 429 throttling.

#### WI-104 — Cap/fix `ssubs[128]` 12.3 MB RAM bloat & TorBox-renewal eviction, bound `streams_answer()` & clear stream caches on logout/profile switch
- **Priority:** `P1` · **Category:** `Memory/I/O` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [stremio.c](src/core/stremio.c#L107), [stremio.c](src/core/stremio.c#L1034-L1096), [stremio.c](src/core/stremio.c#L1207); [streams.c](src/screens/streams.c#L29), [streams.c](src/screens/streams.c#L89), [streams.c](src/screens/streams.c#L127)
- **Verified Evidence:** `ssubs[128]` holds up to **12.3 MB RAM** never freed on logout; `stream_parse()` unconditionally populates `ssubs`, so addons with >128 streams **evict the top streams' embedded subtitles** — and `renewed_stream:1207` calls `stream_parse()` on non-matching candidates, wiping the playing stream's own subtitles during background TorBox renewal! `streams_answer:1093` is uncapped (1,000 streams = 7–14 MB parsed on main thread). `sb_forget_local:107` omits `streams.c`'s 10-min `S.groups`/`S.key` cache, `ssubs`, `KEPT`, and `metaMem`, and `streams.c:127` / `stremio.c:1087` ignore `profiles_active()`/`sb_addons_sig()`/`best_on()`/`dtsMode`.
- **Proposed Change:** Add `int keepSubs` to `stream_parse()` (`0` in `renewed_stream()`; lazy/bounded in `streams_answer()`); cap `streams_answer()` at ~150–200/addon; add `streams_forget()` and clear `ssubs`/`KEPT`/`metaMem` on logout/profile switch; key `streams.c` and `KEPT[]` on `sb_addons_sig()` + profile + playback prefs.
- **Impact & Verification:** Reclaims 10–15 MB peak RAM, stops background renewal wiping subtitles, and fixes cross-account/profile stale streams.

#### WI-105 — Fix truncated cache keys (`cah:`, `gone:`, resume `k[200]`), `on_cat_cached` timeout & `sb_is_imdb` SPARQL digits check
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [stremio.c](src/core/stremio.c#L47), [stremio.c](src/core/stremio.c#L311), [stremio.c](src/core/stremio.c#L351-L402), [stremio.c](src/core/stremio.c#L1239-L1250); [reviews.c](src/core/reviews.c#L119-L137)
- **Verified Evidence:** `hk[620]` (`cah:`) and `k[620]` (`gone:`) truncate configured addon URLs >615 B (colliding AIOStreams/Comet catalogs on one cacheMaxAge/strike!); resume `k[200]` truncates `SB_ID + "_" + SB_VID` (up to 289 B); `on_cat_cached:386` uses 20 s timeout instead of 45 s; `sb_is_imdb:47` doesn't enforce digits-only even though `reviews.c:137` interpolates it into Wikidata SPARQL.
- **Proposed Change:** Widen `hk`/`k` to `SB_ADDON_REQ + 264` and resume key to `SB_ID + SB_VID + 2`; use 45 s timeout in `on_cat_cached()`; skip unchanged `cah:` writes; enforce digits-only (len 3..20) in `sb_is_imdb()`.
- **Impact & Verification:** Fixes AIOStreams/Comet cache collisions, long-ID resume collisions, big-catalog timeouts, and SPARQL safety.

#### WI-106 — Fix `streams.c` `nwAt` fade bug, tall-row focus cutoff, `overP` leak, `best_pick()` `langs_named()` hotspot & "All" 150-item vs "Best fit" mismatch
- **Priority:** `P1` · **Category:** `QoL / UX` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [streams.c](src/screens/streams.c#L26-L85), [streams.c](src/screens/streams.c#L128-L145), [streams.c](src/screens/streams.c#L242-L273); [best.c](src/core/best.c#L205-L208)
- **Verified Evidence:** **Independently confirmed by 2 Helium agents.**
  1. `streams.c:81` overwrites `S.items[]` in-place *before* searching `S.items[j] == S.items[i]` to preserve `S.nwAt[k]`, corrupting fade-in timestamps on async arrivals.
  2. `streams.c:242-243` forces the *entire* previous row into view — a tall 16-line description pushes the focused row off the bottom of the screen!
  3. `streams_close(1)` (`142`) leaves `overP = 1`; `groups_clear()` omits `S.infoS = NULL`; `chipsX` snaps back to 0 abruptly (`273`).
  4. `rebuild()` runs `best_pick()` over only the truncated first 150 `"All"` items (silently hiding addons #5+ and making `"Best fit"` disagree with `best_choose()`!), while `langs_named()` runs ~30k–45k `strstr` calls per addon arrival!
- **Proposed Change:** Snapshot `prevItems`/`prevKind`/`prevNwAt` before overwriting; clamp `listY` so `itemY[idx] + itemH[idx]` stays in view; reset `overP = 0` and `S.infoS = NULL`; run `best_pick()` over *all* non-resume streams in `S.groups[]` + show a quiet overflow footer if `"All"` exceeds cap; tokenize `l` once per stream in `best.c` (10–30× faster `langs_named()`).
- **Impact & Verification:** Smooth async row fade-ins, always-readable focused rows, 100% Best-fit ↔ Auto-Play agreement, and much faster Streams sheet updates.

#### WI-107 — Streams sheet & Auto-Play QoL: failed/slow addon indicator + Retry, inline warning badges, 5-min `skipped[]` TTL & Hold-OK info
- **Priority:** `P2` · **Category:** `QoL / UX` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [streams.c](src/screens/streams.c#L50-L134), [streams.c](src/screens/streams.c#L206-L207), [streams.c](src/screens/streams.c#L343-L358); [best.c](src/core/best.c#L595-L616)
- **Verified Evidence:** Failed/timed-out addons vanish silently with no Retry button; stuck addons spin 60 s without naming which addon; `R_PLAIN` rows show no warning tag for `Not cached` / `DV P5` / `Too heavy` / `DTS` and ignore Hold-OK (`206`) unlike `R_BEST`/`R_RESUME`; `best_skip()` (`597`) blacklists a blipped URL for the **entire app session** with no TTL.
- **Proposed Change:** Report addon failures + offer a Retry button when empty/failed; show `"Waiting for <addon>…"` past 8 s; add a quiet muted warning tag on `R_PLAIN` *only* when a real hazard triggers (keeping SPEC R3 Player HUD untouched) + filename on `R_RESUME` + Hold-OK `info_open()` on `R_PLAIN`; add a 5-minute TTL `{ hash, at }` to `best.c:skipped[]`.
- **Impact & Verification:** Faster recovery from flaky addons/CDNs and avoids picking uncached/broken streams blindly.

#### WI-108 — Fix `coll.c` `ce_tt_came()` flash-write bug & main-thread parse, `trailer.c` uncancelled bursts/Piped cooldown & `taste.c`/`tastegraph.c` overhead/profile leaks
- **Priority:** `P2` · **Category:** `Performance` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [coll.c](src/core/coll.c#L48-L68), [coll.c](src/core/coll.c#L116-L199), [coll.c](src/core/coll.c#L236-L240); [trailer.c](src/core/trailer.c#L227-L245), [trailer.c](src/core/trailer.c#L307), [trailer.c](src/core/trailer.c#L456-L486); [taste.c](src/core/taste.c#L169-L195), [taste.c](src/core/taste.c#L246-L282), [taste.c](src/core/taste.c#L376-L461); [tastegraph.c](src/core/tastegraph.c#L27-L140), [tastegraph.c](src/core/tastegraph.c#L198-L336); [tastectx.c](src/core/tastectx.c#L48)
- **Verified Evidence:**
  - `coll.c`: `ce_tt_came:117` puts `int any = 0` outside the loop (rewriting *every* subsequent collection JSON to flash!); `on_tm` re-parses JSON on main thread instead of `net_json()`; `coll_pump` clears `wdFly` with no token check; `wd_map_send` head-of-line blocks on permanent failures.
  - `trailer.c`: `trailer_tick` retries `imdb_ask` and `piped_try` walks 5 mirrors (up to 100 s!) even after `sent || cancelled`; `on_piped` fails to cool down HTTP 429/500 mirrors with JSON bodies; `trailer_cancel` doesn't call `net_cancel()`; `strtok` at `456`.
  - `taste.c`/`tastegraph.c`: `taste_row` queries `lib_cw_items()` up to 4× and builds throwaway 9-node `cJSON` per card; `taste_row_shown` clones `tasteRest` (400 objs) up to 8×/frame and leaks `seenToday`/`callKey` across profile switches; `taste_init`/`taste_tick` parse/save pool synchronously on main thread; `walk()` repeats `idx_of()` ~2.7M times; `tastegraph.c` omits `pthread_mutex_destroy` & 4 NULL checks.
- **Proposed Change:** Scope `any` inside loop + use `net_json()` + add `wdTok` in `coll.c`; guard `sent || cancelled` + cool down non-media Piped replies + cancel `netId`s + `strtok_r` in `trailer.c`; share single `cw` snapshot, fill `Item` directly, batch `taste_row_shown` & clear on profile switch, move `pool_load`/`save` off main thread, pre-index `walk()` & add NULL checks in `tastegraph.c`.
- **Impact & Verification:** Eliminates wasted flash writes, fast-worker trailer saturation, startup main-thread JSON parse, and 5–10× background Taste CPU.

#### WI-109 — Fix `trakt.c` 429 bypass in `scrobble_get()`, `traktrows.c` double JSON round-trip, `rating.c` offline cache, `audorig.c` Cyrillic & hygiene
- **Priority:** `P2` · **Category:** `Code Hygiene` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [trakt.c](src/core/trakt.c#L51-L59); [scrobble.c](src/core/scrobble.c#L167); [traktrows.c](src/core/traktrows.c#L38-L50); [rating.c](src/core/rating.c#L28-L90); [audorig.c](src/core/audorig.c#L6); [stremio.c](src/core/stremio.c#L447-L468), [stremio.c](src/core/stremio.c#L1165); [traktwatch.c](src/core/traktwatch.c#L73); [reviews.c](src/core/reviews.c#L147)
- **Verified Evidence:** `scrobble_get()` ignores `trakt.c:pausedTo` 429 backoff; `traktrows.c:49-50` prints `cJSON` only for `stremio.c:on_catalog()` to re-parse it synchronously on the main thread; `rating.c` permanently caches `""` on offline/5xx failures; `audorig.c:6` byte-wise `tolower()` never matches capitalized Cyrillic `"Комментарий"`; `stremio.c:447` calls `getenv("SB_POSTER_FAIL")` per card per frame & doesn't `break` after matching TMDB size; `reviews.c:147` lacks slot generation token; `traktwatch.c:73` omits `sn`/`en` range check.
- **Proposed Change:** Check `trakt_paused()` in `scrobble_get()`; add `cJSON`-direct path for `traktrows`; skip caching empty ratings on `st == 0 || st >= 500`; add `"Коммент"` check; cache `SB_POSTER_FAIL` + `break` after `replace_in`; add `reviews` slot gen & `traktwatch` bounds check.
- **Impact & Verification:** Stops Trakt 429 storms, halves Trakt-row Home CPU, fixes transient offline missing ratings & Cyrillic commentary filtering.

---

### Section J — Settings, Profiles, Live TV, Store, Cast/HTTPD, Logging, Crash Reports, Update & i18n
*Files: `src/screens/{settings.c,whos.c,faces.c,livehub.c,livepeek.c,login.c,welcome.c,logcard.c,supportcard.c}`, `src/core/{store.c,profiles.c,profcarry.c,profsync.c,live.c,httpd.c,cast.c,castlink.c,applog.c,crashrep.c,logseal.c,update.c,i18n.c,notify.c,away.c}`*

#### WI-110 — Stop background `crashrep.c:stats_job()` mutating unlocked `store.c` JSON tree & guard `netNow`/`powerOff`/`statsBusy`
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [crashrep.c](src/core/crashrep.c#L319-L337), [crashrep.c](src/core/crashrep.c#L386), [crashrep.c](src/core/crashrep.c#L444-L467); [store.c](src/core/store.c#L65-L95) (`stats_job`, `stats_tick`, `crashrep_set_net`)
- **Verified Evidence:** **Independently confirmed by 2 Helium agents + directly spot-verified (`crashrep.c:460`).** Detached worker `stats_job()` calls `store_get("statsSent", "")`, `store_set("statsExtra", day)`, and `store_set("statsSent", day)` directly on the completely unlocked main-thread `store.c` cJSON tree & hash index! Also `crashrep_set_net()` (from `net_watch` worker) writes `netNow` unlocked while readers copy it, and `powerOff`/`statsBusy`/`perfSent` are plain `volatile int`.
- **Proposed Change:** Save the `day` + kind under `ctxMu` in `stats_job()` and release-store `perfSent = 1`; execute `store_get()`/`store_set()` strictly on the main thread inside `stats_tick()`. Protect `netNow` with `ctxMu` and use `__atomic` for flags.
- **Impact & Verification:** Eliminates a live cross-thread `cJSON` / `state.json` corruption crash. Test with `SB_STATS_DELAY=1` under TSan.

#### WI-111 — Synchronize `L.it`, `L.peek`, and `CSK[]` across Live TV probing threads
- **Priority:** `P0` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [live.c](src/core/live.c#L228-L235), [live.c](src/core/live.c#L264), [live.c](src/core/live.c#L316-L320), [live.c](src/core/live.c#L381), [live.c](src/core/live.c#L418), [live.c](src/core/live.c#L446-L466) (`CSK`, `probe_run`, `pr_run`, `live_start`, `live_peek`, `live_failover`)
- **Verified Evidence:** `probe_run()` reads `L.peek`/`L.it.id` under `L.mu` (`264`), while the main thread writes `L.peek`/`L.it` **unlocked** (`316,320,381,450,459`). `CSK[]` has **no mutex at all**, racing `snprintf` overwrites on the main thread (`231`) against `strcmp` in `probe_run()` (`264`) and `pr_run()` (`418`).
- **Proposed Change:** Move main-thread writes to `L.it`/`L.peek` inside `L.mu`; add `static pthread_mutex_t cskMu` guarding `ch_skip_add`/`ch_skipped`/`ch_skip_clear` (strict lock order `L.mu -> cskMu`, `PR.mu -> cskMu`).
- **Impact & Verification:** Eliminates torn-string UB/crashes during Live TV zapping and failover. Verify under TSan.

#### WI-112 — Gate upstream `update.c` auto-update (prevents fork overwrite + fixes broken 6 h throttle), telemetry defaults & upstream bug URLs
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [update.c](src/core/update.c#L26-L67), [update.c](src/core/update.c#L117-L176), [update.c](src/core/update.c#L226-L230), [update.c](src/core/update.c#L327-L328); [crashrep.c](src/core/crashrep.c#L293-L303); [logcard.c](src/screens/logcard.c#L34-L35)
- **Verified Evidence:** `update.c:327-328` sets `forceCheck = 1` on **every** cold launch, bypassing its own 6-hour `updAt` throttle (still writing `updAt` to `state.json` on every launch!) and polling upstream `stremio-origin/tizen` releases — if upstream publishes `1.2.1+`, the app prompts a QR install that **wipes all 18 revisions of custom features**! Also `update.c:50` uses `CLOCK_REALTIME`, `134/151` ignore `len`, `crashrep.c` defaults `SB_SUMMARIES=1` / `consent="true"`, and `logcard.c:34` links upstream issues.
- **Proposed Change:** Add a fork build guard (e.g., `SB_FORK_DISABLE_UPDATES` or repo override) disabling upstream release prompts by default on custom builds; remove `forceCheck = 1` at `327`, use `CLOCK_MONOTONIC` for intervals, use `cJSON_ParseWithLength`, and verify `SB_SUMMARIES=0` / fork issues URL if desired.
- **Impact & Verification:** Prevents accidental overwrite of custom features and eliminates pointless cold-launch HTTP + flash write.

#### WI-113 — Fix `cast.c` pairing lockout bypass (`wrong = 0` on empty `pair`) & silent WebSocket drops >32 KB
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [cast.c](src/core/cast.c#L28), [cast.c](src/core/cast.c#L92-L97), [cast.c](src/core/cast.c#L121-L128), [cast.c](src/core/cast.c#L164-L167), [cast.c](src/core/cast.c#L206), [cast.c](src/core/cast.c#L282-L297)
- **Verified Evidence:** `cast.c:124` resets `wrong = 0` on every empty `{"t":"pair"}` request — bypassing the 3-try / 60 s lockout for unlimited LAN brute-force guesses! `OUTCAP = 32768` (`28`) and `send_frame:95-96` silently drop WebSocket frames >32 KB (`plibitems`, big `tracks?`) with no error or close, stalling phone sync; `c->in`/`c->out`/`c->msg` (~640 KB across 4 slots) are never freed in `drop()`/`cast_stop()`.
- **Proposed Change:** Never reset `wrong` on empty `pair` (only on success or lockout expiry) + 5 s cooldown on code regen; grow `c->out` dynamically up to 256 KB (or support RFC 6455 64-bit length / chunk `plibitems`); free slot buffers in `cast_stop()` and `c->msg` in `drop()`.
- **Impact & Verification:** Closes LAN pairing brute-force bypass and fixes silent sync hangs on large libraries/track lists.

#### WI-114 — Optimize `store.c`: coalesced state queue, 64-bit `capBytes` race/overflow fix, 1 h `utimensat()` throttle & `notify.c`/`streams` trim
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `L` · **Scope:** `C-only`
- **Location:** [store.c](src/core/store.c#L30-L38), [store.c](src/core/store.c#L79), [store.c](src/core/store.c#L110-L149), [store.c](src/core/store.c#L163-L218); [notify.c](src/core/notify.c#L37-L41); [stremio.c](src/core/stremio.c#L1247-L1260)
- **Verified Evidence:**
  - `tree_flush()` (`135-138`) still calls `cJSON_PrintUnformatted(t->j)` **synchronously on the main thread** every 1.5 s (`store_pump()`) and appends duplicate `state.json` strings into the **same unbounded FIFO queue** behind image-cache writes!
  - `capBytes`, `askBytes`, `keptBytes`, `total`, `written` (`178-218`) are 32-bit `long` on ARMv7 (2 GiB overflow vs 64-bit `off_t`) and `capBytes` races unlocked between `prune_once()` and `cw_run()`.
  - `cache_read:168` calls `utimensat()` on **every single read hit** (turning read-only poster/meta hits into eMMC inode writes!).
  - `notify.c:37-41` runs `cJSON_PrintUnformatted()` **4 times** just to test equality + forces synchronous `store_flush()`; `stremio.c:1247-1260` bloats `state.json` with up to 60 multi-KB signed URLs + headers rewritten on every progress save.
- **Proposed Change:** Give state files a prioritized coalesced single-slot queue (replacing superseded writes); use `int64_t` under a mutex (avoiding 64-bit `__atomic_load_8` libatomic risk on ARMv7 softfp!) for `capBytes`/`keptBytes`; throttle `utimensat()` in `cache_read()` to once per hour (`time(NULL) - st.st_atime > 3600`); add parent-dir `fsync` on state renames; use `cJSON_Compare` in `notify.c` (drop eager flush); cap/split remembered `streams` out of hot `state.json`.
- **Impact & Verification:** Cuts main-thread serialization stalls, fixes 32-bit overflow & `capBytes` race, and slashes eMMC wear >95% on cache reads.

#### WI-115 — Speed up `i18n.c` 70+ file O(N×M) startup merge & add OOM/error guards
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `M` · **Scope:** `C-only` *(optional `C + Assets/Build` to pre-merge `<lang>.*.json` into 1 file per language)*
- **Location:** [i18n.c](src/core/i18n.c#L18-L26), [i18n.c](src/core/i18n.c#L67-L105)
- **Verified Evidence:** `i18n_init()` opens and parses 70+ `<lang>.<part>.json` files sequentially on the main thread and merges every key via `cJSON_DeleteItemFromObjectCaseSensitive()` — **O(N_total × M_part)** on ARMv7! Also `read_all:26` omits `n >= 0` & `malloc` checks; `index_build:18` omits `calloc` check; `subst:105` recomputes `strlen(k1)`/`strlen(k2)` inside the loop.
- **Proposed Change:** Merge directly into a flat string arena + open-addressed hash table (O(N), zero intermediate `cJSON` linked-list rebuilds); add `n >= 0` + NULL checks; hoist `k1len`/`k2len`. Optionally pre-merge `<lang>.json` at package time.
- **Impact & Verification:** Faster cold start & language switch for non-English locales and zero OOM crash paths.

#### WI-116 — Remove blocking `store_writes_wait()` & O(N×M) sync scans from main thread in `profsync.c` / `profcarry.c`
- **Priority:** `P1` · **Category:** `Latency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [profsync.c](src/core/profsync.c#L51-L57), [profsync.c](src/core/profsync.c#L132-L219); [profcarry.c](src/core/profcarry.c#L165-L185)
- **Verified Evidence:** `src_open()` calls **`store_writes_wait()`** on the main/render thread (blocking until every queued image-cache write & `fsync` drains!) + synchronous `store_read_json()`/`store_write_json()` for inactive profiles; `profsync_plib_items`/`profsync_set_items` do O(N × M) nested scans; `hjson:157` calls `cJSON_PrintUnformatted` per entry just to FNV-hash; `rev_put4:169` dirties `profiles` on every loop iteration; `profcarry.c:165` wipes all `sent[]` hashes on any single batch failure.
- **Proposed Change:** Index `remoteMeta` in a temporary hash table (O(N + M)); hash `cJSON` nodes structurally without `PrintUnformatted`; batch `store_root_set_node("profiles")` once after `set_diff()`; move inactive-profile disk I/O off the main thread; clear only the failed batch's hash in `profcarry.c`.
- **Impact & Verification:** Eliminates multi-hundred-ms main-thread hitches during multi-profile / phone-cast sync.

#### WI-117 — QoL + Perf: Add zero-I/O `vcs_usage()` for Settings → Playback (usage + descriptions + clear confirm) & Stats for nerds (killing 15 s 2,048-file `dir_bytes` scans)
- **Priority:** `P1` · **Category:** `QoL / UX` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [vcstore.c](src/core/vcstore.c#L264-L502); [vcache.c](src/core/vcache.c#L1311-L1320); [settings.c](src/screens/settings.c#L292-L296), [settings.c](src/screens/settings.c#L431), [settings.c](src/screens/settings.c#L472), [settings.c](src/screens/settings.c#L619); [nerds.c](src/ui/nerds.c#L44-L55), [nerds.c](src/ui/nerds.c#L71-L87)
- **Verified Evidence:** **Independently confirmed by 3 Helium agents.**
  1. `settings.c:472` (`keep_ds()`) silently hides the helpful descriptions of `videoCache`, `__clearVideo`, `playerNotice`, and `playerClock`!
  2. There is **no `vcs_usage()` API** — users cannot see whether 0 MB or 3.8 GB is used, how many titles are cached, or whether low storage shrank/blocked the cache. Meanwhile a single accidental OK on `Clear Cache` (`619`) or choosing `Off` (`431`) immediately wipes up to 4 GB with no confirmation.
  3. `nerds.c:44-55, 87` recursively `lstat()`s up to **2,048 `video-cache-v1` block files every 15 seconds** during active 4K playback!
- **Proposed Change:** Add zero-I/O `vcs_usage(VcsUsage *out)` (~10 µs RAM sum of `D.idx` under `io`, exposed via `vcache_usage()`). Add `videoCache`, `__clearVideo`, `playerNotice`, `playerClock` to `keep_ds()`, showing concise live usage (`"642 MB of 1 GB used · 4 titles"` / low-space warning) while strictly keeping R5's 5-choice picker & `Clear Cache` last; require a quick 2-step confirmation before wiping when `usedBytes > 0`. In `nerds.c`, skip descending into `video-cache-v1/`, add `u.usedBytes` directly (stretch `dir_bytes` to 60 s during playback), and add a dedicated `video cache` row.
- **Impact & Verification:** Full cache transparency + wipe safety in Settings and eliminates 2,048 flash `lstat()`s every 15 s in Stats for nerds.

#### WI-118 — QoL: Add Settings diagnostics & one-click reset for learned `tvCaps2` flags (`dv81Hls`, `hlsHevcOk`, `ref*`) + speed re-test
- **Priority:** `P1` · **Category:** `QoL / UX` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [best.c](src/core/best.c#L366-L401), [best.c](src/core/best.c#L654-L677); [settings.c](src/screens/settings.c#L289), [settings.c](src/screens/settings.c#L420-L423)
- **Verified Evidence:** `tvCaps2` permanently stores learned flags (`dtsLearned`, `hlsHevcOk`, `dv81Hls`, `dv5Hls`, `refAv1`, `refHevc10`, `refDv`, `ref4k`, `refHdr`) with **zero UI in Settings to inspect or reset them** if poisoned (e.g., pre-rev12 `dv81Hls = 0` or 2 transient 4K errors capping `maxRes = 1080` forever!). Re-running the internet speed test also requires toggling `autoBest` off and back on (`421`).
- **Proposed Change:** Add `best_reset_learned()` clearing learned flags/refusals and re-probing `best_caps_probe()`. Expose a clean action row in Settings → About (or Playback before Clear Cache so Clear Cache stays last per R5!) showing detected limits & allowing one-click reset + direct speed re-test when `best_on()`.
- **Impact & Verification:** Instant user recovery from poisoned capability flags and easy network speed re-tests.

#### WI-119 — Eliminate per-frame `malloc` + O(N²) tab loop, linear `live_reach`/`live_pinned` scans & 1,024-channel `fk[]` cap in `livehub.c`
- **Priority:** `P1` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [livehub.c](src/screens/livehub.c#L211-L230), [livehub.c](src/screens/livehub.c#L287-L303), [livehub.c](src/screens/livehub.c#L323-L367)
- **Verified Evidence:** `hub_draw_body:325-336` calls **`malloc(sizeof pvName)` + `free()` every single frame** with an O(ntab²) `strcmp` loop; every visible tile every frame runs linear `live_reach()` (128 slots) + linear `live_pinned()` (30 cJSON pins); line `303` calls `key_hint(-9999, ...)` twice every frame purely to measure widths; `static float fk[1024]` drops focus lift/shadow past channel 1,024.
- **Proposed Change:** Replace per-frame `malloc` with static buffer (skip loop when settled); cache `w0`/`w1` by `i18n_gen()`; cache pinned/reach lookups by `store_serial()`/ver; track focus animation in a tiny active-focus LRU instead of fixed `fk[1024]`.
- **Impact & Verification:** Eliminates 60 heap alloc/frees per second and thousands of per-frame `strcmp`s in Live Hub.

#### WI-120 — Fix `applog.c` signal-handler buffer races & async-signal-unsafe `snprintf()` + `logseal.c` 3-pass churn & missing `share_snapshot` keys
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [applog.c](src/core/applog.c#L78), [applog.c](src/core/applog.c#L101-L104), [applog.c](src/core/applog.c#L183-L228), [applog.c](src/core/applog.c#L340-L368), [applog.c](src/core/applog.c#L418), [applog.c](src/core/applog.c#L509); [logseal.c](src/core/logseal.c#L16-L19), [logseal.c](src/core/logseal.c#L73-L93)
- **Verified Evidence:**
  - `applog.c:186-219`: `write_record()` calls async-signal-unsafe `snprintf()` inside `on_signal`/`on_hang`, shares global scratch buffers between `SIGSEGV` and `SIGUSR2` without an atomic ownership CAS, uses plain `volatile` for `hbAt`/`hbFront`/`hbHung`/`hangDone`, and omits 4 NULL checks (`78, 340, 418, 509`).
  - `logseal.c:73-93`: `logscrub_line()` executes **3 full heap alloc + byte-by-byte copy + free passes on every kept log line** during playback!
  - `share_snapshot:366-368` omits custom settings (`videoCache`, `playerNotice`, `playerClock`, `dv7Convert`, `nerdStats`, `accent`, `spoilers`, `bgTrailer`, etc.).
- **Proposed Change:** Guard `write_record()` with atomic CAS + async-signal-safe hex/dec formatters + `__atomic` heartbeat flags + 4 NULL checks; add fast-path no-alloc skip in `logscrub_line()` when a line has no `"http"`, `'@'`, or 24-char token run; add custom settings keys to `share_snapshot()`.
- **Impact & Verification:** Reliable crash/hang records, zero per-line `malloc`/`free` churn on ordinary log lines, and complete diagnostic snapshots in Share logs.

#### WI-121 — Cache `preview_acct()` library count, fix `supportcard.c` double `K_OK` draw, free leaked `welcome`/`login` FBOs & move `faces.c` disk reads off main thread
- **Priority:** `P2` · **Category:** `Performance` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [settings.c](src/screens/settings.c#L414-L424), [settings.c](src/screens/settings.c#L792), [settings.c](src/screens/settings.c#L1077-L1101); [supportcard.c](src/screens/supportcard.c#L137-L145); [welcome.c](src/screens/welcome.c#L938-L979), [welcome.c](src/screens/welcome.c#L1185-L1187); [login.c](src/screens/login.c#L122-L128), [login.c](src/screens/login.c#L188); [faces.c](src/screens/faces.c#L149-L158)
- **Verified Evidence:** `settings.c:792` walks the entire `lib` cJSON object *every frame* while Log out is focused, `ab_tick()` reformats every frame, and `draw_row:1087-1088` emits 145 `gfx_circle()`s/frame for the speed spinner; `supportcard.c:139-144` double-draws `K_OK` `key_hint`, defeating focus dimming; `welcome.c:978` leaks `orbT[0..1]` (~660 KB VRAM) and re-parses `whatsnew.json` if `W.url` is empty; `login.c:122` leaks `glowT` (~330 KB VRAM) forever; `faces.c:155` runs up to 16 synchronous `cache_read()`s on the Detail-open animation frame.
- **Proposed Change:** Cache `libCount` & `ab_tick` on `lib_version()`/`store_serial()`, lighten speed spinner; delete duplicate lines `supportcard.c:139-140`; free `orbT[0..1]` & `glowT` on exit + add `loaded` flag in `welcome.c`; read `face2:` via `net_file()`/worker in `faces.c`.
- **Impact & Verification:** Reclaims ~1 MB GPU VRAM, removes Detail-open disk jank & Settings O(N_lib) frame spikes, and fixes support-card visual dimming.

#### WI-122 — Harden `httpd.c` (OOM check, `POST` secrets, security headers, `httpd_stop`) & fix `castlink.c:on_pref()` parity + receiver opt-out
- **Priority:** `P2` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [httpd.c](src/core/httpd.c#L30), [httpd.c](src/core/httpd.c#L68), [httpd.c](src/core/httpd.c#L121-L183); [castlink.c](src/core/castlink.c#L145-L157); [app.c](src/core/app.c#L1126)
- **Verified Evidence:** `httpd.c:68` omits `realloc` NULL check; `/tmdb/set`, `/trakt/set`, `/ts/set` send secrets in `GET` query strings without `Referrer-Policy: no-referrer` / `X-Content-Type-Options: nosniff`; `stopReq` is never wired (`httpd_stop()` missing, socket lingers 15 min); `castlink.c:146` bypasses `settings_apply_pref()` side effects (`bingeWatch` → `enableNextVideo`, `autoBest`) on extra profiles; LAN Cast receiver has no Settings disable switch.
- **Proposed Change:** Check `realloc`, switch `/set` to `POST`, add security headers, wire `httpd_stop()` on exit/background; sync `enableNextVideo` in `castlink.c:on_pref()`; optionally expose a Cast receiver toggle in Settings.
- **Impact & Verification:** Closes OOM crash, tightens local web/LAN security, and keeps remote pref sync consistent.

#### WI-123 — QoL: Surface `Stats for nerds`, reconcile `KH_CH` favorite hint in `livehub.c` & optimize Live TV RAM, parallel probing & A–Z jump
- **Priority:** `P2` · **Category:** `QoL / UX` · **Effort:** `L` · **Scope:** `C-only`
- **Location:** [settings.c](src/screens/settings.c#L236); [livehub.c](src/screens/livehub.c#L154-L165), [livehub.c](src/screens/livehub.c#L307-L311), [livehub.c](src/screens/livehub.c#L353-L367); [live.h](src/core/live.h#L16); [live.c](src/core/live.c#L21-L25), [live.c](src/core/live.c#L129-L225)
- **Verified Evidence:** `nerdStats` is buried at the very bottom of About; `livehub.c:308` shows `KH_CH` (`CH` key) for Favorite on `SB_TPK`, yet `hub_key:154,165` only accepts `K_GREEN` and ignores `K_CH_UP`/`K_CH_DOWN`! `LiveCh` fixed arrays (`64 × 1,000 × 840 B` = up to 45+ MB RAM); `live.c:works()` probes streams sequentially so 1–2 dead streams exhaust the 8 s `GIVEUP` before reaching a working backup; large 6-column channel grids lack A–Z jump/filter.
- **Proposed Change:** Surface `nerdStats` more prominently (keeping `Clear Cache` last in Playback); verify/wire `CH` favorite action in `livehub.c`; pool/heap-allocate `LiveCh` URL strings (3–5× less RAM); probe top 2–3 channel streams concurrently with 2 s connect timeout; add A–Z jump when `l->n > 60`.
- **Impact & Verification:** Faster Live TV tuning with fewer false off-air errors, lower IPTV RAM, consistent `CH` favorite hint, and easier Stats access.

#### WI-124 — (`C + Assets/Build`) Localize custom `settings.c` & missing `httpd.c` phone-page strings across 28 languages
- **Priority:** `P2` · **Category:** `QoL / UX` · **Effort:** `M` · **Scope:** `C + Assets/Build` *(`PK[]` in `httpd.c` is C-only; adding translations to `assets/i18n/` requires updating `repack_tpk()`)*
- **Location:** [settings.c](src/screens/settings.c#L292-L296), [settings.c](src/screens/settings.c#L641); [httpd.c](src/core/httpd.c#L39-L44), [httpd.c](src/core/httpd.c#L111-L115), [httpd.c](src/core/httpd.c#L171-L178)
- **Verified Evidence:** Custom Playback labels (`playerNotice`, `playerClock`, `"Video Cache"`, `"Clear Cache"`, clear toasts) have no translations in `assets/i18n/` (and `"Video Cache"`/`"Clear Cache"` use Title Case vs neighbors' sentence case); `httpd.c:PK[]` omits every playback-link & torrent-server phone-page string, forcing English even on localized TVs.
- **Proposed Change:** Add missing strings to `httpd.c:PK[]`, optionally unify casing while respecting SPEC R5 clarity, and add `assets/i18n/` entries once `repack_tpk()` supports asset overlays.
- **Impact & Verification:** Clean 28-language consistency across Settings and QR phone pages.

#### WI-125 — Refresh `welcome.c` guide mockups to match SPEC R2/R3/R5 + Settings/Profiles/Live hygiene sweep
- **Priority:** `P3` · **Category:** `Code Hygiene` · **Effort:** `M` · **Scope:** `C + Assets/Build` *(optional if bumping `whatsnew.json`; all code cleanups & mockups are `C-only`)*
- **Location:** [welcome.c](src/screens/welcome.c#L284-L298), [welcome.c](src/screens/welcome.c#L557-L594); [settings.c](src/screens/settings.c#L102-L661); [store.c](src/core/store.c#L53); [whos.c](src/screens/whos.c#L450); [profiles.c](src/core/profiles.c#L80-L107); [live.c](src/core/live.c#L36); [livehub.c](src/screens/livehub.c#L235-L244); [livepeek.c](src/screens/livepeek.c#L164-L168); [logcard.c](src/screens/logcard.c#L58); [crashrep.c](src/core/crashrep.c#L358-L360), [crashrep.c](src/core/crashrep.c#L446); [away.c](src/core/away.c#L37-L40)
- **Verified Evidence:** `welcome.c` mock OSD still draws R3-removed stream tech chips (`"4K"`, `"HDR10"`, `"EAC3 5.1"`) & left-aligned buttons, and omits R2/R5 Settings rows. Minor hygiene: dead `lookList`/`if (0 && ...)` & missing `n > 0` / bounds guards in `settings.c:207,392,644,661`; `"uiSoundVol"` missing from `store.c:PERSON[]`; `whos.c:450` skips `board_addons_changed()` if `sig == 0`; `profiles.c:103` collision loop & duplicate `PERSON[]`; non-ISO GNU statement-expr `CH_H` in `live.c:36`; unreachable CRT anim in `livehub.c:235-244`; 30 circles/frame in `livepeek.c:164`; potential RTL double-mirror in `logcard.c:58`; unguarded webOS Luna calls in `crashrep.c:358`/`away.c:37` & non-atomic `keep_summary:446`.
- **Proposed Change:** Update `welcome.c` mockups to match R2/R3/R5 and apply the targeted 1–5 line hygiene cleanups.
- **Impact & Verification:** Accurate interactive guide, stricter ISO C11 cleanliness, and tighter bounds safety.

---

### Section K — Cross-Cutting Concurrency, Lifecycle, 32-bit ARMv7 Hardening, Build/Test DevEx & Docs
*Files: `src/main.c`, `src/platform/tizen/{host_bridge.c,devnet.c}`, `src/core/pace.h`, `tools/*`, `tests/*`, the external Windows Tizen builder (`build_tizen.py`), `TASKS.md`, `HANDOFF.md`*

#### WI-126 — Complete player close, app exit (`main.c`), backgrounding (`sb_host_life(0)`) & `p2p_shutdown()` teardown seams
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `M` · **Scope:** `C-only`
- **Location:** [main.c](src/main.c#L416), [main.c](src/main.c#L554-L560); [host_bridge.c](src/platform/tizen/host_bridge.c#L347-L351); [player.c](src/screens/player.c#L2802-L2869); [prevsrc.c](src/core/prevsrc.c#L95); [p2p.c](src/core/p2p.c#L562-L569)
- **Verified Evidence:**
  1. `main.c:554-560` exits without calling `player_shutdown()`, `hls_conv_stop()`, `sp_close()`, `hproxy_shutdown()`, `ps_cancel()`, or `video_unload()`.
  2. `sb_host_life(0)` (`host_bridge.c:350`) pauses video but does **not** call `vcache_background(1)` directly — if Tizen freezes `sb_host_frame()` immediately on Home/standby, `main.c:416` never runs and `vcache` keeps downloading/writing while backgrounded!
  3. `finish_close:2802` omits `hls_conv_stop()`, `ps_cancel()`, and `pics_tex_drop()`, and `close_player:2861` calls `ps_hold(0)` instead of `ps_cancel()`, letting `prevsrc` keep downloading/decoding up to 150 s / 96 frames on the Home menu!
  4. `p2p_shutdown:562-567` omits `remote_drop()`, leaving external `stremio-service` downloading after app exit.
- **Proposed Change:** Export `player_shutdown()` & `hproxy_shutdown()` and call them in `main.c:556` before `p2p_shutdown()`/`vcache_shutdown()`/`store_flush_now()`/`SDL_GL_DeleteContext()`; add `hls_conv_stop()`, `ps_cancel()`, and `pics_tex_drop()` to `finish_close()` (preserving `keepVideo`); call `vcache_background(1)` directly inside `sb_host_life(0)`; call `remote_drop()` inside `p2p_shutdown()`.
- **Impact & Verification:** Clean worker teardown on exit, zero background bandwidth/flash churn on Home/standby, and no post-close `prevsrc` or remote-torrent leaks.

#### WI-127 — Switch all 9 `pthread_cond_timedwait` sites from `CLOCK_REALTIME` to `CLOCK_MONOTONIC`
- **Priority:** `P1` · **Category:** `Reliability/Concurrency` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [vcache.c](src/core/vcache.c#L103-L121); [video_tizen.c](src/platform/tizen/video_tizen.c#L184-L187); [host_bridge.c](src/platform/tizen/host_bridge.c#L290-L293); [usb.c](src/core/usb.c#L250-L251); [devnet.c](src/platform/tizen/devnet.c#L88-L89); [mkvsubs.c](src/core/mkvsubs.c#L946-L952); [asssubs.c](src/ui/asssubs.c#L166), [asssubs.c](src/ui/asssubs.c#L228); [picsubs.c](src/core/picsubs.c#L76); [seekprev.c](src/core/seekprev.c#L394), [seekprev.c](src/core/seekprev.c#L542-L543), [seekprev.c](src/core/seekprev.c#L778)
- **Verified Evidence:** **Independently identified across 5 Helium agents.** All 9 modules initialize condvars with default `CLOCK_REALTIME`. On a Smart TV waking from standby or syncing NTP/broadcast time, a backward clock jump freezes `host_bridge.c:293` (blocking HostC/D's draw thread!), `video_tizen.c` polling, `vcache.c`, `mkvsubs.c`, `seekprev.c`, `asssubs.c`, `picsubs.c`, and `usb.c`; a forward jump causes busy-spins. Plus `mkvsubs.c:948` can produce `tv_nsec == 1000000000L` (`EINVAL` spin!), and `vcache.c:118` can overflow 32-bit `long` if `ms >= 1148`.
- **Proposed Change:** Add a tiny shared helper `sb_cond_init_mono(pthread_cond_t *cv)` using `pthread_condattr_setclock(&attr, CLOCK_MONOTONIC)` (glibc ≥ 2.3.3, strictly ≤ 2.24) and overflow-safe `sb_mono_deadline(struct timespec *ts, int ms)` across all 9 modules.
- **Impact & Verification:** Makes the entire app 100% immune to TV NTP/standby clock steps and `EINVAL` busy-spins. Verify zero new glibc > 2.24 symbols via `tizen-libcheck.py`.

#### WI-128 — Bound default 8 MiB pthread stacks to 256–1024 KiB across worker threads (reclaims ~250+ MiB 32-bit VA)
- **Priority:** `P1` · **Category:** `Memory/I/O` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [vcache.c](src/core/vcache.c#L238), [vcache.c](src/core/vcache.c#L1178); [net.c](src/core/net.c#L291-L292); [seekprev.c](src/core/seekprev.c#L779-L786), [seekprev.c](src/core/seekprev.c#L1276-L1278); [hproxy.c](src/core/hproxy.c#L392); [nerds.c](src/ui/nerds.c#L87); [plat_tizen.c](src/platform/tizen/plat_tizen.c#L49-L59)
- **Verified Evidence:** **Independently identified across 5 Helium agents.** On 32-bit ARMv7 Linux (2 GB user virtual address space), glibc defaults every `pthread_create(..., NULL, ...)` to an **8 MiB** virtual stack! Together, `net.c` (12 threads = 96 MiB), `seekprev.c` (9–13 threads = ~104 MiB), `vcache.c` (writer+worker = 16 MiB), `hproxy.c` (per-HTTP-request threads!), `nerds.c`, and `plat_tizen.c` reserve **~250+ MiB of 32-bit VA** (while `vcache.c:1068` already proved 512 KiB works cleanly).
- **Proposed Change:** Add a tiny shared `sb_thread_start(..., size_t stackBytes)` helper using `pthread_attr_setstacksize`: `256 KiB` for `nerds`/`plat_tizen` watchers, `512 KiB` for `net`/`vcache`/`seekprev` fetch-load-save-warm/`hproxy` `/s/` relay, and `1 MiB` for FFmpeg-calling `decode_run`/`vfy_run`/converter `serve` (verify peak stack frames stay well below cap, e.g., `hproxy` `req[8192]+path[8192]` + `enc[12300]` = ~29 KiB).
- **Impact & Verification:** Cuts 32-bit virtual address reservation by ~220+ MiB and speeds up per-request `hproxy` thread creation. Verify `/proc/self/status` `VmSize` and run 4K DV7/TrueHD/preview stress tests.

#### WI-129 — (`C + Assets/Build`) Fix `build_tizen.py` warning swallowing (+ hidden `traktwatch.c:2` warning), separate `obj-dev`, `-MMD -MF` builds, fast TPK repack & `private-check.py` false positive
- **Priority:** `P1` · **Category:** `DevEx/Testing` · **Effort:** `M` · **Scope:** `C + Assets/Build` *(edits the external Windows Tizen builder (`build_tizen.py`), `tools/private-check.py`, `tools/elfstrip.py`, `src/core/traktwatch.c:2`)*
- **Location:** `external `build_tizen.py`:55-57, 296, 415-438, 497-510`; [traktwatch.c](src/core/traktwatch.c#L2); [private-check.py](tools/private-check.py#L25), [private-check.py](tools/private-check.py#L69-L96); [elfstrip.py](tools/elfstrip.py#L14-L19)
- **Verified Evidence:** **Empirically verified via full 117-file Zig CC audit!**
  1. `build_tizen.py:55-57` has `if r.stderr.strip(): pass` — **silently hiding every compiler warning!** Our Zig 0.17.0 audit confirmed a hidden warning in `src/core/traktwatch.c:2` (`_DEFAULT_SOURCE` redefined because `-D_GNU_SOURCE` + `-include host_bridge.h` already defines it).
  2. `build_tizen.py:296` hardcodes `-DSB_RELEASE=1` even with `SB_DEV_CFLAGS='-DSB_TPK_NETLOG'`; `newest_h` rebuilds *all* 117 C files on any single `.h` touch; shares one `obj/` dir between release & dev; never deletes stale `.o` files; omits `private-check.py` and unstripped debug-`.so` archival by `SBBUILDID`; and `repack_tpk()` decompresses & re-deflates all ~2,360 base TPK entries every build!
  3. `tools/private-check.py:25` flags `stremio-origin-tizen` (the repo folder name!) against `-DSB_PKG_PREFIX="stremio-origin-tizen-"`, guaranteeing a false positive on every build; line `96` checks global `bad` across multi-file CLI runs. `tools/elfstrip.py` mutates `sys.argv[1]` in place without `with open`.
- **Proposed Change:** Guard `traktwatch.c:2` with `#ifndef _DEFAULT_SOURCE`; print `r.stderr` in `compile_many()` (and optionally fail on unexpected warnings); omit `-DSB_RELEASE=1` when `SB_TPK_NETLOG` is set; split `obj-dev`; switch to `-MMD -MF` per-TU depfiles + stale `.o` pruning; run `private-check.py` on release builds; archive unstripped `.so` by `SBBUILDID`; raw-copy compressed zip bytes (or optionally overlay modified `assets/`/`libsbdts.so`) in `repack_tpk()`; allowlist exact `stremio-origin-tizen-` prefix + per-package `pkg_bad` in `private-check.py`.
- **Impact & Verification:** Restores real zero-warning guarantees, cuts incremental header-edit + TPK repack turnaround dramatically, unlocks `assets/`/`libsbdts.so` updates, and makes `private-check.py` pass cleanly.

#### WI-130 — Close automated test gaps for Revisions 11–18 & add Windows Zig pure-C smoke runner
- **Priority:** `P1` · **Category:** `DevEx/Testing` · **Effort:** `L` · **Scope:** `C-only` *(tests)*
- **Location:** [tests/mkvsubs/run.py](tests/mkvsubs/run.py#L91-L92), [tests/mkvsubs/test_seek.c](tests/mkvsubs/test_seek.c#L9-L12); [tests/vcache/run.py](tests/vcache/run.py#L25-L48); [tests/profiles/test_profiles.c](tests/profiles/test_profiles.c#L4-L25)
- **Verified Evidence:** **Zero automated tests** cover the highest-risk recent revisions (11–18): rev 11 `mkv_tap_*` multi-track PGS & `mkv_cache_offset_try`, revs 12–16 `hproxy` converter (`conv_serve`, `rd_read`, `reqGen`, `-1.ts`) & `video_tizen` (`play_fix`, `rsMu`, `timedSeekWant`), and rev 18 `vcache_prefetch`/`hintSeq` — which is directly how **WI-020 (`tap_wants` rev 11 bypass)** and **WI-012 (`plan_read` 1 MiB seek-prefetch truncation)** slipped through! Existing runners require Linux/WSL and were skipped across revs 10–18.
- **Proposed Change:** Add `tests/run_smoke.py` invoking local `zig cc -target native` for pure-C suites (`test_reveal.c`, `strip_test.c`, `best_test.c` under `SB_BEST_PURE`, `forced`, `audorig`, `resample`, `vcrange`) + WSL hook for POSIX suites; add targeted regression tests for `mkv_tap` multi-track PGS (WI-020/026), `hproxy` `rd_read` short hops & `-1.ts`, `vcache_prefetch` hint retention/1 MiB check, and `video_tizen` `play_fix`/drop purge.
- **Impact & Verification:** Catches Rev 11–18 class regressions locally on Windows in seconds before deploying to the S90F.

#### WI-131 — Fix `main.c` Tizen profiler stack walk, truthful `nerds_frame` accounting & `devnet.c` dev-tooling rough edges
- **Priority:** `P2` · **Category:** `DevEx/Testing` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [main.c](src/main.c#L32-L51), [main.c](src/main.c#L119-L132), [main.c](src/main.c#L526); [devnet.c](src/platform/tizen/devnet.c#L33), [devnet.c](src/platform/tizen/devnet.c#L69-L125)
- **Verified Evidence:** `prof_start:51` scans `/proc/self/maps` for `[stack]` (the **.NET host's** stack, NOT `app_main`'s pthread stack!), breaking `profUp` caller walks on Tizen; `prof_report:46` dumps up to 1,024 `[praw]` lines synchronously on the drawing thread; `nerds_frame:526` omits `accPreFrame` (hiding `net_pump`/`store_pump`/`img_pump` spikes from Stats for nerds!); `devnet.c` holds global `tpk_dev_injecting = 1` across `usleep(40000)` (dropping real user key detection), allocates unbounded `malloc(size - from + 1)` on `/log`, lacks path delimiters on `/key`/`/shot`/`/seek`, uses plain `volatile int` for `tpk_dev_seek_ms`/`prefetch_off`, and `/stats` omits RSS/free/`video_state`/`pace_feeding`.
- **Proposed Change:** Use `pthread_getattr_np` + `pthread_attr_getstack` in `prof_start()`, guard `a >= profBase`, buffer/cap `[praw]`; include `accPreFrame` in `nerds_frame()`; pass `sbh_key_injected(k, down)`, cap `/log` chunks to 512 KiB, add path delimiters, use `__atomic` flags, and enrich `/stats`.
- **Impact & Verification:** Real caller stacks in `/prof?on=1` on S90F, honest CPU ms in Stats for nerds, and safer `/log` + `/stats` benchmarking.

#### WI-132 — Clean up `pace.h` broken include guard & leftover rev 13/17 header/comment hygiene
- **Priority:** `P2` · **Category:** `Code Hygiene` · **Effort:** `S` · **Scope:** `C-only`
- **Location:** [pace.h](src/core/pace.h#L16-L19); [pace.c](src/core/pace.c#L12); [video.h](src/core/video.h#L25), [video.h](src/core/video.h#L36); [mkvsubs.c](src/core/mkvsubs.c#L567), [mkvsubs.c](src/core/mkvsubs.c#L1136), [mkvsubs.c](src/core/mkvsubs.c#L1717)
- **Verified Evidence:** `pace.h:16` closes `#endif` *before* declaring `pace_feed`, `pace_feeding`, and `pace_observe` on lines `17-19`; `pace.c:12` retains test macro `#define FEED_HALF 0`; `video.h:25,36` has glued comments; `mkvsubs.c:567,1136` uses unsynchronized static log throttles `bigSaid`/`said` and line `1717` comment says `2048` while code checks `512`.
- **Proposed Change:** Move `#endif` to the end of `pace.h`, finalize `FEED_HALF` alongside WI-006, move `bigSaid`/`said` onto `MkvSession`, and fix comments.
- **Impact & Verification:** Clean headers and TSan-clean log throttling with zero runtime risk.

#### WI-133 — Reconcile stale `TASKS.md` / `HANDOFF.md` deployment & commit state and document `.so`-only repack boundary
- **Priority:** `P3` · **Category:** `DevEx/Testing` · **Effort:** `S` · **Scope:** `Docs`
- **Location:** `TASKS.md`, `TASKS.md`; `HANDOFF.md`, `HANDOFF.md`
- **Verified Evidence:** `TASKS.md:11` still lists "Revision nine, 2026-12-19" under Pending deployment (revisions 10–18 already deployed!) and lines `20-25` still mark revisions 10–14 uncommitted; `HANDOFF.md:5` conflicts with line `7` on which build is installed on the S90F, `68-78` stops at rev 13, and `92` ("Next session") still refers to rev 8 with "No actual device startup timings are available yet."
- **Proposed Change:** Refresh `TASKS.md` and `HANDOFF.md` to reflect the single live installed build (`release-1f30486.tpk`), pending `release-aa11a3a.tpk`, clean archived history, and `.so`-only repack boundary. Keep all 5 workflow docs locally excluded via `.git/info/exclude`.
- **Impact & Verification:** Prevents future threads from acting on stale deployment/commit state.

---

## 4. Verified Clean & False-Positive Exclusions Log

Every item below was **explicitly audited and verified clean** (or intentionally designed per `SPEC.md` / prior revisions) so engineers and future agent threads do **not** waste time re-auditing or regressing them:

- **Direct Spot-Verification Exclusion (`hproxy.c:64` `tap_feed`):** One agent flagged `tap_feed()`/`serve()` lacking an extra refcount on `Ent.tapUd`; direct verification of `src/core/mkvsubs.c:1201, 1208` confirmed `mkv_tap_open()` calls `mkv_retain(tp->s)` synchronously inside `hproxy.c:mu` and `mkv_tap_close()` calls `mkv_release(tp->s)`. Thus `c->tapSt` owns a valid reference and `tap->open()` is **NOT** a UAF. (The real `NENT = 8` active-tap slot eviction bug at `hproxy.c:424` IS kept in **WI-053**.)
- **Zero `PT_TLS` / Strict Tizen ABI Compliance:** Verified across all 10 domains — `net.c:164-175`, `text.c:53-86`, `seekprev.c:35-40`, and `live.c:190-192` all use `pthread_key_t`/`pthread_once` under `#ifdef SB_TPK` / `#ifdef SB_TIZEN`. `exports.map` exports strictly the 15 `sb_host_*` symbols. `-DSB_TPK=1 -DSB_TIZEN=1 -D_FILE_OFFSET_BITS=64` are active in `build_tizen.py`.
- **SPEC R1–R5 Compliance Verified Intact:**
  - **R1 (`streams.c:68, 83-84`):** Top-pinning at `S.idx == 0` as addons arrive and selection tracking when `S.idx > 0` are intact; Rev 15 `MOVED()` realloc fixup (`94-100`) is intact.
  - **R2 (`player.c:2968-2979`):** `playerNotice` & `playerClock` toggles and `P.dimT` top-gradient suppression work cleanly.
  - **R3 (`player.c:114-116, 1491-1515, 3013-3043, 3613-3776`):** `DOCK_BOTTOM=34`, centered Play/Pause, stationary circular icons, 2 s delayed hints, zero stream chips / `PAUSED` label / side vignette, and intentional glare removal (`aa11a3a`) are intact.
  - **R4 (`player.c:415-471, 615-623, 4184-4197`):** Immediate playback, chronological 5-frame preview strip (center first, inside-out pairs), silent resume, and uniform Tizen reveal matte are intact.
  - **R5 (`settings.c:256-257, 294-296, 401, 605`, `vcstore.c`):** Exact 5-choice Video Cache picker (`Off`–`4 GB`), `Clear Cache` last, separate torrent USB row, phone-cast rejection of `videoCache`, `O_NOFOLLOW` symlink guard, 64-bit offsets >90 GB, and zero raw URLs/tokens/headers in `video-cache-v1` index are intact.
- **Revisions 9–18 Fixes Verified Intact (Do Not Revert):**
  - `video_tizen.c`: `play_fix`, non-fatal refused resume, `rsMu`/`rs_cancel`, `seekPending` CAS, `pub.seekId` filtering, negative track count clamping, `timedSeekWant` 0.4 s coalescing, rounded ms in `video_seek()`.
  - `hproxy.c`: Rev 10 normal priority on `conv_open`/`serve`/`accept_loop`, `vcache` `/vcp/` bypass of `lanes_read`, `reqGen` stale cancel, `send_watch` `poll` loop, `SO_RCVTIMEO = 15 s`, `INADDR_LOOPBACK` binding.
  - `seekprev.c`: Rev 17 `sp_snap` `trylock` + immutable `kt[]` fallback, local `/vcr/` busy yield (`481-488`), `keys_fit` + `pics_fit` 24×12 NCC verification, `tv_window` 7-frame anchoring.
  - `vcache.c`: Lock hierarchy (`publishing -> mu`, `publishing -> vcs::writer -> vcs::io`), `c->fd = -1` before `close(fd)`, 20 s/60 s leader timeout, `NetPipe` `TCP_NODELAY`/`BUFFERSIZE = 256 KiB`, 55 KiB index batched every 32 blocks, `G.live >= 3` bypass & strict short-206 failure (intentionally kept per ARCHITECTURE.md §16).
  - `mkvsubs.c`: EBML negative-offset guard, `parse_head()` bound, `VIDEO_BLOCK_MAX` 8 MiB / 4 MiB sub limit, 64-bit suffix fetch, `scan_locate()` CRC-32 skip & VBR slope, `fetch_cluster()` paging, 2.5 s timeout & 200 ms–2 s backoff, `mp_trak` `uint64_t` overflow guards.
  - `text.c`: `tr[]` ring cannot overflow (`tqn + active + trn == npend <= 256` verified), Rev 17 `#len#fnv64` key truncation + UTF-8 backup, `text_gc()` wired in `app_go()`.
  - `board.c` / `lib.c` / `search.c`: Rev 17 `featAsk[32]`, `head_tick` `wantId`, `on_cat` NULL guard, `uf_frost_tick()` 1 FBO/frame cap, `app_occluder()` backdrop skip behind opaque overlays.
  - `stremio.c` / `best.c` / `cast.c`: `samsung_uhd()` accurately parses `QA55S90FAULXL` as 2160p + HDR10; `sb_random()` + RFC1918 gating in `cast.c`; Rev 15 tracker bounds, `set_str()` UAF fix, `hdr_lines()` smuggling filter, `sb_stream_transport()` ambiguity rejection, `sb_forget_local()` calling `vcache_clear(0)`.
  - `main.c`: Post-close `GlViewRenderer` SIGSEGV is confirmed inside Samsung host teardown after `store_flush_now()` (`ARCHITECTURE.md §18`).
