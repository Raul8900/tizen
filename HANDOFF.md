# Stremio Origin for Samsung Tizen

Updated 2026-12-28 IST

**TV status, 2026-12-28 22:02:02 IST (installed — Phase 1 baseline).** Installed the verified Phase 1 baseline release (`dist\release-phase1-baseline.tpk`, **13,913,596 bytes**, pre-signing SHA-256 `510ae174bb586c08d1ea08edc46a15d497be8a11d1c7c78c1cb85da92b7ce92d`, `GLIBC_2.17`, 5 `DT_NEEDED`, 15 exports, zero dev markers) on the saved S90F. Direct in-place update with the saved Public certificate and matching saved S90F DUID reached 100% in 11,801 ms and completed with exit 0, `ok: true`, `launched: false`. Inventory confirmed `StrOrigTV1.StremioOrigin` v1.2.0 (`installDate: 2026-12-28 22:02:02`, `state: up-to-date`). App left closed; production progress saving enabled and `SB_TPK_NETLOG` disabled. Hold deploying Phase 2 until the user watches a film on this Phase 1 build to capture the "before" `[io]` baseline.
- Contains per-film `[io] film writes` telemetry (logged 10 s after close, or immediately on next film start / source switch / app exit; never blocks Back/UI) and `3ebb067` hint backoff fixes (`429`/`5xx` `Retry-After` global pause, 1.5 s starved-playhead hint block, `test_http.py` 6-spot eviction fix).
- **Test coverage note:** On Windows host, verified `test_reveal`, `test_vcrange` (16 groups), `test_native_resume`, `tests/tizen_startup/run.py`, `tests/seekprev/run.py`, `py_compile test_http.py`, and strict ARMv7 `-Werror` on all modified files. Full Linux `tests/vcache/run.py` cannot execute on this Windows host (no WSL); the user ran `tests/vcache/run.py` on Linux and confirmed `test_http.py` passes 3/3 with the 6-spot `14 MiB` eviction loop.

**Previous baseline, 2026-12-23 IST.** Prior local `develop` and `fork/develop` pointed to `49a8e4a` (Step a `3ebb067` + docs, pending TPK `410eb5bc…050432`, superseded by Phase 1 above). Above `aa11a3a` are: `84d5572` (WI-060 off-UI-thread seek preview decode & batched 5-frame strip), `9e3553f` (WI-001 deferred native startup metadata), `a697637` (WI-014 + WI-015 TorBox probe/freshness/quick-reveal optimizations), `86d05b7` (sanitized `OPTIMIZATION_AND_QOL_BACKLOG.md`), `42c5aea` (tracked workflow docs), and `3ebb067` (Step a WI-012 + `test_native_resume.c`).

**TV status, 2026-12-20 23:33:51 IST (installed).** Installed the combined `aa11a3a` + WI-060 + WI-001 + WI-014 + WI-015 release (`dist\release-wi014-wi015.tpk`) on the saved S90F. The 13,906,164-byte pre-signing package has SHA-256 `a25ffdf4dca6e678a5ce520096a9aec4d473a6758cb43266d3f54e007276de5c`. Direct in-place update with the saved Public certificate and matching saved S90F DUID reached 100% in 6,861 ms and completed with exit 0, `ok: true`, `launched: false`. Inventory confirmed `StrOrigTV1.StremioOrigin` v1.2.0 (`installDate: 2026-12-20 23:33:51`, `state: up-to-date`). App left closed; production progress saving enabled and `SB_TPK_NETLOG` disabled.

