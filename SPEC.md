# SPEC.md — Project Goals, Requirements & Scope

## 1. Project Goals

1. **Personalized Stremio Origin TV experience on Samsung Tizen:** Customize `stremio-origin/tizen` (`v1.2.0` base) for clean, fast, distraction-free streaming on the user's Samsung 55" OLED (`QA55S90FAULXL`), closely matching desirable UX behavior from standard Stremio where upstream differs.
2. **Windows build and Wi-Fi deployment.** Aim for a one-minute turnaround using incremental compilation, TPK repacking and `apps2samsung-cli`. Automatically install each verified app update in place on the saved S90F when reachable over Wi-Fi, preserving login and settings. Keep the latest verified update pending when offline. Follow the standing instructions in `AGENT.md`.

## 2. Target User & Device

- **Primary device:** Samsung 55" OLED (`QA55S90FAULXL`, 2025 S90F / Tizen 10.0 as reported by the TV CLI), operated with a Samsung TV remote (D-pad + OK/Back + playback keys) at `1920x1080` UI coordinate space (`SB_W=1920`, `SB_H=1080`).
- **Tizen compatibility:** Native `libstremioorigin.so` remains compatible with Tizen 4.0+ ARMv7 softfp TVs (`GLIBC <= 2.24`, no `PT_TLS`).

## 3. Functional Requirements

### R1. Streams Sheet Focus Order (`src/screens/streams.c`)
- When opening streams for a movie or episode (focus at index `0`), addons load asynchronously in parallel and are ordered by the user's Stremio addon order.
- Focus MUST remain pinned at the top (`S.idx == 0`) — the first result of the first addon in order (or Resume/Best row if enabled at index `0`) — regardless of which addon responds first.
- Switching from a single-addon tab back to **All** must also land cleanly at index `0`.
- If the user actively scrolls down (`S.idx > 0`) while slower addons are still arriving, selection continues to track that chosen stream (`sel`) so the highlighted item does not shift underneath them.

### R2. Player Top Overlay Toggles (`src/screens/settings.c`, `src/screens/player.c`)
- Under **Settings → Playback**, expose two switches (default `On`):
  - **Content warnings in player** (`playerNotice`): toggles the top-left age rating / IMDb Parents Guide content advisory pill (nudity, violence, profanity, etc.) at playback start.
  - **Clock and profile in player** (`playerClock`): toggles the top-right profile avatar, current time pill, and `ENDS AT` line inside the player only (Home/Settings clock unaffected).
- When no top overlay is active (both off and no torrent/source status pill visible), suppress the top darkening gradient (`P.dimT`) completely.

### R3. Minimal, Clutter-Free Player HUD (`src/screens/player.c`)
- **Remove unnecessary stream metadata:** Do not show stream tech chips (`4K`, `Dolby Vision · HDR10 · EAC3`, file size, audio/subtitle badges), the `year · genre · via addon` line, or the floating `PAUSED` label above the seekbar.
- **Keep title & episode detail only:** Display only the title (logo when available, bold title fallback otherwise) and episode number + episode title (`S2:E3 • Red Badge` / `E5` / trailer label).
- **Bottom bar layout (beneath the seekbar):**
  - **Left:** Title + episode detail vertically aligned with the control row, cleanly bounded/truncated so it never collides with centered buttons.
  - **Center** keeps Play/Pause centered between Restart and Next. Down from a hidden HUD or idle seek bar selects Play/Pause. Up and Down while seeking with chapters keep chapter navigation.
  - **Right** starts with Subtitles, Audio and Sources. Episodes comes next when available, followed by Speed and Picture size.
  - On a 1080p canvas keep 34 px below the main button. Do not dim the sides on pause or scrub. Shade the top and bottom only when controls or notices need it.
  - Keep icons stationary during navigation. After two seconds show a hint above Restart or Next. Expand a menu button only while its tray is open. Give immediate feedback when cycling speed and picture size.

### R4. Seeking and playback startup

The user accepted revision five as the current player baseline on 2026-12-15.

- Start playback immediately, independent of preview generation. Retain the Player Studio on/off switch and ignore any old wait percentage. Resume silently from local or Trakt progress. Preserve restart and source switching.
- Prepare scenes on both sides of the starting or saved position. Reuse cached frames, keep the window moving with playback and prioritize the selected time during a seek.
- Center the selected scene just above the timeline with time, jump and chapter inside it. Add up to two pairs of real, timestamped scenes in chronological order, nearest pair first. Allow a single side only at a timeline boundary. Avoid duplicate scenes and shading over the upper picture.
- Keep time feedback available while the center loads. A cold start or long jump may need new keyframes. Keep playback ahead of preview work, respect memory and network limits and require a verified matching cut before switching to lighter previews.
- On a committed jump, keep the selected subtitle track and resume at the destination. An old read, failed position sample or late callback must not pull a later seek back. Clear the subtitle loading indicator when the reader covers the new position, including dialogue gaps.
- Reveal the picture uniformly once playback is ready. Keep the underlying page hidden and paint only the unused margins black. Preserve the selected aspect mode, authored subtitle positions and shared title transition. Keep oversized plain dialogue and its background inside the screen.

### R5. Progressive video caching and Continue Watching

