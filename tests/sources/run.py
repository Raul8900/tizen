"""Compile and run source-queue, cancellation, streams-sheet, and update-removal tests.

From the repository root run:
  Linux:   python3 -B tests/sources/run.py
  Windows: set CC=D:/origin-build/tools/zig-x86_64-windows-0.17.0/zig.exe cc -target x86_64-windows-gnu && python -B tests/sources/run.py
"""
import os
from pathlib import Path
import shlex
import subprocess
import sys
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = Path(os.environ.get("TIZEN_ROOT", HERE.parents[1])).resolve()

WIN_SDL_H = r"""#ifndef SB_TEST_SDL_H
#define SB_TEST_SDL_H
#include <stdint.h>
typedef uint32_t Uint32;
typedef struct SDL_Window SDL_Window;
typedef struct SDL_KeyboardEvent SDL_KeyboardEvent;
typedef union SDL_Event SDL_Event;
Uint32 SDL_GetTicks(void);
#endif
"""

WIN_GL2_H = r"""#ifndef SB_TEST_GL2_H
#define SB_TEST_GL2_H
#include <stdint.h>
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef float GLfloat;
typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
#endif
"""

WIN_CURL_H = r"""#ifndef SB_TEST_CURL_H
#define SB_TEST_CURL_H
#include <stddef.h>
#include <stdint.h>
typedef void CURL;
typedef void CURLM;
typedef void CURLSH;
typedef int64_t curl_off_t;
typedef int CURLcode;
typedef int CURLMcode;
typedef int CURLSHcode;
typedef int CURLoption;
typedef int CURLINFO;
typedef int CURLSHoption;
typedef int CURLversion;
typedef int curl_lock_data;
typedef int curl_lock_access;
struct curl_slist { char *data; struct curl_slist *next; };
struct curl_waitfd { int fd; short events; short revents; };
typedef struct { int msg; CURL *easy_handle; union { void *whatever; CURLcode result; } data; } CURLMsg;
typedef struct { unsigned version_num; const char *version; const char *ssl_version; } curl_version_info_data;
#define CURLE_OK 0
#define CURLE_COULDNT_RESOLVE_HOST 6
#define CURLE_COULDNT_CONNECT 7
#define CURLE_WRITE_ERROR 23
#define CURLE_OPERATION_TIMEDOUT 28
#define CURLE_ABORTED_BY_CALLBACK 42
#define CURLE_RECV_ERROR 56
#define CURL_GLOBAL_ALL 3
#define CURL_LOCK_DATA_DNS 2
#define CURL_LOCK_DATA_SSL_SESSION 4
#define CURL_LOCK_DATA_CONNECT 5
#define CURLSHOPT_LOCKFUNC 1
#define CURLSHOPT_UNLOCKFUNC 2
#define CURLSHOPT_SHARE 3
#define CURLSHE_OK 0
#define CURLVERSION_NOW 0
#define CURLPAUSE_RECV 1
#define CURLPAUSE_CONT 0
#define CURL_WRITEFUNC_PAUSE 0x10000001
#define CURLINFO_RESPONSE_CODE 1
#define CURLINFO_NUM_CONNECTS 2
#define CURLINFO_EFFECTIVE_URL 3
#define CURLINFO_CONTENT_LENGTH_DOWNLOAD_T 4
#define CURLINFO_CONNECT_TIME 5
#define CURLINFO_APPCONNECT_TIME 6
#define CURLINFO_STARTTRANSFER_TIME 7
#define CURLINFO_SPEED_DOWNLOAD_T 8
#define CURLINFO_CONTENT_LENGTH_DOWNLOAD 9
#define CURLINFO_SIZE_DOWNLOAD 10
#define CURLINFO_TOTAL_TIME 11
#define CURLINFO_NAMELOOKUP_TIME 12
#define CURLINFO_REDIRECT_COUNT 13
#define CURLINFO_REDIRECT_URL 14
#define CURLOPT_TCP_KEEPALIVE 1
#define CURLOPT_DNS_CACHE_TIMEOUT 2
#define CURLOPT_MAXCONNECTS 3
#define CURLOPT_SHARE 4
#define CURLOPT_NOPROGRESS 5
#define CURLOPT_XFERINFODATA 6
#define CURLOPT_XFERINFOFUNCTION 7
#define CURLOPT_HEADERDATA 8
#define CURLOPT_HEADERFUNCTION 9
#define CURLOPT_WRITEDATA 10
#define CURLOPT_WRITEFUNCTION 11
#define CURLOPT_HTTPHEADER 12
#define CURLOPT_RESOLVE 13
#define CURLOPT_POSTFIELDS 14
#define CURLOPT_URL 15
#define CURLOPT_FOLLOWLOCATION 16
#define CURLOPT_MAXREDIRS 17
#define CURLOPT_NOSIGNAL 18
#define CURLOPT_CONNECTTIMEOUT_MS 19
#define CURLOPT_TIMEOUT_MS 20
#define CURLOPT_USERAGENT 21
#define CURLOPT_ACCEPT_ENCODING 22
#define CURLOPT_CAINFO 23
#define CURLOPT_POSTFIELDSIZE 24
#define CURLOPT_CUSTOMREQUEST 25
#define CURLOPT_NOBODY 26
#define CURLOPT_HTTPGET 27
#define CURLOPT_RANGE 28
#define CURLOPT_FAILONERROR 29
#define CURLOPT_CONNECT_ONLY 30
#define CURLOPT_LOW_SPEED_LIMIT 31
#define CURLOPT_LOW_SPEED_TIME 32
#define CURLOPT_BUFFERSIZE 33
#define CURLOPT_PROGRESSFUNCTION 34
#define CURLOPT_PROGRESSDATA 35
#define CURLOPT_UPLOAD 36
#define CURLOPT_INFILESIZE_LARGE 37
#define CURLOPT_PRIVATE 38
#define CURLOPT_ERRORBUFFER 39
#define CURLOPT_PROTOCOLS 40
#define CURLOPT_REDIR_PROTOCOLS 41
#define CURLOPT_SSL_VERIFYPEER 42
#define CURLOPT_SSL_VERIFYHOST 43
#define CURLOPT_HEADER 44
#define CURLOPT_HTTP_CONTENT_DECODING 45
#define CURLOPT_ENCODING 46
#define CURLOPT_FILETIME 47
#define CURLOPT_SUPPRESS_CONNECT_ERRORS 48
#define CURLOPT_TCP_NODELAY 49
#define CURLOPT_FRESH_CONNECT 50
#define CURLOPT_FORBID_REUSE 51
#define CURLOPT_SOCKOPTFUNCTION 52
#define CURLOPT_SOCKOPTDATA 53
#define CURLOPT_SSL_CIPHER_LIST 54
#define CURLOPT_PINNEDPUBLICKEY 55
#define CURLOPT_PROXY 56
#define CURLOPT_REFERER 57
#define CURLOPT_COOKIE 58
#define CURLOPT_VERBOSE 59
#define CURLOPT_CONNECTTIMEOUT 60
#define CURLOPT_TIMEOUT 61
#define CURLOPT_MAXFILESIZE_LARGE 62
#define CURLOPT_AUTOREFERER 63
#define CURLOPT_POST 64
#define CURLPROTO_HTTP 1
#define CURLPROTO_HTTPS 2
#define CURL_SOCKET_BAD (-1)
#define CURLM_OK 0
#define CURLMSG_DONE 1
#define CURL_REDIR_POST_ALL 7
#endif
"""