**WI-014 + WI-015 (Antigravity).** Combined on top of WI-001 and WI-060. Cuts cold TorBox opens to 1 RTT (`torbox-bg-tail`), reuses persistent warm `NetPipe` handles across reopens/episode switches, parallelizes retained TorBox `Tail || Bookmark` verification under an adaptive `T_req >= T_tls` (or warm `< 45 s`) gate, scales cached opening retention from `4 MiB` to `24 MiB` on `>= 512 MiB` caches (covering AVPlay's full `prepare_async` prebuffer), merges restored-block CRC32 verification into one linear pass (`verify_copy()`), fixes RFC 9111 `Age:`/`Expires:`/`must-revalidate` freshness in `vcrange.c`, widens quick-reveal `dt < 0.55 s` / `-10 s` GOP margins + `resumeBoosted` on `buffering 100%`, and hardens `net.c`. Live public TorBox edge probes measured `3.12x–4.37x` faster cold open probes (`196.6 -> 63.1 ms` Cloudflare, `553.9 -> 126.6 ms` BunnyCDN) and `2.13x–3.06x` faster stale reopen probes (`241.3 -> 113.4 ms` Cloudflare, `706.2 -> 230.5 ms` BunnyCDN). On-device S90F playback timing of the combined build remains to be observed. See `ARCHITECTURE.md` section 22.

**WI-001 (Codex), prior release.** Installed at 22:41:43 IST (`dist\release-wi001.tpk`, 13,894,018 bytes, SHA-256 `d130c28f3938c36fda97341aac9eab8dc585bcbf47d95d6327882a2c1a90544e`) on the WI-060 baseline using the native startup changes, audio-ready notification and preview mute guards only. In the comparison on one 4K title, the warm median from the prepared callback to the native seek fell from 30 to 13 ms and media open to first blend from 1,017 to 976 ms. The normal reveal guard was active in every trial. Do not attribute the much larger variation on the first open to the code. The earlier 2,864 ms measurement combined callback wait and post-callback setup. See `ARCHITECTURE.md` section 21 and `tests/tizen_startup/`. No Git commit or publication.

**WI-060 (Codex), prior release.** Installed at 21:32:09 IST. `dist\release-wi060.tpk` has SHA-256 `201be892805cfeaea5554dc0f2180b224349ec53f688d3d04f3d398395cef714`. It contains `aa11a3a` plus the two `seekprev` files and the strip changes in `player.c`. The older `dist\release-aa11a3a.tpk` has SHA-256 `7057abee7fb33b82634ac7ce5aecae12d9af7116db4d417b5176c2feff2312a6`. Preserve WI-060 and `tests/seekprev/`. The new strip produced all five pictures for 64/64 measured targets before the next input with cached JPEGs. See section 20.

**Working tree state.** Synced on `develop` (`fork/develop`). The five workflow notes (`AGENT.md`, `SPEC.md`, `ARCHITECTURE.md`, `TASKS.md`, `HANDOFF.md`) are tracked on `develop`; private device identifiers live only in untracked `LOCAL_DEVICE.md` (`.git/info/exclude`).

**S90F baseline.** On the 4K test episode the measured median seek wait fell from 3.92 s to 2.42 s over 11 uncached seeks per condition. The separate revision-seventeen measurements from OK to first picture were 4.6–4.75 s at a cached position and 5.3–6.25 s at an uncached position. See `ARCHITECTURE.md` sections 18–19. The earlier tests restored GoT S1E4 to 1296 s. The development seek harness is `dist/dev/seekbench.sh <label> [first target] [on/off order] [arrow scrubs]`. The same viewer safeguards as below apply.

**Driving the TV for measurements (`dist/dev/bench.sh`, git-ignored).** Run it only when the user says the TV is free. It refuses to start if another app is in front or the viewer pressed a key in the last 180 s, and stops at once on a viewer key or `[life] to the back`. The film step sends no OK: a scrub commits by itself 1.2 s after the last arrow, and an OK arriving after that pauses the film. Arrows then walk the controls to Restart, and a second OK restarts the film at 0. The run ends by putting the place back; check `bench-<label>-place.txt`. Never leave the film playing.

**Reading the TV's logs (new, 2026-12-20).** A development build (`$env:SB_DEV_CFLAGS='-DSB_TPK_NETLOG'` before `build_tizen.py`) answers on `http://<tv-ip>:8079` while the app is in front: `/log` (the kept applog, or `/log?from=N` from byte N, `X-Size` header = its size), `/key?k=Return&n=3&gap=120` (presses remote keys by their Tizen names: Left, Right, Up, Down, Return, XF86Back, ...), `/shot` (PNG of the app's layer; the film itself is on the TV's video plane). Tizen freezes a background app, so nothing answers while another app is in front (`http://<tv>:8001/api/v2/applications/StrOrigTV1.StremioOrigin` says `visible`). Code: `src/platform/tizen/devnet.c`. Never publish such a build: `tools/private-check.py` fails on its marker. A build without the flag rebuilds every object (stamp `build/tizen/obj/.devflags`). Copies: `dist/dev/` (the TV log of 2026-12-20 in `tvlog1.log`). On revision twelve the user reproduced "Playback error" by seeking and pressing OK 2–3 times on the converted GoT S01E03 remux. The user reported revision ten stopped the video stutter.

**Standing Wi-Fi rule.** Install the latest verified app update on the saved S90F when reachable without asking for a separate push. If offline, record the latest pending digest and retry during project work or at the next session. See `AGENT.md` section 2.

## Working copy

- Work in `D:\stremio-origin-tizen` on `develop` or a feature branch. Keep `main` at upstream 1.2.0. The five workflow notes are tracked on `develop`; keep `LOCAL_DEVICE.md` locally excluded from Git.
- Existing customizations include top-of-list stream focus, two Playback overlay switches, lower player controls, silent resume and revision five's background seek previews. A cold seek can still show time before pictures arrive.
- Revision six adds a shared internal video cache for eligible HTTP(S) files and retained Continue Watching for TorBox. Settings → Playback → Video Cache offers Off, 512 MB, 1 GB (default), 2 GB and 4 GB. Clear Cache is last. Off, Clear Cache and logout remove stored video. Native torrent storage and the separate seek-preview cache are unchanged.
- Revision seven verifies coverage at the presented bookmark and looks for movement in real Tizen position samples. The art, logo and loading label blend into the video over about 125 ms. Eligible long TorBox sessions can refresh identity in the background. See `src/core/resume_reveal.h` and `ARCHITECTURE.md` sections 7–8 for the measurements and safeguards.
- Revision eight keeps data readable during writes, tries a second range for slower TorBox transfers, and reduces competing preview, subtitle and audio-conversion reads. Stats for nerds includes incoming rate, average file bitrate, contiguous seconds and slow cache reads. See `ARCHITECTURE.md` section 9 for benchmark results, limitations and reproduction instructions.
- Revision nine routes actual playback bytes to the selected MKV subtitle track and fixes seek recovery on large or unindexed files. It filters obsolete native seek results, detects cold playback sooner and fades the whole loading screen uniformly inside the intended picture area. See section 10 of `ARCHITECTURE.md` and `tests/mkvsubs/`.
- Revision ten targets the frame drops (a frame a second) seen on 20 GB+ files, mostly with the controls or a tray open. While a heavy film (4K, remux, 12 GB+, 25 Mbps+ or sound converted here) is fed through the app (video cache, torrent engine or converter), the drawing runs at 30 fps with no busy wait. The converter and the `hproxy` serving threads now run at normal priority instead of nice 5. A `[feed]` log line every 5 s and a Stats for nerds `cpu` row show drawing and app CPU, the core count, cache delivery against the file's bitrate and how often the TV waited. `SB_FEED=0/1` disables or forces it in development builds. See `ARCHITECTURE.md` section 11.
- Revision eleven aimed to keep every subtitle track from the TV's playback bytes, with a 30 s lookback and 90 s lookahead for unselected picture tracks. One earlier filter still restricts cached blocks to the selected track in `src/core/mkvsubs.c` (`tap_wants`). See WI-020 and WI-026 before assuming mid-film track changes can use already-read bytes.
- Revision twelve: seeking a converted film (TrueHD/DTS sound or DV 7) more than 25 s after its conversion started could reload it from the loading screen. A one-stream conversion reopens at each seek, which clears the picture flag, and the 25 s "no picture" guard counted from the conversion's start. Every seek now restarts that guard. A converted stream that already played and then fails after a seek is converted again from that moment (at most once a minute), keeping Dolby Vision, and no negative `dv81Hls`/`hlsHevcOk` lesson is learned. See `ARCHITECTURE.md` section 13.
- Revision thirteen: (1) `cache_recover` no longer handles errors or 30 s waits while the sound is converted here and the cache itself is fine; it had renewed the whole film (loading screen, subtitles reset, converter state wiped). (2) A one-stream conversion coalesces bursts of seeks: the old stream stops at once and the new one opens 0.4 s after the last seek (`video_tizen.c`). See `ARCHITECTURE.md` section 14. The user confirmed revision ten stopped the stutter but noticed the 30 fps controls; revision thirteen turns the cap off (`FEED_HALF 0` in `pace.c`) and keeps no-spin pacing and normal-priority converter threads, as a test of whether 60 fps stutters.
- Revision fourteen's retry was reverted. Revision fifteen uses the native playback state to reconcile refused play and pause requests after seeks. Repeated OK presses were tested on the S90F. Revision sixteen fixed stale address lookups and stalled converter connections. Revision seventeen moved store writes and preview reads off the drawing thread and removed a blocking lock at seek commit. See `ARCHITECTURE.md` sections 15–18.
- The existing Cache torrents on USB setting dates to upstream 1.1.0 and uses a separate per-drive switch.
- See `src/core/vcache.c`, `vcstore.c`, `vcrange.c`, `src/screens/player.c`, `src/core/stremio.c` and `src/platform/tizen/video_tizen.c`. Read sections 5 and 6 of `ARCHITECTURE.md` for ownership, file identity, renewal, checks and limitations. Test sources and a Linux runner live in `tests/vcache/`.

## Git branches

Created 2026-12-19. Pushed the same day to the public fork `Raul8900/tizen` (git remote `fork`; local branches track it). Push with `git -c credential.helper= -c "credential.helper=!gh auth git-credential" push fork <branch>` so Windows Credential Manager is never used. No PRs opened yet. Stacked: each branch contains the ones above it, so upstream PRs go in this order, each based on the previous branch.

| Branch | Commits | Content |
| --- | --- | --- |
| `feat/streams-focus-pin` | 1 | Streams sheet focus stays on top (Gemini) |
| `feat/player-overlay-toggles` | 1 | `playerNotice` / `playerClock` settings (Gemini) |
| `feat/player-centered-controls` | 1 | Centred transport, compact title (Gemini) |
| `feat/seek-preview-strip` | 4 | Revisions 2–5 |
| `feat/progressive-video-cache` | 4 | Revision 6: SHA-256 fix, `vcstore`/`vcrange`, `NetPipe`, cache + integration |
| `feat/cached-resume-reveal` | 1 | Revision 7 |
| `perf/cache-high-bitrate` | 1 | Revision 8 |
| `fix/mkv-subtitle-seek` | 1 | Revision 9, subtitle and seek half |
| `fix/player-loading-reveal` | 1 | Revision 9, reveal and drawing half (original stack tip `68a685a`) |
| `develop` | 15 more | Player and stream fixes, reliability work, seek prefetch and focus sweep removal through `aa11a3a` |

- `fix/sha256-unsigned-shift` is the same one-line fix based directly on `main`, for an independent PR.
- Author dates are the original revision times. Revisions 5–8 trees were rebuilt and matched their saved TPKs (build ID masked); all other commits build with only upstream's `traktwatch.c` warning (revisions 4–5 also carry a `seekprev.c` misleading-indentation warning, fixed in 6).
- Revision 7's commit keeps revision 6's `test_http.py`/`cache_driver.c`; their long-watch changes land with revision 8 (the pre-8 versions were not saved).
- `refs/backup/wip-2026-12-19` holds a snapshot of the pre-commit working tree. Delete with `git update-ref -d refs/backup/wip-2026-12-19` once no longer needed.

## Packaging and earlier builds

The Windows builder replaces only `lib/libstremioorigin.so` and `res/libstremioorigin.so` in the base 1.2.0 TPK. Asset and host changes require a separate packaging step. Keep development builds with the log server private. The development counterpart of the latest release is `dist\dev\noglare-dev.tpk`.

- Revision eighteen release `dist\release-1f30486.tpk` had SHA-256 `8f18a13872e263e6f32e23a7a5935f5983adf8ecd43e58f69200ab22783f354f`, 15 exports and no dev marker. Its development counterpart was `dist\dev\pf3-dev.tpk`.

- Revision seventeen release `dist\release-a2a8612.tpk` had SHA-256 `30ab5593956f8c06a6fe66b57a355f7766e67a4d2a7b151478c30683ce7ac470`, 13,885,984 bytes, 15 exports and no dev marker. The private check flagged the package-name prefix. The TV then ran `dist\dev\after-dev.tpk` (`376c4e47…a8b6`) for measurements against `dist\dev\base-dev.tpk`. The converter paths on the TV and native Linux tests remained open at that point.
- Revision sixteen (development): `dist\dev\r16-dev.tpk`, SHA-256 `bd77529282a4d24459b8534687969990519dedee0f85fcd0b3a43b0ba2d6f5f4`, 13,880,742 bytes, zero warnings, 15 exports, ELF checks. Installed 2026-12-20 12:53 IST.

- Revision fifteen (development, log server on) previously used the default TPK path: SHA-256 `18863540aee25cb95bc57d6244807944c80e3049275da52504545157820834a5`, 13,880,034 bytes, zero warnings, 15 exports, ELF checks. The development copy installed then (`dist\dev\r15-dev.tpk`) lacks only the refusal-line rate limit. A release build needs `SB_DEV_CFLAGS` unset.

- Revision fourteen used the default TPK path (installed 2026-12-20 12:14:47), 13,870,976 bytes before signing.
- SHA-256 `d14afc72c365ef0deae879b2a072100838dcd5568755e39018d01736d8c455b5`. Revision fourteen checks: zero warnings, ELF compliance, 15 exports, `git diff --check`.
- Revision thirteen was `3598a36ca1966519d38c7f02de6cda0dd706fb72d84257a90fdc64bb40141373` (the 30 fps cap off; an earlier revision-thirteen build `7c817f80…` with the cap was never installed). Revision twelve was `1cc1572b…`, eleven `fcc2d899…`, ten `d4460fc0…`.
- Revision thirteen checks: zero warnings, ELF compliance, 15 exports, `git diff --check`.
- Revision twelve checks: zero warnings, ELF compliance, 15 exports, `git diff --check`.
- Revision eleven checks: zero warnings, ELF compliance, 15 exports, `git diff --check`. `tests/mkvsubs/run.py` not run (needs Linux; no WSL here).
- Revision ten checks: build with zero warnings, ELF compliance (GLIBC_2.17 newest), 15 host exports, `git diff --check`. Not run: the native test suites (no changed module has tests) and any on-TV measurement. Revision nine's package was overwritten; rebuild it from `68a685a` if needed.
- Revision nine's checks: ARMv7, ELF checks, 15 host exports, strict compilation, native and integration tests, sanitizers, media checksums, navigation, transition simulations and base TPK comparison passed. The chat workspace retains the revision eight package and relevant sources under `work/player9/baseline/`.

## Earlier installation records

The S90F received the revision eighteen release `1f30486` at 14:59 IST on 2026-12-20. This replaced the development build used for profiling. The later user confirmation is recorded at the top.

On 2026-12-20 the S90F reported `StrOrigTV1.StremioOrigin` v1.2.0 installed at 12:06:04 IST (state `up-to-date`). Revision thirteen pre-signing SHA-256 `3598a36ca1966519d38c7f02de6cda0dd706fb72d84257a90fdc64bb40141373` matched before and after. DUID matched; Public certificate; `ok: true`, `launched: false`. The first attempt found the TV `RestartRequired`.

On 2026-12-20 the S90F reported `StrOrigTV1.StremioOrigin` v1.2.0 installed at 11:20:13 IST (state `up-to-date`). Revision twelve pre-signing SHA-256 `1cc1572bc4c13da6244658800f3997a64e3b49b5c53c16f93379fdf498b04b99` matched before and after. DUID matched; Public certificate; `ok: true`, `launched: false`.

On 2026-12-20 the S90F reported `StrOrigTV1.StremioOrigin` v1.2.0 installed at 11:05:54 IST (state `up-to-date`). Revision eleven pre-signing SHA-256 `fcc2d899383e00f1e2e2cb0874fd7aacc3732c31b49261149e22bc4b72f7855d` matched before and after. Saved S90F DUID matched; Public certificate; `ok: true`, `launched: false`.

On 2026-12-20 the S90F reported `StrOrigTV1.StremioOrigin` v1.2.0 installed at 10:36:48 IST (state `up-to-date`). Revision ten pre-signing SHA-256 `d4460fc049c112655351e87a860aa2174d687ffa814cea59b4ab65e3fcbbee05` matched before and after. Saved S90F DUID matched; Public certificate reused; 100% in about 7 s; `ok: true`, `launched: false`.

On 2026-12-19 the S90F reported `StrOrigTV1.StremioOrigin` v1.2.0 installed at 17:40:04 IST (catalog state `up-to-date`). Revision nine pre-signing SHA-256 `c840b4a78130229559bb40b0976d07c2241f3510293109caf96e95a0dc2cefa7` matched before and after installation. The TV ran Tizen 10.0 and the saved S90F DUID matched. The in-place upgrade reused the Public certificate, reached 100% in about 8 s and returned exit 0, `ok: true` and `launched: false`.

### Previous builds

On 2026-12-18 the S90F reported `StrOrigTV1.StremioOrigin` v1.2.0 installed at 23:50:13 IST. Revision eight pre-signing SHA-256 `36c5b56a65a112c6a3e6a6a6d32eddb9436e4c09b434f462b4f903235397781f` matched before and after installation. The saved DUID matched. The in-place upgrade reused the Public certificate, reached 100% and returned exit 0, `ok: true` and `launched: false`.

On 2026-12-18 the S90F reported installation of `StrOrigTV1.StremioOrigin` v1.2.0 at 22:13:39 IST. The revision seven pre-signing SHA-256 was `489b5cf630ce8cebaab14cc215bac4c9c355738b0c0a230552cc64f6d68e5076`. The saved DUID matched. The direct in-place installation reused the Public certificate, reached 100% and returned exit 0, `ok: true` and `launched: false`.

On 2026-12-18 revision six replaced revision five in place on the S90F running Tizen 10.0. The saved device ID matched and the installer reused the Public certificate. It returned exit code 0, `ok: true` and `launched: false`. The TV subsequently listed `StrOrigTV1.StremioOrigin` v1.2.0. Local revisions share the version label. Revision six was 13,840,414 bytes before signing with SHA-256 `370f099d99a6f5f6bdce83966c60f257cf72bad19c756495dd69baeb012eb425`. The chat workspace retains that package in `work/resume7/baseline/`.

The previous revision five package from 2026-12-15 was 13,784,642 bytes before signing with SHA-256 `13f1adccbffb1690eebb95b25f88c66103c1fe039f8e0f363f26107d41d7b552`. A copy is in the chat workspace under `work/video-impl/baseline/`.

## Next session

Read `AGENT.md` and `TASKS.md`, then recheck `develop` (synced with `fork/develop`). Approved storage-wear & seek roadmap (awaiting user go per phase): **Phase 2** (tiny progress sidecar saved every 10 s + `WI-114` `utimensat` throttle + `WI-038`/background-save/`P.marked` fixes) → **Phase 3** (0.8 s flat cached seek commit wait) → **Phase 4** (USB-only rolling video cache after `WI-011` + small internal TV resume data) → **Phase 5** (30-day TorBox instant resume, own commit) → **Phase 6** (switchable player start buffer test). Use the TV only when the user says it is free for measurements. Continue the standing deployment and GitHub push rules for future verified updates.
