/* Video cache storage. Supports independent instances for the small internal TV
   resume store and the USB-only rolling cache, plus a default legacy store for
   existing tests. Each block is stored as a short dense file so FAT32/exFAT/ext4
   all work without sparse hole punching.
   WI-011: disk reads run outside the `io` mutex using per-slot reader pins and
   deferred unlinks so concurrent readers never stall behind slow flash/USB I/O. */
#include "core/vcstore.h"
#include "core/store.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define MIB 1048576LL
#define MAX_BLOCKS 2048
#define MAX_FILES 32
#define SPACE_FLOOR (192 * MIB)
#define BLOCK_CHARGE (VCS_BLOCK + 16384LL)
#define INDEX_RESERVE (2 * MIB)
#define KEEP_SECONDS (30LL * 86400)
#define MAGIC 0x56434331u
#define SNAP_MAX_ADDED 64

typedef struct {
  int64_t start;
  uint32_t length, crc;
  uint16_t owner, startup;
  uint32_t reserved;
} Block;
typedef struct {
  uint32_t magic;
  uint32_t version;
  VcsFile file[MAX_FILES];
  Block block[MAX_BLOCKS];
  uint32_t crc;
} Index;

_Static_assert(sizeof(Index) * 2 < VCS_BLOCK, "reserve one slot for both indexes");

/* Always acquire writer before io. Only the writer can allocate slots,
   change owners, or replace the index. Readers take io only for slot lookup
   and pinning (reading[k]++), then perform file I/O with io unlocked. */
struct VcsStore {
  pthread_mutex_t writer;
  pthread_mutex_t io;
  pthread_cond_t ioCv;
  char dir[1152];
  int isUsb, noAutoCheckpoint;
  int ready, limit, count, capacity, owner, dirty, blocked, restricted, restrictedRev;
  long long charge, cursor, hint, hintEnd, restrictedUntil;
  unsigned serial;
  Index idx;
  int order[MAX_BLOCKS], n;
  unsigned char checked[MAX_BLOCKS];
  uint16_t reading[MAX_BLOCKS];
  unsigned char deadSlot[MAX_BLOCKS];
};

static VcsStore defaultStore = {
  .writer = PTHREAD_MUTEX_INITIALIZER,
  .io = PTHREAD_MUTEX_INITIALIZER,
  .ioCv = PTHREAD_COND_INITIALIZER
};

static pthread_mutex_t ioStatMu = PTHREAD_MUTEX_INITIALIZER;
static long long vcsInternalWritten;
static long long vcsUsbWritten;

long long vcs_internal_bytes_written(void) {
  pthread_mutex_lock(&ioStatMu);
  long long n = vcsInternalWritten;
  pthread_mutex_unlock(&ioStatMu);
  return n;
}
long long vcs_usb_bytes_written(void) {
  pthread_mutex_lock(&ioStatMu);
  long long n = vcsUsbWritten;
  pthread_mutex_unlock(&ioStatMu);
  return n;
}
long long vcs_bytes_written(void) {
  pthread_mutex_lock(&ioStatMu);
  long long n = vcsInternalWritten + vcsUsbWritten;
  pthread_mutex_unlock(&ioStatMu);
  return n;
}

VcsStore *vcs_new(int isUsb) {
  VcsStore *s = calloc(1, sizeof *s);
  if (!s) return NULL;
  pthread_mutex_init(&s->writer, NULL);
  pthread_mutex_init(&s->io, NULL);
  pthread_cond_init(&s->ioCv, NULL);
  s->isUsb = !!isUsb;
  return s;
}
void vcs_free(VcsStore *s) {
  if (!s || s == &defaultStore) return;
  pthread_mutex_destroy(&s->io);
  pthread_mutex_destroy(&s->writer);
  pthread_cond_destroy(&s->ioCv);
  free(s);
}
void vcs_s_set_no_auto_checkpoint(VcsStore *s, int on) {
  if (!s) return;
  pthread_mutex_lock(&s->writer);
  pthread_mutex_lock(&s->io);
  s->noAutoCheckpoint = !!on;
  pthread_mutex_unlock(&s->io);
  pthread_mutex_unlock(&s->writer);
}

static void lock_writer(VcsStore *s) {
  pthread_mutex_lock(&s->writer);
  pthread_mutex_lock(&s->io);
}
static void unlock_writer(VcsStore *s) {
  pthread_mutex_unlock(&s->io);
  pthread_mutex_unlock(&s->writer);
}
static double mono_sec(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}
static uint32_t checksum(const void *p, int n) { return (uint32_t)crc32(0, p, (uInt)n); }
static int same(const VcsHash *a, const VcsHash *b) { return !memcmp(a, b, sizeof *a); }
static int valid(const VcsStore *s, unsigned ser) { return ser && ser == s->serial && s->owner; }
static VcsFile *current(VcsStore *s) { return &s->idx.file[s->owner - 1]; }
static void make_path(const VcsStore *s, char *p, const char *name) { snprintf(p, 1200, "%s/%s", s->dir, name); }
static void block_path(const VcsStore *s, char *p, int k) { snprintf(p, 1200, "%s/b%04d", s->dir, k); }
static int remove_file(const char *p) { return unlink(p) == 0 || errno == ENOENT; }
static void sync_dir(const char *dir) {
#ifdef O_DIRECTORY
  int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#else
  int dfd = open(dir, O_RDONLY | O_CLOEXEC);
#endif
  if (dfd >= 0) {
    (void)fsync(dfd);
    close(dfd);
  }
}
static int read_all(int fd, void *out, int len) {
  unsigned char *p = out;
  while (len > 0) {
    ssize_t r = read(fd, p, (size_t)len);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return 0;
    p += r; len -= (int)r;
  }
  return 1;
}
static int write_file(const VcsStore *s, const char *p, const void *data, int len, int sync) {
  int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return 0;
  const unsigned char *b = data;
  long long done = 0;
  while (len > 0) {
    ssize_t w = write(fd, b, (size_t)len);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) break;
    b += w; len -= (int)w; done += w;
  }
  if (done > 0) {
    pthread_mutex_lock(&ioStatMu);
    if (s && s->isUsb) vcsUsbWritten += done;
    else vcsInternalWritten += done;
    pthread_mutex_unlock(&ioStatMu);
  }
  int ok = !len && (!sync || !fsync(fd));
  return close(fd) == 0 && ok;
}
/* Called under writer + io. Snapshots index into a copy and releases io across
   disk write/fsync/rename/dir-fsync so concurrent readers never stall (WI-011). */
