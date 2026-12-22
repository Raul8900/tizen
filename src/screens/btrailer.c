#include "screens/btrailer.h"
#include "core/away.h"
#include "screens/player.h"
#include "screens/saver.h"
#include "screens/board.h"
#include "core/app.h"
#include "screens/cwmenu.h"
#include <stdlib.h>
#include "core/store.h"
#include "core/bgtrailer.h"
#include "screens/homeedit.h"
#include "core/trailer.h"
#include "core/video.h"
#include "core/pace.h"
#include "ui/gfx.h"
#include "screens/livepeek.h"
#include <stdio.h>
#include <string.h>

/* own = the decoder holds the trailer (the player takes it over the moment it opens) */
static double castHold; /* until when a phone's play is awaited (no trailer meanwhile) */
void btr_cast_hold(double secs) { castHold = app_now() + secs; fprintf(stderr, "[btr] held for a phone's play (%.0f s)\n", secs); }
static struct { int own, under, live, backing, held, resumes, byKey, quiet, endFade, unloadLater; double holdAt, pauseAt; unsigned holdGen; double backAt, resumeAt, coverAt; Tween cover, zoom, melt, card; double reAt; int reN; int shownCard, swPh; double swAt; } B; /* shownCard / swPh / swAt: the place it shows in, and a move between the two under way */ /* reAt / reN: the poster's crop sent again a few times after it opens (a TV can drop one) */ /* held: we paused it ourselves */

/* Settings › Trailers on Home › Where: behind the page (the backdrop gives way to it) or in the poster the focus
   rests on (it grows into a 16:9 card once the trailer plays; the page stays as it is) */
__attribute__((weak)) void video_plane_again(void) {}
static int card_mode(void) { return (!home_rows_only() && !strcmp(store_get("trailerPlace", "bg"), "card")) || board_bg_hidden() || board_shelf_card(); } /* (a rows-only face: "In the poster" synced from the LG TV is kept, not applied) */ /* (Unfold has no backdrop to play behind: its trailer is always in its unit's picture, whatever Where says) */
/* the page frames the video 2.5% larger around (960, 400) inside 1920x799, cover-cropped: the picture zooms
   to exactly that framing as it fades off */
