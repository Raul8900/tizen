/* Native integration driver. Keep the actual network/producer/loopback and
   disk code. Route every test hostname (including redirects) ONLY to the
   controlled fixture server. No user state or live provider credentials. */
#include <assert.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#define SB_TPK 1
static int sbh_newer(void) { return 1; }
#define net_pipe_new test_pipe_new
#include "core/net.c"
#undef net_pipe_new
#include "core/vcache.h"
#include "core/profiles.h"
#include "core/store.h"
#include "core/usb.h"
#include "sha256.h"

static const char *root;
static struct curl_slist *mapping;
static char account[64] = "accountA", profile[64] = "main", transport[120] = "https://config.test/config/SECRET", setting[12] = "1024";
static char clearGen[64] = "testgen1", usbMigrated[8] = "1";
static int usbPresent = 1;
static unsigned usbSer = 1;
static long long available = -1;
static long long partition = -1;
static int hold;
/* Emulate the MKV reader attached to a single cache session. The gate
   pauses one callback while a newer seek or a close runs concurrently. */
typedef struct { long long pos, bytes; } TapRead;
static struct { int refs, opened, closed, gate; TapRead read[3]; } tap;
static pthread_mutex_t tap_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tap_cv = PTHREAD_COND_INITIALIZER;
static void tap_ref(void *ud, int delta) {
  assert(ud == &tap);
  pthread_mutex_lock(&tap_lock);
  tap.refs += delta;
  assert(tap.refs >= 0 && (tap.refs || tap.opened == tap.closed));
  pthread_mutex_unlock(&tap_lock);
}
static void *tap_open(void *ud, long long pos) {
  pthread_mutex_lock(&tap_lock);
  assert(ud == &tap && tap.refs == 1 && tap.opened < 3);
  TapRead *r = &tap.read[tap.opened++];
  r->pos = pos;
  pthread_mutex_unlock(&tap_lock);
  return r;
}
static void tap_feed(void *st, const unsigned char *p, long n) {
  TapRead *r = st;
  pthread_mutex_lock(&tap_lock);
  assert(tap.refs == 1 && n > 0);
  /* Compare every byte against test_http.payload(pos, n, version=1). */
  for (long i = 0; i < n; i++)
    assert(p[i] == (((r->pos + r->bytes + i + 107) % 65521) * 13 + 1) % 251);
  r->bytes += n;
  if (tap.gate == 1) {
    tap.gate = 2;
    struct timespec deadline;
    assert(!clock_gettime(CLOCK_REALTIME, &deadline));
    deadline.tv_sec += 30;
    while (tap.gate == 2) assert(!pthread_cond_timedwait(&tap_cv, &tap_lock, &deadline));
  }
  pthread_mutex_unlock(&tap_lock);
}
static void tap_close(void *st) {
  pthread_mutex_lock(&tap_lock);
  assert(tap.refs == 1 && ((TapRead *)st)->bytes > 0);
  tap.closed++;
  pthread_mutex_unlock(&tap_lock);
}
static const HpTapOps tap_ops = {tap_open, tap_feed, tap_close, tap_ref};

/* The test binary links with --wrap=time. Simulate a long film without
   changing monotonic deadlines, network timeouts or the system clock. */
