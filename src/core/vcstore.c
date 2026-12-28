/* Internal video storage. A single bounded pool of short, dense files works
   even when the filesystem cannot punch holes in a 90 GB sparse file.
   A block is published only after the write succeeds. An interrupted rewrite
   can leave an older index, so every restored block is checked on first use. */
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
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define MIB 1048576LL
#define MAX_BLOCKS 2048
#define MAX_FILES 32
#define SPACE_FLOOR (192 * MIB)
#define BLOCK_CHARGE (VCS_BLOCK + 16384LL)
#define INDEX_RESERVE (2 * MIB)
#define KEEP_SECONDS (7 * 86400)
#define MAGIC 0x56434331u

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
   change owners, or replace the index. Readers take io alone and may
   discard a corrupt published slot, never an unpublished write. */
static pthread_mutex_t writer = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t io = PTHREAD_MUTEX_INITIALIZER;
static void lock_writer(void) {
  pthread_mutex_lock(&writer);
  pthread_mutex_lock(&io);
}
static void unlock_writer(void) {
  pthread_mutex_unlock(&io);
  pthread_mutex_unlock(&writer);
}
static struct {
  char dir[1152];
  int ready, limit, count, capacity, owner, dirty, blocked, restricted, restrictedRev;
  long long charge, cursor, hint, hintEnd, restrictedUntil;
  unsigned serial;
  Index idx;
  int order[MAX_BLOCKS], n;
  unsigned char checked[MAX_BLOCKS];
} D;

static uint32_t checksum(const void *p, int n) { return (uint32_t)crc32(0, p, (uInt)n); }
static int same(const VcsHash *a, const VcsHash *b) { return !memcmp(a, b, sizeof *a); }
static int valid(unsigned s) { return s && s == D.serial && D.owner; }
static VcsFile *current(void) { return &D.idx.file[D.owner - 1]; }
static void path(char *p, const char *name) { snprintf(p, 1200, "%s/%s", D.dir, name); }
static void block_path(char *p, int k) { snprintf(p, 1200, "%s/b%04d", D.dir, k); }
static int remove_file(const char *p) { return unlink(p) == 0 || errno == ENOENT; }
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
static pthread_mutex_t ioStatMu = PTHREAD_MUTEX_INITIALIZER;
static long long vcsWritten;
long long vcs_bytes_written(void) {
  pthread_mutex_lock(&ioStatMu);
  long long n = vcsWritten;
  pthread_mutex_unlock(&ioStatMu);
  return n;
}
static int write_file(const char *p, const void *data, int len, int sync) {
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
    vcsWritten += done;
    pthread_mutex_unlock(&ioStatMu);
  }
  int ok = !len && (!sync || !fsync(fd));
  return close(fd) == 0 && ok;
}
static int checkpoint(int final) {
  if (!D.dirty) return 1;
  char tmp[1200], live[1200]; path(tmp, "index.new"); path(live, "index");
  D.idx.magic = MAGIC; D.idx.version = 1;
  D.idx.crc = checksum(&D.idx, offsetof(Index, crc));
  if (!write_file(tmp, &D.idx, sizeof D.idx, final) || rename(tmp, live)) {
    remove_file(tmp); return 0;
  }
  D.dirty = 0; return 1;
}
static void restore(void) {
  char p[1200]; path(p, "index");
  int fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  int ok = fd >= 0 && read_all(fd, &D.idx, sizeof D.idx) && D.idx.magic == MAGIC &&
           D.idx.version == 1 && D.idx.crc == checksum(&D.idx, offsetof(Index, crc));
  if (fd >= 0) close(fd);
  if (!ok) { memset(&D.idx, 0, sizeof D.idx); return; }
  int64_t now = time(NULL);
  for (int i = 0; i < MAX_FILES; i++) {
    VcsFile *f = &D.idx.file[i];
    if (f->size <= 0 || f->size > (1LL << 54) || !f->kind || f->used > now ||
        f->used < now - KEEP_SECONDS || f->bookmark < 0 || f->bookmark >= f->size)
      memset(f, 0, sizeof *f);
  }
  for (int i = 0; i < MAX_BLOCKS; i++) {
    Block *b = &D.idx.block[i];
    if (!b->owner || b->owner > MAX_FILES || !b->length || b->length > VCS_BLOCK ||
        b->start < 0 || b->start > D.idx.file[b->owner - 1].size - b->length)
      memset(b, 0, sizeof *b);
  }
}
/* Only names owned by this format are removed, and only under the private
   directory. No recursive removal and no traversal through a symlink. */
