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
- When the user picks a cached TorBox stream from Torrentio (not a resume row, not the remembered stream, and with no saved USB cache blocks), silently play an already-loaded exact-file match from StremThru (preferred) or AIOStreams instead (requiring identical non-empty filename, size agreement, matching hash when present, cached TorBox non-P2P non-Torrentio link). Fall back once to the original picked stream on error, size mismatch, or startup timeout (3 s cache-ready timeout with USB cache; 4 s redirect-resolve / 12 s prepare timeout on direct playback, never timing out once the TV player has prepared and is filling its native buffer, and never during DTS/DV7 track probe or conversion).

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
- The rolling video cache lives **only on USB**, never on internal TV storage. When no usable USB drive is connected (or **Video Cache** is **Off**), grey out the **Video Cache** row when no drive is present and explain why (matching the torrent USB row) while keeping the viewer's chosen size for when the drive returns; films play directly through the TV's native player with zero internal TV flash video writes and zero in-app RAM ring buffering. If a drive appears after startup, enable the row then without slowing startup. If unplugged mid-film, continue cleanly at the same position via direct playback (no freeze or error). Measure free space on the USB drive itself and never reject a drive because our own cache filled it. Keep the preference local across profiles.
- **Clear Cache** is the final Playback action. **Video Cache = Off**, **Clear Cache**, and logout clear USB cached video (and bump a persisted `clearGen` marker so any unplugged USB drive is wiped on ANY mismatch before reuse when it returns) without changing watch history, thumbnails or account. Delete any legacy internal `<dataDir>/video-cache-v1` and `<dataDir>/resume-cache-v1` directories once on first run so zero internal flash remains occupied by old video caches.
- When a usable USB drive is attached and **Video Cache** is enabled, start the player as bytes arrive for eligible HTTP(S) movie and episode files, continue downloading ahead (`128 MiB` range windows) and redirect work when the user seeks. Keep the timeline, subtitles, chapters and revision five previews functional. The native torrent engine and its existing settings remain separate.
- On Back or a source switch while using USB cache, retain verified data including startup ranges and the area around the presented keyframe for up to 7 days (`KEEP_SECONDS = 7 days`). On Continue Watching, use the current profile's saved position, original addon selection and matching representation. An exact cached match within its validated freshness window (up to 5 minutes for TorBox, or explicit `max-age`/`Expires` obeying `no-store`, `no-cache`, `must-revalidate`, and RFC 9111 `Age`) may start from USB cache while rechecking the origin. Eviction, an unavailable range, a changed or unidentifiable source, or storage failure falls back cleanly to ordinary direct playback.
- When a verified USB-cached resume has enough retained media and the native clock advances there, blend the artwork directly into playback with no additional minimum wait. Qualifying progressive VOD opens (both USB-cached and direct HTTP(S) movies/episodes, excluding live channels, HLS, P2P, trailers, relays, and converted audio) seek to the saved resume position right after prepare before starting playback (accepting up to 10 s forward/backward 4K GOP snap, falling back cleanly to post-start resume if a pre-start seek is refused or misses, and retrying start once if the TV player refuses start while the pre-start seek is still in flight), skip the `0.35 s` dwell once two consecutive advancing native clock samples confirm motion, dissolve the loading artwork away in `0.15 s` (keeping `0.45 s` when returning to loading, on trailers, and on live channels), and request a `3000 ms` startup prebuffer while keeping Samsung's stock default (`0`) rebuffer for all post-start stalls and seeks (live streams, HLS/DASH, and timed conversions keep platform defaults).
- During a long USB-cached watch, an eligible TorBox file may refresh its five-minute reuse window in the background (`240 s`). Give playback priority. Each extension requires a successful identity check and must respect any stricter response policy.
- For high-bitrate USB playback, let the player read buffered bytes during storage writes (never holding the I/O lock across disk reads, `WI-011`). Give its current position priority over previews and subtitle scans. Use at most one additional media transfer when it helps a large TorBox file on USB and fall back automatically if it stalls. Preserve byte order, identity checks and storage budgets.
- Show estimated continuous cache coverage, incoming throughput, average file bitrate and cache read and write delays in Stats for nerds. Count internal TV and USB cache writes separately in per-film `[io]` logs. Keep normal playback free of diagnostic overlays.
- Keep the original player path available on failure. Recheck the account, profile and addon before reuse or renewal. Clear retained video on logout. Never save signed URLs, account credentials or request headers in the video index.

## 4. Explicit Out-of-Scope Boundaries

- **No .NET host (`tizentv/`) rewrites unless required by a TV OS change:** Keep upstream `HostA`–`HostD` assemblies from the base `v1.2.0` `.tpk` intact for C-only iterations.
- **No private upstream keys:** Do not extract or ship upstream's private Trakt/TMDB/account-seal keys (`NOTICE-keys.md`). Users may add their own Trakt/TMDB keys in Settings or via `D:\origin-build\keys.env` if desired.
- **No cross-repo edits by default:** Changes in `D:\stremio-origin-tizen` do not automatically modify `D:\stremio-origin-android-phone` unless explicitly requested.