static int elapsed;
time_t __wrap_time(time_t *out) {
  struct timespec ts;
  assert(!clock_gettime(CLOCK_REALTIME, &ts));
  time_t value = ts.tv_sec + __atomic_load_n(&elapsed, __ATOMIC_RELAXED);
  if (out) *out = value;
  return value;
}
NetPipe *net_pipe_new(void) {
  NetPipe *p = test_pipe_new(); assert(p);
  assert(f_easy_setopt(p->c, CURLOPT_CONNECT_TO, mapping) == CURLE_OK);
  assert(f_easy_setopt(p->c, CURLOPT_PROXY, "") == CURLE_OK);
  return p;
}
const char *sb_user_id(void) { return account; }
const char *profiles_active(void) { return profile; }
const char *sb_stream_transport(const char *name) { (void)name; return transport; }
const char *store_root_get(const char *k, const char *def) {
  if (!strcmp(k, "videoCache")) return setting;
  if (!strcmp(k, "vcacheClearGen")) return clearGen;
  if (!strcmp(k, "vcacheUsbMigrated")) return usbMigrated;
  return def;
}
void store_root_set(const char *k, const char *v) {
  if (!strcmp(k, "vcacheClearGen") && v) snprintf(clearGen, sizeof clearGen, "%s", v);
  else if (!strcmp(k, "vcacheUsbMigrated") && v) snprintf(usbMigrated, sizeof usbMigrated, "%s", v);
}
void store_flush(void) {}
int usb_drive(UsbDrive *out) {
  if (!usbPresent || !root) return 0;
  if (out) {
    memset(out, 0, sizeof *out);
    snprintf(out->mnt, sizeof out->mnt, "%s", root);
    snprintf(out->fs, sizeof out->fs, "ext4");
    snprintf(out->id, sizeof out->id, "test-usb");
    out->freeMb = 4096; out->totalMb = 8192;
  }
  return 1;
}
unsigned usb_serial(void) { return usbSer; }
const char *store_data_dir(void) { return root; }
static long long dir_used_bytes(const char *sub) {
  char path[1200]; snprintf(path, sizeof path, "%s/%s", root, sub);
  DIR *d = opendir(path);
  if (!d) return 0;
  long long used = 0;
  struct dirent *de;
  while ((de = readdir(d))) {
    struct stat st;
    if (de->d_name[0] != '.' && !fstatat(dirfd(d), de->d_name, &st, 0))
      used += (long long)st.st_blocks * 512;
  }
  closedir(d);
  return used;
}
static long long free_for_sub(const char *sub) {
  if (__atomic_load_n(&hold, __ATOMIC_ACQUIRE)) {
    int expected = 1;
    __atomic_compare_exchange_n(&hold, &expected, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    while (__atomic_load_n(&hold, __ATOMIC_ACQUIRE)) usleep(1000);
  }
  long long v = __atomic_load_n(&available, __ATOMIC_RELAXED);
  if (v >= 0) return v;
  long long cap = __atomic_load_n(&partition, __ATOMIC_RELAXED);
  if (cap >= 0) {
    cap -= dir_used_bytes(sub);
    return cap > 0 ? cap : 0;
  }
  struct statvfs st;
  return statvfs(root, &st) ? -1 : (long long)st.f_bavail * st.f_frsize;
}
long long store_free_bytes(void) { return free_for_sub("resume-cache-v1"); }
long long vcs_usb_free_bytes(const char *dir) { (void)dir; return free_for_sub("video-cache-v1"); }
int main(int argc, char **argv) {
  assert(argc == 4);
  /* Include every possible byte value, particularly bytes >= 0x80 in
     the high word of the transform. Compare with an independent digest. */
  unsigned char bytes[256], digest[32]; char hex[65]; SHA256_CTX hash;
  for (int i = 0; i < 256; i++) bytes[i] = (unsigned char)i;
  sha256_init(&hash); sha256_update(&hash, bytes, sizeof bytes); sha256_final(&hash, digest);
  for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
  assert(!strcmp(hex, "40aff2e9d2d8922e47afd4648e6967497158785fbd1da870e7110266bf944880"));
  root = argv[1];
  assert(!strcmp(argv[2], "127.0.0.1") || !strcmp(argv[2], "10.0.2.2"));
  signal(SIGPIPE, SIG_IGN);
  assert(resolve() && f_global_init(CURL_GLOBAL_ALL) == 0);
  share_start();
  char rule[128]; snprintf(rule, sizeof rule, "::%s:%d", argv[2], atoi(argv[3]));
  mapping = f_slist_append(NULL, rule); assert(mapping);
  assert(vcache_limit(NULL) == 1024 && vcache_limit("1024") == 1024 && vcache_limit("x") == 1024);
  assert(!vcache_limit("0") && vcache_limit("512") == 512 && vcache_limit("2048") == 2048 && vcache_limit("4096") == 4096);
  vcache_init();
  setvbuf(stdout, NULL, _IOLBF, 0);
  puts("ready");
  VcacheUrls lastUrls = {0};
  char lastEpisode[128] = "", lastOpts[64] = "";
  char line[6000];
  while (fgets(line, sizeof line, stdin)) {
    line[strcspn(line, "\r\n")] = 0;
    if (!strcmp(line, "quit")) break;
    if (!strncmp(line, "open ", 5)) {
      Stream st = {0}; VcacheUrls u; char episode[128], opts[64]; double resume;
      assert(sscanf(line + 5, "%4095s %127s %lf %63s", st.url, episode, &resume, opts) == 4);
      strcpy(st.addon, "fixture"); strcpy(st.filename, "feature.mkv");
      if (strstr(opts, "hdr")) strcpy(st.hdrs, "User-Agent: Fixture\nReferer: test-ref\n");
      if (strstr(opts, "resp")) strcpy(st.rhdrs, "X-Test: 1\n");
      if (strstr(opts, "mp4")) strcpy(st.filename, "feature.mp4");
      if (strstr(opts, "p2p")) st.p2p = 1;
      const char *sz = strstr(opts, "size=");
      if (sz) st.size = strtod(sz + 5, NULL);
      if (vcache_open(&st, "tt000", episode, resume, &u)) {
        lastUrls = u; snprintf(lastEpisode, sizeof lastEpisode, "%s", episode);
        snprintf(lastOpts, sizeof lastOpts, "%s", opts);
        assert(vcache_current(&u, &st, "tt000", episode));
        assert(!vcache_current(&u, &st, "tt001", episode));
        profile[0] ^= 1;
        assert(!vcache_current(&u, &st, "tt000", episode));
        profile[0] ^= 1;
        printf("%s %s\n", u.play, u.read);
      } else puts("bypass");
    } else if (!strncmp(line, "bg_renew ", 9)) {
      vcache_set_bg_renew(atoi(line + 9)); puts("ok");
    } else if (!strncmp(line, "renew_supply ", 13)) {
      Stream st = {0}; char fn[256] = "";
      int got = sscanf(line + 13, "%4095s %255s", st.url, fn);
      assert(got >= 1);
      strcpy(st.addon, "fixture");
      strcpy(st.filename, got >= 2 ? fn : (strstr(lastOpts, "mp4") ? "feature.mp4" : "feature.mkv"));
      if (strstr(lastOpts, "hdr")) strcpy(st.hdrs, "User-Agent: Fixture\nReferer: test-ref\n");
      printf("%d\n", vcache_renew_supply(&lastUrls, &st, "tt000", lastEpisode));
    } else if (!strcmp(line, "renew_fail")) {
      vcache_renew_fail(); puts("ok");
    } else if (!strcmp(line, "renew_state")) {
      VcacheStats v; int active = vcache_stats(&v);
      printf("%d %d %u\n", active, v.renewing, v.renewGen);
    } else if (!strcmp(line, "attach")) {
      printf("%d\n", vcache_tap_set(&tap_ops, &tap));
    } else if (!strncmp(line, "gate ", 5)) {
      pthread_mutex_lock(&tap_lock);
      tap.gate = !!atoi(line+5);
      pthread_cond_broadcast(&tap_cv);
      pthread_mutex_unlock(&tap_lock);
      puts("ok");
    } else if (!strcmp(line, "tap")) {
      pthread_mutex_lock(&tap_lock);
      printf("%d %d %d %d", tap.refs, tap.opened, tap.closed, tap.gate);
      for (int i = 0; i < tap.opened; i++) printf(" %lld %lld", tap.read[i].pos, tap.read[i].bytes);
      puts("");
      pthread_mutex_unlock(&tap_lock);
    } else if (!strcmp(line, "stats")) {
      VcacheStats v; int active = vcache_stats(&v);
      printf("%d %d %d %d %d %lld %lld %lld %lld %d %lld %lld %d %d\n", active, v.ready, v.restored, v.waiting, v.error,
             v.window.size, v.window.cached, v.window.ahead, v.window.capacity, v.window.count,
             v.bookmarkMs, v.retainedAhead, v.rechecking, v.ramOnly);
    } else if (!strncmp(line, "advance ", 8)) {
      __atomic_add_fetch(&elapsed, atoi(line+8), __ATOMIC_RELAXED); puts("ok");
    } else if (!strcmp(line, "clear")) { vcache_clear(1); puts("ok"); }
    else if (!strcmp(line, "result")) printf("%d\n", vcache_clear_result());
    else if (!strcmp(line, "close")) { vcache_close(); puts("ok"); }
    else if (!strncmp(line, "limit ", 6)) {
      assert(sscanf(line+6, "%11s", setting) == 1); vcache_settings_changed(); puts("ok");
    } else if (!strncmp(line, "hold ", 5)) {
      __atomic_store_n(&hold, !!atoi(line+5), __ATOMIC_RELEASE); puts("ok");
    } else if (!strcmp(line, "held")) {
      printf("%d\n", __atomic_load_n(&hold, __ATOMIC_ACQUIRE) == 2);
    } else if (!strncmp(line, "space ", 6)) {
      __atomic_store_n(&available, atoll(line+6), __ATOMIC_RELAXED); puts("ok");
    } else if (!strncmp(line, "partition ", 10)) {
      __atomic_store_n(&partition, atoll(line+10), __ATOMIC_RELAXED); puts("ok");
    } else if (!strncmp(line, "scope ", 6)) {
      assert(sscanf(line+6, "%63s %63s %119s", account, profile, transport) == 3); puts("ok");
    } else if (!strncmp(line, "bg ", 3)) { vcache_background(atoi(line+3)); puts("ok"); }
    else if (!strncmp(line, "usb ", 4)) {
      usbPresent = !!atoi(line + 4); usbSer++; vcache_pump(); puts("ok");
    }
    else if (!strncmp(line, "mark ", 5)) {
      double pos; long long at; int exact = 1;
      int n = sscanf(line+5, "%lf %lld %d", &pos, &at, &exact);
      assert(n >= 2); vcache_position(pos, at, exact); puts("ok");
    } else if (!strncmp(line, "prefetch ", 9)) {
      long long at; double hold_s;
      assert(sscanf(line+9, "%lld %lf", &at, &hold_s) == 2);
      printf("%d\n", vcache_prefetch(at, hold_s));
    } else { fprintf(stderr, "bad test command\n"); return 2; }
  }
  __atomic_store_n(&hold, 0, __ATOMIC_RELEASE);
  vcache_shutdown();
  assert(!tap.refs && tap.opened == tap.closed);
  f_slist_free_all(mapping);
  puts("closed"); return 0;
}