WIN_SHIM_H = r"""#ifndef SB_SRC_WIN_SHIM_H
#define SB_SRC_WIN_SHIM_H
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <ctype.h>
#include <direct.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifndef F_OK
#define F_OK 0
#endif
#ifndef RTLD_NOW
#define RTLD_NOW 2
#endif
#ifndef RTLD_NOLOAD
#define RTLD_NOLOAD 4
#endif
#define mkdir(p, m) _mkdir(p)
#define timegm _mkgmtime
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#define unlink _unlink
#define access _access
#define sleep(s) Sleep((s) * 1000)
#ifdef RGB
#undef RGB
#endif

static inline int poll(struct pollfd *fds, unsigned long nfds, int timeout) {
  (void)fds; (void)nfds; (void)timeout; return 0;
}
static inline char *strcasestr(const char *h, const char *n) {
  if (!*n) return (char *)h;
  size_t nl = strlen(n);
  for (; *h; h++) {
    size_t i = 0;
    while (i < nl && h[i] && tolower((unsigned char)h[i]) == tolower((unsigned char)n[i])) i++;
    if (i == nl) return (char *)h;
  }
  return NULL;
}
#endif
"""

WIN_DLFCN_H = r"""#ifndef SB_TEST_DLFCN_H
#define SB_TEST_DLFCN_H
void *dlopen(const char *name, int flags);
void *dlsym(void *h, const char *sym);
const char *dlerror(void);
#endif
"""

