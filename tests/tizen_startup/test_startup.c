/* Exercise the real Tizen queue and pump with a controllable native player.
   Assertions depend on observable call order, not how fast the host runs. */
#define _GNU_SOURCE
#define SB_TPK 1
#define SB_TIZEN 1
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#include "platform/tizen/host_bridge.h"
#include "platform/tizen/video_tizen.c"

Uint32 SDL_GetTicks(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (Uint32)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000);
}
static int modern = 1;
int sbh_newer(void) { return modern; }
void *sbh_native_window(void) { return &modern; }
void sbh_drawable(int *w, int *h) { *w = 1920; *h = 1080; }
int sbh_clip_open(void) { return 0; }
void sbh_trace(const char *stage, const char *detail) {}
void *tpk_dlopen(const char *path, int flags) { abort(); }
void *tpk_dlsym(void *handle, const char *name) { abort(); }
char *tpk_dlerror(void) { abort(); }
int hproxy_url(const char *url, const char *req, const char *resp, char *out, size_t cap) { abort(); }
int net_pipe_sync(const char *url, const char *hdrs, int head, NetHdrSink hs,
                  NetSink sink, void *ud, int stall) { abort(); }

enum Event {
    EV_NONE, EV_BUFTIME, EV_PREPARE, EV_LETTERBOX, EV_WINDOW, EV_VOLUME, EV_DURATION, EV_BOOKMARK, EV_SEEK, EV_START,
    EV_POSITION, EV_SIZE, EV_CODEC, EV_AUDIO, EV_LANGUAGE, EV_CROP, EV_DESTROY, EV_COUNT
};
typedef struct {
    cb0 ready;
    void *data;
    _Atomic int seq, first[EV_COUNT], count[EV_COUNT], block;
    int state, ms, failStart, noDuration, seekMs, pct, bufPre, bufRe;
} Fake;
static Fake players[48], *current;
static int synchronous, nextFailBuf;
static pthread_t ui;

/* Blocking a chosen operation gives deterministic control over very slow IPC. */
static void record(Fake *f, int event) {
    assert(!f->count[EV_DESTROY]);
    int rank = ++f->seq;
    if (!f->first[event]) f->first[event] = rank;
    f->count[event]++;
    while (f->block == event) usleep(1000);
}
static int create(void **handle) {
    static size_t next;
    assert(next < sizeof(players) / sizeof(*players));
    *handle = current = &players[next++];
    return 0;
}
static int set_uri(void *h, const char *uri) { (void)h; (void)uri; return 0; }
static int buf_time(void *h, int pre, int re) {
    Fake *f = h;
    assert(f->state == 0); /* must be called in IDLE before prepare_async */
    f->bufPre = pre;
    f->bufRe = re;
    record(h, EV_BUFTIME);
    return nextFailBuf ? -1 : 0;
}
static int display(void *h, int mode) {
    if (mode == DM_LETTER_BOX) record(h, EV_LETTERBOX);
    return 0;
}
static int window(void *h, int x, int y, int w, int height) {
    assert(x == 100 && y == 80 && w == 640 && height == 360);
    record(h, EV_WINDOW);
    return 0;
}
static int crop(void *h, double x, double y, double w, double height) {
    if (x == 0 && y == 0 && w == 1 && height == 1) return 0;
    assert(x == .25 && y == .25 && w == .5 && height == .5);
    record(h, EV_CROP);
    return 0;
}
static int volume(void *h, float left, float right) {
    assert(left == right);
    ((Fake *)h)->pct = (int)(left * 100 + .5f);
    record(h, EV_VOLUME);
    return 0;
}
static int prepare(void *h, cb0 done, void *data) {
    Fake *f = h;
    f->ready = done;
    f->data = data;
    f->state = PS_READY;
    record(h, EV_PREPARE);
    if (synchronous) done(data);
    return 0;
}
static int duration(void *h, int *d) {
    assert(!pthread_equal(ui, pthread_self()));
    record(h, EV_DURATION);
    *d = 300000; /* The value is untrustworthy when the call fails. */
    return ((Fake *)h)->noDuration ? -1 : 0;
}
static int size_of_video(void *h, int *w, int *height) {
    record(h, EV_SIZE);
    *w = 3840;
    *height = 2160;
    return 0;
}
static int codec(void *h, char **a, char **v) {
    record(h, EV_CODEC);
    *a = strdup("aac");
    *v = strdup("hevc");
    return 0;
}
static int audio(void *h, int type, int *count) {
    assert(type == ST_AUDIO);
    record(h, EV_AUDIO);
    *count = 2;
    return 0;
}
static int language(void *h, int type, int i, char **s) {
    assert(type == ST_AUDIO && (i == 0 || i == 1));
    record(h, EV_LANGUAGE);
    *s = strdup(i ? "hin" : "eng");
    return 0;
}
static double bookmark(void) {
    assert(pthread_equal(ui, pthread_self()) && video_duration() == 300);
    record(current, EV_BOOKMARK);
    return 123.4568;
}
static int seek(void *h, int ms, bool accurate, cb0 done, void *token) {
    Fake *f = h;
    f->ms = f->seekMs = ms;
    record(h, EV_SEEK);
    done(token);
    return 0;
}
static int start(void *h) {
    Fake *f = h;
    assert(!pthread_equal(ui, pthread_self()));
    record(h, EV_START);
    if (f->failStart) return -1;
    f->state = PS_PLAYING;
    return 0;
}
static int state(void *h, int *s) { *s = ((Fake *)h)->state; return 0; }
static int position(void *h, int *ms) {
    Fake *f = h;
    record(h, EV_POSITION);
    if (f->state == PS_PLAYING) f->ms += 32;
    *ms = f->ms;
    return 0;
}
static int stop(void *h) { ((Fake *)h)->state = PS_READY; return 0; }
static int destroy(void *h) { record(h, EV_DESTROY); return 0; }

