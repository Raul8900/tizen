/* Pure matcher for switching a Torrentio TorBox pick to an already-loaded
   StremThru or AIOStreams stream for the exact same cached TorBox file. */
#ifndef SB_STREAM_MATCH_H
#define SB_STREAM_MATCH_H
#include "core/stremio.h"

/* Parse the first file size from display text, distinguishing SI (GB/MB/KB/TB)
   from binary (GiB/MiB/KiB/TiB) units. Returns 0 when absent. */
double stream_match_label_bytes(const char *text);

/* Exact videoSize when > 0, else parsed from title then name. Returns 0 if unknown. */
double stream_match_size_bytes(const Stream *s);

/* 1 if cached HTTP(S) TorBox stream (not P2P, not uncached, not another debrid). */
int stream_match_is_cached_torbox(const Stream *s);

/* 1 if picked stream is Torrentio serving a cached TorBox file. */
int stream_match_is_torrentio_torbox(const Stream *s);

/* 1 = StremThru, 2 = AIOStreams (preferred in that order), 0 = ineligible.
   Always rejects any stream whose addon, name, or URL references Torrentio. */
int stream_match_alt_rank(const Stream *s);

/* 1 iff both streams strictly refer to the same cached TorBox file. */
int stream_match_same_file(const Stream *picked, const Stream *alt);

/* Runtime check against actual Content-Length / cache window size (0 = unknown yet -> 1). */
int stream_match_size_ok(const Stream *picked, long long actualBytes);

/* Returns index in cands[0..n-1] of best alternate, or -1 if ineligible or no match. */
int stream_match_pick_alt(const Stream *picked, const Stream *const *cands, int n,
                          const Stream *remembered, int hasSavedResume, int isResumeRow);

/* Timeout decision for a switched alternate addon stream. Returns NULL while still
   within budget, or a short reason string when it should fall back to the picked stream. */
const char *stream_match_alt_timeout(int hasCache, int cacheReady, int resolving,
                                     int hasMedia, int live, int converting,
                                     double elapsedSec);

#endif
