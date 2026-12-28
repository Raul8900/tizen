/* Personal build: automatic update checks, update notices, and remote install rows
   are removed. Keeps update_current() (app version) and the top-bar capsule notice
   mechanism used by USB drive prompts (update_notice / plat_luna_pump). */
#include "core/update.h"
#include <math.h>
#include "ui/glass.h"
#include "core/app.h"
#include "core/store.h"
#include "core/keys.h"
#include "core/hit.h"
#include "platform/plat.h"
#include "screens/settings.h"
#include "screens/player.h"
#include "ui/gfx.h"
#include "ui/text.h"
#include "cJSON.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static struct {
  char cur[24]; int read; unsigned serial;
  int pill, pf; double hideAt, openAt; Tween pa, slide, dot;
  SGlass glass; unsigned shown, glassFor; double shownAt, goAt; /* the capsule's frosted glass, baked once each time it comes out */
  int kind; struct { char lb[128], badge[48]; void (*ok)(void); int pend; } n; /* kind 1: the other notice's capsule */
} U;

/* "1.0.0" from appinfo.json beside the binary (the package), or pkg/ for the Mac preview */
static void read_current(void) {
  if (U.read) return; U.read = 1;
  const char *cands[2] = { "%s/../appinfo.json", "%s/../pkg/appinfo.json" };
  for (int i = 0; i < 2 && !U.cur[0]; i++) {
    char p[1200]; snprintf(p, sizeof p, cands[i], plat_asset_dir());
    FILE *f = fopen(p, "rb"); if (!f) continue; char b[4096]; size_t n = fread(b, 1, sizeof b - 1, f); b[n] = 0; fclose(f);
    cJSON *j = cJSON_Parse(b); cJSON *v = cJSON_GetObjectItemCaseSensitive(j, "version");
    if (cJSON_IsString(v) && v->valuestring) snprintf(U.cur, sizeof U.cur, "%s", v->valuestring);
    cJSON_Delete(j);
  }
  { char w[1200], sh[1200]; snprintf(w, sizeof w, "%s/relaunch.wait", plat_data_dir()); snprintf(sh, sizeof sh, "%s/relaunch.sh", plat_data_dir()); if (access(w, F_OK)) unlink(sh); } /* the script that opened the app again after an old update: done once it stops waiting */
  /* Personal build: forget any saved upstream update version so an old notice can never return. */
  if (*store_get("updVer", "")) store_remove("updVer");
}
const char *update_current(void) { read_current(); return U.cur; }
const char *update_avail(void) { return NULL; }
int update_note_count(void) { return 0; }
const char *update_note(int i) { (void)i; return ""; }
int update_state(void) { return UPD_IDLE; }
const char *update_msg(void) { return ""; }
unsigned update_serial(void) { return U.serial; }
void update_check(int manual) { (void)manual; read_current(); if (*store_get("updVer", "")) store_remove("updVer"); }
void update_install(void) {}