- In Settings → Playback, expose one **Video Cache** choice with **Off**, **512 MB**, **1 GB** (default), **2 GB** and **4 GB**. OK confirms. Leaving the picker without confirming must keep the current setting and saved data.
- The rolling video cache lives **only on USB**, never on internal TV storage. When no usable USB drive is connected, grey out the **Video Cache** row and explain why (matching the torrent USB row) while keeping the viewer's chosen size for when the drive returns; films continue to play without the rolling cache. If a drive appears after startup, enable the row then without slowing startup. If unplugged mid-film, continue cleanly at the same position without the rolling cache (no freeze or error). Measure free space on the USB drive itself and never reject a drive because our own cache filled it. Keep the preference local across profiles.
- Small resume data stays on internal TV storage (`512 MB` cap, oldest titles removed first, `192 MiB` internal free-space floor) **always** — with or without a USB drive, and even when **Video Cache** is set to **Off** (there is no option to disable internal resume data). Save the opening `24 MiB`, last `2 MiB` and startup blocks once per file. While playing, maintain ~`4 MiB` before to `48 MiB` after the current position (in a shrinkable RAM buffer with `curl_easy_pause` backpressure when USB rolling cache is off or no drive is connected, or copied from USB otherwise; never hurting seek previews or playback under memory pressure) and atomically save the continuous bookmark window (outward from the bookmark, `fsync` before index commit, skipping `< 10 s` moves, never blocking Back or the UI) on Back, source switch, background, or after `60 s` paused (`>= 20 min` apart, max `2` pause saves per viewing). Resume reads internal TV storage first, then USB if present, then the network.
- **Clear Cache** is the final Playback action. **Video Cache = Off** disables and clears only the USB rolling cache (bumping `clearGen` so any unplugged USB drive is wiped before reuse) while leaving internal TV resume data intact and active. **Clear Cache** and logout remove both internal resume data and USB cached video without changing watch history, thumbnails or account (with a persisted `clearGen` marker wiping any unplugged USB drive on ANY mismatch before reuse when it returns), while leaving internal resume data active for subsequent playback. A missing USB drive is not **Off** and must not clear or disable internal resume data. Delete the legacy internal rolling cache once on first run.
- For eligible HTTP(S) movie and episode files, start the player as bytes arrive, continue downloading ahead and redirect work when the user seeks. Keep the timeline, subtitles, chapters and revision five previews functional. The native torrent engine and its existing settings remain separate.
- On Back or a source switch, retain verified data including startup ranges and the area around the presented keyframe for up to 30 days (`KEEP_SECONDS = 30 days`). On Continue Watching, use the current profile's saved position, original addon selection and matching representation. For an exact saved TorBox match within 30 days of its last successful check, start from saved data immediately and check the file in parallel. If the download link expired (e.g., past TorBox's 3-hour link window), renew it in the background while the saved part plays without tearing down the player or showing the loading screen (a brief spinner is fine if renewal is slow; reload once at the same position if renewal fails). Accept a renewed URL (with a different request hash) only if filename, size, head, tail and bookmark checks all match; never play or splice unchecked network bytes; if the file changed, delete its saved data and reopen at the same position. Still obey `no-store`, `no-cache`, `must-revalidate`, and explicit shorter `max-age`/`Expires`; other providers keep the existing five-minute / explicit-freshness rules. Eviction, an unavailable range, a changed or unidentifiable source, or storage failure can require network access or ordinary playback.
- When the saved position has enough retained media and the native clock advances there, blend the artwork directly into playback with no additional minimum wait. Keep the logo and loading text in the same fade. Preserve the normal startup guard for gaps, buffering, a corrective seek and other unconfirmed starts.
- During a long watch, an eligible TorBox file may refresh its reuse window in the background. Give playback priority. Each extension requires a successful identity check and must respect any stricter response policy. Keep the 30-day maximum from the last successful check for eligible TorBox files (and the five-minute maximum for other providers).
- For high-bitrate playback, let the player read buffered bytes during storage writes (never holding the I/O lock across disk reads). Give its current position priority over previews and subtitle scans. Use at most one additional media transfer when it helps a large TorBox file on USB and fall back automatically if it stalls. Preserve byte order, identity checks and storage budgets.
- Show estimated continuous cache coverage, incoming throughput, average file bitrate and cache read and write delays in Stats for nerds. Count internal TV and USB cache writes separately in per-film `[io]` logs. Keep normal playback free of diagnostic overlays.
- When the user picks a cached Torrentio TorBox stream from the Sources sheet (excluding the Resume row, the remembered stream for that title, or any stream with saved cache/resume data), prefer an already-loaded non-Torrentio StremThru (first) or AIOStreams match for the exact same cached TorBox file (identical non-empty filename, matching hashes when both are present, exact size equality or within 2 % for displayed labels accounting for SI GB vs binary GiB, non-P2P, cached only) without issuing new searches or waiting for unanswered addons. Fall back to the picked stream once on error, size mismatch, non-DTS player failure, or no link/first bytes within 3 s, and remember whichever stream actually played.
- Keep the original player path available on failure. Recheck the account, profile and addon before reuse or renewal. Clear retained video on logout. Never save signed URLs, account credentials or request headers in the video index.

## 4. Explicit Out-of-Scope Boundaries

- **No .NET host (`tizentv/`) rewrites unless required by a TV OS change:** Keep upstream `HostA`–`HostD` assemblies from the base `v1.2.0` `.tpk` intact for C-only iterations.
- **No private upstream keys:** Do not extract or ship upstream's private Trakt/TMDB/account-seal keys (`NOTICE-keys.md`). Users may add their own Trakt/TMDB keys in Settings or via `D:\origin-build\keys.env` if desired.
- **No cross-repo edits by default:** Changes in `D:\stremio-origin-tizen` do not automatically modify `D:\stremio-origin-android-phone` unless explicitly requested.