/* Timeouts only detect deadlocks. No wall-clock speed thresholds. */
#define WAIT(test) do { \
    Uint32 begin = SDL_GetTicks(); \
    while (!(test)) { \
        if (SDL_GetTicks() - begin > 4000) { \
            fprintf(stderr, "timeout waiting for %s at line %d\n", #test, __LINE__); \
            abort(); \
        } \
        video_pump(); \
        usleep(1000); \
    } \
} while (0)
static Fake *open_fake(int managed) {
    Fake *last = current;
    if (managed) video_load_resume("http://127.0.0.1:1/vcp/test", bookmark);
    else video_load("http://127.0.0.1:1/s/test");
    WAIT(current != last && current->ready);
    return current;
}
static void complete(Fake *f) { f->ready(f->data); video_pump(); }
static void close_fake(Fake *f) {
    video_unload();
    WAIT(f->count[EV_DESTROY]);
    assert(video_state() == VID_IDLE);
}
static void before(Fake *f, int a, int b) {
    assert(f->first[a] && f->first[a] < f->first[b]);
}

static void fullscreen(void) {
    Fake *f = open_fake(0);
    f->block = EV_AUDIO;
    complete(f);
    VidTrack tracks[2];
    /* Even a request during startup must not starve the first position poll. */
    assert(video_audio_tracks(tracks, 2) == 0);
    assert(!video_take_audio_ready());
    WAIT(video_live());
    assert(video_duration() == 300 && video_state() == VID_PLAYING);
    f->block = EV_NONE;
    WAIT(video_take_audio_ready());
    assert(!video_take_audio_ready() && video_audio_tracks(tracks, 2) == 2);
    WAIT(video_width() == 3840);
    assert(video_height() == 2160 && !strcmp(tracks[1].lang, "hin"));
    assert(f->count[EV_LETTERBOX] == 1 && f->count[EV_START] == 1);
    before(f, EV_LETTERBOX, EV_PREPARE);
    before(f, EV_START, EV_DURATION);
    before(f, EV_START, EV_SIZE);
    before(f, EV_POSITION, EV_AUDIO);
    if (f->first[EV_CODEC]) before(f, EV_START, EV_CODEC);
    if (f->first[EV_VOLUME]) before(f, EV_START, EV_VOLUME);
    close_fake(f);
}
static void managed_resume(void) {
    Fake *f = open_fake(1);
    f->block = EV_DURATION;
    f->ready(f->data);
    /* Without even one UI tick the worker should already be reading duration.
       Resume decisions themselves must wait for the UI. */
    for (int i = 0; i < 3000 && !f->count[EV_DURATION]; i++) usleep(1000);
    assert(f->count[EV_DURATION] == 1 && !f->count[EV_BOOKMARK]);
    complete(f); /* A duplicate prepared callback cannot enqueue a second probe. */
    f->block = EV_NONE;
    WAIT(video_live() && video_resume_moving());
    WAIT(f->count[EV_AUDIO] && video_width() == 3840);
    before(f, EV_DURATION, EV_BOOKMARK);
    before(f, EV_BOOKMARK, EV_SEEK);
    before(f, EV_SEEK, EV_START);
    before(f, EV_START, EV_SIZE);
    before(f, EV_START, EV_AUDIO);
    assert(f->count[EV_DURATION] == 1 && f->count[EV_START] == 1);
    assert(f->seekMs == 123457 && f->count[EV_BOOKMARK] == 1 && f->count[EV_SEEK] == 1);
    close_fake(f);

    synchronous = 1;
    f = open_fake(1);
    synchronous = 0;
    WAIT(video_live());
    assert(f->count[EV_DURATION] == 1 && f->count[EV_BOOKMARK] == 1 && f->count[EV_START] == 1);
    before(f, EV_SEEK, EV_START);
    close_fake(f);
}
static void prestart_controls(void) {
    video_start_silent(1);
    Fake *f = open_fake(0);
    complete(f);
    WAIT(f->count[EV_START]);
    before(f, EV_VOLUME, EV_START);
    assert(f->pct == 0);
    close_fake(f);
    video_start_silent(0);

    f = open_fake(0);
    video_set_volume(0, 0); /* muted background trailer or live preview */
    complete(f);
    WAIT(f->count[EV_START]);
    before(f, EV_VOLUME, EV_START);
    assert(!f->pct);
    close_fake(f);

    f = open_fake(0);
    video_set_window(100, 80, 640, 360);
    video_set_volume(27, 0);
    complete(f);
    WAIT(f->count[EV_START]);
    before(f, EV_WINDOW, EV_START);
    before(f, EV_VOLUME, EV_START);
    assert(f->pct == 27);
    close_fake(f);
    video_set_window(0, 0, 1920, 1080);

    assert(video_set_crop(960, 540, 1920, 1080, 100, 80, 640, 360));
    f = open_fake(0);
    complete(f);
    WAIT(f->count[EV_START]);
    before(f, EV_SIZE, EV_CROP);
    before(f, EV_CROP, EV_START);
    close_fake(f);
    video_set_window(0, 0, 1920, 1080);

    f = open_fake(0);
    video_pause();
    complete(f);
    WAIT(video_state() == VID_PAUSED && video_has_media());
    assert(!f->count[EV_START] && !video_live());
    video_play();
    WAIT(video_live());
    assert(f->count[EV_START] == 1 && video_duration() == 300);
    close_fake(f);

    f = open_fake(1);
    video_seek(70.9987);
    video_pause();
    complete(f);
    WAIT(video_state() == VID_PAUSED && f->count[EV_SEEK]);
    assert(!f->count[EV_BOOKMARK] && !f->count[EV_START] && f->seekMs == 70999);
    video_play();
    WAIT(video_live());
    before(f, EV_SEEK, EV_START);
    close_fake(f);

    /* A deliberate restart supersedes a resume, even during a slow probe. */
    f = open_fake(1);
    f->block = EV_DURATION;
    complete(f);
    WAIT(f->count[EV_DURATION]);
    video_seek(0);
    f->block = EV_NONE;
    WAIT(video_live());
    assert(!f->count[EV_BOOKMARK] && !f->count[EV_SEEK] && f->count[EV_START] == 1);
    close_fake(f);
}
static void replace_while_reading(void) {
    Fake *old = open_fake(1);
    old->block = EV_DURATION;
    complete(old);
    WAIT(old->count[EV_DURATION]);
    video_load("http://127.0.0.1:1/s/replacement");
    old->block = EV_NONE;
    WAIT(current != old && current->ready);
    Fake *f = current;
    assert(old->count[EV_DESTROY] && !old->count[EV_START] && !old->count[EV_BOOKMARK]);
    complete(old);
    assert(!video_has_media() && !f->count[EV_START] && video_duration() == 0);
    complete(f);
    WAIT(video_live());
    assert(f->count[EV_START] == 1 && !f->count[EV_BOOKMARK] && !f->count[EV_SEEK]);
    close_fake(f);
}
static void fallbacks(void) {
    Fake *f = open_fake(1);
    f->noDuration = 1;
    complete(f);
    WAIT(video_live());
    assert(!video_duration() && !f->count[EV_BOOKMARK] && !f->count[EV_SEEK]);
    close_fake(f);

    f = open_fake(0);
    f->failStart = 1;
    complete(f);
    WAIT(video_state() == VID_ERROR);
    assert(!video_live() && video_error()[0] && f->count[EV_START] == 1);
    close_fake(f);

    modern = 0;
    f = open_fake(0);
    complete(f);
    WAIT(video_live());
    before(f, EV_LETTERBOX, EV_PREPARE);
    before(f, EV_VOLUME, EV_PREPARE);
    close_fake(f);

    /* Missing optional getters must not leave the next stream waiting for
       metadata, or expose duration and geometry from the previous handle. */
    modern = 1;
    P.get_duration = NULL;
    P.get_video_size = NULL;
    P.get_codec_info = NULL;
    P.get_track_count = NULL;
    f = open_fake(1);
    complete(f);
    WAIT(video_live());
    assert(!video_duration() && !video_width() && !video_height());
    assert(!f->count[EV_BOOKMARK] && !f->count[EV_SEEK]);
    close_fake(f);
}
static void buffering_time_tests(void) {
    modern = 1;
    P.set_streaming_buffering_time = buf_time;
    /* Progressive VOD served through local video cache (/vcp/, both ordinary and managed)
       sets (1000, 1000) in IDLE before prepare_async. */
    Fake *last = current;
    video_load("http://127.0.0.1:1/vcp/cold");
    WAIT(current != last && current->ready);
    Fake *f = current;
    complete(f);
    WAIT(video_live());
    assert(f->count[EV_BUFTIME] == 1 && f->bufPre == 1000 && f->bufRe == 1000);
    before(f, EV_BUFTIME, EV_PREPARE);
    close_fake(f);

    f = open_fake(1);
    complete(f);
    WAIT(video_live());
    assert(f->count[EV_BUFTIME] == 1 && f->bufPre == 1000 && f->bufRe == 1000);
    before(f, EV_BUFTIME, EV_PREPARE);
    close_fake(f);

    /* Uncached /s/ proxy and direct remote streams keep Samsung's platform defaults so
       high-bitrate remote dips never enter a 1-second rebuffer loop. */
    f = open_fake(0);
    complete(f);
    WAIT(video_live());
    assert(f->count[EV_BUFTIME] == 0);
    close_fake(f);

    last = current;
    start_player("https://cdn.example/film.mkv", 0);
    WAIT(current != last && current->ready);
    f = current; complete(f); WAIT(video_live());
    assert(f->count[EV_BUFTIME] == 0);
    close_fake(f);

    /* HLS (.m3u8), DASH (.mpd), Smooth Streaming (.ism/manifest), timed conversion, and live streams keep platform defaults. */
    video_load("http://127.0.0.1:9999/live/stream.M3U8");
    f = current; complete(f); WAIT(video_live());
    assert(f->count[EV_BUFTIME] == 0);
    close_fake(f);

    video_load("http://127.0.0.1:9999/dash/manifest.mpd");
    f = current; complete(f); WAIT(video_live());
    assert(f->count[EV_BUFTIME] == 0);
    close_fake(f);

    video_load("http://127.0.0.1:9999/smooth/vid.IsM/MaNiFeSt");
    f = current; complete(f); WAIT(video_live());
    assert(f->count[EV_BUFTIME] == 0);
    close_fake(f);

    video_load_timed("http://127.0.0.1:9999/h/conv", 300.0);
    f = current; complete(f); WAIT(video_live());
    assert(f->count[EV_BUFTIME] == 0);
    close_fake(f);

    /* Live arming before video_load (matching livepeek/live_reload), video_live_rejoin preserving live,
       and subsequent VOD video_load WITHOUT intervening video_unload (lpk_release handoff) clearing live. */
    video_set_next_live(1);
    video_load("http://127.0.0.1:9999/channel/stream");
    f = current; complete(f); WAIT(video_live());
    assert(f->count[EV_BUFTIME] == 0);
    video_live_rejoin();
    WAIT(current != f);
    Fake *fRejoin = current;
    complete(fRejoin); WAIT(video_live());
    assert(fRejoin->count[EV_BUFTIME] == 0);
    /* Direct VOD load without video_unload() must clear isLiveSrc and restore short buffering! */
    video_load("http://127.0.0.1:9999/vcp/after-live/video.mkv");
    WAIT(current != fRejoin);
    Fake *fVod = current;
    complete(fVod); WAIT(video_live());
    assert(fVod->count[EV_BUFTIME] == 1 && fVod->bufPre == 1000 && fVod->bufRe == 1000);
    /* Deferred switch (deferOn) while previous handle is busy destroying: live flag must hold until deferred start runs. */
    fVod->block = EV_DESTROY;
    video_set_next_live(1);
    video_load("http://127.0.0.1:9999/channel/deferred");
    WAIT(fVod->count[EV_DESTROY]);
    fVod->block = EV_NONE;
    WAIT(current != fVod);
    Fake *fDef = current;
    complete(fDef); WAIT(video_live());
    assert(fDef->count[EV_BUFTIME] == 0);
    close_fake(fDef);

    /* Non-zero refusal from the TV must not break playback. */
    nextFailBuf = 1;
    video_load("http://127.0.0.1:9999/vcp/refuse/video.mkv");
    nextFailBuf = 0;
    f = current; complete(f); WAIT(video_live());
    assert(f->count[EV_BUFTIME] == 1);
    close_fake(f);

    /* Missing symbol (NULL on older Tizen TVs) must remain a safe no-op. */
    P.set_streaming_buffering_time = NULL;
    f = open_fake(0);
    complete(f); WAIT(video_live());
    assert(f->count[EV_BUFTIME] == 0);
    close_fake(f);
}
int main(void) {
    ui = pthread_self();
    lib = &modern;
    P.create = create;
    P.set_uri = set_uri;
    P.set_display_mode = display;
    P.set_display_roi_area = window;
    P.set_video_roi = crop;
    P.set_volume = volume;
    P.prepare_async = prepare;
    P.get_duration = duration;
    P.get_video_size = size_of_video;
    P.get_codec_info = codec;
    P.get_track_count = audio;
    P.get_track_language_code = language;
    P.set_play_position = seek;
    P.get_play_position = position;
    P.get_state = state;
    P.start = start;
    P.stop = stop;
    P.destroy = destroy;
    fullscreen();
    managed_resume();
    prestart_controls();
    replace_while_reading();
    buffering_time_tests();
    fallbacks();
    puts("PASS native startup, delayed tracks, cached resume, controls, replacement and errors");
    return 0;
}