static int checkpoint(VcsStore *s, int final) {
  if (!s->dirty) return 1;
  Index *snap = malloc(sizeof *snap);
  if (!snap) return 0;
  char tmp[1200], live[1200], dirCopy[sizeof s->dir];
  make_path(s, tmp, "index.new");
  make_path(s, live, "index");
  memcpy(dirCopy, s->dir, sizeof dirCopy);
  s->idx.magic = MAGIC; s->idx.version = 1;
  s->idx.crc = checksum(&s->idx, offsetof(Index, crc));
  *snap = s->idx;
  int dirtySnap = s->dirty;
  pthread_mutex_unlock(&s->io);
  int ok = write_file(s, tmp, snap, (int)sizeof *snap, final) && !rename(tmp, live);
  if (!ok) remove_file(tmp);
  else if (final) sync_dir(dirCopy);
  free(snap);
  pthread_mutex_lock(&s->io);
  if (ok && s->dirty == dirtySnap) s->dirty = 0;
  return ok;
}
static void restore(VcsStore *s) {
  char p[1200]; make_path(s, p, "index");
  int fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  int ok = fd >= 0 && read_all(fd, &s->idx, sizeof s->idx) && s->idx.magic == MAGIC &&
           s->idx.version == 1 && s->idx.crc == checksum(&s->idx, offsetof(Index, crc));
  if (fd >= 0) close(fd);
  if (!ok) { memset(&s->idx, 0, sizeof s->idx); return; }
  int64_t now = time(NULL);
  for (int i = 0; i < MAX_FILES; i++) {
    VcsFile *f = &s->idx.file[i];
    if (f->size <= 0 || f->size > (1LL << 54) || !f->kind || f->used > now ||
        f->used < now - KEEP_SECONDS || f->bookmark < 0 || f->bookmark >= f->size)
      memset(f, 0, sizeof *f);
  }
  for (int i = 0; i < MAX_BLOCKS; i++) {
    Block *b = &s->idx.block[i];
    if (!b->owner || b->owner > MAX_FILES || !b->length || b->length > VCS_BLOCK ||
        b->start < 0 || b->start > s->idx.file[b->owner - 1].size - b->length)
      memset(b, 0, sizeof *b);
  }
}
static int sweep(VcsStore *s, int clear) {
  DIR *dir = opendir(s->dir);
  if (!dir) return 0;
  unsigned char seen[MAX_BLOCKS] = {0};
  int ok = 1;
  for (;;) {
    errno = 0;
    struct dirent *de = readdir(dir);
    if (!de) { if (errno) ok = 0; break; }
    const char *nm = de->d_name; char p[1200];
    if (!strcmp(nm, "index.new") || (clear && !strcmp(nm, "index"))) {
      make_path(s, p, nm); if (!remove_file(p)) ok = 0; continue;
    }
    if (nm[0] != 'b' || strlen(nm) != 5 || strspn(nm + 1, "0123456789") != 4) continue;
    int i = atoi(nm + 1); block_path(s, p, i);
    struct stat st;
    if (!clear && i < MAX_BLOCKS && s->idx.block[i].owner &&
        !lstat(p, &st) && S_ISREG(st.st_mode) && st.st_size == s->idx.block[i].length) {
      seen[i] = 1;
      if (st.st_blocks * 512LL > s->charge) s->charge = st.st_blocks * 512LL;
    }
    else if (!remove_file(p)) ok = 0;
  }
  closedir(dir);
  s->count = 0;
  for (int i = 0; i < MAX_BLOCKS; i++) {
    if (seen[i]) s->count++;
    else memset(&s->idx.block[i], 0, sizeof(Block));
  }
  return ok;
}

static void wait_readers_idle(VcsStore *s) { /* under writer + io */
  for (;;) {
    int busy = 0;
    for (int i = 0; i < MAX_BLOCKS; i++)
      if (s->reading[i] || s->deadSlot[i]) { busy = 1; break; }
    if (!busy) return;
    pthread_cond_wait(&s->ioCv, &s->io);
  }
}

/* Sorted offsets for the one playing file. Looking up a read never scans
   the other profiles' data. */