static int sweep(int clear) {
  DIR *dir = opendir(D.dir);
  if (!dir) return 0;
  unsigned char seen[MAX_BLOCKS] = {0};
  int ok = 1;
  for (;;) {
    errno = 0;
    struct dirent *de = readdir(dir);
    if (!de) { if (errno) ok = 0; break; }
    const char *s = de->d_name; char p[1200];
    if (!strcmp(s, "index.new") || (clear && !strcmp(s, "index"))) {
      path(p, s); if (!remove_file(p)) ok = 0; continue;
    }
    if (s[0] != 'b' || strlen(s) != 5 || strspn(s + 1, "0123456789") != 4) continue;
    int i = atoi(s + 1); block_path(p, i);
    struct stat st;
    if (!clear && i < MAX_BLOCKS && D.idx.block[i].owner &&
        !lstat(p, &st) && S_ISREG(st.st_mode) && st.st_size == D.idx.block[i].length) {
      seen[i] = 1;
      if (st.st_blocks * 512LL > D.charge) D.charge = st.st_blocks * 512LL;
    }
    else if (!remove_file(p)) ok = 0;
  }
  closedir(dir);
  D.count = 0;
  for (int i = 0; i < MAX_BLOCKS; i++) {
    if (seen[i]) D.count++;
    else memset(&D.idx.block[i], 0, sizeof(Block));
  }
  return ok;
}

/* Sorted offsets for the one playing file. Looking up a read never scans
   the other profiles' data. */
