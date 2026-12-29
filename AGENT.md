# AGENT.md — Permanent Rules & Guardrails

Read this file at the start of every thread working on `D:\stremio-origin-tizen`. Pair it with `HANDOFF.md` and `TASKS.md` before taking action, and load `SPEC.md` / `ARCHITECTURE.md` only when changing scope, UI architecture, or build/packaging flow.

## 1. Repository, Device & Local Paths

- **Repo root:** `D:\stremio-origin-tizen` (do NOT touch unrelated local sibling repos listed in untracked `LOCAL_DEVICE.md` unless explicitly asked).
- **External build toolchain & caches:** `D:\origin-build`
  - **Zig 0.17.0 (ARMv7 Tizen cross-compiler):** `D:\origin-build\tools\zig-x86_64-windows-0.17.0\zig.exe`
  - **CMake & Ninja:** `D:\origin-build\tools\cmake-3.31.6-windows-x86_64\bin\cmake.exe`, `D:\origin-build\tools\ninja\ninja.exe`
  - **Tizen sysroot headers & stub libs (GLESv2, EGL, KHR, PulseAudio, curl):** `D:\origin-build\tizen-sysroot\`
  - **Dependency source tarballs (`SDL2-2.30.12`, `zlib-1.3.1`, `curl-8.11.1`):** `D:\origin-build\src\`
  - **Windows Tizen build script:** `D:\origin-build\tizen\build_tizen.py`
  - **Base upstream release TPK (used to repack updated `libstremioorigin.so`):** `D:\origin-build\tizen\base\stremio-origin-tizen-1.2.0.tpk`
  - **Deploy CLI:** `D:\origin-build\tizen\cli\apps2samsung-cli.exe` (v3.3.1)
- **Samsung TV target & signing certificate:**
  - **TV:** Samsung 55" OLED (`QA55S90FAULXL`), Tizen 10.0 — read the private DUID, local TV IP, and host PC IP from untracked `LOCAL_DEVICE.md` (check with `apps2samsung-cli.exe scan --json` if IP changes via DHCP).
  - **Saved Samsung Public Certificate:** `%APPDATA%\Apps2Samsung\Certificate` — automatically reused by `apps2samsung-cli.exe` for in-place upgrades (preserves Stremio account sign-in and settings on the TV).
- **Workflow docs:** `AGENT.md`, `SPEC.md`, `ARCHITECTURE.md`, `TASKS.md`, `HANDOFF.md` are tracked on `develop` (`fork/develop`) for shared contributor/agent context (exclude them when opening clean upstream PRs against `origin/main`). Keep `LOCAL_DEVICE.md` untracked via `.git/info/exclude`.

## 2. Tech Stack & Build Commands

- **Native app:** C11 (`src/core/`, `src/ui/`, `src/screens/`, `src/platform/tizen/`, `src/main.c`), statically linked SDL 2.30.12 (dummy video + dynamic `libpulse.so.0`) and zlib 1.3.1, FreeType/HarfBuzz/FriBidi, libass, cJSON, libwebp, qrcodegen. Compiled to `libstremioorigin.so` for `arm-linux-gnueabi.2.24` (`-mcpu=cortex_a9 -mfloat-abi=softfp`).
- **Tizen .NET host wrapper:** `tizentv/` (`HostA`..`HostD` multi-Tizen-generation picker; app ID `StrOrigTV1`, package `StrOrigTV1.StremioOrigin`). Usually untouched for C-only changes — `build_tizen.py` swaps `lib/libstremioorigin.so` and `res/libstremioorigin.so` inside the base `.tpk`.
- **Host OS & shell:** Windows PowerShell 5.1 (no `&&`/`||` chaining; use `;` and check `$LASTEXITCODE`).
### Build locally

Run the build from the project root for code changes. Documentation edits do not need a build or a device connection.

```powershell
Set-Location -LiteralPath 'D:\stremio-origin-tizen'
python3 -u D:\origin-build\tizen\build_tizen.py
if ($LASTEXITCODE -ne 0) { throw 'Tizen build failed' }
```

### Automatically install verified builds on the S90F over Wi-Fi

**Standing user authorization from 2026-12-18.** After completing and verifying an app update, install the newest verified TPK in place whenever the saved Samsung S90F is reachable and ready on the local network. Do this without waiting for a separate “push” message. Honor any later instruction to hold or skip an installation. Keep Git publication separate.

1. Complete the build and relevant regression checks. Record the pre-signing SHA-256 and compare it with the last confirmed deployment in `HANDOFF.md`. Skip identical builds unless the user requests a reinstall. Local revisions can share the same version label.
2. Check the last address in `LOCAL_DEVICE.md` first. If it changed, use `apps2samsung-cli.exe scan --json` and verify the candidate with `tv <ip> --json`. Only install to the saved S90F DUID from `LOCAL_DEVICE.md` when ready. Never choose a TV by IP or model alone.
3. Reuse the saved Public certificate. Install in place and leave the app closed unless the user requests a launch. Preserve the installation, account and settings on failure. Do not uninstall, reset, replace the certificate or override readiness warnings.
4. Require installer exit 0, `ok: true` and a completed install. Confirm `StrOrigTV1.StremioOrigin` in the TV's installed apps and record the installed digest and date. A staged upload alone is pending.
5. If offline or unavailable, keep the newest verified package and digest marked pending in `HANDOFF.md`. Retry when the TV becomes reachable during project work or at the next Tizen session. Check the saved digest before retrying. Supersede older pending packages with the latest verified build. Report the outcome.

```powershell
$cli = 'D:\origin-build\tizen\cli\apps2samsung-cli.exe'
$ip = '<TV_IP_FROM_LOCAL_DEVICE_MD>'
$expectedDuid = '<TV_DUID_FROM_LOCAL_DEVICE_MD>'
$pkg = 'D:\stremio-origin-tizen\dist\stremio-origin-tizen-1.2.0.tpk'
$tv = & $cli tv $ip --json | ConvertFrom-Json
if ($LASTEXITCODE -ne 0 -or !$tv.ok -or !$tv.tv.ready -or $tv.duid -cne $expectedDuid) { throw 'Check the S90F address and readiness' }
if ((Get-FileHash -LiteralPath $pkg -Algorithm SHA256).Hash -ne $verifiedSha256) { throw 'Set $verifiedSha256 to the digest from the verified build' }
$installed = & $cli install $pkg --tv $ip --json | ConvertFrom-Json
if ($LASTEXITCODE -ne 0 -or !$installed.ok -or $installed.via -eq 'tvstore' -or $installed.duid -cne $tv.duid) { throw 'Direct install unconfirmed' }
$inventory = & $cli installed --tv $ip --json | ConvertFrom-Json
$app = $inventory.apps | Where-Object { $_.appId -eq 'StrOrigTV1.StremioOrigin' }
if ($LASTEXITCODE -ne 0 -or !$inventory.ok -or !$app) { throw 'Check installation on the TV' }
$app | Select-Object appId, version, installDate
```

### Reading the TV's logs yourself

Retail Samsung Developer Mode gives no shell. Build with `$env:SB_DEV_CFLAGS='-DSB_TPK_NETLOG'`, install, open the app, then `curl http://<tv-ip>:8079/log` (also `/log?from=N`, `/key?k=Return`, `/shot`). Details in `HANDOFF.md`. Never publish that build.

