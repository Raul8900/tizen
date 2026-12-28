"""Compile and run Phase 2 tests (progress sidecar, WI-114 utimensat throttle, 3a/3b/3c).

From the repository root run:
  Linux:   python3 -B tests/phase2/run.py
  Windows: set CC=zig cc -target x86_64-windows-gnu && python -B tests/phase2/run.py
"""
import os
from pathlib import Path
import shlex
import subprocess
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = Path(os.environ.get("TIZEN_ROOT", HERE.parents[1])).resolve()

WIN_SHIM_H = r"""#pragma once
#include <direct.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifndef AT_FDCWD
#define AT_FDCWD (-100)
#endif
#ifndef UTIME_NOW
#define UTIME_NOW ((1L << 30) - 1L)
#endif
#ifndef UTIME_OMIT
#define UTIME_OMIT ((1L << 30) - 2L)
#endif

static inline int sb_win_mkdir(const char *p, unsigned mode) { (void)mode; return _mkdir(p); }
#define mkdir(p, m) sb_win_mkdir((p), (m))
static inline int sb_win_fsync(int fd) { return _commit(fd); }
#define fsync(fd) sb_win_fsync(fd)

#ifndef __SB_WIN_TIME_HELPERS
#define __SB_WIN_TIME_HELPERS
static inline struct tm *sb_win_gmtime_r(const time_t *t, struct tm *out) {
  return gmtime_s(out, t) == 0 ? out : NULL;
}
#define gmtime_r(t, o) sb_win_gmtime_r((t), (o))
static inline time_t sb_win_timegm(struct tm *tm) { return _mkgmtime(tm); }
#define timegm(tm) sb_win_timegm(tm)
#endif

int sb_win_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags);
#define utimensat(d, p, t, f) sb_win_utimensat((d), (p), (t), (f))
int sb_win_stat_hook(const char *path, struct stat *st);
#define stat(p, s) sb_win_stat_hook((p), (s))
int sb_win_rename(const char *oldp, const char *newp);
#define rename(a, b) sb_win_rename((a), (b))
"""

WIN_SHIM_C = r"""#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static int utimeCalls;
static char fakePath[1200];
static time_t fakeAtime;

int test_utimensat_calls(void) { return utimeCalls; }
void test_utimensat_reset(void) { utimeCalls = 0; fakePath[0] = 0; fakeAtime = 0; }
void test_set_fake_atime(const char *path, time_t at) {
  if (!path) { fakePath[0] = 0; return; }
  snprintf(fakePath, sizeof fakePath, "%s", path);
  fakeAtime = at;
}
int sb_win_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags) {
  (void)dirfd; (void)path; (void)times; (void)flags;
  utimeCalls++;
  if (path && !strcmp(path, fakePath)) fakeAtime = time(NULL);
  return 0;
}
int sb_win_stat_hook(const char *path, struct stat *st) {
  int r = stat(path, st);
  if (r == 0 && fakePath[0] && path && !strcmp(path, fakePath)) st->st_atime = fakeAtime;
  return r;
}
int sb_win_rename(const char *oldp, const char *newp) {
  return MoveFileExA(oldp, newp, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
}
"""

WIN_STATVFS_H = r"""#pragma once
struct statvfs {
  unsigned long f_bsize;
  unsigned long f_frsize;
  unsigned long long f_blocks;
  unsigned long long f_bfree;
  unsigned long long f_bavail;
};
static inline int statvfs(const char *path, struct statvfs *v) {
  (void)path;
  if (!v) return -1;
  v->f_bsize = 4096;
  v->f_frsize = 4096;
  v->f_blocks = 1024ULL * 1024ULL;
  v->f_bfree = 512ULL * 1024ULL;
  v->f_bavail = 512ULL * 1024ULL;
  return 0;
}
"""

