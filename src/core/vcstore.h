/* Private storage for vcache. All filesystem calls run on workers. The serial
   identifies the current writer and prevents late reads/writes after a switch. */
#ifndef SB_VCSTORE_H
#define SB_VCSTORE_H

#include <stdint.h>

#define VCS_BLOCK (2 * 1024 * 1024)
#define VCS_MAX_RANGES 32
typedef struct { unsigned char b[32]; } VcsHash;
typedef struct {
  VcsHash scope, request;     /* profile, episode and configured source / exact request */
  VcsHash validator, prefix;  /* never store a URL, a header or a token */
  int64_t size, checked, used, bookmark, positionMs, freshUntil;
  int32_t kind, format, revalidate, reserved;
} VcsFile;
typedef struct {
  long long size, cached, ahead, capacity;
  int count;
  struct { long long start, end; } ranges[VCS_MAX_RANGES]; /* [start, end) */
} VcsWindow;

/* One private directory for every title. limit is a ceiling in MiB, zero
   means disabled. A purge also removes abandoned files after a crash. */
int vcs_configure(const char *root, int limit, int purge);
int vcs_lookup(const VcsHash *scope, const VcsHash *request, VcsFile *out);
int vcs_block_avail(const VcsHash *scope, const VcsHash *request, long long offset, int maxLen);
int vcs_begin(unsigned serial, const VcsFile *file, int reuse);
int vcs_recheck_file(unsigned serial, VcsFile *out);
void vcs_seal_validator(unsigned serial, int kind, const VcsHash *validator, long long checked, long long until, int revalidate);
void vcs_freshness(unsigned serial, long long checked, long long until, int revalidate);
void vcs_restrict(unsigned serial, long long until, int revalidate);
void vcs_invalidate(const VcsHash *scope, const VcsHash *request, int discard);
void vcs_focus(unsigned serial, long long cursor);
void vcs_hint(unsigned serial, long long hint, long long hintEnd);
void vcs_mark(unsigned serial, long long offset, long long positionMs);
int vcs_end(unsigned serial, int discard);
int vcs_put(unsigned serial, long long offset, const unsigned char *p, int n, int startup);
int vcs_read(unsigned serial, long long offset, unsigned char *p, int n);
/* First gap at/after offset, up to the next cached byte or EOF. */
long long vcs_gap(unsigned serial, long long offset, long long *end);
void vcs_window(unsigned serial, long long offset, VcsWindow *out);
long long vcs_bytes_written(void);
#endif