static int lower(const VcsStore *s, long long at) {
  int lo = 0, hi = s->n;
  while (lo < hi) {
    int mid = (lo + hi) / 2;
    const Block *b = &s->idx.block[s->order[mid]];
    if (b->start + b->length <= at) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}
static void insert(VcsStore *s, int k) {
  int i = lower(s, s->idx.block[k].start);
  memmove(s->order + i + 1, s->order + i, (size_t)(s->n - i) * sizeof(int));
  s->order[i] = k; s->n++;
}
static void remove_from_order(VcsStore *s, int k, long long start) {
  int i = lower(s, start);
  if (i < s->n && s->order[i] == k) {
    s->n--;
    memmove(s->order + i, s->order + i + 1, (size_t)(s->n - i) * sizeof(int));
  }
}
/* Called under s->io (either with writer held or from vcs_s_read on corruption).
   If readers currently hold slot k pinned, defer unlink until the last reader exits.
   Otherwise mark deadSlot[k] while unlinking outside s->io so writers never reuse k
   prematurely and readers never stall behind unlink(). */
static int drop_slot(VcsStore *s, int k) {
  Block *b = &s->idx.block[k];
  if (!b->owner) return 1;
  int wasOwner = b->owner == s->owner;
  long long start = b->start;
  if (wasOwner) remove_from_order(s, k, start);
  memset(b, 0, sizeof *b);
  s->checked[k] = 0;
  s->count--;
  s->dirty++;
  s->deadSlot[k] = 1;
  if (s->reading[k] > 0) return 1; /* last reader will unlink and clear deadSlot[k] */
  char p[1200]; block_path(s, p, k);
  pthread_mutex_unlock(&s->io);
  int ok = remove_file(p);
  pthread_mutex_lock(&s->io);
  s->deadSlot[k] = 0;
  pthread_cond_broadcast(&s->ioCv);
  if (!ok) { s->blocked = 1; return 0; }
  return 1;
}
static int forget(VcsStore *s, int owner) {
  for (int i = 0; i < MAX_BLOCKS; i++)
    if (s->idx.block[i].owner == owner && !drop_slot(s, i)) return 0;
  memset(&s->idx.file[owner - 1], 0, sizeof(VcsFile)); s->dirty++;
  return 1;
}
/* Prefer evicting cold read-ahead over an unfinished title's opening,
   container index, preceding keyframe and first few seconds after resume.
   Never evicts a slot actively pinned by a concurrent reader (WI-011). */
static int victim(const VcsStore *s) {
  int chosen = -1, best = INT_MAX;
  int64_t oldest = INT64_MAX, farthest = -1;
  int64_t cap = (long long)s->capacity * VCS_BLOCK;
  int64_t ahead = cap / 4;
  if (ahead < 8 * MIB) ahead = 8 * MIB;
  if (ahead > 32 * MIB) ahead = 32 * MIB;
  /* 512 MiB ceiling minus index reserve and block overhead yields ~253 blocks (506 MiB),
     so use 480 MiB as the threshold to ensure a 512 MB store retains the full 24 MiB opening. */
  int64_t headKeep = cap >= 480 * MIB ? 24 * MIB : cap >= 240 * MIB ? 12 * MIB : 4 * MIB;
  for (int i = 0; i < MAX_BLOCKS; i++) {
    const Block *b = &s->idx.block[i];
    if (!b->owner || s->reading[i] || s->deadSlot[i]) continue;
    const VcsFile *f = &s->idx.file[b->owner - 1];
    int64_t d = b->start - f->bookmark;
    int startup = b->startup || b->start < headKeep || b->start + b->length > f->size - 2 * MIB;
    int rank;
    if (b->owner != s->owner) {
      rank = startup ? 3 : d >= -4 * MIB && d < 32 * MIB ? 2 : 0;
    } else {
      rank = startup ? 6 : d < -cap / 8 || d > cap * 4 / 5 ? 1 : 5;
      if (s->cursor >= 0 && b->start + b->length > s->cursor - VCS_BLOCK &&
          b->start < s->cursor + ahead) rank = 7;
      if (s->hint >= 0 && b->start + b->length > s->hint && b->start < s->hintEnd)
        rank = 7;
    }
    int64_t distance = d < 0 ? -d * 4 : d;
    if (rank < best || (rank == best && (f->used < oldest || (f->used == oldest && distance > farthest)))) {
      chosen = i; best = rank; oldest = f->used; farthest = distance;
    }
  }
  return chosen;
}
/* Snapshot eviction on the internal TV resume store: oldest OTHER titles first
   (never touching oldBm[] or current owner's startup/head/tail blocks before commit). */
static int victim_other_title(const VcsStore *s, const unsigned char *skipSlots) {
  int chosen = -1;
  int64_t oldest = INT64_MAX;
  int bestRank = INT_MAX;
  for (int i = 0; i < MAX_BLOCKS; i++) {
    const Block *b = &s->idx.block[i];
    if (!b->owner || b->owner == s->owner || s->reading[i] || s->deadSlot[i]) continue;
    if (skipSlots && skipSlots[i]) continue;
    const VcsFile *f = &s->idx.file[b->owner - 1];
    int rank = b->startup ? 1 : 0;
    /* Oldest title removed first; within the same title drop bookmark blocks before startup. */
    if (f->used < oldest || (f->used == oldest && rank < bestRank)) {
      chosen = i; oldest = f->used; bestRank = rank;
    }
  }
  return chosen;
}
/* Default USB free-space check: measures the USB mount itself via statvfs(dir).
   Weak so unit tests can mock a full partition without changing production behavior. */
__attribute__((weak)) long long vcs_usb_free_bytes(const char *dir) {
  struct statvfs v;
  return statvfs(dir, &v) ? -1 : (long long)((unsigned long long)v.f_bavail * v.f_frsize);
}
/* statvfs can wait behind flash/USB writeback. Hold writer to exclude new
   allocations, but allow reads of the existing files in the meantime. */
static long long space_available(VcsStore *s) {
  char dir[sizeof s->dir];
  int isUsb = s->isUsb;
  memcpy(dir, s->dir, sizeof dir);
  pthread_mutex_unlock(&s->io);
  long long avail = isUsb ? vcs_usb_free_bytes(dir) : store_free_bytes();
  pthread_mutex_lock(&s->io);
  return avail;
}
static long long space_floor(const VcsStore *s) {
  (void)s;
  return SPACE_FLOOR;
}
static int room(VcsStore *s, int extra) {
  long long avail = space_available(s);
  long long floor = space_floor(s);
  if (s->charge < BLOCK_CHARGE) s->charge = BLOCK_CHARGE;
  long long cap = ((long long)s->limit * MIB - INDEX_RESERVE) / s->charge;
  if (avail < 0) return 0;
  long long usable = s->count + (avail - floor - INDEX_RESERVE) / s->charge;
  if (usable < cap) cap = usable;
  s->capacity = cap < 0 ? 0 : cap > MAX_BLOCKS ? MAX_BLOCKS : (int)cap;
  while (s->count + extra > s->capacity) {
    int k = victim(s); if (k < 0 || !drop_slot(s, k)) return 0;
  }
  if (extra && avail < floor + INDEX_RESERVE + s->charge) {
    while ((avail = space_available(s)) < floor + INDEX_RESERVE + s->charge) {
      if (avail < 0 || s->count < 8) return 0;
      int k = victim(s); if (k < 0 || !drop_slot(s, k)) return 0;
    }
  }
  return !s->blocked;
}
static int read_gen_matches(const VcsStore *s, const char *gen) {
  char p[1200], cur[64] = "";
  make_path(s, p, "clear.gen");
  int fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return 0;
  ssize_t r = read(fd, cur, sizeof cur - 1);
  close(fd);
  if (r <= 0) return 0;
  cur[r] = 0;
  while (r > 0 && (cur[r - 1] == '\n' || cur[r - 1] == '\r')) cur[--r] = 0;
  return !strcmp(cur, gen);
}
static int write_gen_durable(const VcsStore *s, const char *gen) {
  char p[1200], tmp[1200];
  make_path(s, p, "clear.gen");
  make_path(s, tmp, "clear.gen.new");
  if (!write_file(s, tmp, gen, (int)strlen(gen), 1) || rename(tmp, p)) {
    remove_file(tmp);
    return 0;
  }
  sync_dir(s->dir);
  return 1;
}
void vcs_s_reset(VcsStore *s) {
  if (!s) return;
  lock_writer(s);
  if (!s->serial) {
    wait_readers_idle(s);
    s->ready = s->limit = s->count = s->capacity = s->owner = s->dirty = s->blocked = 0;
    s->restricted = s->restrictedRev = s->n = 0;
    s->charge = s->cursor = s->hint = s->hintEnd = s->restrictedUntil = 0;
    s->dir[0] = 0;
    memset(&s->idx, 0, sizeof s->idx);
    memset(s->checked, 0, sizeof s->checked);
    memset(s->deadSlot, 0, sizeof s->deadSlot);
  }
  unlock_writer(s);
}
int vcs_s_configure_gen(VcsStore *s, const char *dir, int limit, int purge, const char *gen) {
  if (!s) return 0;
  lock_writer(s);
  int ok = 0;
  if (s->serial || !dir || !*dir || strlen(dir) >= sizeof s->dir) goto done;
  wait_readers_idle(s);
  int reload = !s->ready || s->blocked || strcmp(dir, s->dir) != 0;
  int needGenWrite = 0;
  if (reload) {
    int isUsb = s->isUsb, noAuto = s->noAutoCheckpoint;
    s->ready = s->limit = s->count = s->capacity = s->owner = s->dirty = s->blocked = 0;
    s->restricted = s->restrictedRev = s->n = 0;
    s->charge = s->cursor = s->hint = s->hintEnd = s->restrictedUntil = 0;
    memset(&s->idx, 0, sizeof s->idx);
    memset(s->checked, 0, sizeof s->checked);
    memset(s->reading, 0, sizeof s->reading);
    memset(s->deadSlot, 0, sizeof s->deadSlot);
    strcpy(s->dir, dir);
    s->isUsb = isUsb;
    s->noAutoCheckpoint = noAuto;
    struct stat st;
    if (mkdir(s->dir, 0700) && errno != EEXIST) goto done;
    if (lstat(s->dir, &st) || !S_ISDIR(st.st_mode)) goto done;
  }
  /* Validate clear.gen BEFORE restore()/room()/checkpoint() so a stale drive
     filled with old blocks is wiped first and reclaims space immediately. */
  if (gen && *gen) {
    if (purge || !read_gen_matches(s, gen)) {
      purge = 1;
      needGenWrite = 1;
    }
  }
  if (reload) {
    if (!purge && limit) restore(s);
    if (!sweep(s, purge || !limit)) goto done;
    s->ready = 1;
  } else if (purge || !limit) {
    s->ready = sweep(s, 1); if (!s->ready) goto done;
  }
  if (purge || !limit) {
    memset(&s->idx, 0, sizeof s->idx);
    memset(s->checked, 0, sizeof s->checked);
    s->n = 0; s->count = 0; s->dirty = s->blocked = 0;
  }
  if (needGenWrite && !write_gen_durable(s, gen)) goto done;
  s->limit = limit;
  ok = !limit || (room(s, 0) && checkpoint(s, 1));
done:
  unlock_writer(s); return ok;
}
int vcs_s_configure(VcsStore *s, const char *dir, int limit, int purge) {
  return vcs_s_configure_gen(s, dir, limit, purge, NULL);
}
int vcs_s_check_gen(VcsStore *s, const char *gen) {
  if (!s || !gen || !*gen) return 0;
  lock_writer(s);
  int ok = 0;
  if (!s->ready || s->serial) goto done;
  wait_readers_idle(s);
  if (read_gen_matches(s, gen)) {
    ok = 1;
    goto done;
  }
  /* ANY mismatch (missing, lower, or higher, e.g. after reinstall) wipes before reuse. */
  if (!sweep(s, 1)) goto done;
  memset(&s->idx, 0, sizeof s->idx);
  s->n = 0; s->count = 0; s->dirty = 0; s->blocked = 0;
  memset(s->checked, 0, sizeof s->checked);
  if (!write_gen_durable(s, gen)) goto done;
  ok = !s->limit || (room(s, 0) && checkpoint(s, 1));
done:
  unlock_writer(s);
  return ok;
}
int vcs_s_lookup(VcsStore *s, const VcsHash *scope, const VcsHash *request, VcsFile *out) {
  if (!s) return -1;
  lock_writer(s);
  int match = 0; int64_t now = time(NULL);
  if (s->ready && !s->blocked && s->limit && room(s, 0) && s->capacity >= 8) {
    for (int i = 0; i < MAX_FILES; i++) {
      VcsFile *f = &s->idx.file[i];
      if (!f->kind || !same(scope, &f->scope) || f->used > now || f->used < now - KEEP_SECONDS) continue;
      int exact = same(request, &f->request);
      if (match && !exact && (match == 2 || out->used >= f->used)) continue;
      for (int j = 0; j < MAX_BLOCKS; j++) if (s->idx.block[j].owner == i + 1) {
        *out = *f; match = exact ? 2 : 1; break;
      }
    }
  } else match = -1;
  unlock_writer(s); return match;
}
int vcs_s_has_saved(VcsStore *s, const VcsHash *scope) {
  if (!s || !scope) return 0;
  if (pthread_mutex_trylock(&s->writer) != 0) return 1; /* busy: conservatively skip switch */
  if (pthread_mutex_trylock(&s->io) != 0) {
    pthread_mutex_unlock(&s->writer);
    return 1;
  }
  int found = 0;
  int64_t now = time(NULL);
  if (s->ready && !s->blocked && s->limit) {
    for (int i = 0; i < MAX_FILES && !found; i++) {
      const VcsFile *f = &s->idx.file[i];
      if (!f->kind || !same(scope, &f->scope) || f->used > now || f->used < now - KEEP_SECONDS) continue;
      for (int j = 0; j < MAX_BLOCKS; j++) {
        if (s->idx.block[j].owner == i + 1) { found = 1; break; }
      }
    }
  }
  unlock_writer(s);
  return found;
}
int vcs_s_block_avail(VcsStore *s, const VcsHash *scope, const VcsHash *request, long long offset, int maxLen) {
  if (!s || offset < 0 || maxLen <= 0) return 0;
  lock_writer(s);
  int avail = 0;
  if (s->ready && !s->blocked && s->limit) {
    int owner = 0;
    for (int i = 0; i < MAX_FILES; i++) {
      VcsFile *f = &s->idx.file[i];
      if (f->kind && same(scope, &f->scope) && same(request, &f->request)) { owner = i + 1; break; }
    }
    if (owner) {
      for (int j = 0; j < MAX_BLOCKS; j++) {
        Block *b = &s->idx.block[j];
        if (b->owner == owner && b->start <= offset && b->start + b->length > offset) {
          long long rem = b->start + b->length - offset;
          avail = rem > maxLen ? maxLen : (int)rem;
          break;
        }
      }
    }
  }
  unlock_writer(s);
  return avail;
}
int vcs_s_begin(VcsStore *s, unsigned serial, const VcsFile *file, int reuse) {
  if (!s) return 0;
  lock_writer(s);
  int ok = 0, k = -1, cold = 0;
  if (s->serial || !serial || !s->ready || !s->limit || s->blocked || file->size <= 0) goto done;
  for (int i = 0; i < MAX_FILES; i++) {
    VcsFile *f = &s->idx.file[i];
    if (f->used < s->idx.file[cold].used) cold = i;
    if (!f->size || !same(&f->scope, &file->scope)) continue;
    if (same(&f->request, &file->request) ||
        (reuse && f->size == file->size && f->kind == file->kind &&
         same(&f->validator, &file->validator) && same(&f->prefix, &file->prefix))) {
      k = i;
      if (same(&f->request, &file->request)) break;
    }
  }
  if (k < 0) { k = cold; reuse = 0; }
  VcsFile *f = &s->idx.file[k];
  if (!reuse || f->size != file->size || f->kind != file->kind ||
      !same(&f->validator, &file->validator) || !same(&f->prefix, &file->prefix)) {
    if (!forget(s, k + 1)) goto done;
  }
  s->owner = k + 1; s->serial = serial; *f = *file; f->used = time(NULL);
  s->n = 0; s->cursor = -1; s->hint = -1; s->hintEnd = 0;
  s->restricted = s->restrictedRev = 0; s->restrictedUntil = 0; s->dirty++;
  memset(s->checked, 0, sizeof s->checked);
  for (int i = 0; i < MAX_BLOCKS; i++) if (s->idx.block[i].owner == s->owner) insert(s, i);
  ok = 1;
done:
  unlock_writer(s); return ok;
}
int vcs_s_get_file(VcsStore *s, unsigned serial, VcsFile *out) {
  if (!s || !out) return 0;
  pthread_mutex_lock(&s->io);
  int ok = valid(s, serial) && !s->blocked;
  if (ok) *out = *current(s);
  pthread_mutex_unlock(&s->io);
  return ok;
}
int vcs_s_recheck_file(VcsStore *s, unsigned serial, VcsFile *out) {
  if (!s) return 0;
  pthread_mutex_lock(&s->io);
  int ok = valid(s, serial) && !s->blocked && !s->restricted && !current(s)->revalidate;
  if (ok) *out = *current(s);
  pthread_mutex_unlock(&s->io); return ok;
}
int vcs_s_update_request(VcsStore *s, unsigned serial, const VcsHash *newReq) {
  if (!s || !newReq) return 0;
  lock_writer(s);
  int ok = 0;
  if (valid(s, serial) && !s->blocked) {
    VcsFile *cur = current(s);
    VcsHash sc = cur->scope;
    for (int i = 0; i < MAX_FILES; i++) {
      if (i == s->owner - 1) continue;
      VcsFile *f = &s->idx.file[i];
      if (f->size && same(&f->scope, &sc) && same(&f->request, newReq)) {
        if (!forget(s, i + 1)) goto done;
      }
    }
    cur->request = *newReq;
    cur->used = time(NULL);
    s->dirty++;
    ok = 1;
  }
done:
  unlock_writer(s);
  return ok;
}
int vcs_s_flush_index(VcsStore *s, unsigned serial) {
  if (!s) return 0;
  lock_writer(s);
  int ok = valid(s, serial) && !s->blocked && checkpoint(s, 1);
  if (valid(s, serial) && !ok) s->blocked = 1;
  unlock_writer(s);
  return ok;
}
void vcs_s_seal_validator(VcsStore *s, unsigned serial, int kind, const VcsHash *validator,
                          long long checked, long long until, int revalidate) {
  if (!s) return;
  pthread_mutex_lock(&s->io);
  if (valid(s, serial) && !s->blocked && !current(s)->kind && kind > 0 && validator) {
    VcsFile *f = current(s);
    f->kind = kind; f->validator = *validator; f->checked = checked;
    if (s->restrictedRev || f->revalidate || revalidate) {
      s->restricted = s->restrictedRev = 1;
      f->revalidate = 1; f->freshUntil = 0;
    } else {
      long long cap = until;
      if (s->restrictedUntil && (!cap || s->restrictedUntil < cap)) cap = s->restrictedUntil;
      f->freshUntil = cap; f->revalidate = 0;
    }
    s->dirty++;
  }
  pthread_mutex_unlock(&s->io);
}
void vcs_s_update_validator(VcsStore *s, unsigned serial, int kind, const VcsHash *validator,
                            long long checked, long long until, int revalidate) {
  if (!s) return;
  pthread_mutex_lock(&s->io);
  if (valid(s, serial) && !s->blocked && kind > 0 && validator) {
    VcsFile *f = current(s);
    f->kind = kind; f->validator = *validator; f->checked = checked;
    if (s->restrictedRev || revalidate) {
      s->restricted = s->restrictedRev = 1;
      f->revalidate = 1; f->freshUntil = 0;
    } else {
      long long cap = until;
      if (s->restrictedUntil && (!cap || s->restrictedUntil < cap)) cap = s->restrictedUntil;
      f->freshUntil = cap; f->revalidate = 0;
    }
    s->dirty++;
  }
  pthread_mutex_unlock(&s->io);
}
void vcs_s_freshness(VcsStore *s, unsigned serial, long long checked, long long until, int revalidate) {
  if (!s) return;
  pthread_mutex_lock(&s->io);
  if (valid(s, serial) && (!s->restricted || revalidate)) {
    VcsFile *f = current(s);
    if (revalidate) s->restricted = s->restrictedRev = 1;
    f->checked = checked; f->freshUntil = until; f->revalidate = revalidate; s->dirty++;
  }
  pthread_mutex_unlock(&s->io);
}
void vcs_s_restrict(VcsStore *s, unsigned serial, long long until, int revalidate) {
  if (!s) return;
  pthread_mutex_lock(&s->io);
  if (valid(s, serial)) {
    VcsFile *f = current(s);
    s->restricted = 1;
    if (revalidate) {
      s->restrictedRev = 1;
      if (!f->revalidate || f->freshUntil) { f->revalidate = 1; f->freshUntil = 0; s->dirty++; }
    }
    if (until) {
      if (!s->restrictedUntil || until < s->restrictedUntil) s->restrictedUntil = until;
      if (f->freshUntil > until) { f->freshUntil = until; s->dirty++; }
    }
  }
  pthread_mutex_unlock(&s->io);
}
void vcs_s_invalidate(VcsStore *s, const VcsHash *scope, const VcsHash *request, int discard) {
  if (!s) return;
  lock_writer(s);
  if (!s->serial && s->ready) {
    for (int i = 0; i < MAX_FILES; i++) {
      VcsFile *f = &s->idx.file[i];
      if (!f->kind || !same(scope, &f->scope) || !same(request, &f->request)) continue;
      f->freshUntil = 0; f->revalidate = 1; s->dirty++;
      if (discard) forget(s, i + 1);
    }
    if (!checkpoint(s, 1)) s->blocked = 1;
  }
  unlock_writer(s);
}
void vcs_s_focus(VcsStore *s, unsigned serial, long long cursor) {
  if (!s) return;
  pthread_mutex_lock(&s->io);
  if (valid(s, serial)) s->cursor = cursor;
  pthread_mutex_unlock(&s->io);
}
void vcs_s_hint(VcsStore *s, unsigned serial, long long hint, long long hintEnd) {
  if (!s) return;
  pthread_mutex_lock(&s->io);
  if (valid(s, serial)) { s->hint = hint; s->hintEnd = hint >= 0 && hintEnd > hint ? hintEnd : 0; }
  pthread_mutex_unlock(&s->io);
}
void vcs_s_mark(VcsStore *s, unsigned serial, long long offset, long long positionMs) {
  if (!s) return;
  pthread_mutex_lock(&s->io);
  if (valid(s, serial) && offset >= 0 && offset < current(s)->size) {
    current(s)->bookmark = offset; current(s)->positionMs = positionMs; current(s)->used = time(NULL);
  }
  pthread_mutex_unlock(&s->io);
}
int vcs_s_end(VcsStore *s, unsigned serial, int discard) {
  if (!s) return 1;
  lock_writer(s);
  int ok = 1;
  if (valid(s, serial)) {
    if (discard || !current(s)->kind) ok = forget(s, s->owner);
    s->owner = s->n = 0; s->serial = 0; s->hint = -1; s->hintEnd = 0; s->dirty++;
    if (!checkpoint(s, 1)) ok = 0;
  }
  unlock_writer(s); return ok;
}
int vcs_s_blocked(VcsStore *s) {
  if (!s) return 0;
  pthread_mutex_lock(&s->io);
  int b = s->blocked;
  pthread_mutex_unlock(&s->io);
  return b;
}
long long vcs_s_capacity_bytes(VcsStore *s) {
  if (!s) return 0;
  pthread_mutex_lock(&s->io);
  long long cap = (long long)s->capacity * VCS_BLOCK;
  pthread_mutex_unlock(&s->io);
  return cap;
}
int vcs_s_has_range(VcsStore *s, unsigned serial, long long offset, int n) {
  if (!s || offset < 0 || n <= 0) return 0;
  pthread_mutex_lock(&s->io);
  int covered = 0;
  if (valid(s, serial)) {
    long long pos = offset, end = offset + n;
    for (int i = lower(s, pos); i < s->n && pos < end; i++) {
      const Block *b = &s->idx.block[s->order[i]];
      if (b->start > pos) break;
      pos = b->start + b->length;
    }
    covered = pos >= end;
  }
  pthread_mutex_unlock(&s->io);
  return covered;
}
int vcs_s_put(VcsStore *s, unsigned serial, long long offset, const unsigned char *p, int n, int startup) {
  if (!s) return 0;
  lock_writer(s);
  int ok = 0;
  if (!valid(s, serial) || s->blocked || offset < 0 || n <= 0 || n > VCS_BLOCK ||
      offset > current(s)->size - n) goto done;
  while (n > 0) {
    int i = lower(s, offset), take = n;
    if (i < s->n) {
      Block *b = &s->idx.block[s->order[i]];
      if (b->start <= offset) {
        int skip = (int)(b->start + b->length - offset);
        if (skip >= n) break;
        offset += skip; p += skip; n -= skip; continue;
      }
      if (b->start - offset < n) take = (int)(b->start - offset);
    }
    if (!room(s, 1) || s->capacity < 8) goto done;
    int k = 0;
    while (k < MAX_BLOCKS && (s->idx.block[k].owner || s->reading[k] || s->deadSlot[k])) k++;
    if (k == MAX_BLOCKS) goto done;
    char name[1200]; block_path(s, name, k);
    /* Sync one-time startup blocks on the internal resume store so they are durable
       before any later atomic index commit; rolling USB writes stay async until checkpoint. */
    int syncWrite = s->noAutoCheckpoint && startup;
    pthread_mutex_unlock(&s->io);
    uint32_t crc = checksum(p, take);
    struct stat st;
    int saved = write_file(s, name, p, take, syncWrite) && !lstat(name, &st) && st.st_size == take;
    pthread_mutex_lock(&s->io);
    if (!saved || s->blocked) {
      if (!remove_file(name)) s->blocked = 1;
      goto done;
    }
    if (st.st_blocks * 512LL > s->charge) {
      s->charge = st.st_blocks * 512LL;
      if (!room(s, 1)) { if (!remove_file(name)) s->blocked = 1; goto done; }
    }
    s->idx.block[k] = (Block){offset, (uint32_t)take, crc, (uint16_t)s->owner, startup != 0, 0};
    s->checked[k] = 1; s->count++; insert(s, k); s->dirty++;
    p += take; offset += take; n -= take;
  }
  ok = s->noAutoCheckpoint || s->dirty < 32 || checkpoint(s, 0);
done:
  unlock_writer(s); return ok;
}
/* Atomic crash-safe bookmark snapshot replacement on the internal TV resume store:
   1. Write new blocks outward from bookmark into fresh slots with fsync(fd).
   2. Reuse identical blocks already on flash (matching offset, length, CRC32) with 0 writes.
   3. Atomically detach old bookmark slots, attach new slots, write+fsync index.new,
      rename index.new -> index, and fsync(dir).
   4. Only AFTER index commit, unlink the detached old bookmark block files.
   Interrupted at any point before rename(), the previous snapshot remains 100% intact. */
int vcs_s_commit_snapshot(VcsStore *s, unsigned serial, long long bookmark, long long positionMs,
                          VcsSnapFetch fetch, void *ud, int maxBlocks, double maxSeconds) {
  if (!s || !fetch || maxBlocks <= 0) return -1;
  if (maxBlocks > SNAP_MAX_ADDED) maxBlocks = SNAP_MAX_ADDED;
  unsigned char *buf = malloc(VCS_BLOCK);
  if (!buf) return -1;

  typedef struct { int slot; long long start; uint32_t len, crc; } Staged;
  Staged added[SNAP_MAX_ADDED];
  int nAdded = 0, nReused = 0, ret = -1;
  unsigned char oldBm[MAX_BLOCKS] = {0};
  unsigned char stagedSlot[MAX_BLOCKS] = {0};
  double t0 = mono_sec();

  lock_writer(s);
  if (!valid(s, serial) || s->blocked || !s->ready || !s->limit) goto done;
  VcsFile *f = current(s);
  if (!f->kind) goto done;
  if (bookmark < 0 || bookmark >= f->size) goto done;
  /* Identify previous non-startup bookmark blocks of current title. All permanent
     head/tail/cues blocks carry startup=1, so any !b->startup block is replaceable. */
  for (int i = 0; i < MAX_BLOCKS; i++) {
    Block *b = &s->idx.block[i];
    if (b->owner == s->owner && !b->startup) oldBm[i] = 1;
  }

  /* Update capacity estimate without touching oldBm or current owner's startup blocks. */
  long long avail = space_available(s);
  long long floor = space_floor(s);
  if (s->charge < BLOCK_CHARGE) s->charge = BLOCK_CHARGE;
  if (avail < 0) goto done;
  long long cap = ((long long)s->limit * MIB - INDEX_RESERVE) / s->charge;
  long long usable = s->count + (avail - floor - INDEX_RESERVE) / s->charge;
  if (usable < cap) cap = usable;
  s->capacity = cap < 0 ? 0 : cap > MAX_BLOCKS ? MAX_BLOCKS : (int)cap;

  for (int idx = 0; idx < maxBlocks; idx++) {
    if (maxSeconds > 0 && idx > 0 && mono_sec() - t0 >= maxSeconds) break;
    long long off = 0;
    pthread_mutex_unlock(&s->io);
    int len = fetch(ud, idx, &off, buf);
    pthread_mutex_lock(&s->io);
    if (len <= 0 || !valid(s, serial) || s->blocked) break;
    if (off < 0 || len > VCS_BLOCK || off > f->size - len) continue;

    /* Walk sub-slices of [off, off+len), skipping kept (!oldBm) blocks and reusing exact oldBm matches. */
    long long curOff = off;
    const unsigned char *curP = buf;
    int rem = len;
    while (rem > 0) {
      if (maxSeconds > 0 && (nAdded > 0 || nReused > 0) && mono_sec() - t0 >= maxSeconds) break;
      int take = rem;
      int skipIt = 0;
      for (int j = 0; j < s->n; j++) {
        int sk = s->order[j];
        Block *b = &s->idx.block[sk];
        if (b->start + b->length <= curOff) continue;
        if (b->start >= curOff + take) break;
        if (!oldBm[sk]) {
          /* Kept permanent block (head/tail/startup or already-kept reuse): skip overlap. */
          if (b->start <= curOff) {
            int adv = (int)(b->start + b->length - curOff);
            if (adv >= rem) { rem = 0; skipIt = 1; break; }
            curOff += adv; curP += adv; rem -= adv; skipIt = 1; break;
          }
          if (b->start - curOff < take) take = (int)(b->start - curOff);
        } else if (b->start == curOff && (int)b->length == take) {
          /* Exact match with existing bookmark block: check CRC to reuse with 0 flash writes! */
          pthread_mutex_unlock(&s->io);
          uint32_t crc = checksum(curP, take);
          pthread_mutex_lock(&s->io);
          if (s->idx.block[sk].owner == s->owner && oldBm[sk] && s->idx.block[sk].crc == crc) {
            oldBm[sk] = 0;
            nReused++;
            curOff += take; curP += take; rem -= take; skipIt = 1; break;
          }
        }
      }
      if (skipIt) continue;
      if (take <= 0 || nAdded >= SNAP_MAX_ADDED) break;

      /* Also avoid overlapping anything already staged in `added[]`. */
      int overlapStaged = 0;
      for (int a = 0; a < nAdded; a++) {
        if (curOff < added[a].start + added[a].len && curOff + take > added[a].start) {
          overlapStaged = 1; break;
        }
      }
      if (overlapStaged) { curOff += take; curP += take; rem -= take; continue; }

      /* Make room by evicting OLDEST OTHER TITLES ONLY (never touch oldBm or current startup). */
      while (s->count + nAdded + 1 > s->capacity) {
        int vk = victim_other_title(s, stagedSlot);
        if (vk < 0 || !drop_slot(s, vk)) break;
      }
      if (s->count + nAdded + 1 > s->capacity) { rem = 0; idx = maxBlocks; break; }
      avail = space_available(s);
      while (avail >= 0 && avail < floor + INDEX_RESERVE + s->charge) {
        int vk = victim_other_title(s, stagedSlot);
        if (vk < 0 || !drop_slot(s, vk)) break;
        avail = space_available(s);
      }
      if (avail < floor + INDEX_RESERVE + s->charge) { rem = 0; idx = maxBlocks; break; }

      int k = 0;
      while (k < MAX_BLOCKS && (s->idx.block[k].owner || s->reading[k] || s->deadSlot[k] || stagedSlot[k])) k++;
      if (k == MAX_BLOCKS) { rem = 0; idx = maxBlocks; break; }
      stagedSlot[k] = 1;

      char name[1200]; block_path(s, name, k);
      pthread_mutex_unlock(&s->io);
      uint32_t crc = checksum(curP, take);
      struct stat st;
      int saved = write_file(s, name, curP, take, 1) && !lstat(name, &st) && st.st_size == take;
      pthread_mutex_lock(&s->io);
      if (!saved || s->blocked) {
        remove_file(name);
        stagedSlot[k] = 0;
        rem = 0; idx = maxBlocks; break;
      }
      if (st.st_blocks * 512LL > s->charge) s->charge = st.st_blocks * 512LL;
      added[nAdded++] = (Staged){k, curOff, (uint32_t)take, crc};
      curOff += take; curP += take; rem -= take;
    }
  }

  /* If nothing succeeded at all, leave the previous snapshot completely intact on disk! */
  if (nAdded == 0 && nReused == 0) {
    ret = 0;
    goto done;
  }

  /* Save previous state for rollback if atomic index rename fails. */
  int oldSlots[MAX_BLOCKS], nOld = 0;
  for (int i = 0; i < MAX_BLOCKS; i++) {
    if (oldBm[i] && s->idx.block[i].owner == s->owner) oldSlots[nOld++] = i;
  }
  Block *savedOld = nOld ? malloc((size_t)nOld * sizeof *savedOld) : NULL;
  if (nOld && !savedOld) goto rollback_staged;

  /* Detach old bookmark slots from index in memory with deadSlot=2 ("awaiting
     atomic index commit": DO NOT allow concurrent exiting readers to unlink
     these files until checkpoint(s, 1) durably commits index!). */
  for (int j = 0; j < nOld; j++) {
    int k = oldSlots[j];
    savedOld[j] = s->idx.block[k];
    remove_from_order(s, k, s->idx.block[k].start);
    memset(&s->idx.block[k], 0, sizeof(Block));
    s->checked[k] = 0;
    s->deadSlot[k] = 2;
    s->count--;
  }
  /* Attach newly written fsync'd blocks. */
  for (int a = 0; a < nAdded; a++) {
    int k = added[a].slot;
    s->idx.block[k] = (Block){added[a].start, added[a].len, added[a].crc, (uint16_t)s->owner, 0, 0};
    s->checked[k] = 1;
    s->count++;
    insert(s, k);
  }
  int64_t prevBm = f->bookmark, prevMs = f->positionMs, prevUsed = f->used;
  f->bookmark = bookmark;
  f->positionMs = positionMs;
  f->used = time(NULL);
  s->dirty++;

  /* Atomic index commit: write index.new + fsync + rename + dir fsync. */
  if (!checkpoint(s, 1)) {
    /* Rollback in-memory index and clean up only the uncommitted new block files. */
    for (int a = 0; a < nAdded; a++) {
      int k = added[a].slot;
      remove_from_order(s, k, s->idx.block[k].start);
      memset(&s->idx.block[k], 0, sizeof(Block));
      s->checked[k] = 0;
      s->count--;
    }
    for (int j = 0; j < nOld; j++) {
      int k = oldSlots[j];
      s->idx.block[k] = savedOld[j];
      s->deadSlot[k] = 0;
      s->count++;
      insert(s, k);
    }
    f->bookmark = prevBm; f->positionMs = prevMs; f->used = prevUsed;
    free(savedOld);
    goto rollback_staged;
  }
  free(savedOld);

  /* Index is now durably committed on disk. Safe to promote deadSlot 2->1 and
     delete old bookmark files (or let pinned readers delete them on exit)! */
  for (int j = 0; j < nOld; j++) {
    int k = oldSlots[j];
    s->deadSlot[k] = 1;
    if (s->reading[k] == 0) {
      char p[1200]; block_path(s, p, k);
      pthread_mutex_unlock(&s->io);
      int rmOk = remove_file(p);
      pthread_mutex_lock(&s->io);
      s->deadSlot[k] = 0;
      if (!rmOk) s->blocked = 1;
    }
    /* If reading[k] > 0, deadSlot[k] stays 1 so last reader unlinks it automatically. */
  }
  pthread_cond_broadcast(&s->ioCv);
  ret = nAdded + nReused;
  goto done;

rollback_staged:
  for (int a = 0; a < nAdded; a++) {
    char p[1200]; block_path(s, p, added[a].slot);
    pthread_mutex_unlock(&s->io);
    remove_file(p);
    pthread_mutex_lock(&s->io);
  }
done:
  unlock_writer(s);
  free(buf);
  return ret;
}

static int verify_copy(int fd, const Block *b, int skip, unsigned char *out, int take) {
  unsigned char buf[65536];
  unsigned pos = 0, left = b->length;
  unsigned wantStart = (unsigned)skip, wantEnd = (unsigned)(skip + take);
  uint32_t crc = 0;
  while (left) {
    unsigned n = left > sizeof buf ? sizeof buf : left;
    if (!read_all(fd, buf, (int)n)) return 0;
    crc = (uint32_t)crc32(crc, buf, n);
    if (pos + n > wantStart && pos < wantEnd) {
      unsigned lo = pos > wantStart ? pos : wantStart;
      unsigned hi = pos + n < wantEnd ? pos + n : wantEnd;
      memcpy(out + (lo - wantStart), buf + (lo - pos), hi - lo);
    }
    pos += n; left -= n;
  }
  return crc == b->crc;
}
/* WI-011: release s->io across open/lseek/read/verify_copy/close.
   Slot `k` stays pinned via reading[k]++ until file I/O completes. */
int vcs_s_read(VcsStore *s, unsigned serial, long long offset, unsigned char *p, int n) {
  if (!s || n <= 0) return 0;
  pthread_mutex_lock(&s->io);
  int got = 0, k = -1, skip = 0, take = 0, checked = 0;
  Block snap = {0};
  char name[1200];
  if (valid(s, serial)) {
    int i = lower(s, offset);
    if (i < s->n) {
      int cand = s->order[i];
      Block *b = &s->idx.block[cand];
      if (b->start <= offset && !s->deadSlot[cand] && s->reading[cand] < UINT16_MAX) {
        k = cand;
        snap = *b;
        checked = s->checked[k];
        skip = (int)(offset - b->start);
        take = (int)b->length - skip;
        if (take > n) take = n;
        block_path(s, name, k);
        s->reading[k]++;
      }
    }
  }
  pthread_mutex_unlock(&s->io);
  if (k < 0) return 0;

  int ok = 0, missing = 0;
  int fd = open(name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd >= 0) {
    ok = checked
      ? (lseek(fd, skip, SEEK_SET) == skip && read_all(fd, p, take))
      : verify_copy(fd, &snap, skip, p, take);
    close(fd);
  } else if (errno == ENOENT) {
    missing = 1;
  }

  pthread_mutex_lock(&s->io);
  s->reading[k]--;
  int sameBlock = s->idx.block[k].owner == snap.owner && s->idx.block[k].start == snap.start &&
                  s->idx.block[k].length == snap.length && s->idx.block[k].crc == snap.crc;
  if (ok) {
    got = take;
    if (sameBlock) s->checked[k] = 1;
  } else if ((fd >= 0 || missing) && sameBlock && !s->deadSlot[k]) {
    drop_slot(s, k);
  }
  if (s->reading[k] == 0 && s->deadSlot[k] == 1) {
    pthread_mutex_unlock(&s->io);
    remove_file(name);
    pthread_mutex_lock(&s->io);
    s->deadSlot[k] = 0;
    pthread_cond_broadcast(&s->ioCv);
  } else if (s->reading[k] == 0) {
    pthread_cond_broadcast(&s->ioCv);
  }
  pthread_mutex_unlock(&s->io);
  return got;
}
long long vcs_s_gap(VcsStore *s, unsigned serial, long long offset, long long *end) {
  if (!s) { *end = offset; return offset; }
  pthread_mutex_lock(&s->io);
  long long gap = offset; *end = offset;
  if (valid(s, serial)) {
    *end = current(s)->size;
    for (int i = lower(s, offset); i < s->n; i++) {
      Block *b = &s->idx.block[s->order[i]];
      if (b->start > gap) { *end = b->start; break; }
      gap = b->start + b->length;
    }
  }
  pthread_mutex_unlock(&s->io); return gap;
}
void vcs_s_window(VcsStore *s, unsigned serial, long long offset, VcsWindow *out) {
  memset(out, 0, sizeof *out);
  if (!s) return;
  pthread_mutex_lock(&s->io);
  if (valid(s, serial)) {
    out->size = current(s)->size; out->capacity = (long long)s->capacity * VCS_BLOCK;
    for (int i = 0; i < s->n; i++) {
      Block *b = &s->idx.block[s->order[i]];
      long long hi = b->start + b->length; out->cached += b->length;
      if (b->start <= offset + out->ahead && hi > offset + out->ahead) out->ahead = hi - offset;
      int n = out->count;
      if (n && out->ranges[n - 1].end == b->start) out->ranges[n - 1].end = hi;
      else if (n < VCS_MAX_RANGES) {
        out->ranges[n].start = b->start; out->ranges[n].end = hi; out->count++;
      }
    }
  }
  pthread_mutex_unlock(&s->io);
}

/* Returns 2 if legacy directory existed and was removed, 1 if already absent, 0 on error. */
int vcs_remove_legacy_dir(const char *root) {
  if (!root || !*root || strlen(root) + 32 >= 1152) return 0;
  char dirPath[1152];
  snprintf(dirPath, sizeof dirPath, "%s/video-cache-v1", root);
  struct stat st;
  if (lstat(dirPath, &st)) return errno == ENOENT ? 1 : 0;
  if (!S_ISDIR(st.st_mode)) return 0;
  DIR *d = opendir(dirPath);
  if (!d) return errno == ENOENT ? 1 : 0;
  int ok = 1;
  for (;;) {
    errno = 0;
    struct dirent *de = readdir(d);
    if (!de) { if (errno) ok = 0; break; }
    const char *nm = de->d_name;
    if (!strcmp(nm, ".") || !strcmp(nm, "..")) continue;
    int owned = !strcmp(nm, "index") || !strcmp(nm, "index.new") ||
                !strcmp(nm, "clear.gen") || !strcmp(nm, "clear.gen.new") ||
                (nm[0] == 'b' && strlen(nm) == 5 && strspn(nm + 1, "0123456789") == 4);
    if (!owned) continue;
    char p[1200];
    snprintf(p, sizeof p, "%s/%s", dirPath, nm);
    if (!remove_file(p)) ok = 0;
  }
  closedir(d);
  if (rmdir(dirPath) && errno != ENOENT && errno != ENOTEMPTY) ok = 0;
  return ok ? 2 : 0;
}

/* ---- Legacy default-store wrappers (keeps existing tests/vcache working unchanged) ---- */
int vcs_configure(const char *root, int limit, int purge) {
  if (!root || !*root || strlen(root) + 24 >= sizeof defaultStore.dir) return 0;
  char directory[sizeof defaultStore.dir];
  snprintf(directory, sizeof directory, "%s/video-cache-v1", root);
  return vcs_s_configure(&defaultStore, directory, limit, purge);
}
int vcs_lookup(const VcsHash *scope, const VcsHash *request, VcsFile *out) {
  return vcs_s_lookup(&defaultStore, scope, request, out);
}
int vcs_block_avail(const VcsHash *scope, const VcsHash *request, long long offset, int maxLen) {
  return vcs_s_block_avail(&defaultStore, scope, request, offset, maxLen);
}
int vcs_begin(unsigned serial, const VcsFile *file, int reuse) {
  return vcs_s_begin(&defaultStore, serial, file, reuse);
}
int vcs_recheck_file(unsigned serial, VcsFile *out) {
  return vcs_s_recheck_file(&defaultStore, serial, out);
}
void vcs_seal_validator(unsigned serial, int kind, const VcsHash *validator, long long checked, long long until, int revalidate) {
  vcs_s_seal_validator(&defaultStore, serial, kind, validator, checked, until, revalidate);
}
void vcs_freshness(unsigned serial, long long checked, long long until, int revalidate) {
  vcs_s_freshness(&defaultStore, serial, checked, until, revalidate);
}
void vcs_restrict(unsigned serial, long long until, int revalidate) {
  vcs_s_restrict(&defaultStore, serial, until, revalidate);
}
void vcs_invalidate(const VcsHash *scope, const VcsHash *request, int discard) {
  vcs_s_invalidate(&defaultStore, scope, request, discard);
}
void vcs_focus(unsigned serial, long long cursor) { vcs_s_focus(&defaultStore, serial, cursor); }
void vcs_hint(unsigned serial, long long hint, long long hintEnd) { vcs_s_hint(&defaultStore, serial, hint, hintEnd); }
void vcs_mark(unsigned serial, long long offset, long long positionMs) { vcs_s_mark(&defaultStore, serial, offset, positionMs); }
int vcs_end(unsigned serial, int discard) { return vcs_s_end(&defaultStore, serial, discard); }
int vcs_put(unsigned serial, long long offset, const unsigned char *p, int n, int startup) {
  return vcs_s_put(&defaultStore, serial, offset, p, n, startup);
}
int vcs_read(unsigned serial, long long offset, unsigned char *p, int n) {
  return vcs_s_read(&defaultStore, serial, offset, p, n);
}
long long vcs_gap(unsigned serial, long long offset, long long *end) {
  return vcs_s_gap(&defaultStore, serial, offset, end);
}
void vcs_window(unsigned serial, long long offset, VcsWindow *out) {
  vcs_s_window(&defaultStore, serial, offset, out);
}
