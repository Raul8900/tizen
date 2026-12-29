/* HTTP boundary of the private video cache. End offsets are exclusive. */
#ifndef SB_VCRANGE_H
#define SB_VCRANGE_H
#include <stddef.h>

enum { VC_BINARY, VC_MKV, VC_MP4, VC_WEBM, VC_AVI };
#define VC_TORBOX_FRESH_MAX (30LL * 86400) /* 30 days for cached TorBox files */
#define VC_OTHER_FRESH_MAX  300LL          /* 5 minutes for other providers */
typedef struct {
  int code, done, bad, revalidate, noStore, format, ranged, hasLength;
  int hasMaxAge, mustRevalidate, hasAge, hasDate, hasExpires, badExpires;
  int hasRetryAfter, hasRetryDate;
  long long start, end, total, length, maxAge, ageVal, dateSec, expiresSec;
  long long retryAfterSec, retryDateSec;
  char etag[256], modified[96];
} VcReply;
int vc_eligible(const char *url, const char *headers);
int vc_torbox(const char *url);
int vc_format(const char *name);
const char *vc_type(int format);
void vc_header(const char *line, void *reply);
int vc_reply_ok(const VcReply *r, long long from, long long end);
int vc_suffix_range_ok(const VcReply *r, long long wantLen);
int vc_parse_location(const char *curUrl, const char *headerLine, char *out, size_t cap);
int vc_torbox_cdn(const char *url);
long long vc_trim_end_for_span(long long pos, long long end, long long spanStart, long long spanEnd);
long long vc_fresh_seconds(const VcReply *r, int provider, long long now, int *revalidate);
int vc_retry_after(const VcReply *r, long long now, int defSec, int maxSec);
int vc_range(const char *range, long long size, long long *from, long long *end);
int vc_renew_stream_ok(const char *origFilename, const char *origUrl,
                       const char *newFilename, const char *newUrl,
                       const char *newHdrs, const char *newRhdrs, int newP2p);
#endif