static void place(void) {
  if (card_mode()) { float x, y, w, h; if (!board_trailer_rect(&x, &y, &w, &h)) return; /* the card as it will be grown (it uncovers the picture as it grows), always filled: */
    int vw = video_width(), vh = video_height(); if (!vw || !vh) { video_set_window(x, y, w, h); return; }
    float va = (float)vw / vh, ca = w / h, bars = va > 1.70f && va < 1.82f ? 1.34f : 1.0f; /* (a 16:9 picture is most often a scope film letterboxed in it: the bars are cut too) */
    float sw = va > ca ? vh * ca : vw, sh = va > ca ? vh : vw / ca; sw /= bars; sh /= bars; /* (cover: the card's shape cut from the middle) */
    int sx = (int)((vw - sw) / 2), sy = (int)((vh - sh) / 2);
    int crop = video_set_crop(sx, sy, (int)sw, (int)sh, x, y, w, h);
    if (!crop) { float k = (float)vw / sw, ww = w * k, wh = h * k; video_set_window(x + w / 2 - ww / 2, y + h / 2 - wh / 2, ww, wh); } /* (no crop on this TV: the picture larger than the card, the card showing its middle) */
    fprintf(stderr, "[btr] place: in the poster %.0f,%.0f %.0fx%.0f, %s %d,%d %dx%d of %dx%d\n", x, y, w, h, crop ? "crop" : "window over it", sx, sy, (int)sw, (int)sh, vw, vh); return; }
  int vw = video_width(), vh = video_height(); if (!vw || !vh) { fprintf(stderr, "[btr] place: no picture size yet, window 0,0 1920x799\n"); video_set_window(0, 0, SB_W, 799); return; }
  /* a TV whose plane takes the whole screen only (webOS 3/4): the picture fills it and the box shows its top part */
  if (!video_partial_plane()) { fprintf(stderr, "[btr] place: %dx%d on the whole screen (this TV places the plane full-screen only)\n", vw, vh); video_set_window(0, 0, SB_W, SB_H); return; }
  float bx = -24, by = -10, bw = 1968, bh = 819, k = bw / vw > bh / vh ? bw / vw : bh / vh;
  float Vw = vw * k, Vh = vh * k, Vx = bx + (bw - Vw) / 2, Vy = by + (bh - Vh) / 2;
  float x0 = Vx > 0 ? Vx : 0, y0 = Vy > 0 ? Vy : 0, x1 = Vx + Vw < SB_W ? Vx + Vw : SB_W, y1 = Vy + Vh < by + bh ? Vy + Vh : by + bh;
  if (x1 <= x0 || y1 <= y0) return;
  int sx = (int)((x0 - Vx) / k), sy = (int)((y0 - Vy) / k), sw = (int)((x1 - x0) / k), sh = (int)((y1 - y0) / k);
  int crop = video_set_crop(sx, sy, sw, sh, x0, y0, x1 - x0, y1 - y0);
  fprintf(stderr, "[btr] place: %dx%d, %s %d,%d %dx%d -> %.0f,%.0f %.0fx%.0f\n", vw, vh, crop ? "crop" : "no crop on this TV: window", sx, sy, sw, sh, x0, y0, x1 - x0, y1 - y0);
  if (!crop) video_set_window(x0, y0, x1 - x0, y1 - y0);
}
static void h_load(const char *url, const char *mime, const char *titleId, void *ud) {
  (void)mime; (void)titleId; (void)ud; if (player_open()) return;
  fprintf(stderr, "[trailer] background %s\n", url);
  B.unloadLater = 0; video_load(url); B.own = 1; B.live = 0; B.backing = 0; B.held = 0; B.resumes = 0;
#ifdef SB_TPK
  if (!B.under) video_set_volume(0, 0); /* remember the mute before native start */
#endif
  B.quiet = 1; /* silent until it shows (set once the media is loaded) */
}
static void h_hide(int now, void *ud) {
  /* the sound fades out (0.45 s) as the picture gives way, and the video pauses once it is silent; at once only when asked */
  (void)ud; if (B.own && !player_open()) { if (now) { video_set_volume(0, 0); video_pause(); B.held = 1; } else { video_set_volume(0, 450); B.pauseAt = B.byKey ? 0 : app_now() + 0.47; } } /* a move: it plays on, silent, until the next title's picture covers it (a frozen frame read as a hang) */
  if (card_mode() || B.card.v > 0.001f) { tween_to(&B.card, 0, now ? 0.01f : 0.45f, EASE_CSS_EASE); if (B.under) { B.backing = 1; B.backAt = app_now() + (now ? 0 : 0.46); B.byKey = 0; B.coverAt = 0; B.holdGen = 0; }
    if (B.own && !player_open()) { if (now) { video_set_volume(0, 0); video_pause(); B.held = 1; B.pauseAt = 0; } else { video_set_volume(0, 250); B.pauseAt = app_now() + 0.47; } } return; } /* in the poster: the card glides back to the poster (0.45 s) as its sound fades; the picture runs on under it and stops once closed (nothing asked of the TV in the key's own frame) */ /* in the poster: silent and still at once, the card shrinks back to the poster */
  tween_to(&B.melt, 0, 0.9f, EASE_CSS_EASE);
  if (now || !B.under) { B.under = 0; B.backing = 0; B.coverAt = 0; B.holdGen = 0; B.byKey = 0; tween_set(&B.cover, 1); tween_to(&B.zoom, 1, 0.7f, EASE_STD); return; }
  /* over its last frame, at the same framing. Stopped by a key (a move to another title): its own backdrop never
     comes back; the frame holds until the next title's backdrop takes over, and the cover brings that one up (1.2 s at
     most, then whatever is there). Ended by itself: its own backdrop comes back at once */
  B.backing = 1;
  if (B.byKey) { B.holdGen = app_bg_gen(); B.coverAt = app_now() + 5.0; B.backAt = B.coverAt + 0.46; B.holdAt = app_now(); }
  else { B.holdGen = 0; B.coverAt = app_now(); B.backAt = B.coverAt + 0.46; }
  B.byKey = 0;
}
static void unload_now(void) { B.unloadLater = 0; if (B.own && !player_open()) video_unload(); B.own = 0; B.live = 0; }
/* the decoder goes only once the picture covers the video again: let go earlier, its plane went black under the page
   for a moment (the frame held for the next title, a key pressed meanwhile) before the backdrop came back */