EMPTY_H = "/* test shim */\n"


def main():
    with TemporaryDirectory(prefix="tizen-sources-") as tmp:
        build = Path(tmp)
        cc_env = os.environ.get("CC")
        cc = shlex.split(cc_env) if cc_env else ["cc"]
        exe = build / ("test_sources.exe" if os.name == "nt" else "test_sources")

        inc = build / "inc"
        inc.mkdir()
        (inc / "SDL2").mkdir()
        (inc / "SDL2" / "SDL.h").write_text(WIN_SDL_H)

        flags = [
            "-std=gnu11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wno-unused-parameter",
            "-Wno-missing-field-initializers",
            "-I" + str(inc),
            "-I" + str(ROOT / "src"),
            "-I" + str(ROOT / "third_party" / "cjson"),
        ]
        libs = ["-lm", "-lpthread"]
        sources = [
            str(HERE / "test_sources.c"),
            str(ROOT / "src" / "core" / "net.c"),
            str(ROOT / "src" / "core" / "addons.c"),
            str(ROOT / "src" / "core" / "stremio.c"),
            str(ROOT / "src" / "core" / "stream_match.c"),
            str(ROOT / "src" / "core" / "update.c"),
            str(ROOT / "src" / "screens" / "streams.c"),
            str(ROOT / "third_party" / "cjson" / "cJSON.c"),
        ]

        if os.name == "nt":
            (inc / "GLES2").mkdir()
            (inc / "GLES2" / "gl2.h").write_text(WIN_GL2_H)
            (inc / "curl").mkdir()
            (inc / "sys").mkdir()
            (inc / "netinet").mkdir()
            (inc / "arpa").mkdir()
            (inc / "curl" / "curl.h").write_text(WIN_CURL_H)
            (inc / "dlfcn.h").write_text(WIN_DLFCN_H)
            (inc / "sys" / "socket.h").write_text(EMPTY_H)
            (inc / "netinet" / "in.h").write_text(EMPTY_H)
            (inc / "arpa" / "inet.h").write_text(EMPTY_H)
            (inc / "poll.h").write_text(EMPTY_H)
            (inc / "zlib.h").write_text(
                "#ifndef SB_Z_H\n#define SB_Z_H\n#include <stdint.h>\n"
                "typedef unsigned int uInt; typedef unsigned long uLong; typedef unsigned long uLongf;\n"
                "#define Z_OK 0\n"
                "static inline int compress(unsigned char *d, uLongf *dl, const unsigned char *s, uLong sl){(void)d;(void)dl;(void)s;(void)sl;return -1;}\n"
                "static inline int uncompress(unsigned char *d, uLongf *dl, const unsigned char *s, uLong sl){(void)d;(void)dl;(void)s;(void)sl;return -1;}\n"
                "static inline uLong crc32(uLong c, const void *b, uInt n){(void)b;(void)n;return c;}\n#endif\n"
            )
            shim_h = build / "win_shim.h"
            shim_h.write_text(WIN_SHIM_H)
            flags.extend(["-include", str(shim_h), "-D_CRT_SECURE_NO_WARNINGS", "-DUSE_MOCK_CURL", "-Wno-pointer-sign"])
            libs.append("-lws2_32")
        else:
            # On Linux, test against the real system libcurl.so loaded by net.c via dlopen().
            libs.extend(["-lz", "-ldl"])

        cmd = [*cc, *flags, *sources, "-o", str(exe), *libs]
        print("Running:", " ".join(cmd), flush=True)
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe), str(build)], check=True)


if __name__ == "__main__":
    main()
