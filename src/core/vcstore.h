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

typedef struct VcsStore VcsStore;

/* Callback providing snapshot block `idx` (ordered outward from bookmark) into
   `buf` (VCS_BLOCK bytes). Return >0 byte length, 0 when no more blocks, <0 on error. */
typedef int (*VcsSnapFetch)(void *ud, int idx, long long *offset, unsigned char *buf);

/* Multi-instance API: internal TV resume store (isUsb=0) and USB rolling cache (isUsb=1). */
VcsStore *vcs_new(int isUsb);
void vcs_free(VcsStore *s);
void vcs_s_set_no_auto_checkpoint(VcsStore *s, int on);
int vcs_s_configure(VcsStore *s, const char *dir, int limit, int purge);
/* Configure store with generation check BEFORE restore/room/checkpoint: if
   <dir>/clear.gen is missing or does not match `gen`, wipes the directory first
   and writes `gen` durably. */
int vcs_s_configure_gen(VcsStore *s, const char *dir, int limit, int purge, const char *gen);
/* Reset in-memory state (e.g. after USB unplug) so next configure reloads fresh from disk. */
void vcs_s_reset(VcsStore *s);
/* Verify <dir>/clear.gen matches `gen`. Any mismatch (missing, lower, higher)
   wipes all blocks and index before reuse, then writes `gen` durably. */
int vcs_s_check_gen(VcsStore *s, const char *gen);
int vcs_s_lookup(VcsStore *s, const VcsHash *scope, const VcsHash *request, VcsFile *out);
/* Non-blocking, pure-RAM, read-only check: 1 if any unexpired block exists for scope
   (or store lock is currently busy), 0 if definitely none. Never calls statvfs() or evicts. */
int vcs_s_has_saved(VcsStore *s, const VcsHash *scope);
int vcs_s_block_avail(VcsStore *s, const VcsHash *scope, const VcsHash *request, long long offset, int maxLen);
int vcs_s_begin(VcsStore *s, unsigned serial, const VcsFile *file, int reuse);
int vcs_s_get_file(VcsStore *s, unsigned serial, VcsFile *out);
int vcs_s_recheck_file(VcsStore *s, unsigned serial, VcsFile *out);
int vcs_s_update_request(VcsStore *s, unsigned serial, const VcsHash *newReq);
int vcs_s_flush_index(VcsStore *s, unsigned serial);
void vcs_s_seal_validator(VcsStore *s, unsigned serial, int kind, const VcsHash *validator, long long checked, long long until, int revalidate);
void vcs_s_update_validator(VcsStore *s, unsigned serial, int kind, const VcsHash *validator, long long checked, long long until, int revalidate);
void vcs_s_freshness(VcsStore *s, unsigned serial, long long checked, long long until, int revalidate);
void vcs_s_restrict(VcsStore *s, unsigned serial, long long until, int revalidate);
void vcs_s_invalidate(VcsStore *s, const VcsHash *scope, const VcsHash *request, int discard);
void vcs_s_focus(VcsStore *s, unsigned serial, long long cursor);
void vcs_s_hint(VcsStore *s, unsigned serial, long long hint, long long hintEnd);
void vcs_s_mark(VcsStore *s, unsigned serial, long long offset, long long positionMs);
int vcs_s_end(VcsStore *s, unsigned serial, int discard);
int vcs_s_put(VcsStore *s, unsigned serial, long long offset, const unsigned char *p, int n, int startup);
int vcs_s_has_range(VcsStore *s, unsigned serial, long long offset, int n);
int vcs_s_blocked(VcsStore *s);
long long vcs_s_capacity_bytes(VcsStore *s);
long long vcs_usb_free_bytes(const char *dir); /* weak default uses statvfs(dir) */
int vcs_s_read(VcsStore *s, unsigned serial, long long offset, unsigned char *p, int n);
long long vcs_s_gap(VcsStore *s, unsigned serial, long long offset, long long *end);
void vcs_s_window(VcsStore *s, unsigned serial, long long offset, VcsWindow *out);
int vcs_s_commit_snapshot(VcsStore *s, unsigned serial, long long bookmark, long long positionMs,
                          VcsSnapFetch fetch, void *ud, int maxBlocks, double maxSeconds);

/* Safely remove legacy internal <root>/video-cache-v1 once on migration. */
int vcs_remove_legacy_dir(const char *root);

/* Separate write counters (internal TV flash vs USB rolling cache) and total. */
long long vcs_internal_bytes_written(void);
long long vcs_usb_bytes_written(void);
long long vcs_bytes_written(void);

/* Legacy single-store API (delegates to default internal store; preserves tests/vcache). */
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
long long vcs_gap(unsigned serial, long long offset, long long *end);
void vcs_window(unsigned serial, long long offset, VcsWindow *out);
#endif
