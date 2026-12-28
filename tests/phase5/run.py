"""Compile and run Phase 5 tests (30-day TorBox freshness, 30-day retention,
request-hash update & flush, renewal acceptance guards, and stremio renewal flow).
Runs natively on both Linux and Windows (via a temporary POSIX/zlib shim on Windows)."""
import os
from pathlib import Path
import shlex
import subprocess
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = Path(os.environ.get("TIZEN_ROOT", HERE.parents[1])).resolve()

WIN_ZLIB_H = r"""#ifndef SB_WIN_ZLIB_H
#define SB_WIN_ZLIB_H
#include <stdint.h>
typedef unsigned int uInt;
typedef unsigned long uLong;
typedef unsigned long uLongf;
#define Z_OK 0
static inline int compress(unsigned char *dst, uLongf *dlen, const unsigned char *src, uLong slen) {
  (void)dst; (void)src; (void)slen; *dlen = 0; return -1;
}
static inline int uncompress(unsigned char *dst, uLongf *dlen, const unsigned char *src, uLong slen) {
  (void)dst; (void)dlen; (void)src; (void)slen; return -1;
}
static inline uLong crc32(uLong crc, const void *buf, uInt len) {
  static uint32_t tbl[256];
  static int ready = 0;
  if (!ready) {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
      tbl[i] = c;
    }
    ready = 1;
  }
  const unsigned char *p = (const unsigned char *)buf;
  uint32_t c = (uint32_t)crc ^ 0xffffffffu;
  for (uInt i = 0; i < len; i++) c = tbl[(c ^ p[i]) & 0xffu] ^ (c >> 8);
  return (uLong)(c ^ 0xffffffffu);
}
#endif
"""

WIN_STATVFS_H = r"""#ifndef SB_WIN_STATVFS_H
#define SB_WIN_STATVFS_H
struct statvfs { unsigned long f_bavail, f_frsize, f_blocks; };
static inline int statvfs(const char *p, struct statvfs *v) {
  (void)p; v->f_bavail = 1048576; v->f_frsize = 4096; v->f_blocks = 2097152; return 0;
}
#endif
"""

WIN_SHIM_H = r"""#ifndef SB_PHASE5_WIN_SHIM_H
#define SB_PHASE5_WIN_SHIM_H
#include <ctype.h>
#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <windows.h>

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_BINARY
#define O_BINARY _O_BINARY
#endif
#define mkdir(p, m) _mkdir(p)
#define timegm _mkgmtime

static inline int sb_win_open2(const char *p, int f) { return _open(p, f | _O_BINARY); }
static inline int sb_win_open3(const char *p, int f, int m) { (void)m; return _open(p, f | _O_BINARY, _S_IREAD | _S_IWRITE); }
#define SB_OPEN_PICK(_1,_2,_3,NAME,...) NAME
#define open(...) SB_OPEN_PICK(__VA_ARGS__, sb_win_open3, sb_win_open2)(__VA_ARGS__)

static inline int sb_win_fsync(int fd) {
  int r = _commit(fd);
  if (r != 0 && errno == EBADF) return 0;
  return r;
}
#define fsync(fd) sb_win_fsync(fd)

static inline int sb_win_rename(const char *a, const char *b) {
  return MoveFileExA(a, b, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : -1;
}
#define rename(a, b) sb_win_rename((a), (b))

static inline char *sb_win_strcasestr(const char *h, const char *n) {
  if (!*n) return (char *)h;
  size_t nl = strlen(n);
  for (; *h; h++) {
    size_t i = 0;
    while (i < nl && tolower((unsigned char)h[i]) == tolower((unsigned char)n[i])) i++;
    if (i == nl) return (char *)h;
  }
  return NULL;
}
#define strcasestr sb_win_strcasestr

struct sb_win_stat { unsigned short st_mode; long long st_size; long long st_blocks; };
int sb_win_lstat(const char *p, struct sb_win_stat *out);
#define stat sb_win_stat
#define lstat(p, s) sb_win_lstat((p), (s))
#endif
"""

WIN_SHIM_C = r"""#include <sys/stat.h>
#include <errno.h>
#undef stat
#undef lstat
#undef open
#undef rename
#undef fsync
#undef mkdir

int sb_win_lstat(const char *p, struct sb_win_stat *out) {
  struct _stat64 s;
  if (_stat64(p, &s) != 0) return -1;
  out->st_mode = s.st_mode;
  out->st_size = s.st_size;
  out->st_blocks = (s.st_size + 511LL) / 512LL;
  return 0;
}
"""


def main():
    with TemporaryDirectory(prefix="tizen-phase5-") as tmp:
        build = Path(tmp).resolve()
        data_root = build / "data"
        data_root.mkdir()
        cc = shlex.split(os.environ.get("CC", "cc"), posix=(os.name != "nt"))
        exe = build / ("test_phase5.exe" if os.name == "nt" else "test_phase5")
        extra_flags = []
        extra_srcs = []
        libs = ["-pthread"]
        if os.name == "nt":
            inc = build / "win_inc"
            (inc / "sys").mkdir(parents=True)
            (inc / "zlib.h").write_text(WIN_ZLIB_H, encoding="utf-8")
            (inc / "sys" / "statvfs.h").write_text(WIN_STATVFS_H, encoding="utf-8")
            shim_h = build / "win_shim.h"
            shim_c = build / "win_shim.c"
            shim_h.write_text(WIN_SHIM_H, encoding="utf-8")
            shim_c.write_text(WIN_SHIM_C, encoding="utf-8")
            extra_flags.extend(["-I" + str(inc), "-include", str(shim_h)])
            extra_srcs.append(str(shim_c))
        else:
            extra_flags.extend(["-D_GNU_SOURCE", "-D_FILE_OFFSET_BITS=64"])
            libs.append("-lz")

        cmd = [
            *cc, "-std=c11", "-O2", "-UNDEBUG", "-Wall", "-Wextra", "-Werror",
            "-Wno-unused-parameter", "-Wno-misleading-indentation",
            "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
            "-I" + str(ROOT / "src"),
            "-I" + str(ROOT / "third_party" / "cjson"),
            "-I" + str(ROOT / "tests" / "vcache"),
            *extra_flags,
            str(ROOT / "src" / "core" / "vcrange.c"),
            str(ROOT / "src" / "core" / "vcstore.c"),
            str(ROOT / "src" / "core" / "addons.c"),
            str(ROOT / "src" / "core" / "stremio.c"),
            str(ROOT / "third_party" / "cjson" / "cJSON.c"),
            str(HERE / "test_phase5.c"),
            *extra_srcs,
            "-o", str(exe), *libs,
        ]
        subprocess.run(cmd, check=True, cwd=ROOT)
        subprocess.run([str(exe), str(data_root)], check=True, timeout=60)


if __name__ == "__main__":
    main()
