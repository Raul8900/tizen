/* Small per-profile playback progress sidecar (progress.json / progress-<id>.json).
   Periodic 10 s playback saves write this tiny (<1 KB) atomic file instead of
   rewriting the full state.json library. At startup and profile switch, whichever
   is newer (sidecar vs state.json) wins; a damaged or half-written file is ignored. */
#ifndef SB_PROGRESS_H
#define SB_PROGRESS_H

#include <stddef.h>
#include "cJSON.h"

/* Resolve the active profile's progress sidecar path ("<dataDir>/progress[-<id>].json"). */
void progress_path(char *out, size_t cap);

/* Current wall-clock UTC epoch ms (strictly monotonic non-decreasing) and matching ISO-8601 text. */
long long progress_now_ms(char *isoOut, size_t isoCap);

/* Parse an ISO-8601 UTC timestamp ("YYYY-MM-DDTHH:MM:SS[.mmm]Z") to epoch ms (0 if invalid). */
double progress_iso_ms(const char *iso);

/* Returns 1 if a sidecar file currently exists on disk. */
int progress_exists(const char *file);

/* Save one title's progress into the sidecar at `file`.
   sync == 0: async via store writer thread (never blocks UI).
   sync == 1: synchronous atomic write+fsync+rename (for background/exit). */
int progress_save_file(const char *file, const char *id, const char *vid, const char *type,
                       const char *name, double timeOffsetMs, double durationMs,
                       long long tsMs, const char *iso, int sync);

/* Reconcile the sidecar at `file` into `lib` (title id -> libraryItem object).
   Entries strictly newer than state.json's item update `lib` in place; older or
   equal entries leave `lib` untouched; damaged/truncated files are ignored.
   Returns the number of entries applied (> 0 means `lib` changed). */
int progress_reconcile_file(const char *file, cJSON *lib);

/* Queue removal of a sidecar file after any pending async writes. */
void progress_remove_file(const char *file);

/* Clear the in-memory sidecar mirror (on profile switch, logout, or tests). */
void progress_reset_cache(void);

#endif