### Automated TV testing rules

- **Always mute during automated TV tests:** Keep the TV/app muted throughout any automated TV test run (use player mute in `SB_TPK_NETLOG` builds or Samsung TV mute, and restore volume/unmute when finished).
- **Avoid adult/explicit titles:** Pick mainstream PG/PG-13 titles from Home for automated test playback.
- **Remote input:** Do not abort automated TV tests on incidental remote input unless explicitly asked to stop (log a note instead).

## 3. Git & GitHub Rules

- **Remote:** `origin` → `https://github.com/stremio-origin/tizen.git` (upstream, branch `main`, kept at `7399ed5 Stremio Origin 1.2.0`). Local work lives on `develop` and stacked feature branches; see `HANDOFF.md` → Git branches.
- **Standing push rule (user authorization, 2026-12-23):** Always commit and push verified edits to `fork/develop` (`Raul8900/tizen`) after making changes — do not leave verified work uncommitted locally. Keep `main` at upstream `7399ed5` and never push to `origin`.
- **Identity & auth:**
  - Never trigger Windows Git Credential Manager; push with `git -c credential.helper= -c "credential.helper=!gh auth git-credential" push fork <branch>` (or `gh` CLI).
  - All commits/PRs must use `Rahul Singh <rahullko0@gmail.com>` (`Raul8900`). **No AI co-author trailers.**
  - Never commit Windows build scripts, `build/`, `dist/`, `LOCAL_DEVICE.md`, or private keys.

