"""Compile and run Phase 4 storage, WI-011, clearGen, migration, and atomic snapshot tests.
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

WIN_SHIM_H = r"""#ifndef SB_PHASE4_WIN_SHIM_H
#define SB_PHASE4_WIN_SHIM_H
#include <io.h>
#include <direct.h>
#include <fcntl.h>
#include <sys/stat.h>
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_BINARY
#define O_BINARY _O_BINARY
#endif
int sb_win_open(const char *p, int flags, ...);
int sb_win_fsync(int fd);
int sb_win_rename(const char *a, const char *b);
int sb_win_mkdir(const char *p, int mode);
struct sb_win_stat { unsigned short st_mode; long long st_size; long long st_blocks; };
int sb_win_lstat(const char *p, struct sb_win_stat *st);
#define open sb_win_open
#define fsync sb_win_fsync
#define rename sb_win_rename
#define mkdir sb_win_mkdir
#define stat sb_win_stat
#define lstat sb_win_lstat
#endif
"""

WIN_SHIM_C = r"""#undef open
#undef fsync
#undef rename
#undef mkdir
#undef stat
#undef lstat
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <direct.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <errno.h>

int sb_win_open(const char *p, int flags, ...) {
  int mode = 0600;
  if (flags & _O_CREAT) {
    va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap);
  }
  return _open(p, flags | _O_BINARY, mode);
}
int sb_win_fsync(int fd) { return _commit(fd); }
int sb_win_rename(const char *a, const char *b) {
  if (MoveFileExA(a, b, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 0;
  errno = EIO;
  return -1;
}
int sb_win_mkdir(const char *p, int mode) { (void)mode; return _mkdir(p); }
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
    with TemporaryDirectory(prefix="tizen-phase4-") as tmp:
        build = Path(tmp).resolve()
        data_root = build / "data"
        data_root.mkdir()
        cc = shlex.split(os.environ.get("CC", "cc"), posix=(os.name != "nt"))
        exe = build / ("test_phase4.exe" if os.name == "nt" else "test_phase4")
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
            "-I" + str(ROOT / "src"),
            "-I" + str(ROOT / "third_party" / "cjson"),
            *extra_flags,
            str(ROOT / "src" / "core" / "vcstore.c"),
            str(HERE / "test_phase4.c"),
            *extra_srcs,
            "-o", str(exe), *libs,
        ]
        subprocess.run(cmd, check=True, cwd=ROOT)
        subprocess.run([str(exe), str(data_root)], check=True, timeout=60)


if __name__ == "__main__":
    main()
