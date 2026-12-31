/* Tizen's HTTP video cache. Rolling cache lives ONLY on USB; small resume data
   (one-time head/tail/startup + [-4, +48 MiB] bookmark snapshot) lives on
   internal TV storage (512 MiB cap, 192 MiB free floor). In no-USB mode, a
   shrinkable 52 MiB RAM buffer feeds playback with curl_easy_pause backpressure
   and writes snapshots to internal TV storage only on pause/background/leave. */
#ifndef SB_VCACHE_H
#define SB_VCACHE_H
#include "core/stremio.h"
#include "core/vcstore.h"
#include "core/hproxy.h"

typedef struct { char play[160], read[160]; VcsHash scope; } VcacheUrls;
enum { VC_OK, VC_BYPASS, VC_EXPIRED, VC_CHANGED, VC_USB_LOST };
typedef struct {
  int ready, restored, waiting, error, rechecking, ramOnly, renewing;
  unsigned renewGen;
  float readyMs, firstReadMs; /* open to publish, then duration of the first primary read */
  float mbps, maxReadMs, maxWriteMs;
  int slowReads;
  long long mediaBytes, sideBytes; /* upstream payload only, excluding identity probes */
  long long bookmarkMs, retainedAhead; /* contiguous bytes at the saved keyframe on open */
  VcsWindow window;
} VcacheStats;

void vcache_init(void);
void vcache_pump(void);
void vcache_shutdown(void);
void vcache_background(int behind);
void vcache_paused(int isPaused);
int vcache_ram_mb(void);
int vcache_ram_only(void);
void vcache_trim_memory(int level);
int vcache_limit(const char *setting);
void vcache_settings_changed(void);
void vcache_clear(int notify);
int vcache_clear_result(void); /* 1 cleared, -1 failed, 0 no notification */
int vcache_open(const Stream *st, const char *id, const char *vid, double resume, VcacheUrls *urls);
/* Attach once, on the player thread after opening the reader. Each primary
   GET has its own parser. The session owns one reference until teardown. */
int vcache_tap_set(const HpTapOps *ops, void *ud);
/* Check again before retrying a failed source or accepting an async renewal. */
int vcache_current(const VcacheUrls *urls, const Stream *st, const char *id, const char *vid);
/* Read-only check: 1 if this exact stream has saved data in internal or USB store. */
int vcache_has_saved(const Stream *st, const char *id, const char *vid);
/* Enable in-session background link renewal (player.c turns this on). */
void vcache_set_bg_renew(int on);
/* Supply a renewed Stream from sb_renew_stream() while saved bytes play.
   Validates scope, session token, and filename; returns 1 if handed to worker. */
int vcache_renew_supply(const VcacheUrls *urls, const Stream *st, const char *id, const char *vid);
void vcache_renew_fail(void);
void vcache_position(double seconds, long long keyframe, int exact);
/* A seek about to be made, its keyframe's byte: fetched first for hold seconds (renewed by asking again); -1 drops it.
   Never waits: 0 when the cache was busy (ask again), 1 done */
int vcache_prefetch(long long byte, double hold);
int vcache_stats(VcacheStats *out);
void vcache_close(void);
#endif
