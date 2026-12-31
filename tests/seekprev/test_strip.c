/* Exercise the real cached-picture code and worker. No network, video, SDL or GL. */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#define SB_TIZEN 1
#define SB_TPK 1
#define SB_GL_H
typedef unsigned GLuint;
#ifdef _WIN32
#undef far
#undef near
#endif
static _Thread_local int drawing;
static _Atomic int pause_decode, entered, decoded;
/* Stop one real JPEG decode at a known point outside the context lock. */
static unsigned char *test_unpack(const unsigned char *b, int len, int *x, int *y, int *ch, int req) {
    assert(!drawing);
    decoded++;
    if (pause_decode) {
        entered = 1;
        while (pause_decode) usleep(1000);
    }
    return stbi_load_from_memory(b, len, x, y, ch, req);
}
#define stbi_load_from_memory test_unpack
#include "core/seekprev.c"
#undef stbi_load_from_memory

enum { W = 480, H = 270, COUNT = 41, STEP = 10, LAST = (COUNT-1)*STEP };
static int uploads, created, tag[128], fail_once;
static int shade(int k) { return 30 + 5 * k; }

void mkv_release(MkvSession *m) { abort(); }
void gfx_tex_update(unsigned tex, const unsigned char *p, int x, int y, int w, int h, int ch) {
    assert(drawing && tex > 0 && tex < 128);
    assert(p && !x && !y && w == W && h == H && ch == 3);
    tag[tex] = p[3 * W * (H / 2)];
    uploads++;
}
unsigned gfx_tex_create(const unsigned char *p, int w, int h, int ch, int linear) {
    if (fail_once) { fail_once = 0; return 0; }
    unsigned tex = ++created;
    gfx_tex_update(tex, p, 0, 0, w, h, ch);
    return tex;
}
void gfx_tex_free(unsigned tex) { assert(drawing); }

static void append_jpeg(void *opaque, void *data, int len) {
    Ent *e = opaque;
    e->jpg = realloc(e->jpg, (size_t)e->len + len);
    assert(e->jpg);
    memcpy(e->jpg + e->len, data, len);
    e->len += len;
}
/* Monotone tags let us detect a stale or overwritten texture independently
   of timestamps. The real worker also sees a letterboxed frame. */
static Ctx *fixture(void) {
    Ctx *c = cur = calloc(1, sizeof *c);
    assert(c);
    c->refs = c->hSet = c->partial = 1;
    c->slot = STEP; c->dur = LAST; c->nk = COUNT;
    c->W = W; c->H = H;
    c->e = calloc(COUNT, sizeof *c->e);
    c->kt = calloc(COUNT, sizeof *c->kt);
    unsigned char *rgb = calloc(W * H, 3);
    assert(c->e && c->kt && rgb);
    for (int i = 0; i < COUNT; i++) {
        c->kt[i] = i * STEP;
        memset(rgb + 16*W*3, shade(i), (H-32)*W*3);
        Ent *e = c->e + i;
        assert(stbi_write_jpg_to_func(append_jpeg, e, W, H, 3, rgb, 72));
        c->jpgBytes += e->len;
        e->st = 2;
    }
    free(rgb);
    c->got = c->saved = COUNT;
    assert(!pthread_mutex_init(&c->mu, NULL));
    assert(!pthread_cond_init(&c->cv, NULL));
    jpeg_start(c);
    assert(c->jpegWorker);
    return c;
}

/* No partial pairs, duplicate textures, mislabeled pictures or false center. */
static int poll_strip(int k, int focus) {
    SpPic row[SP_STRIP_SIZE] = {0};
    int ok = sp_get_strip(k * STEP, LAST, STEP, focus, row);
    assert(ok == !!row[2].tex);
    int count = 0;
    for (int i = 0; i < SP_STRIP_SIZE; i++) if (row[i].tex) {
        assert(ok && row[i].k == k + i - 2 && row[i].t == row[i].k * STEP);
        assert(row[i].tex < 128 && abs(tag[row[i].tex] - shade(row[i].k)) < 2);
        count++;
    }
    if (k >= 2 && k < COUNT-2) {
        assert(!!row[0].tex == !!row[4].tex && !!row[1].tex == !!row[3].tex);
        assert(!row[0].tex || row[1].tex);
    }
    return count;
}

static void expect_row(int k, int expected) {
    double end = mono() + 3;
    while (poll_strip(k, 1) != expected) {
        assert(mono() < end);
        usleep(1000);
    }
    assert(sp_shown_t() == k * STEP);
}

static void wait_idle(Ctx *c) {
    double end = mono() + 3;
    for (;;) {
        pthread_mutex_lock(&c->mu);
        int idle = !c->busyKey && !c->nWant;
        pthread_mutex_unlock(&c->mu);
        if (idle) return;
        assert(mono() < end);
        usleep(1000);
    }
}

static void hold_center(Ctx *c, int k) {
    wait_idle(c);
    entered = 0;
    pause_decode = 1;
    double end = mono() + 3;
    while (!entered) {
        assert(!poll_strip(k, 1));
        assert(mono() < end);
        usleep(1000);
    }
    pthread_mutex_lock(&c->mu);
    assert(c->busyKey == k+1);
    pthread_mutex_unlock(&c->mu);
}

