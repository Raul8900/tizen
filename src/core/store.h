/* Persistent state: settings, the sign-in, the library cache and small caches, kept as one JSON
   document in the data folder and written back a moment after a change (never on every key). */
#ifndef SB_STORE_H
#define SB_STORE_H
#include "cJSON.h"

void store_init(const char *dataDir);
/* string / number values under the top-level object (settings and the like) */
const char *store_get(const char *key, const char *def);
void        store_set(const char *key, const char *value);
/* a preview (the Appearance studio): store_get answers v for key until cleared (v NULL); nothing is saved or synced */
void        store_preview(const char *key, const char *v);
void        store_preview_clear(void);
const char *store_kept(const char *key, const char *def);  /* the kept value, whatever is previewed */
/* whole JSON branches (library, addons, user): the returned node belongs to the store */
cJSON      *store_node(const char *key);
void        store_set_node(const char *key, cJSON *node);  /* takes ownership */
void        store_remove(const char *key);
unsigned    store_serial(void);    /* bumps on every change: a value read once stays good while it holds */
void        store_flush(void);     /* a changed state file queued for the writer thread at once (the drawing thread never waits for the disk) */
void        store_flush_now(void); /* written before it returns, after every queued write (at exit) */
void        store_pump(void);      /* writes a little after the last change; call per frame */

/* file caches: bytes under a name (hashed from the key), with an age in seconds */
unsigned char *cache_read(const char *key, long maxAgeSec, size_t *len);
int            cache_file(const char *key, long maxAgeSec, char *path, size_t cap);  /* 1: a copy exists (and is young enough); its path */
void           cache_prune_start(int capMb);  /* the cache folder kept under capMb, least recently used first (a thread) */
long           cache_cap_bytes(void);         /* the cap given to cache_prune_start (0 before) */
long           cache_kept_bytes(void);        /* the cache folder's size after the prune at start (-1 until it ran) */
void           cache_write(const char *key, const unsigned char *data, size_t len);
void           cache_basename(const char *key, char *out, size_t cap);   /* the file a key is kept in (its name only) */
void           cache_protect_set(const char (*names)[40], int n);     /* these files are never pruned (the pictures on screen) */
const char    *store_data_dir(void);

/* profiles (core/profiles.c): a person's keys go to that person's tree while an extra profile is in use */
int         store_is_person_key(const char *k);   /* a person's key (preferences, library, their own lists, aspect_*) */
int         store_is_person_pref(const char *k);  /* of those, a preference (what follows a person between devices) */
void        store_person_attach(cJSON *tree, const char *file); /* the person in use: an extra profile's tree and file (taken), NULL: main */
int         store_person_on(void);
const char *store_person_key_at(int i);          /* the person's keys, one by one (NULL past the last; aspect_* not listed) */
cJSON      *store_tree(int root);               /* the whole tree read: root 1 the root's (main's, the account's), 0 the person in use's */                /* an extra profile is in use */
void        store_on_person_set(void (*f)(const char *k)); /* told of each change of a person's key (revisions) */
/* the root's own keys whoever is in use: the account's real library and the like, never a person's file */
cJSON      *store_root_node(const char *k);
const char *store_root_get(const char *k, const char *def);
void        store_root_set(const char *k, const char *value);
void        store_root_set_node(const char *k, cJSON *node);  /* takes ownership */
void        store_root_remove(const char *k);
/* JSON files of the data folder: read (NULL when absent; one that fails to parse is kept aside as .bad, *bad set) and written (temp, then rename) */
cJSON      *store_read_json(const char *file, int *bad);
int         store_write_json(const char *file, const cJSON *j);
void        store_writes_wait(void);   /* every write already queued is done (before reading a file the store let go) */
void        store_write_latest_async(const char *path, const void *data, size_t len, unsigned *gen); /* latest-wins atomic write on writer thread */
int         store_write_latest_now(const char *path, const void *data, size_t len, unsigned *gen);   /* synchronous latest-wins atomic write+fsync */
void        store_remove_file(const char *path);   /* removed now and again after any write already queued for it */
long long   store_free_bytes(void);               /* room left where the data folder is (-1 unknown) */
void        store_bytes_written(long long *state, long long *cache); /* cumulative bytes written by store.c */
long long   store_proc_write_bytes(void);         /* Linux /proc/self/io write_bytes (-1 if unavailable) */
#endif