static void h_unload(void *ud) { (void)ud; if (B.under && B.cover.v < 0.999f) { B.unloadLater = 1; return; } unload_now(); }
void btr_init(void) { static BgtHooks h = { h_load, h_hide, h_unload, NULL }; bgt_init(&h); tween_set(&B.cover, 1); tween_set(&B.zoom, 1); tween_set(&B.melt, 0); }
void btr_key(int arrow) { castHold = 0; /* (a key: the TV is being used, the hold is over) */ if (arrow && B.under && !B.backing) B.byKey = 1; bgt_key(); } /* only a move to another title holds the frame for the next backdrop */
void btr_volume_apply(void) { if (B.own && B.under && !B.backing && !player_open()) video_set_volume(atoi(store_get("bgTrailerVol", "70")), 150); } /* (the studio's Volume: heard at once) */
int btr_playing(void) { return B.under && !B.backing && !B.byKey; } /* (a key just pressed counts as leaving: the same frame the focus moves) */
unsigned btr_hold_gen(void) { return B.under && B.backing ? B.holdGen : 0; }
/* play pressed with a trailer on: it plays on under the player's art as that fades in, and is let go once covered */
static int handing; static double handAt;
void btr_handover(void) { handing = 1; handAt = app_now(); tween_to(&B.melt, 0, 0.3f, EASE_CSS_EASE); if (B.own) video_set_volume(0, 250); } /* Play pressed: its sound goes at once, as the loader comes (its picture stays until covered) */
int btr_handing(void) { return handing; }
void btr_release(void) { handing = 0; bgt_release_now(); B.under = 0; B.backing = 0; tween_set(&B.card, 0); tween_set(&B.cover, 1); tween_set(&B.zoom, 1); tween_set(&B.melt, 0); }
int btr_under(void) { return B.under; }
int btr_owns(void) { return B.own; }
float btr_cover(void) { return B.cover.v; }
float btr_zoom(void) { return B.zoom.v; }
float btr_melt(void) { return B.melt.v; }
int btr_card_closing(void) { return B.backing && B.card.v > 0.001f; } /* (the card on its way back to the poster) */
const char *btr_card_title(void) { return B.card.v > 0.001f ? bgt_title() : ""; }
float btr_card_any(void) { return B.card.v; }
float btr_card_k(const char *id) { if (B.card.v <= 0.001f || !id || strcmp(id, bgt_title())) return 0; return B.card.v; } /* the poster with that id grown into its trailer's card, 0..1 */
void btr_tick(float dt) {
  trailer_tick();
  if (player_open() && (B.own || bgt_state() != BGT_OFF)) { B.own = 0; btr_release(); } /* the player has the decoder now */
  if (player_open() || (castHold && app_now() >= castHold)) castHold = 0; /* (the phone's play came, or never did) */
  const Item *f = NULL;
  if (app_is_board(SCR) && !topNav.active && screens[SCR] && screens[SCR]->focused) f = screens[SCR]->focused();
  float stWait = 0; if (homeedit_on()) f = homeedit_trailer_item(&stWait); /* the Appearance studio: only its Trailers card's preview, on Home's focused title */
  BgtView v = { app_trailer_idle(), app_is_board(SCR), f, topNav.active || app_overlay != NULL || /* (a sheet or the long-press menu: it gives way, softly, and none starts under it) */ player_open() || !app_splash_done || saver_on() || lpk_busy() || castHold > 0 || !app_focused(), /* (#69: the TV's focus elsewhere, an overlay or another app: none plays under it) */ /* (a phone's play on its way: none starts, one playing gives way) */ /* (a channel previews in its own box) */
                board_spot_up(), pace_period() > 21.5, card_mode() ? 1.5f : 0 };
  if (homeedit_on()) { if (!f) v.blocked = 1; else { v.wait = stWait; bgt_now(); } } /* (the studio's preview: decided every frame, started without the usual rest) */
  if (card_mode()) { float x, y, w, h; if (!board_trailer_rect(&x, &y, &w, &h)) v.blocked = 1; } /* (in the poster: only a poster can grow; a wide or round card, the grid: none) */
  bgt_tick(&v);
  if (handing && (player_art_full() || !player_open() || app_now() - handAt > 1.5)) { handing = 0; bgt_release_now(); B.under = 0; B.backing = 0; tween_set(&B.cover, 1); tween_set(&B.zoom, 1); tween_set(&B.melt, 0); } /* covered: now it goes */
  if (B.own && !player_open()) {
    video_pump();
    VidState vs = video_state();
    if (B.quiet && video_has_media()) { B.quiet = 0; if (!B.under) video_set_volume(0, 0); } /* (as soon as the media exists: silent until it shows) */
    /* the backdrop gives way only once the trailer has been playing steadily for a moment (its plane placed early):
       the TV says "playing" a few frames before the picture is there, which showed as black between the two */
    static double steadyAt; double now = app_now();
    if (!B.live && video_live() && vs == VID_PLAYING) { if (!steadyAt) { steadyAt = now; place(); } } else if (!B.live) steadyAt = 0;
    int stu = homeedit_on(); /* (the studio's preview: shown sooner, opened quicker; a choice is being looked at, not a title read) */
    if (!B.live && steadyAt && now - steadyAt > (card_mode() ? (stu ? 0.6 : 1.0) : stu ? 0.25 : 0.5)) { B.live = 1; steadyAt = 0; place(); /* (in the poster: the crop taken by now, the TV ignores one sent too soon; the card opens on a filled picture) */
      if (bgt_state() == BGT_LOAD) { bgt_playing(); B.under = 1; B.backing = 0; fprintf(stderr, "[btr] showing %dx%d\n", video_width(), video_height());
        B.endFade = 0; B.pauseAt = 0; video_set_volume(atoi(store_get("bgTrailerVol", "70")), 1800); /* the sound comes up softly to the chosen level */
        B.shownCard = card_mode(); B.swPh = 0;
        if (card_mode()) { tween_to(&B.card, 1, 0.5f, EASE_CSS_EASE); B.reAt = now; B.reN = 0; } /* in the poster: the card grows now that the picture is there (never before its first frames) */
        else { float ct = stu ? 0.6f : 1.2f; tween_set(&B.cover, 1); tween_to(&B.cover, 0, ct, EASE_STD); tween_to(&B.zoom, 1.025f, ct, EASE_STD); tween_to(&B.melt, 1, stu ? 0.5f : 0.9f, EASE_CSS_EASE); } } }
    if ((vs == VID_ENDED || vs == VID_ERROR) && (bgt_state() == BGT_LOAD || bgt_state() == BGT_SHOW)) { if (vs == VID_ERROR) bgt_failed(); else bgt_ended(); } /* (failed before it shows: the next lower one) */
    /* paused by something other than us (the pipeline settling, a focus change of the TV's own): it plays on, a few
       times at most, a second apart, so a pipeline that insists is not fought every frame */
    if (vs == VID_PAUSED && !B.held && app_focused() && (bgt_state() == BGT_LOAD || bgt_state() == BGT_SHOW) && B.resumes < 3 && app_now() >= B.resumeAt) { /* (never against the TV while its focus is elsewhere) */
      B.resumes++; B.resumeAt = app_now() + 1.0; fprintf(stderr, "[btr] paused without us: play again (%d)\n", B.resumes); video_play(); }
  }
  /* Where changed while one plays (the studio's Behind Home / In the poster): it moves, never a cut. Into the poster: the
     picture closes back over it (0.3 s), then the card grows on the poster; back behind: the card shrinks into the poster,
     then the picture opens on it again */
  if (B.under && !B.backing && B.live && !player_open()) { int cm = card_mode(); double now = app_now();
    if (B.shownCard < 0) B.shownCard = cm;
    if (cm != B.shownCard && !B.swPh) { B.swPh = 1; B.swAt = now; fprintf(stderr, "[btr] where: %s, moving there\n", cm ? "in the poster" : "behind Home");
      if (cm) { tween_to(&B.cover, 1, 0.3f, EASE_CSS_EASE); tween_to(&B.melt, 0, 0.3f, EASE_CSS_EASE); tween_to(&B.zoom, 1, 0.3f, EASE_STD); } else tween_to(&B.card, 0, 0.3f, EASE_CSS_EASE); }
    if (B.swPh && now - B.swAt >= 0.32) { B.swPh = 0; B.shownCard = cm; place();
      if (cm) { tween_to(&B.card, 1, 0.45f, EASE_CSS_EASE); B.reAt = now; B.reN = 0; } else { tween_to(&B.cover, 0, 0.6f, EASE_STD); tween_to(&B.zoom, 1.025f, 0.6f, EASE_STD); tween_to(&B.melt, 1, 0.5f, EASE_CSS_EASE); } } }
  else if (!B.under) { B.shownCard = -1; B.swPh = 0; }
  if (card_mode() && B.under && !B.backing && B.reN < 3) { static const double RE[3] = { 1.0, 2.2, 4.5 }; if (app_now() - B.reAt >= RE[B.reN]) { B.reN++; place(); video_plane_again(); } } /* the crop again, a few times: never the bars of a dropped one */
  /* covered again: the video goes from under the picture, which eases back to its own framing */
  if (B.backing && app_now() >= B.backAt) { B.backing = 0; B.under = 0; tween_to(&B.zoom, 1, 0.6f, EASE_STD); }
  if (B.pauseAt && app_now() >= B.pauseAt) { B.pauseAt = 0; if (B.own && !player_open()) { video_pause(); B.held = 1; } } /* silent now: it stops */
  if (B.under && !B.backing && !B.endFade) { double d = video_duration(), p = video_time(); if (d > 3 && p > d - 1.6) { B.endFade = 1; video_set_volume(0, 1300); } } /* its last moments: the sound fades out before it ends */
  if (B.holdGen && B.coverAt && app_bg_gen() != B.holdGen) B.coverAt = app_now(); /* the next title's backdrop is in: up it comes */
  if (B.holdGen && B.coverAt && (topNav.active || !app_is_board(SCR))) B.coverAt = app_now(); /* up into the tabs (or off the page): no next title is coming, its own backdrop comes back now */
  if (B.holdGen && B.coverAt && app_bg_gen() == B.holdGen && !app_bg_pending() && app_now() - B.holdAt > 0.6 && app_idle() > 0.6) B.coverAt = app_now(); /* no other title's picture on its way (a move along the edge): its own comes back; else it waits for that one (5 s at most), never showing its own between */
  if (B.coverAt && app_now() >= B.coverAt) { B.coverAt = 0; if (B.backing) tween_to(&B.cover, 1, 0.45f, EASE_CSS_EASEOUT); B.backAt = app_now() + 0.46; }
  tween_tick(&B.cover, dt); tween_tick(&B.zoom, dt); tween_tick(&B.melt, dt); tween_tick(&B.card, dt);
  if (B.unloadLater && (!B.under || B.cover.v >= 0.999f)) unload_now(); /* covered now */
}
