/* HTTP boundary of the private video cache. End offsets are exclusive. */
#ifndef SB_VCRANGE_H
#define SB_VCRANGE_H
#include <stddef.h>

enum { VC_BINARY, VC_MKV, VC_MP4, VC_WEBM, VC_AVI };
typedef struct {
  int code, done, bad, revalidate, noStore, format, ranged, hasLength;
  long long start, end, total, length, maxAge;
  char etag[256], modified[96];
} VcReply;
int vc_eligible(const char *url, const char *headers);
int vc_torbox(const char *url);
int vc_format(const char *name);
const char *vc_type(int format);
void vc_header(const char *line, void *reply);
int vc_reply_ok(const VcReply *r, long long from, long long end);
int vc_range(const char *range, long long size, long long *from, long long *end);
#endif