## 4. Coding Conventions & Non-Negotiable Guardrails

- **Tizen ELF/ABI compliance (STRICT):**
  - Target MUST remain 32-bit ARM little-endian **soft-float** (`-target arm-linux-gnueabi.2.24 -mcpu=cortex_a9 -mfloat-abi=softfp`), **no TLS segment (`PT_TLS`)**, both `DT_HASH` and `DT_GNU_HASH` (`-Wl,--hash-style=both`), `--no-undefined`, `--version-script=src/platform/tizen/exports.map`, and `GLIBC <= 2.24`.
  - Allowed `DT_NEEDED` ONLY: `libc.so.6`, `libm.so.6`, `libpthread.so.0`, `libdl.so.2`, `librt.so.1`, `ld-linux.so.3`, `libGLESv2.so.2`. Everything else (`libEGL`, `libcurl`, `libpulse`, Tizen player/window libs) MUST be opened via `dlopen` at runtime.
  - Every build MUST pass `tools/elfstrip.py`, `tools/tizen-libcheck.py`, and the 15 `sb_host_*` export check (all run automatically by `build_tizen.py`).
- **Zero compiler warnings:** Match upstream `-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers` cleanly in C11.
- **TV UI layout discipline (`1920x1080` canvas, `SB_W=1920`, `SB_H=1080`):**
  - Always verify D-pad navigation (`K_UP`/`K_DOWN`/`K_LEFT`/`K_RIGHT`/`K_OK`/`K_BACK`), default focus index, and expanding pill widths (`foc_update`) so controls never overlap on 1080p TVs (including when 6 right-hand buttons are visible on series episodes).
  - Preserve `sx_image("logo:...", ...)` keys for smooth shared-element transitions.
- **Private keys (`NOTICE-keys.md`):** Never attempt to extract, inspect, or reverse-engineer upstream private keys (`SBX_G1`, Trakt, TMDB) from official builds. Building with empty `sbkeys.h` / `sbxk.h` (`SBX_GEN 0`) is expected and supported.
- **Verification.** For code changes, check the build, ELF compliance, exports, appropriate regression tests, `git diff --check` and `git diff --stat`. Follow the Wi-Fi deployment rule in section 2. Record local checks, installation and observed TV playback separately.

## 5. Multi-Thread Workflow Protocol

1. **Thread start:** Read `AGENT.md` + `HANDOFF.md` + `TASKS.md`. Load `SPEC.md` / `ARCHITECTURE.md` if modifying UI design, settings schema, or build/packaging pipeline.
2. **Claiming work:** Mark your active task under `In Progress` in `TASKS.md` with a short thread/tool label so parallel threads do not edit the same files.
3. **Thread end.** Move finished tasks to `Done` and refresh `HANDOFF.md` with the current checkout, installed versus local build, outstanding limits and the next prompt. Close accepted work. Keep `SPEC.md` current when behavior changes and `ARCHITECTURE.md` current when implementation or verification changes. Preserve the local Git exclusion for `LOCAL_DEVICE.md` and never commit device DUIDs, LAN IPs, or personal paths into tracked docs.