static void sparse_rows(Ctx *c) {
    const int want[5] = {17, 19, 20, 22, 23};
    wait_idle(c);
    pthread_mutex_lock(&c->mu);
    reset_pixels(c);
    for (int k = 0; k < COUNT; k++) c->e[k].st = 0;
    for (int i = 0; i < 5; i++) c->e[want[i]].st = 2;
    pthread_mutex_unlock(&c->mu);
    /* In Player Studio this should work without taking over video focus. */
    double end = mono() + 3;
    for (;;) {
        SpPic row[5] = {0};
        sp_get_strip(200, LAST, STEP, 0, row);
        assert(!!row[1].tex == !!row[3].tex);
        assert(!!row[0].tex == !!row[4].tex);
        if (row[0].tex) {
            for (int i = 0; i < 5; i++) {
                assert(row[i].k == want[i]);
                assert(abs(tag[row[i].tex] - shade(want[i])) < 2);
            }
            break;
        }
        assert(mono() < end);
        usleep(1000);
    }
    wait_idle(c);
    pthread_mutex_lock(&c->mu);
    assert(!c->focusOn);
    c->e[23].st = 0;
    c->revision++;
    pthread_mutex_unlock(&c->mu);
    SpPic row[5] = {0};
    assert(sp_get_strip(200, LAST, STEP, 1, row));
    assert(!row[0].tex && row[1].tex && row[3].tex && !row[4].tex);
    /* No suitable center in reach means no orphaned side pictures. */
    memset(row, 0, sizeof row);
    assert(!sp_get_strip(260, LAST, STEP, 1, row));
    for (int i = 0; i < 5; i++) assert(!row[i].tex);
    pthread_mutex_lock(&c->mu);
    reset_pixels(c);
    for (int k = 0; k < COUNT; k++) c->e[k].st = 2;
    pthread_mutex_unlock(&c->mu);
}

int main(void) {
    drawing = 1;
    Ctx *c = fixture();
    hold_center(c, 20);
    /* Supersede the entire queue in both directions. */
    for (int i = 0; i < 500; i++) assert(!poll_strip(i % 2 ? 35 : 5, 1));
    pthread_mutex_lock(&c->mu);
    assert(c->nWant > 0 && c->nWant <= WANT_MAX && c->wantRgb[c->nWant-1] == 35);
    pthread_mutex_unlock(&c->mu);
    fail_once = 1;
    pause_decode = 0;
    expect_row(35, 5);
    wait_idle(c);
    assert(!fail_once && c->barN >= 3 && c->barT == 16 && c->barB == 16);

    /* Reads and release must never block on a busy worker. */
    int before = decoded, prior = uploads;
    pthread_mutex_lock(&c->mu);
    for (int i = 0; i < 1000; i++) assert(poll_strip(35, 1) == 5);
    assert(!sp_release_strip());
    assert(!poll_strip(5, 1));
    pthread_mutex_unlock(&c->mu);
    assert(sp_release_strip());
    assert(poll_strip(35, -1) == 5);
    assert(before == decoded && prior == uploads);
    sparse_rows(c);

    hold_center(c, 5);
    sp_trim();
    pause_decode = 0;
    wait_idle(c);
    pthread_mutex_lock(&c->mu);
    assert(ring_find(c, 5) < 0);
    pthread_mutex_unlock(&c->mu);
    sp_mem_level(2);
    before = decoded;
    for (int i = 0; i < 100; i++) assert(!poll_strip(5, 1));
    assert(before == decoded);
    sp_mem_level(0);
    expect_row(5, 5);
    for (int i = 0; i < COUNT; i++) {
        int left = i < 2 ? i : 2;
        int right = COUNT-1-i < 2 ? COUNT-1-i : 2;
        expect_row(i, left + 1 + right);
    }
    expect_row(0, 3);
    wait_idle(c);

    /* A bad cached JPEG is retired after a bounded retry. */
    sp_trim();
    pthread_mutex_lock(&c->mu);
    c->e[20].jpg[0] = 0;
    pthread_mutex_unlock(&c->mu);
    double end = mono() + 3;
    for (;;) {
        SpPic row[5] = {0};
        sp_get_strip(200, LAST, STEP, 1, row);
        pthread_mutex_lock(&c->mu);
        int retired = c->e[20].st == 3 && !c->e[20].jpg;
        pthread_mutex_unlock(&c->mu);
        if (retired) break;
        assert(mono() < end);
        usleep(1000);
    }
    sp_trim();
    hold_center(c, 12);
    pthread_mutex_lock(&c->mu);
    stop_workers(c);
    pthread_mutex_unlock(&c->mu);
    pause_decode = 0;
    end = mono() + 3;
    for (;;) {
        pthread_mutex_lock(&c->mu);
        int done = c->refs == 1;
        pthread_mutex_unlock(&c->mu);
        if (done) break;
        assert(mono() < end);
        usleep(1000);
    }
    cur = NULL;
    ctx_drop(c);

    /* may_fill() must hold background preview reads for 15 s after play/resume/seek on SB_TPK. */
    Ctx mf = {0};
    double now = 100.0;
    mf.lastTick = now;
    mf.partial = 0;
    mf.prep = 0;
    mf.ph = 4; /* warm */
    mf.ahead = 10.0;
    mf.prevAhead = 10.0;
    mf.seekAt = 80.0;
    mf.playSince = now - 1.5;
    assert(!may_fill(&mf, now));
    mf.playSince = now - 14.9;
    assert(!may_fill(&mf, now));
    mf.playSince = now - 15.1;
    assert(may_fill(&mf, now));
    mf.buffering = 1;
    assert(!may_fill(&mf, now));
    mf.paused = 1;
    assert(!may_fill(&mf, now)); /* buffering still blocks until clear */
    mf.buffering = 0;
    assert(may_fill(&mf, now)); /* paused always allowed when not buffering */

    puts("PASS real JPEG strip, reversals, upload retry, worker contention, sparse rows, pressure, trim, edges, invalid input, 15s fill guard and close");
    return 0;
}