LINUX_UTIME_WRAP_C = r"""#define _GNU_SOURCE
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>

extern int __real_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags);
static int utimeCalls;

int test_utimensat_calls(void) { return utimeCalls; }
void test_utimensat_reset(void) { utimeCalls = 0; }

int __wrap_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags) {
  utimeCalls++;
  return __real_utimensat(dirfd, path, times, flags);
}
"""


def main():
    with TemporaryDirectory(prefix="tizen-phase2-") as tmp:
        build = Path(tmp).resolve()
        (build / "SDL2").mkdir()
        (build / "SDL2/SDL.h").write_text(
            "#pragma once\n"
            "typedef unsigned Uint32;\n"
            "typedef struct SDL_Window SDL_Window;\n"
            "typedef struct SDL_KeyboardEvent SDL_KeyboardEvent;\n"
            "typedef union SDL_Event SDL_Event;\n"
            "Uint32 SDL_GetTicks(void);\n"
        )
        data = build / "data"
        data.mkdir()

        cc = shlex.split(os.environ.get("CC", "cc"), posix=(os.name != "nt"))
        exe = build / ("test_phase2.exe" if os.name == "nt" else "test_phase2")
        flags = [
            "-std=gnu11", "-O2", "-g", "-UNDEBUG", "-D_GNU_SOURCE",
            "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-missing-field-initializers",
            "-Wno-misleading-indentation",
            "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
            "-pthread",
            "-I" + str(build),
            "-I" + str(ROOT / "src"),
            "-I" + str(ROOT / "third_party/cjson"),
            "-I" + str(ROOT / "third_party/crypto"),
        ]
        sources = [
            str(ROOT / "src/core/store.c"),
            str(ROOT / "src/core/progress.c"),
            str(ROOT / "src/core/profiles.c"),
            str(ROOT / "src/core/stremio.c"),
            str(ROOT / "src/core/addons.c"),
            str(ROOT / "third_party/cjson/cJSON.c"),
            str(ROOT / "third_party/crypto/sha256.c"),
            str(HERE / "test_phase2.c"),
        ]
        libs = ["-lm"]
        if os.name == "nt":
            (build / "sys").mkdir()
            (build / "sys/statvfs.h").write_text(WIN_STATVFS_H)
            (build / "win_shim.h").write_text(WIN_SHIM_H)
            (build / "win_shim.c").write_text(WIN_SHIM_C)
            flags.extend(["-include", str(build / "win_shim.h")])
            # Compile win_shim.c without -include win_shim.h so it calls real stat()
            shim_obj = build / "win_shim.o"
            subprocess.run([*cc, "-std=gnu11", "-O2", "-c", str(build / "win_shim.c"), "-o", str(shim_obj)], check=True)
            sources.append(str(shim_obj))
            # Provide tiny zlib stub on Windows if libz is absent; stremio.c only uses uncompress/compress in unused watched bitfield
            z_h = build / "zlib.h"
            z_h.write_text(
                "#pragma once\n"
                "typedef unsigned long uLongf;\n"
                "#define Z_OK 0\n"
                "static inline int uncompress(unsigned char *d, uLongf *dl, const unsigned char *s, unsigned long sl) { (void)d;(void)dl;(void)s;(void)sl; return -1; }\n"
                "static inline int compress(unsigned char *d, uLongf *dl, const unsigned char *s, unsigned long sl) { (void)d;(void)dl;(void)s;(void)sl; return -1; }\n"
            )
        else:
            wrap_c = build / "linux_utime_wrap.c"
            wrap_c.write_text(LINUX_UTIME_WRAP_C)
            sources.append(str(wrap_c))
            flags.append("-Wl,--wrap=utimensat")
            libs.extend(["-lz", "-ldl"])

        cmd = [*cc, *flags, *sources, "-o", str(exe), *libs]
        subprocess.run(cmd, check=True, cwd=ROOT)
        subprocess.run([str(exe), str(data)], check=True, timeout=30)


if __name__ == "__main__":
    main()
