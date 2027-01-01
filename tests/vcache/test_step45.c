/* Host tests for Step 5 stream_match rules (filename, SI/binary size, hash,
   cached TorBox checks, non-Torrentio check, StremThru > AIOStreams priority,
   no-switch guards, and runtime size verification). */
#include "core/stream_match.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static Stream mk(const char *addon, const char *name, const char *title,
                 const char *fn, const char *url, double size, const char *hash, int p2p) {
  Stream s;
  memset(&s, 0, sizeof s);
  snprintf(s.addon, sizeof s.addon, "%s", addon);
  snprintf(s.name, sizeof s.name, "%s", name);
  snprintf(s.title, sizeof s.title, "%s", title);
  snprintf(s.filename, sizeof s.filename, "%s", fn);
  snprintf(s.url, sizeof s.url, "%s", url);
  snprintf(s.hash, sizeof s.hash, "%s", hash ? hash : "");
  s.size = size;
  s.p2p = p2p;
  return s;
}

int main(void) {
  /* SI vs binary size parsing. */
  assert(fabs(stream_match_label_bytes("4.93 GB") - 4.93e9) < 1e4);
  assert(fabs(stream_match_label_bytes("2.12GiB") - 2.12 * 1073741824.0) < 10.0);
  assert(fabs(stream_match_label_bytes("700 MB") - 700e6) < 10.0);
  assert(fabs(stream_match_label_bytes("512 MiB") - 512.0 * 1048576.0) < 10.0);
  assert(fabs(stream_match_label_bytes("1,5 GB") - 1.5e9) < 10.0);
  assert(stream_match_label_bytes("Movie 2024 1080p x265 DDP5.1") == 0);
  assert(stream_match_label_bytes("H264 512 kbps") == 0);
  assert(stream_match_label_bytes("DDP5.1 TB+ 4.93 GB") == 4.93e9);
  assert(stream_match_label_bytes("Movie 2024 TB 12.5 GB") == 12.5e9);
  assert(stream_match_label_bytes("Movie 2024 TB+") == 0);

  const char *fn = "Interstellar.2014.1080p.EAC3.mkv";
  Stream t = mk("Torrentio TB", "[TB+] Torrentio\n1080p", "Interstellar\n👤 10 💾 4.93 GB",
                fn, "https://addon-a.example/resolve/1", 0, "", 0);
  Stream st = mk("StremThru Torz", "[TB+] StremThru\n1080p", "Interstellar\n💾 4.90 GB",
                 fn, "https://addon-b.example/st/1", 4927733696.0, "596ea1af", 0);
  Stream aio = mk("AIOStreams Nightly", "TorBox 1080p", "Interstellar 4.93 GB",
                  fn, "https://addon-c.example/aio/1", 4927733696.0, "596ea1af", 0);

  assert(stream_match_is_torrentio_torbox(&t));
  assert(stream_match_alt_rank(&st) == 1);
  assert(stream_match_alt_rank(&aio) == 2);
  assert(stream_match_same_file(&t, &st));
  assert(stream_match_same_file(&t, &aio));

  /* Priority: StremThru (rank 1) beats AIOStreams (rank 2) even when listed after. */
  const Stream *cands[] = { &aio, &st };
  assert(stream_match_pick_alt(&t, cands, 2, NULL, 0, 0) == 1);

  /* Skip when resume row, saved resume data, or remembered stream matches picked. */
  assert(stream_match_pick_alt(&t, cands, 2, NULL, 0, 1) == -1);
  assert(stream_match_pick_alt(&t, cands, 2, NULL, 1, 0) == -1);
  assert(stream_match_pick_alt(&t, cands, 2, &t, 0, 0) == -1);
  Stream remDiff = mk("StremThru Torz", "[TB+]", "other", "other.mkv",
                      "https://addon-b.example/other", 1000, "", 0);
  assert(stream_match_pick_alt(&t, cands, 2, &remDiff, 0, 0) == 1);

  /* Reject empty or differing filename. */
  Stream noFn = t; noFn.filename[0] = 0;
  Stream stNoFn = st; stNoFn.filename[0] = 0;
  assert(!stream_match_same_file(&noFn, &stNoFn));
  Stream diffFn = st; strcpy(diffFn.filename, "Other.mkv");
  assert(!stream_match_same_file(&t, &diffFn));

  /* Reject exact size mismatch when both have exact size. */
  Stream tExact = t; tExact.size = 4927733696.0;
  Stream stDiff1 = st; stDiff1.size = 4927733697.0;
  assert(!stream_match_same_file(&tExact, &stDiff1));
  assert(stream_match_same_file(&tExact, &st));

  /* Reject > 2% label-vs-exact size mismatch (like 72.65 GB vs 70.77 GB). */
  Stream bigT = mk("Torrentio TB", "[TB+] Torrentio", "💾 72.65 GB",
                   "Big.mkv", "https://a.example/1", 0, "", 0);
  Stream bigSt = mk("StremThru Torz", "[TB+] StremThru", "💾 70.77 GB",
                    "Big.mkv", "https://b.example/1", 70767721851.0, "bb71334a", 0);
  assert(!stream_match_same_file(&bigT, &bigSt));
  assert(!stream_match_size_ok(&bigT, 70767721851LL));
  assert(stream_match_size_ok(&t, 4927733696LL));
  assert(stream_match_size_ok(&tExact, 4927733696LL));
  assert(!stream_match_size_ok(&tExact, 4927733700LL));

  /* Reject missing size on either side when not exact. */
  Stream noSz = t; noSz.title[0] = 0; noSz.name[0] = 0;
  Stream stNoSz = st; stNoSz.size = 0; stNoSz.title[0] = 0; stNoSz.name[0] = 0;
  assert(!stream_match_same_file(&noSz, &stNoSz));

  /* Reject hash mismatch when both present. */
  Stream tHash = t; strcpy(tHash.hash, "deadbeef");
  assert(!stream_match_same_file(&tHash, &st));
  Stream tSameH = t; strcpy(tSameH.hash, "596EA1AF");
  assert(stream_match_same_file(&tSameH, &st));

  /* Reject P2P, uncached, other debrid, and AIOStreams wrapping Torrentio. */
  Stream p2p = st; p2p.p2p = 1;
  assert(!stream_match_same_file(&t, &p2p));
  Stream uncached = st; strcpy(uncached.name, "[TB download] StremThru");
  assert(!stream_match_same_file(&t, &uncached));
  Stream rd = st; strcpy(rd.name, "[RD+] Real-Debrid");
  assert(!stream_match_same_file(&t, &rd));
  Stream wrapped = aio; strcpy(wrapped.url, "https://addon-c.example/torrentio/1");
  assert(stream_match_alt_rank(&wrapped) == 0);
  assert(!stream_match_same_file(&t, &wrapped));
  Stream wrappedName = aio; strcpy(wrappedName.name, "Torrentio | TorBox 1080p");
  assert(stream_match_alt_rank(&wrappedName) == 0);

  /* False-positive release tags in title must NOT reject valid TorBox matches. */
  Stream relTags = mk("StremThru Torz", "[TB+] StremThru",
                      "Movie WEB-DL+ [AD] [DL] [ED] Extended+ Unrated+ 4.93 GB",
                      fn, "https://addon-b.example/st/2", 4927733696.0, "596ea1af", 0);
  assert(stream_match_same_file(&t, &relTags));

  /* Uncached StremThru/AIOStreams tags must be rejected. */
  Stream bareTbBracket = mk("StremThru Torz", "[TB] StremThru",
                            "Interstellar 4.93 GB", fn, "https://addon-b.example/st/3",
                            4927733696.0, "596ea1af", 0);
  assert(!stream_match_same_file(&t, &bareTbBracket));
  Stream dlEmoji = st; strcpy(dlEmoji.name, "[TB+] \xe2\xac\x87 StremThru");
  assert(!stream_match_same_file(&t, &dlEmoji));
  Stream cloudEmoji = st; strcpy(cloudEmoji.title, "\xe2\x98\x81 4.93 GB");
  assert(!stream_match_same_file(&t, &cloudEmoji));
  Stream bareTitleTb = mk("StremThru Torz", "StremThru 1080p",
                          "Movie 2024 1.5 TB group-TB 4.93 GB", fn,
                          "https://addon-b.example/st/4", 4927733696.0, "596ea1af", 0);
  assert(!stream_match_same_file(&t, &bareTitleTb));
  /* Cached [TB] WITH lightning bolt IS accepted. */
  Stream boltTb = mk("StremThru Torz", "[TB] \xe2\x9a\xa1 StremThru",
                     "Interstellar 4.93 GB", fn, "https://addon-b.example/st/5",
                     4927733696.0, "596ea1af", 0);
  assert(stream_match_same_file(&t, &boltTb));

  /* Real Torrentio "GB" (actually GiB) vs StremThru/AIOStreams exact bytes:
     Hanuman Ansh: 7.66 GiB == 8,225,006,880 B (0.001% diff, 6.8% if SI-only!). */
  Stream hanT = mk("Torrentio TB", "[TB+] Torrentio\n1080p",
                   "Hanuman.Ansh\n\xf0\x9f\x92\xbe 7.66 GB",
                   "Hanuman.mkv", "https://a.example/han", 0, "", 0);
  Stream hanSt = mk("StremThru Torz", "\xe2\x9a\xa1\xef\xb8\x8f [TB]\nTorz\n1080p",
                    "\xf0\x9f\x93\xa6 7.7 GB", "Hanuman.mkv",
                    "https://b.example/han", 8225006880.0, "814bdad7", 0);
  assert(stream_match_same_file(&hanT, &hanSt));
  assert(stream_match_size_ok(&hanT, 8225006880LL));
  /* Speed: 4.81 GiB == 5,160,027,069 B (0.09% diff). */
  Stream spdT = mk("Torrentio TB", "[TB+] Torrentio\n1080p HDR",
                   "Speed\n\xf0\x9f\x92\xbe 4.81 GB",
                   "Speed.mkv", "https://a.example/spd", 0, "", 0);
  Stream spdSt = mk("StremThru Torz", "\xe2\x9a\xa1\xef\xb8\x8f [TB]\nTorz\n1080p",
                    "\xf0\x9f\x93\xa6 4.8 GB", "Speed.mkv",
                    "https://b.example/spd", 5160027069.0, "ed56dd32", 0);
  assert(stream_match_same_file(&spdT, &spdSt));
  assert(stream_match_size_ok(&spdT, 5160027069LL));
  /* Explicit binary GiB vs wrong SI bytes (>2% apart) stays rejected. */
  Stream gibOnly = mk("Torrentio TB", "[TB+] Torrentio", "7.66 GiB",
                      "Hanuman.mkv", "https://a.example/han2", 0, "", 0);
  assert(!stream_match_size_ok(&gibOnly, 7660000000LL));

  /* Startup fallback timeout rules (USB cache vs direct playback):
     - Never fires before armed (elapsed < 0, e.g. during DTS/DV7 defer) or once live.
     - USB cache mode: 3.0 s until cache ready; never after cacheReady.
     - Direct mode: 4.0 s while resolving redirect ("link_timeout"),
       12.0 s while waiting for AVPlay prepare ("prepare_timeout"),
       and NEVER while AVPlay has prepared (hasMedia=1) and is filling Samsung's native buffer,
       or during DTS/DV7 HLS conversion. */
  assert(stream_match_alt_timeout(0, 0, 1, 0, 0, 0, -1.0) == NULL);
  assert(stream_match_alt_timeout(1, 0, 0, 0, 0, 0, -1.0) == NULL);
  assert(stream_match_alt_timeout(0, 0, 1, 0, 1, 0, 30.0) == NULL);
  assert(stream_match_alt_timeout(1, 0, 0, 0, 1, 0, 30.0) == NULL);
  /* USB cache mode */
  assert(stream_match_alt_timeout(1, 0, 0, 0, 0, 0, 2.99) == NULL);
  assert(strcmp(stream_match_alt_timeout(1, 0, 0, 0, 0, 0, 3.0), "timeout") == 0);
  assert(stream_match_alt_timeout(1, 1, 0, 0, 0, 0, 15.0) == NULL);
  /* Direct mode: redirect hang */
  assert(stream_match_alt_timeout(0, 0, 1, 0, 0, 0, 3.99) == NULL);
  assert(strcmp(stream_match_alt_timeout(0, 0, 1, 0, 0, 0, 4.0), "link_timeout") == 0);
  /* Direct mode: redirect done, waiting for AVPlay prepare_async */
  assert(stream_match_alt_timeout(0, 0, 0, 0, 0, 0, 4.5) == NULL);
  assert(stream_match_alt_timeout(0, 0, 0, 0, 0, 0, 11.99) == NULL);
  assert(strcmp(stream_match_alt_timeout(0, 0, 0, 0, 0, 0, 12.0), "prepare_timeout") == 0);
  /* Direct mode: AVPlay prepared (hasMedia=1), filling Samsung's 15 s buffer -> MUST NOT time out! */
  assert(stream_match_alt_timeout(0, 0, 0, 1, 0, 0, 3.5) == NULL);
  assert(stream_match_alt_timeout(0, 0, 0, 1, 0, 0, 8.0) == NULL);
  assert(stream_match_alt_timeout(0, 0, 0, 1, 0, 0, 20.0) == NULL);
  /* Direct mode: HLS audio/DV7 conversion running -> converter manages its own startup timeout */
  assert(stream_match_alt_timeout(0, 0, 0, 0, 0, 1, 15.0) == NULL);

  puts("passed step 5 stream_match checks");
  return 0;
}