/* ---- the capsule notice (used by USB prompts) ---- */
int update_pill_focused(void) { return U.pf; }
float update_dot_hide(void) { return U.dot.v; }
static void pill_hide(void) {
  if (U.pf || !U.pill) return;
  U.pill = 0; U.hideAt = 0; tween_to(&U.pa, 0, 0.3f, EASE_IN_OUT); tween_to(&U.slide, 0, 0.45f, EASE_LINEAR); tween_to(&U.dot, 0, 0.2f, EASE_IN_OUT);
}
void update_open(void) {
  U.goAt = app_now(); U.openAt = app_now(); U.pf = 0; U.pill = 0; U.hideAt = 0; tween_to(&U.pa, 0, 0.3f, EASE_IN_OUT); tween_to(&U.slide, 0, 0.45f, EASE_LINEAR); tween_to(&U.dot, 0, 0.2f, EASE_IN_OUT);
  if (app_overlay) { app_overlay->key(K_BACK); app_overlay = NULL; }
  topNav.idx = NAV_SET; app_go(SCR_SET, NULL, 1); settings_open_about();
}
static void notice_ok(void);
int update_notice_key(void) { if (!U.pill || U.pa.v < 0.5f || U.kind != 1) return 0; notice_ok(); return 1; } /* the red key while a notice is out: straight to what it is about */
static void notice_ok(void) { void (*ok)(void) = U.n.ok; U.goAt = app_now(); U.pf = 0; pill_hide(); U.n.ok = NULL; if (ok) ok(); }
void update_notice(const char *label, const char *badge, void (*ok)(void)) {
  snprintf(U.n.lb, sizeof U.n.lb, "%s", label); snprintf(U.n.badge, sizeof U.n.badge, "%s", badge); U.n.ok = ok; U.n.pend = 1; /* shown by update_tick once the capsule is free */
}
void update_notice_cancel(void (*ok)(void)) {
  if (U.n.ok != ok) return; U.n.pend = 0; U.n.ok = NULL;
  if (U.kind == 1 && U.pill) { U.pf = 0; pill_hide(); }
}
int update_pill_key(int k, int onSettings) {
  if (U.pf) {
    if (k == K_OK && U.kind == 1) { notice_ok(); return 1; }
    U.pf = 0; U.hideAt = app_now() + 4;
    if (k == K_LEFT || k == K_UP) return 1; /* Left: back onto the Settings icon */
    return 0; /* Right and Down go on from the Settings icon */
  }
  if (k == K_RIGHT && U.pill && onSettings) { U.pf = 1; U.hideAt = 0; return 1; }
  return 0;
}
static void pill_click(int a, int b) { (void)a; (void)b; if (U.kind == 1) notice_ok(); }
static const char *pill_lb(void) { return U.kind == 1 ? U.n.lb : ""; }
/* the capsule: the words, then the remote's red key drawn as on the remote: the key that takes you there */
#define KEY_W 46.0f
#define KEY_H 26.0f
static float pill_w(void) { return 92 + text_width(pill_lb(), 23, 600, 0.1f) + 16 + KEY_W + 26; }
/* Search makes room when it sits beyond the Settings icon (the notice's side), with the notice's own motion */
float update_search_shift(float searchX, float setX) {
  if (U.kind != 1 || U.slide.v <= 0.001f) return 0;
  int beyond = app_rtl() ? searchX < setX : searchX > setX; if (!beyond) return 0;
  return (pill_w() - 76) * ease_apply(EASE_ROW, U.slide.v) * (app_rtl() ? -1 : 1);
}
void update_pill_draw(float setX) {
  float a = U.pa.v; if (a <= 0.001f || U.kind != 1) return;
  const char *lb = pill_lb(); int rtl = app_rtl(), f = U.pf;
  float W = pill_w(), h = 68, y = 16, /* (the bar's pills' height) */ dx = -36 * (1 - ease_apply(EASE_ROW, U.slide.v)) * (rtl ? -1 : 1);
  float x0 = (rtl ? setX + 76 - W : setX) + dx;
  if (U.pill && a > 0.5f) hit_act(rtl ? x0 : setX + 76, y, W - 76, h, pill_click, 0, 0); /* beside the icon: the icon keeps its own clicks */
  /* frosted glass, like the sheets: the page behind baked once where the capsule settles, then a light tint over it */
  if (U.glassFor != U.shown) { U.glassFor = U.shown; float xf = rtl ? setX + 76 - W : setX; sglass_bake(&U.glass, xf, y, W, h); }
  gfx_opacity_push(a);
  gfx_shadow(x0, y + 14, W, h, 34, 34, BLACK_A(87));
  gfx_opacity_push(0.78f); sglass_draw(&U.glass, x0, y, W, h, 34); gfx_opacity_pop(); /* glass, the page a little seen through it */
  double now = app_now(); float go = U.goAt > 0 && now - U.goAt < 0.5 ? 1 - (float)((now - U.goAt) / 0.5) : 0; /* OK: it lights up as it takes you there */
  if (f) { gfx_rrect(x0, y, W, h, 34, acc_a(0.5f)); gfx_rrect_v(x0, y, W, h, 34, WHITE_A(51), WHITE_A(15)); }
  else gfx_rrect_v(x0, y, W, h, 34, WHITE_A(34), WHITE_A(6)); /* a sheen from above */
  if (go > 0) gfx_rrect(x0, y, W, h, 34, acc_a(0.75f * go));
  gfx_ring(x0, y, W, h, 34, 1.5f, go > 0 ? col_alpha(ACC2, 0.4f + 0.6f * go) : WHITE_A(44));
  float tx = rtl ? x0 + W - 92 : x0 + 92, kx = rtl ? x0 + 26 : x0 + W - 26 - KEY_W, ky = 50 - KEY_H / 2;
  text_draw(lb, tx, 50 - text_line_height(23) / 2.0f, 23, 600, f ? WHITE_A(255) : WHITE_A(230), 0.1f, 0, rtl ? ALIGN_RIGHT : ALIGN_LEFT);
  { float br = 0.5f + 0.5f * sinf((float)(now - U.shownAt) * 2.4f); /* the red key, as on the remote: a soft rounded block, two small dots; it glows gently */
    gfx_shadow(kx, ky + 2, KEY_W, KEY_H, 8, 8, BLACK_A(90)); gfx_rrect(kx, ky, KEY_W, KEY_H, 8, RGB(0xef, 0x3b, 0x3b)); gfx_rrect_v(kx, ky, KEY_W, KEY_H, 8, WHITE_A((int)(40 + 30 * br)), WHITE_A(0));
    gfx_circle(kx + KEY_W / 2 - 7, ky + KEY_H / 2, 2.6f, RGBA(90, 10, 10, 170)); gfx_circle(kx + KEY_W / 2 + 7, ky + KEY_H / 2, 2.6f, RGBA(90, 10, 10, 170)); }
  gfx_opacity_pop();
}

void update_tick(float dt) {
  read_current();
  tween_tick(&U.pa, dt); tween_tick(&U.slide, dt); tween_tick(&U.dot, dt); sglass_tick(&U.glass, dt);
  plat_luna_pump();
  if (U.pf && !topNav.active) { U.pf = 0; U.hideAt = app_now() + 4; } /* the highlight left the top bar */
  if (U.pill && U.hideAt && app_now() >= U.hideAt) pill_hide();
  if (U.n.pend && !U.pill && U.pa.v <= 0.001f && !player_open()) { /* the other notice, once the capsule is back in */
    U.n.pend = 0; U.kind = 1; U.pill = 1; U.shown++; U.shownAt = app_now(); U.goAt = 0; U.hideAt = app_now() + 10; tween_to(&U.pa, 1, 0.3f, EASE_IN_OUT); tween_to(&U.slide, 1, 0.55f, EASE_LINEAR); tween_to(&U.dot, 1, 0.2f, EASE_IN_OUT); }
}
