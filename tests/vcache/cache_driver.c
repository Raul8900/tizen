/* Native integration driver. Keep the actual network/producer/loopback and
   disk code. Route every test hostname (including redirects) ONLY to the
   controlled fixture server. No user state or live provider credentials. */
#include <assert.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <signal.h>
#define SB_TPK 1
static int sbh_newer(void) { return 1; }
#define net_pipe_new test_pipe_new
#include "core/net.c"
#undef net_pipe_new
#include "core/vcache.h"
#include "core/profiles.h"
#include "core/store.h"
#include "sha256.h"

static const char *root;
static struct curl_slist *mapping;
static char account[64] = "accountA", profile[64] = "main", transport[120] = "https://config.test/config/SECRET", setting[12] = "1024";
static long long available = -1;
static long long partition = -1;
NetPipe *net_pipe_new(void) {
  NetPipe *p = test_pipe_new(); assert(p);
  assert(f_easy_setopt(p->c, CURLOPT_CONNECT_TO, mapping) == CURLE_OK);
  assert(f_easy_setopt(p->c, CURLOPT_PROXY, "") == CURLE_OK);
  return p;
}
const char *sb_user_id(void) { return account; }
const char *profiles_active(void) { return profile; }
const char *sb_stream_transport(const char *name) { (void)name; return transport; }
const char *store_root_get(const char *k, const char *def) { return strcmp(k, "videoCache") ? def : setting; }
const char *store_data_dir(void) { return root; }
long long store_free_bytes(void) {
  long long v = __atomic_load_n(&available, __ATOMIC_RELAXED);
  if (v >= 0) return v;
  long long cap = __atomic_load_n(&partition, __ATOMIC_RELAXED);
  if (cap >= 0) {
    char path[1200]; snprintf(path, sizeof path, "%s/video-cache-v1", root);
    DIR *d = opendir(path);
    if (!d) return cap;
    struct dirent *de;
    while ((de = readdir(d))) {
      struct stat st;
      if (de->d_name[0] != '.' && !fstatat(dirfd(d), de->d_name, &st, 0))
        cap -= (long long)st.st_blocks * 512;
    }
    closedir(d); return cap > 0 ? cap : 0;
  }
  struct statvfs st;
  return statvfs(root, &st) ? -1 : (long long)st.f_bavail * st.f_frsize;
}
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
      if (vcache_open(&st, "tt000", episode, resume, &u)) {
        assert(vcache_current(&u, &st, "tt000", episode));
        assert(!vcache_current(&u, &st, "tt001", episode));
        profile[0] ^= 1;
        assert(!vcache_current(&u, &st, "tt000", episode));
        profile[0] ^= 1;
        printf("%s %s\n", u.play, u.read);
      } else puts("bypass");
    } else if (!strcmp(line, "stats")) {
      VcacheStats v; int active = vcache_stats(&v);
      printf("%d %d %d %d %d %lld %lld %lld %lld %d\n", active, v.ready, v.restored, v.waiting, v.error,
             v.window.size, v.window.cached, v.window.ahead, v.window.capacity, v.window.count);
    } else if (!strcmp(line, "clear")) { vcache_clear(1); puts("ok"); }
    else if (!strcmp(line, "result")) printf("%d\n", vcache_clear_result());
    else if (!strcmp(line, "close")) { vcache_close(); puts("ok"); }
    else if (!strncmp(line, "limit ", 6)) {
      assert(sscanf(line+6, "%11s", setting) == 1); vcache_settings_changed(); puts("ok");
    } else if (!strncmp(line, "space ", 6)) {
      __atomic_store_n(&available, atoll(line+6), __ATOMIC_RELAXED); puts("ok");
    } else if (!strncmp(line, "partition ", 10)) {
      __atomic_store_n(&partition, atoll(line+10), __ATOMIC_RELAXED); puts("ok");
    } else if (!strncmp(line, "scope ", 6)) {
      assert(sscanf(line+6, "%63s %63s %119s", account, profile, transport) == 3); puts("ok");
    } else if (!strncmp(line, "bg ", 3)) { vcache_background(atoi(line+3)); puts("ok"); }
    else if (!strncmp(line, "mark ", 5)) {
      double pos; long long at;
      assert(sscanf(line+5, "%lf %lld", &pos, &at) == 2); vcache_position(pos, at); puts("ok");
    } else { fprintf(stderr, "bad test command\n"); return 2; }
  }
  vcache_shutdown();
  f_slist_free_all(mapping);
  puts("closed"); return 0;
}