static int lower(long long at) {
  int lo = 0, hi = D.n;
  while (lo < hi) {
    int mid = (lo + hi) / 2;
    Block *b = &D.idx.block[D.order[mid]];
    if (b->start + b->length <= at) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}
static void insert(int k) {
  int i = lower(D.idx.block[k].start);
  memmove(D.order + i + 1, D.order + i, (size_t)(D.n - i) * sizeof(int));
  D.order[i] = k; D.n++;
}
static int drop(int k) {
  Block *b = &D.idx.block[k];
  char p[1200]; block_path(p, k);
  if (!remove_file(p)) { D.blocked = 1; return 0; }
  if (b->owner == D.owner) {
    int i = lower(b->start);
    if (i < D.n && D.order[i] == k) {
      D.n--; memmove(D.order + i, D.order + i + 1, (size_t)(D.n - i) * sizeof(int));
    }
  }
  memset(b, 0, sizeof *b); D.checked[k] = 0; D.count--; D.dirty++;
  return 1;
}
static int forget(int owner) {
  for (int i = 0; i < MAX_BLOCKS; i++)
    if (D.idx.block[i].owner == owner && !drop(i)) return 0;
  memset(&D.idx.file[owner - 1], 0, sizeof(VcsFile)); D.dirty++;
  return 1;
}
/* Prefer evicting cold read-ahead over an unfinished title's opening,
   container index, preceding keyframe and first few seconds after resume. */
static int victim(void) {
  int chosen = -1, best = INT_MAX;
  int64_t oldest = INT64_MAX, farthest = -1;
  int64_t cap = (long long)D.capacity * VCS_BLOCK;
  int64_t ahead = cap / 4;
  if (ahead < 8 * MIB) ahead = 8 * MIB;
  if (ahead > 32 * MIB) ahead = 32 * MIB;
  /* Retain enough opening bytes for AVPlay's prepare_async() prebuffer (~2.5 s
     of a 77 Mbps 4K remux = ~24 MiB) on 512 MiB+ caches so Continue Watching
     finishes prepare from local flash instead of stalling on origin fetches. */
  int64_t headKeep = cap >= 512 * MIB ? 24 * MIB : cap >= 256 * MIB ? 12 * MIB : 4 * MIB;
  for (int i = 0; i < MAX_BLOCKS; i++) {
    Block *b = &D.idx.block[i]; if (!b->owner) continue;
    VcsFile *f = &D.idx.file[b->owner - 1];
    int64_t d = b->start - f->bookmark;
    int startup = b->startup || b->start < headKeep || b->start + b->length > f->size - 2 * MIB;
    int rank;
    if (b->owner != D.owner) {
      rank = startup ? 3 : d >= -4 * MIB && d < 32 * MIB ? 2 : 0;
    } else {
      rank = startup ? 6 : d < -cap / 8 || d > cap * 4 / 5 ? 1 : 5;
      /* A seek or a variable-bitrate time estimate can leave the decoder
         far outside the bookmark window. Keep a full request ahead of
         that read when the pool permits it. */
      if (D.cursor >= 0 && b->start + b->length > D.cursor - VCS_BLOCK &&
          b->start < D.cursor + ahead) rank = 7;
      if (D.hint >= 0 && b->start + b->length > D.hint && b->start < D.hintEnd)
        rank = 7;
    }
    int64_t distance = d < 0 ? -d * 4 : d;
    if (rank < best || (rank == best && (f->used < oldest || (f->used == oldest && distance > farthest)))) {
      chosen = i; best = rank; oldest = f->used; farthest = distance;
    }
  }
  return chosen;
}
/* statvfs can wait behind flash writeback. Hold writer to exclude new
   allocations, but allow reads of the existing files in the meantime. */
static long long space_available(void) {
  pthread_mutex_unlock(&io);
  long long avail = store_free_bytes();
  pthread_mutex_lock(&io);
  return avail;
}
/* A 2 MiB file can occupy more than 2 MiB (extent tables, etc.). Account
   for at least 16 KiB of overhead per block and increase that allowance
   if the filesystem reports more. Both indexes and the directory also
   fit inside the selected ceiling. Keep separate free space for the TV. */
static int room(int extra) {
  long long avail = space_available();
  if (D.charge < BLOCK_CHARGE) D.charge = BLOCK_CHARGE;
  long long cap = ((long long)D.limit * MIB - INDEX_RESERVE) / D.charge;
  if (avail < 0) return 0;
  long long usable = D.count + (avail - SPACE_FLOOR - INDEX_RESERVE) / D.charge;
  if (usable < cap) cap = usable;
  D.capacity = cap < 0 ? 0 : cap > MAX_BLOCKS ? MAX_BLOCKS : (int)cap;
  while (D.count + extra > D.capacity) {
    int k = victim(); if (k < 0 || !drop(k)) return 0;
  }
  /* A discarded tail or metadata block can free much less than a full
     slot. Check the actual free space again before allocating its replacement. */
  if (extra && avail < SPACE_FLOOR + INDEX_RESERVE + D.charge) {
    while ((avail = space_available()) < SPACE_FLOOR + INDEX_RESERVE + D.charge) {
      if (avail < 0 || D.count < 8) return 0;
      int k = victim(); if (k < 0 || !drop(k)) return 0;
    }
  }
  return !D.blocked;
}
int vcs_configure(const char *root, int limit, int purge) {
  lock_writer();
  int ok = 0;
  if (D.serial || !root || !*root || strlen(root) + 24 >= sizeof D.dir) goto done;
  char directory[sizeof D.dir]; snprintf(directory, sizeof directory, "%s/video-cache-v1", root);
  if (!D.ready || strcmp(directory, D.dir)) {
    memset(&D, 0, sizeof D); strcpy(D.dir, directory);
    struct stat st;
    if (mkdir(D.dir, 0700) && errno != EEXIST) goto done;
    if (lstat(D.dir, &st) || !S_ISDIR(st.st_mode)) goto done;
    if (!purge && limit) restore();
    if (!sweep(purge || !limit)) goto done;
    D.ready = 1;
  } else if (purge || !limit) {
    D.ready = sweep(1); if (!D.ready) goto done;
  }
  if (purge || !limit) { memset(&D.idx, 0, sizeof D.idx); D.dirty = D.blocked = 0; }
  D.limit = limit;
  ok = !limit || (room(0) && checkpoint(1));
done:
  unlock_writer(); return ok;
}
int vcs_lookup(const VcsHash *scope, const VcsHash *request, VcsFile *out) {
  lock_writer();
  int match = 0; int64_t now = time(NULL);
  if (D.ready && !D.blocked && D.limit && room(0) && D.capacity >= 8) {
    for (int i = 0; i < MAX_FILES; i++) {
      VcsFile *f = &D.idx.file[i];
      if (!f->kind || !same(scope, &f->scope) || f->used > now || f->used < now - KEEP_SECONDS) continue;
      int exact = same(request, &f->request);
      if (match && !exact && (match == 2 || out->used >= f->used)) continue;
      for (int j = 0; j < MAX_BLOCKS; j++) if (D.idx.block[j].owner == i + 1) {
        *out = *f; match = exact ? 2 : 1; break;
      }
    }
  } else match = -1;
  unlock_writer(); return match;
}
int vcs_block_avail(const VcsHash *scope, const VcsHash *request, long long offset, int maxLen) {
  if (offset < 0 || maxLen <= 0) return 0;
  lock_writer();
  int avail = 0;
  if (D.ready && !D.blocked && D.limit) {
    int owner = 0;
    for (int i = 0; i < MAX_FILES; i++) {
      VcsFile *f = &D.idx.file[i];
      if (f->kind && same(scope, &f->scope) && same(request, &f->request)) { owner = i + 1; break; }
    }
    if (owner) {
      for (int j = 0; j < MAX_BLOCKS; j++) {
        Block *b = &D.idx.block[j];
        if (b->owner == owner && b->start <= offset && b->start + b->length > offset) {
          long long rem = b->start + b->length - offset;
          avail = rem > maxLen ? maxLen : (int)rem;
          break;
        }
      }
    }
  }
  unlock_writer();
  return avail;
}
int vcs_begin(unsigned serial, const VcsFile *file, int reuse) {
  lock_writer();
  int ok = 0, k = -1, cold = 0;
  if (D.serial || !serial || !D.ready || !D.limit || D.blocked || file->size <= 0) goto done;
  for (int i = 0; i < MAX_FILES; i++) {
    VcsFile *f = &D.idx.file[i];
    if (f->used < D.idx.file[cold].used) cold = i;
    if (!f->size || !same(&f->scope, &file->scope)) continue;
    if (same(&f->request, &file->request) ||
        (reuse && f->size == file->size && f->kind == file->kind &&
         same(&f->validator, &file->validator) && same(&f->prefix, &file->prefix))) {
      k = i;
      if (same(&f->request, &file->request)) break;
    }
  }
  if (k < 0) { k = cold; reuse = 0; }
  VcsFile *f = &D.idx.file[k];
  if (!reuse || f->size != file->size || f->kind != file->kind ||
      !same(&f->validator, &file->validator) || !same(&f->prefix, &file->prefix)) {
    if (!forget(k + 1)) goto done;
  }
  D.owner = k + 1; D.serial = serial; *f = *file; f->used = time(NULL);
  D.n = 0; D.cursor = -1; D.hint = -1; D.hintEnd = 0; D.restricted = D.restrictedRev = 0; D.restrictedUntil = 0; D.dirty++;
  memset(D.checked, 0, sizeof D.checked);
  for (int i = 0; i < MAX_BLOCKS; i++) if (D.idx.block[i].owner == D.owner) insert(i);
  ok = 1;
done:
  unlock_writer(); return ok;
}
/* Snapshot the current file and bookmark without holding the I/O lock
   across requests. A stricter policy disables optional rechecks. */
int vcs_recheck_file(unsigned serial, VcsFile *out) {
  pthread_mutex_lock(&io);
  int ok = valid(serial) && !D.blocked && !D.restricted && !current()->revalidate;
  if (ok) *out = *current();
  pthread_mutex_unlock(&io); return ok;
}
void vcs_seal_validator(unsigned serial, int kind, const VcsHash *validator, long long checked, long long until, int revalidate) {
  pthread_mutex_lock(&io);
  if (valid(serial) && !D.blocked && !current()->kind && kind > 0 && validator) {
    VcsFile *f = current();
    f->kind = kind; f->validator = *validator; f->checked = checked;
    if (D.restrictedRev || f->revalidate || revalidate) {
      D.restricted = D.restrictedRev = 1;
      f->revalidate = 1; f->freshUntil = 0;
    } else {
      long long cap = until;
      if (D.restrictedUntil && (!cap || D.restrictedUntil < cap)) cap = D.restrictedUntil;
      f->freshUntil = cap; f->revalidate = 0;
    }
    D.dirty++;
  }
  pthread_mutex_unlock(&io);
}
void vcs_freshness(unsigned serial, long long checked, long long until, int revalidate) {
  pthread_mutex_lock(&io);
  /* A stricter range response or revocation wins even when an earlier
     background check finishes later. Only a new open resets this guard. */
  if (valid(serial) && (!D.restricted || revalidate)) {
    VcsFile *f = current();
    if (revalidate) D.restricted = D.restrictedRev = 1;
    f->checked = checked; f->freshUntil = until; f->revalidate = revalidate; D.dirty++;
  }
  pthread_mutex_unlock(&io);
}
void vcs_restrict(unsigned serial, long long until, int revalidate) {
  pthread_mutex_lock(&io);
  if (valid(serial)) {
    VcsFile *f = current();
    D.restricted = 1;
    if (revalidate) {
      D.restrictedRev = 1;
      if (!f->revalidate || f->freshUntil) { f->revalidate = 1; f->freshUntil = 0; D.dirty++; }
    }
    if (until) {
      if (!D.restrictedUntil || until < D.restrictedUntil) D.restrictedUntil = until;
      if (f->freshUntil > until) { f->freshUntil = until; D.dirty++; }
    }
  }
  pthread_mutex_unlock(&io);
}
/* A denied request can fail before acquiring a writer. Retain a signed
   link's bytes for verified renewal only. Drop a changed or forbidden file. */
void vcs_invalidate(const VcsHash *scope, const VcsHash *request, int discard) {
  lock_writer();
  if (!D.serial && D.ready) {
    for (int i = 0; i < MAX_FILES; i++) {
      VcsFile *f = &D.idx.file[i];
      if (!f->kind || !same(scope, &f->scope) || !same(request, &f->request)) continue;
      f->freshUntil = 0; f->revalidate = 1; D.dirty++;
      if (discard) forget(i + 1);
    }
    if (!checkpoint(1)) D.blocked = 1;
  }
  unlock_writer();
}
void vcs_focus(unsigned serial, long long cursor) {
  pthread_mutex_lock(&io);
  if (valid(serial)) D.cursor = cursor;
  pthread_mutex_unlock(&io);
}
void vcs_hint(unsigned serial, long long hint, long long hintEnd) {
  pthread_mutex_lock(&io);
  if (valid(serial)) { D.hint = hint; D.hintEnd = hint >= 0 && hintEnd > hint ? hintEnd : 0; }
  pthread_mutex_unlock(&io);
}
void vcs_mark(unsigned serial, long long offset, long long positionMs) {
  pthread_mutex_lock(&io);
  if (valid(serial) && offset >= 0 && offset < current()->size) {
    current()->bookmark = offset; current()->positionMs = positionMs; current()->used = time(NULL);
  }
  pthread_mutex_unlock(&io);
}
int vcs_end(unsigned serial, int discard) {
  lock_writer();
  int ok = 1;
  if (valid(serial)) {
    if (discard || !current()->kind) ok = forget(D.owner);
    D.owner = D.n = 0; D.serial = 0; D.hint = -1; D.hintEnd = 0; D.dirty++;
    if (!checkpoint(1)) ok = 0;
  }
  unlock_writer(); return ok;
}
int vcs_put(unsigned serial, long long offset, const unsigned char *p, int n, int startup) {
  lock_writer();
  int ok = 0;
  if (!valid(serial) || D.blocked || offset < 0 || n <= 0 || n > VCS_BLOCK ||
      offset > current()->size - n) goto done;
  /* A metadata reader and the producer can meet. Keep the first committed
     bytes, and never publish an overlap or a hole as a hit. */
  while (n > 0) {
    int i = lower(offset), take = n;
    if (i < D.n) {
      Block *b = &D.idx.block[D.order[i]];
      if (b->start <= offset) {
        int skip = (int)(b->start + b->length - offset);
        if (skip >= n) break;
        offset += skip; p += skip; n -= skip; continue;
      }
      if (b->start - offset < n) take = (int)(b->start - offset);
    }
    if (!room(1) || D.capacity < 8) goto done;
    int k = 0; while (k < MAX_BLOCKS && D.idx.block[k].owner) k++;
    if (k == MAX_BLOCKS) goto done;
    char name[1200]; block_path(name, k);
    /* The slot is free and absent from the sorted index. The writer lock
       keeps its number and owner stable while reads of other slots proceed. */
    pthread_mutex_unlock(&io);
    /* Hash p while still hot in L1/L2 cache before write_file() + lstat(). */
    uint32_t crc = checksum(p, take);
    struct stat st;
    int saved = write_file(name, p, take, 0) && !lstat(name, &st) && st.st_size == take;
    pthread_mutex_lock(&io);
    if (!saved || D.blocked) {
      if (!remove_file(name)) D.blocked = 1;
      goto done;
    }
    if (st.st_blocks * 512LL > D.charge) {
      D.charge = st.st_blocks * 512LL;
      if (!room(1)) { if (!remove_file(name)) D.blocked = 1; goto done; }
    }
    D.idx.block[k] = (Block){offset, (uint32_t)take, crc, D.owner, startup != 0, 0};
    D.checked[k] = 1; D.count++; insert(k); D.dirty++;
    p += take; offset += take; n -= take;
  }
  ok = D.dirty < 32 || checkpoint(0);
done:
  unlock_writer(); return ok;
}
/* Verify CRC32 of a restored block in one linear pass while simultaneously
   copying the requested [skip, skip + take) slice into out (zero second read). */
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
int vcs_read(unsigned serial, long long offset, unsigned char *p, int n) {
  pthread_mutex_lock(&io);
  int got = 0;
  if (valid(serial) && n > 0) {
    int i = lower(offset);
    if (i < D.n) {
      int k = D.order[i]; Block *b = &D.idx.block[k];
      if (b->start <= offset) {
        int skip = (int)(offset - b->start), take = (int)b->length - skip;
        if (take > n) take = n;
        char name[1200]; block_path(name, k);
        int fd = open(name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd >= 0) {
          int ok = D.checked[k]
            ? (lseek(fd, skip, SEEK_SET) == skip && read_all(fd, p, take))
            : verify_copy(fd, b, skip, p, take);
          if (ok) { got = take; D.checked[k] = 1; }
          else drop(k);
          close(fd);
        } else if (errno == ENOENT) {
          drop(k);
        }
      }
    }
  }
  pthread_mutex_unlock(&io); return got;
}
long long vcs_gap(unsigned serial, long long offset, long long *end) {
  pthread_mutex_lock(&io);
  long long gap = offset; *end = offset;
  if (valid(serial)) {
    *end = current()->size;
    for (int i = lower(offset); i < D.n; i++) {
      Block *b = &D.idx.block[D.order[i]];
      if (b->start > gap) { *end = b->start; break; }
      gap = b->start + b->length;
    }
  }
  pthread_mutex_unlock(&io); return gap;
}
void vcs_window(unsigned serial, long long offset, VcsWindow *out) {
  memset(out, 0, sizeof *out);
  pthread_mutex_lock(&io);
  if (valid(serial)) {
    out->size = current()->size; out->capacity = (long long)D.capacity * VCS_BLOCK;
    for (int i = 0; i < D.n; i++) {
      Block *b = &D.idx.block[D.order[i]];
      long long hi = b->start + b->length; out->cached += b->length;
      if (b->start <= offset + out->ahead && hi > offset + out->ahead) out->ahead = hi - offset;
      int n = out->count;
      if (n && out->ranges[n - 1].end == b->start) out->ranges[n - 1].end = hi;
      else if (n < VCS_MAX_RANGES) {
        out->ranges[n].start = b->start; out->ranges[n].end = hi; out->count++;
      }
    }
  }
  pthread_mutex_unlock(&io);
}
