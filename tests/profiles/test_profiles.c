/* tests/profiles: the store's routing of a person's keys and the profiles core: rule 1 (one profile: state.json the
   same), the merge (twice = once, any order, tombstones, ties), the lock, parking an account's profiles, a broken
   parked list rebuilt from the profile files, switching */
#include <SDL2/SDL.h>
#include "core/store.h"
#include "core/profiles.h"
#include "core/profsync.h"
#include "core/profcarry.h"
#include "core/sbx.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>

Uint32 SDL_GetTicks(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (Uint32)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
void plat_thread_background(int n) { (void)n; }

static int fails, checks;
#define CHECK(c, what) do { checks++; if (!(c)) { fails++; printf("FAIL %s (line %d)\n", what, __LINE__); } } while (0)
static char dir[600];
static void fresh(void) { store_person_attach(NULL, NULL); char cmd[700]; snprintf(cmd, sizeof cmd, "rm -rf %s && mkdir -p %s", dir, dir); if (system(cmd)) {} store_init(dir); }
static char *file_text(const char *name) { char p[800]; snprintf(p, sizeof p, "%s/%s", dir, name); FILE *f = fopen(p, "rb"); if (!f) return NULL; fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET); char *b = malloc((size_t)n + 1); size_t g = fread(b, 1, (size_t)n, f); b[g] = 0; fclose(f); return b; }
static int count_files(const char *prefix) { DIR *d = opendir(dir); struct dirent *e; int n = 0; while (d && (e = readdir(d))) if (!strncmp(e->d_name, prefix, strlen(prefix))) n++; if (d) closedir(d); return n; }
static void seed_account(const char *id) { cJSON *u = cJSON_CreateObject(); cJSON_AddStringToObject(u, "_id", id); cJSON_AddStringToObject(u, "email", "someone@example.com"); store_set_node("user", u); store_set("authKey", "k"); store_set("castId", "deadbeef-0000-0000-0000-000000000000"); }
static void wait_switch(void) { for (int i = 0; i < 400 && profiles_switching(); i++) { usleep(5000); profiles_tick(); } }

static void test_rule1(void) {
  fresh(); seed_account("acct0001aaaa"); store_set("uiLang", "fr"); store_set("subsLang", "fre"); store_flush_now();
  char *before = file_text("state.json");
  profiles_account_enter("acct0001aaaa");
  store_set("subsLang", "fre"); store_get("uiLang", ""); store_set_node("lib", cJSON_CreateObject()); store_flush_now();
  char *after = file_text("state.json");
  cJSON *b = cJSON_Parse(before), *a = cJSON_Parse(after); int same = 1; const cJSON *e;
  cJSON_ArrayForEach(e, a) if (!cJSON_GetObjectItemCaseSensitive(b, e->string) && strcmp(e->string, "lib") && strcmp(e->string, "profiles")) same = 0;
  CHECK(same, "an existing user: nothing new but the list of profiles");
  const cJSON *pp = cJSON_GetObjectItemCaseSensitive(a, "profiles"), *ll = cJSON_GetObjectItemCaseSensitive(pp, "list");
  CHECK(cJSON_GetArraySize(ll) == 1 && !strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(ll, 0), "id")->valuestring, "main"), "an existing user: their main profile made for them");
  CHECK(!strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(ll, 0), "name")->valuestring, "Someone"), "named from the account");
  CHECK(count_files("profile") == 0, "one profile: no profile file (main's is state.json)");
  CHECK(profiles_on() && profiles_count() == 1 && profiles_is_main() && !store_person_on(), "one profile: main, in use");
  CHECK(!strcmp(store_get("subsLang", ""), "fre"), "their settings as they were");
  cJSON_Delete(a); cJSON_Delete(b); free(before); free(after);
}
static void test_routing(void) {
  fresh(); seed_account("acct0002bbbb"); profiles_account_enter("acct0002bbbb"); store_set("uiLang", "en"); store_set("subsLang", "eng");
  char id[12]; CHECK(profiles_add("Sam", 42, 3, id, sizeof id), "add a profile");
  CHECK(profiles_on() && profiles_count() == 2, "two profiles");
  char f[1200]; profiles_file_of(id, f, sizeof f); CHECK(access(f, F_OK) == 0, "its file made");
  CHECK(profiles_use(id), "use it"); wait_switch();
  CHECK(!strcmp(profiles_active(), id) && store_person_on(), "in use");
  CHECK(!strcmp(store_get("uiLang", ""), "en"), "a copy of the maker's preferences");
  store_set("subsLang", "spa"); store_set("authKey", "k2"); store_set("aspect_tt1", "fill");
  cJSON *l = cJSON_CreateObject(); cJSON_AddItemToObject(l, "tt9", cJSON_CreateObject()); store_set_node("lib", l);
  CHECK(!strcmp(store_root_get("subsLang", ""), "eng"), "a person's key never in the root while they are in use");
  CHECK(!strcmp(store_root_get("authKey", ""), "k2"), "a device key always in the root");
  CHECK(!cJSON_GetObjectItemCaseSensitive(store_root_node("lib"), "tt9"), "their library is not the account's");
  CHECK(store_root_get("aspect_tt1", NULL) == NULL, "aspect_* is a person's");
  store_flush_now(); char *pt = NULL; { char base[600]; snprintf(base, sizeof base, "profile-%.8s-%s.json", "acct0002", id); pt = file_text(base); }
  CHECK(pt && strstr(pt, "\"spa\"") && strstr(pt, "tt9") && !strstr(pt, "authKey"), "written in their file, a device key never"); free(pt);
  CHECK(profiles_use(PROF_MAIN), "back to main"); wait_switch();
  CHECK(!store_person_on() && !strcmp(store_get("subsLang", ""), "eng"), "main's own again");
  char pf[200]; profiles_person_file("trakt.auth", pf, sizeof pf); CHECK(!strcmp(pf, "trakt.auth"), "main keeps today's file names");
  profiles_use(id); wait_switch(); profiles_person_file("trakt.auth", pf, sizeof pf); { char want[200]; snprintf(want, sizeof want, "trakt-%s.auth", id); CHECK(!strcmp(pf, want), "an extra profile's file name"); }
  char tf[1400]; snprintf(tf, sizeof tf, "%s/%s", store_data_dir(), pf); { FILE *w = fopen(tf, "w"); if (w) { fputs("{}", w); fclose(w); } } /* (its Trakt link) */
  CHECK(profiles_delete(id), "delete it"); CHECK(profiles_is_main() && !store_person_on(), "deleting the one in use: main");
  CHECK(access(f, F_OK) != 0, "its file gone"); CHECK(access(tf, F_OK) != 0, "its Trakt file gone with it"); CHECK(!profiles_delete(PROF_MAIN), "main never deleted");
}
static void test_lock(void) {
  fresh(); seed_account("acct0003cccc"); profiles_account_enter("acct0003cccc"); char id[12]; profiles_add("Kid", 1, 1, id, sizeof id);
  CHECK(!profiles_set_pin(id, "12a4") && !profiles_set_pin(id, "123"), "a lock is four digits");
  CHECK(profiles_set_pin(id, "4821") && profiles_locked(id), "locked");
  CHECK(profiles_check_pin(id, "4821") && !profiles_check_pin(id, "4812"), "the right code opens it, another does not");
  const Profile *p = profiles_get(id); CHECK(!strstr(p->pin, "4821"), "kept as a hash, never the code");
  for (int i = 0; i < 5; i++) profiles_pin_wrong(); CHECK(profiles_pin_wait() > 25, "five wrong: closed 30 s");
  CHECK(profiles_set_pin(id, NULL) && !profiles_locked(id), "unlocked");
}
/* the merge: a list as another device would send it */
static cJSON *recj(const char *id, const char *name, long long r, const char *by, int del) { cJSON *o = cJSON_CreateObject(); cJSON_AddStringToObject(o, "id", id); cJSON_AddStringToObject(o, "name", name); cJSON *f = cJSON_AddObjectToObject(o, "face"); cJSON_AddNumberToObject(f, "s", 5); cJSON_AddNumberToObject(f, "p", 2); cJSON_AddNumberToObject(o, "r", (double)r); cJSON_AddStringToObject(o, "by", by); if (del) cJSON_AddNumberToObject(o, "del", 1); return o; }
static char *final_list(void) { cJSON *l = profiles_list_json(); char *t = cJSON_PrintUnformatted(l); cJSON_Delete(l); return t; }
static void test_merge(void) {
  cJSON *A = cJSON_CreateArray(); cJSON_AddItemToArray(A, recj("main", "Ann", 3, "aaaaaaaa", 0)); cJSON_AddItemToArray(A, recj("abcdefgh", "Bo", 4, "aaaaaaaa", 0));
  cJSON *B = cJSON_CreateArray(); cJSON_AddItemToArray(B, recj("abcdefgh", "Bob", 4, "bbbbbbbb", 0)); cJSON_AddItemToArray(B, recj("zzzzzzzz", "Cy", 2, "bbbbbbbb", 0));
  fresh(); seed_account("acct0004dddd"); profiles_account_enter("acct0004dddd");
  CHECK(profiles_merge(A) > 0, "a list taken"); CHECK(profiles_merge(A) == 0, "the same list twice: no change");
  profiles_merge(B); char *ab = final_list();
  fresh(); seed_account("acct0004dddd"); profiles_account_enter("acct0004dddd"); profiles_merge(B); profiles_merge(A); char *ba = final_list();
  CHECK(!strcmp(ab, ba), "A then B = B then A");
  CHECK(!strcmp(profiles_get("abcdefgh")->name, "Bob"), "equal revisions: the greater device id wins, on both sides");
  free(ab); free(ba);
  cJSON *D = cJSON_CreateArray(); cJSON_AddItemToArray(D, recj("zzzzzzzz", "", 6, "aaaaaaaa", 1)); profiles_merge(D);
  CHECK(profiles_get("zzzzzzzz")->del, "a deletion taken");
  cJSON *S = cJSON_CreateArray(); cJSON_AddItemToArray(S, recj("zzzzzzzz", "Cy again", 5, "cccccccc", 0));
  CHECK(profiles_merge(S) == 0 && profiles_get("zzzzzzzz")->del, "a stale edit never brings a deleted profile back");
  long long r = profiles_next_rev(); CHECK(r > 6, "the local counter above every revision seen");
  cJSON_Delete(A); cJSON_Delete(B); cJSON_Delete(D); cJSON_Delete(S);
}
static void test_parking(void) {
  fresh(); seed_account("acctAAAA1111"); profiles_account_enter("acctAAAA1111"); char id[12]; profiles_add("Sam", 9, 4, id, sizeof id);
  profiles_use(id); wait_switch(); store_set("subsLang", "ita"); store_flush_now();
  profiles_account_leave();
  CHECK(!store_root_node("profiles") && !store_person_on(), "leaving: the list parked, main in use");
  CHECK(count_files("profiles-park-acctAAAA") == 1, "parked under the account's id");
  seed_account("acctBBBB2222"); profiles_account_enter("acctBBBB2222"); CHECK(profiles_count() == 1 && !profiles_get(id), "another account: its own main only, none of the first's profiles");
  profiles_account_leave();
  seed_account("acctAAAA1111"); profiles_account_enter("acctAAAA1111");
  CHECK(profiles_on() && profiles_get(id) && !profiles_get(id)->del, "back: the first account's profiles");
  profiles_use(id); wait_switch(); CHECK(!strcmp(store_get("subsLang", ""), "ita"), "and their own preferences");
  /* three accounts parked: the oldest goes */
  profiles_account_leave(); sleep(1);
  for (int k = 0; k < 2; k++) { char a[16]; snprintf(a, sizeof a, "acctX%03d0000", k); seed_account(a); profiles_account_enter(a); char x[12]; profiles_add("P", 1, 1, x, sizeof x); profiles_account_leave(); sleep(1); }
  CHECK(count_files("profiles-park-") == 2, "two parked accounts at most");
  CHECK(count_files("profiles-park-acctAAAA") == 0 && count_files("profile-acctAAAA") == 0, "the oldest went, with its files");
}
static void test_recovery(void) {
  fresh(); seed_account("acctCCCC3333"); profiles_account_enter("acctCCCC3333"); char id[12], id2[12]; profiles_add("One", 1, 1, id, sizeof id); profiles_add("Two", 2, 2, id2, sizeof id2);
  profiles_account_leave();
  char p[800]; snprintf(p, sizeof p, "%s/profiles-park-acctCCCC.json", dir); FILE *f = fopen(p, "wb"); fputs("{broken", f); fclose(f);
  seed_account("acctCCCC3333"); profiles_account_enter("acctCCCC3333");
  CHECK(profiles_get(id) && profiles_get(id2) && profiles_count() == 3, "a broken list: rebuilt from the profile files present, never main alone");
  CHECK(count_files("profiles-park-acctCCCC.json.bad") == 1, "the bad file kept aside");
  char pf[1200]; profiles_file_of(id, pf, sizeof pf); f = fopen(pf, "wb"); fputs("{nope", f); fclose(f);
  profiles_use(id); wait_switch(); CHECK(store_person_on() && store_get("subsLang", NULL) == NULL, "a broken profile file: an empty profile, nobody else's data");
}

/* the exchange (core/profsync.c): a message taken twice changes nothing, the order does not matter, ties settle the
   same way, a side that learns nothing answers nothing, an extra profile's library both ways */
static cJSON *bundle_of(const char *key, const char *val, long long r, const char *by) { cJSON *b = cJSON_CreateObject(); cJSON_AddNumberToObject(b, "v", 1); cJSON *k = cJSON_AddObjectToObject(b, "k");
  cJSON *a = cJSON_CreateArray(); cJSON_AddItemToArray(a, cJSON_CreateString(val)); cJSON_AddItemToArray(a, cJSON_CreateNumber((double)r)); cJSON_AddItemToArray(a, cJSON_CreateString(by)); cJSON_AddItemToObject(k, key, a);
  cJSON_AddObjectToObject(b, "show"); cJSON_AddObjectToObject(b, "aspect"); return b; }
static cJSON *msg_with(const char *id, cJSON *bundle) { cJSON *m = profsync_message(); cJSON *pr = cJSON_GetObjectItemCaseSensitive(m, "prefs"); cJSON_DeleteItemFromObjectCaseSensitive(pr, id); cJSON_AddItemToObject(pr, id, bundle); return m; }
static void test_sync(void) {
  fresh(); seed_account("acct0006ffff"); store_set("subsLang", "eng"); profsync_init(); profiles_account_enter("acct0006ffff");
  { cJSON *l = cJSON_CreateArray(); cJSON *r = cJSON_CreateObject(); cJSON_AddStringToObject(r, "id", "main"); cJSON_AddStringToObject(r, "name", "A"); cJSON_AddItemToArray(l, r); cJSON *m = cJSON_CreateObject(); cJSON_AddItemToObject(m, "list", l);
    int rep = 0; profsync_take(m, &rep); CHECK(profiles_count() == 1 && profiles_is_main(), "a phone's list of one: still main alone"); cJSON_Delete(m); }
  char id[12]; profiles_add("Sam", 5, 2, id, sizeof id);
  store_set("subsLang", "fre"); /* main's, with a revision now */
  cJSON *m = profsync_message(); CHECK(m && cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(m, "prefs"), id), "the message has every profile's bundle");
  int rep = 9; CHECK(profsync_take(m, &rep) == 0 && rep == 0, "our own message back: nothing changes, nothing to answer"); cJSON_Delete(m);
  /* a newer value from the phone, twice */
  m = msg_with("main", bundle_of("subsLang", "spa", 1000, "phone001")); rep = 9;
  CHECK(profsync_take(m, &rep) == 1 && !strcmp(store_get("subsLang", ""), "spa"), "a newer value taken"); CHECK(profsync_take(m, &rep) == 0 && rep == 0, "the same message again: no change, no answer"); cJSON_Delete(m);
  CHECK(profiles_next_rev() > 1000, "the counter rises past what it saw");
  /* order: older after newer leaves the newer; ties: the greater device */
  m = msg_with("main", bundle_of("subsLang", "ita", 999, "zzzzzzzz")); rep = 0; CHECK(profsync_take(m, &rep) == 0 && !strcmp(store_get("subsLang", ""), "spa") && rep == 1, "an older value: ours stays and is told back"); cJSON_Delete(m);
  m = msg_with("main", bundle_of("subtitleSize", "3", 2000, "aaaaaaaa")); profsync_take(m, &rep); cJSON_Delete(m);
  m = msg_with("main", bundle_of("subtitleSize", "4", 2000, "bbbbbbbb")); profsync_take(m, &rep); cJSON_Delete(m);
  m = msg_with("main", bundle_of("subtitleSize", "3", 2000, "aaaaaaaa")); profsync_take(m, &rep); cJSON_Delete(m);
  CHECK(!strcmp(store_get("subtitleSize", ""), "4"), "equal revisions: the greater device wins, whatever came last");
  /* an extra profile not in use: its own file takes its values, main's untouched */
  m = msg_with(id, bundle_of("subsLang", "deu", 3000, "phone001")); profsync_take(m, &rep); cJSON_Delete(m);
  CHECK(!strcmp(store_get("subsLang", ""), "spa"), "another profile's value never lands on the one in use");
  profiles_use(id); wait_switch(); CHECK(!strcmp(store_get("subsLang", ""), "deu"), "it is in that profile's own file");
  /* the derived keys never travel */
  { cJSON *b = profsync_bundle(id); CHECK(b && !cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(b, "k"), "enableNextVideo"), "derived keys stay home"); cJSON_Delete(b); }
  profiles_use(PROF_MAIN); wait_switch();
  /* the library of an extra profile over the link */
  cJSON *items = cJSON_CreateArray();
  for (int i = 0; i < 60; i++) { cJSON *it = cJSON_CreateObject(); char t[32], mt[40]; snprintf(t, sizeof t, "tt%07d", i); snprintf(mt, sizeof mt, "2026-11-%02dT10:00:00.000Z", 1 + i % 28); cJSON_AddStringToObject(it, "_id", t); cJSON_AddStringToObject(it, "_mtime", mt); cJSON_AddStringToObject(it, "type", "movie"); cJSON_AddItemToArray(items, it); }
  { cJSON *h = cJSON_CreateObject(); cJSON_AddStringToObject(h, "_id", "origin:lib:x:tt1"); cJSON_AddStringToObject(h, "_mtime", "2027-01-01T00:00:00.000Z"); cJSON_AddItemToArray(items, h); }
  CHECK(profsync_plib_take(id, items) == 60, "an extra profile's titles taken (the hidden one not)"); CHECK(profsync_plib_take(id, items) == 0, "the same titles again: no change");
  CHECK(profsync_plib_take(PROF_MAIN, items) == 0, "never main's library over the link");
  cJSON *meta = profsync_plib_meta(id); CHECK(meta && cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(meta, "meta")) == 60, "its meta lists them");
  cJSON *none = cJSON_CreateArray(); cJSON *out = profsync_plib_items(id, none); CHECK(out && cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(out, "items")) == 50, "to a side that has none: 50 at a time");
  CHECK(!profsync_plib_items(id, cJSON_GetObjectItemCaseSensitive(meta, "meta")), "to a side that has them all: nothing");
  CHECK(!cJSON_GetArraySize(store_root_node("lib")) , "the account's real library untouched");
  cJSON_Delete(out); cJSON_Delete(none); cJSON_Delete(meta); cJSON_Delete(items);
}
/* the carrier (core/profcarry.c, part 6): off sends nothing; on, the list and each bundle written as hidden entries */
static pthread_mutex_t pmu = PTHREAD_MUTEX_INITIALIZER; static volatile int posts; static char lastBody[60000]; static NetCb getCb; static void *getUd;
unsigned net_post_json(const char *url, const char *json, NetCb cb, void *ud) { pthread_mutex_lock(&pmu); posts++; snprintf(lastBody, sizeof lastBody, "%s", json); if (strstr(url, "datastoreGet")) { getCb = cb; getUd = ud; } pthread_mutex_unlock(&pmu); return 1; }
struct cJSON *net_json(const unsigned char *b) { return cJSON_Parse((const char *)b); }
void net_json_free(struct cJSON *j) { cJSON_Delete(j); }
const char *sb_auth_key(void) { return store_get("authKey", NULL); }
int sb_signed_in(void) { return sb_auth_key() != NULL; }
const char *sb_user_id(void) { return "acct0007gggg"; }
int sb_hidden_id(const char *id) { return id && profcarry_ours(id); }
static int wait_posts(int want, int ms) { for (int i = 0; i < ms / 50; i++) { profcarry_tick(); if (posts >= want) { usleep(50 * 1000); return posts; } usleep(50 * 1000); } return posts; }
static void feed(const cJSON *items) { cJSON *o = cJSON_CreateObject(); cJSON_AddItemToObject(o, "result", cJSON_Duplicate(items, 1)); char *t = cJSON_PrintUnformatted(o); cJSON_Delete(o); getCb(200, (const unsigned char *)t, strlen(t), getUd); free(t); }
static void test_carry(void) {
  fresh(); seed_account("acct0007gggg"); profsync_init(); profiles_account_enter("acct0007gggg"); char id[12]; profiles_add("Lee", 9, 4, id, sizeof id);
  setenv("SB_PROFSYNC", "1", 1); posts = 0; wait_posts(1, 4000); CHECK(posts == 0 && !profcarry_on(), "a build without the secret: on, yet nothing written"); unsetenv("SB_PROFSYNC");
  { uint8_t sec[32]; for (int i = 0; i < 32; i++) sec[i] = (uint8_t)(200 - i); sbx_test_secret(sec); }
  setenv("SB_PROFSYNC", "0", 1); posts = 0; wait_posts(1, 1500); CHECK(posts == 0 && !profcarry_on(), "off: nothing written to the account"); unsetenv("SB_PROFSYNC");
  CHECK(profcarry_on(), "on by default"); CHECK(!store_root_get("profSync", NULL), "off: no key of its own");
  cJSON *pl = cJSON_CreateObject(); cJSON_AddStringToObject(pl, "x", "y"); cJSON *it = carry_wrap("prefs:abc", pl, "2026-11-18T10:00:00.000Z");
  const char *eid = it ? cJSON_GetObjectItemCaseSensitive(it, "_id")->valuestring : "", *en = it ? cJSON_GetObjectItemCaseSensitive(it, "name")->valuestring : "{";
  CHECK(it && strlen(eid) == 24 && !strchr(en, '{') && !strstr(en, "abc") && profcarry_ours(eid), "sealed: a keyed id, unreadable text");
  char nm[64]; cJSON *back = carry_unwrap(it, nm, sizeof nm); CHECK(back && !strcmp(cJSON_GetObjectItemCaseSensitive(back, "x")->valuestring, "y") && !strcmp(nm, "prefs:abc"), "the codec: sealed and back, its name inside");
  const cJSON *st = cJSON_GetObjectItemCaseSensitive(it, "state");
  CHECK(!strcmp(cJSON_GetObjectItemCaseSensitive(it, "type")->valuestring, "other") && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(it, "removed")) && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(it, "temp"))
        && cJSON_GetObjectItemCaseSensitive(it, "posterShape") && cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(st, "timeOffset")) && cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(st, "duration")), "a complete library item: other, removed, not temp, a full state");
  cJSON_Delete(back); cJSON_Delete(pl); cJSON_Delete(it);
  { cJSON *e = carry_wrap("prefs:abc", NULL, "2026-11-18T10:00:00.000Z"); CHECK(e && !carry_unwrap(e, NULL, 0), "an emptied entry carries nothing"); cJSON_Delete(e); }
  setenv("SB_PROFSYNC", "1", 1); posts = 0; wait_posts(1, 5000); CHECK(posts == 0, "nothing written before the account's own entries were read"); /* (a start that wrote first put this device's list over the account's) */
  profcarry_fetch(); /* (the library's first answer: no entries of ours there, nothing to read) */ posts = 0; wait_posts(1, 8000);
  CHECK(posts == 1 && strstr(lastBody, "\"type\":\"other\"") && !strstr(lastBody, "origin:") && !strstr(lastBody, "prefs") && !strstr(lastBody, "profiles") && !strstr(lastBody, id) && !strstr(lastBody, "Lee"), "on: written once after the quiet, nothing readable on the wire");
  posts = 0; wait_posts(1, 3000); CHECK(posts == 0, "on, nothing changed: nothing written again");
  /* entries from before the seal: read, merged, written sealed, emptied */
  profcarry_seen("origin:profiles", 1000); profcarry_fetch(); CHECK(getCb != NULL, "the old entry asked for");
  { cJSON *lst = profiles_list_json(); cJSON *rec = cJSON_Parse("{\"id\":\"kimkimki\",\"name\":\"Kim\",\"face\":{\"s\":3,\"p\":2},\"ord\":5,\"r\":5,\"by\":\"zzzzzzzz\"}"); cJSON_AddItemToArray(lst, rec);
    cJSON *payload = cJSON_CreateObject(); cJSON_AddNumberToObject(payload, "v", 1); cJSON_AddItemToObject(payload, "list", lst); char *txt = cJSON_PrintUnformatted(payload); cJSON_Delete(payload);
    cJSON *items = cJSON_CreateArray(); cJSON *old = cJSON_CreateObject(); cJSON_AddStringToObject(old, "_id", "origin:profiles"); cJSON_AddStringToObject(old, "name", txt); cJSON_AddStringToObject(old, "type", "other"); cJSON_AddItemToArray(items, old); free(txt);
    posts = 0; feed(items); cJSON_Delete(items); }
  CHECK(profiles_get("kimkimki") != NULL, "an old plain entry merged");
  wait_posts(1, 8000);
  CHECK(posts == 1 && strstr(lastBody, "\"_id\":\"origin:profiles\",\"name\":\"\"") && !strstr(lastBody, "Kim"), "then written sealed, and the old one emptied");
  /* a sealed entry read back (on the worker) */
  { cJSON *lst = profiles_list_json(); cJSON *rec = cJSON_Parse("{\"id\":\"annannan\",\"name\":\"Ann\",\"face\":{\"s\":4,\"p\":1},\"ord\":6,\"r\":5,\"by\":\"zzzzzzzz\"}"); cJSON_AddItemToArray(lst, rec);
    cJSON *payload = cJSON_CreateObject(); cJSON_AddNumberToObject(payload, "v", 1); cJSON_AddItemToObject(payload, "list", lst);
    cJSON *sealed = carry_wrap("profiles", payload, "2026-11-19T10:00:00.000Z"); cJSON_Delete(payload);
    const char *sid = cJSON_GetObjectItemCaseSensitive(sealed, "_id")->valuestring; profcarry_seen(sid, 2000); profcarry_fetch();
    cJSON *items = cJSON_CreateArray(); cJSON_AddItemToArray(items, sealed); feed(items); cJSON_Delete(items);
    for (int i = 0; i < 40 && !profiles_get("annannan"); i++) { profcarry_tick(); usleep(50 * 1000); } }
  CHECK(profiles_get("annannan") != NULL, "a sealed entry opened and merged");
  /* another account's entry: not ours, never opened */
  { cJSON *pl2 = cJSON_CreateObject(); cJSON_AddStringToObject(pl2, "x", "y"); cJSON *e = carry_wrap("prefs:zz", pl2, "2026-11-19T10:00:00.000Z"); char eid2[32]; snprintf(eid2, sizeof eid2, "%s", cJSON_GetObjectItemCaseSensitive(e, "_id")->valuestring);
    sbx_account("someone-else"); CHECK(!sbx_is_ours(eid2) && !carry_unwrap(e, NULL, 0), "another account: not ours, does not open"); sbx_account("acct0007gggg"); cJSON_Delete(e); cJSON_Delete(pl2); }
  unsetenv("SB_PROFSYNC");
}

/* the sets (dismissals, per-show choices): entry by entry, tombstones, twice = once */
static cJSON *item4(const char *k, cJSON *v, long long r, const char *by) { cJSON *a = cJSON_CreateArray(); cJSON_AddItemToArray(a, cJSON_CreateString(k)); cJSON_AddItemToArray(a, v ? v : cJSON_CreateNull()); cJSON_AddItemToArray(a, cJSON_CreateNumber((double)r)); cJSON_AddItemToArray(a, cJSON_CreateString(by)); return a; }
static void test_sets(void) {
  fresh(); seed_account("acct0008hhhh"); profsync_init(); profiles_account_enter("acct0008hhhh"); char id[12]; profiles_add("Ann", 3, 1, id, sizeof id);
  /* a dismissal made here gets a revision and is listed */
  cJSON *cw = cJSON_CreateObject(); cJSON *o = cJSON_AddObjectToObject(cw, "tt0944947"); cJSON_AddStringToObject(o, "lw", "2026-11-01T00:00:00.000Z"); cJSON_AddNumberToObject(o, "at", 1.7e9); store_set_node("cwHide", cw);
  cJSON *m = profsync_set_meta(PROF_MAIN); const cJSON *row = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(m, "meta"), 0);
  CHECK(row && !strcmp(cJSON_GetArrayItem(row, 0)->valuestring, "cwHide\ttt0944947") && cJSON_GetArrayItem(row, 1)->valuedouble > 0, "a dismissal made here: listed with its revision");
  cJSON *none = cJSON_CreateArray(); cJSON *out = profsync_set_items(PROF_MAIN, none); CHECK(out && cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(out, "items")) == 1, "to a side that lacks it: sent, its own data with it");
  CHECK(!profsync_set_items(PROF_MAIN, cJSON_GetObjectItemCaseSensitive(m, "meta")), "to a side that has it: nothing"); cJSON_Delete(out); cJSON_Delete(m);
  /* from the phone, for Ann (not in use): her file takes it, twice = once */
  cJSON *items = cJSON_CreateArray(); cJSON *d = cJSON_CreateObject(); cJSON_AddStringToObject(d, "lw", "x"); cJSON_AddNumberToObject(d, "at", 5);
  cJSON_AddItemToArray(items, item4("cwHide\ttt1", d, 9000, "phone001")); cJSON_AddItemToArray(items, item4("twPbDrop\t123", cJSON_CreateTrue(), 9001, "phone001")); cJSON_AddItemToArray(items, item4("upHide\ttt2:1:3", cJSON_CreateNumber(1.8e9), 9002, "phone001"));
  CHECK(profsync_set_take(id, items) == 3, "Ann's three entries taken"); CHECK(profsync_set_take(id, items) == 0, "the same again: no change");
  CHECK(!cJSON_GetObjectItemCaseSensitive(store_node("cwHide"), "tt1"), "never on the one in use");
  /* a tombstone from the phone takes it away; the stale dismissal after it does not bring it back */
  cJSON *t1 = cJSON_CreateArray(); cJSON_AddItemToArray(t1, item4("cwHide\ttt1", NULL, 9500, "phone001")); CHECK(profsync_set_take(id, t1) == 1, "un-dismissed elsewhere: gone here");
  CHECK(profsync_set_take(id, items) == 0, "the older dismissal arriving late: stays gone");
  profiles_use(id); wait_switch(); CHECK(!cJSON_GetObjectItemCaseSensitive(store_node("cwHide"), "tt1") && cJSON_IsArray(store_node("twPbDrop")) && cJSON_GetArraySize(store_node("twPbDrop")) == 1, "in Ann's own file: the list as an array again");
  /* taken away here: a tombstone that travels */
  store_set_node("upHide", cJSON_CreateObject()); cJSON *mm = profsync_set_meta(id); int tomb = 0; const cJSON *e; cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(mm, "meta")) if (!strcmp(cJSON_GetArrayItem(e, 0)->valuestring, "upHide\ttt2:1:3") && cJSON_GetArrayItem(e, 1)->valuedouble > 9002) tomb = 1;
  CHECK(tomb, "removed here: a newer tombstone listed");
  cJSON *rm = cJSON_CreateArray(); cJSON *rr = cJSON_CreateArray(); cJSON_AddItemToArray(rr, cJSON_CreateString("upHide\ttt2:1:3")); cJSON_AddItemToArray(rr, cJSON_CreateNumber(9002)); cJSON_AddItemToArray(rr, cJSON_CreateString("phone001")); cJSON_AddItemToArray(rm, rr);
  cJSON *oi = profsync_set_items(id, rm); int sentNull = 0; cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(oi, "items")) if (cJSON_IsNull(cJSON_GetArrayItem(e, 1))) sentNull = 1;
  CHECK(sentNull, "a side that still has it: told it is gone");
  cJSON_Delete(oi); cJSON_Delete(rm); cJSON_Delete(mm); cJSON_Delete(t1); cJSON_Delete(items); cJSON_Delete(none);
  /* Taste's marks (core/taste.h): a person's set as the dismissals, entry by entry, a change of mark its own revision */
  { cJSON *mk = cJSON_CreateObject(), *o2 = cJSON_AddObjectToObject(mk, "tt0111161"); cJSON_AddNumberToObject(o2, "m", 3); cJSON_AddStringToObject(o2, "ty", "movie"); cJSON_AddNumberToObject(o2, "t", 1.7e9); store_set_node("tasteMarks", mk);
    cJSON *m2 = profsync_set_meta(id); int listed = 0; const cJSON *e2; cJSON_ArrayForEach(e2, cJSON_GetObjectItemCaseSensitive(m2, "meta")) if (!strcmp(cJSON_GetArrayItem(e2, 0)->valuestring, "tasteMarks\ttt0111161")) listed = 1;
    CHECK(listed, "a mark made here: listed with its revision"); cJSON_Delete(m2);
    cJSON *v = cJSON_CreateObject(); cJSON_AddNumberToObject(v, "m", 1); cJSON_AddStringToObject(v, "ty", "movie"); cJSON_AddNumberToObject(v, "t", 1.8e9);
    cJSON *it2 = cJSON_CreateArray(); cJSON_AddItemToArray(it2, item4("tasteMarks\ttt0111161", v, 99000, "phone001")); CHECK(profsync_set_take(id, it2) == 1, "a newer mark from the phone: taken");
    CHECK(profsync_set_take(id, it2) == 0, "the same again: no change");
    const cJSON *now = cJSON_GetObjectItemCaseSensitive(store_node("tasteMarks"), "tt0111161"); CHECK(now && cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(now, "m")) == 1, "the mark is now Not for me");
    cJSON *t3 = cJSON_CreateArray(); cJSON_AddItemToArray(t3, item4("tasteMarks\ttt0111161", NULL, 99500, "phone001")); CHECK(profsync_set_take(id, t3) == 1, "taken away elsewhere: gone here");
    CHECK(profsync_set_take(id, it2) == 0, "the older mark arriving late: stays gone"); cJSON_Delete(it2); cJSON_Delete(t3); }
  profiles_use(PROF_MAIN); wait_switch();
}

/* 5 an account across every device: two devices adding at once make more; every one shows the same 5 (main, then
   the order they were made in), the others kept and back when one goes */
static void test_cap(void) {
  fresh(); seed_account("acct0009cap0"); profiles_account_enter("acct0009cap0");
  cJSON *l = cJSON_CreateArray(); const char *ids[7] = { "main", "aaaa0001", "aaaa0002", "aaaa0003", "bbbb0001", "bbbb0002", "bbbb0003" }; int ords[7] = { 0, 1, 2, 3, 4, 4, 5 };
  for (int i = 0; i < 7; i++) { cJSON *e = cJSON_CreateObject(); cJSON_AddStringToObject(e, "id", ids[i]); char nm[8]; snprintf(nm, sizeof nm, "P%d", i); cJSON_AddStringToObject(e, "name", nm); cJSON_AddNumberToObject(e, "ord", ords[i]); cJSON_AddNumberToObject(e, "r", 10 + i); cJSON_AddStringToObject(e, "by", "dev1"); cJSON_AddItemToArray(l, e); }
  profiles_merge(l);
  CHECK(profiles_count() == 5, "seven merged in: five shown");
  CHECK(!strcmp(profiles_at(0)->id, "main") && !strcmp(profiles_at(4)->id, "bbbb0001"), "the same five on every device: main, then by order (ties by id)");
  char tmp[12]; CHECK(!profiles_add("Extra", 1, 1, tmp, sizeof tmp), "no more added past five");
  cJSON *d = cJSON_CreateArray(); cJSON *e = cJSON_CreateObject(); cJSON_AddStringToObject(e, "id", "aaaa0002"); cJSON_AddStringToObject(e, "name", "P2"); cJSON_AddNumberToObject(e, "ord", 2); cJSON_AddNumberToObject(e, "r", 99); cJSON_AddStringToObject(e, "by", "dev1"); cJSON_AddNumberToObject(e, "del", 1); cJSON_AddItemToArray(d, e);
  profiles_merge(d);
  CHECK(profiles_count() == 5 && !strcmp(profiles_at(4)->id, "bbbb0002"), "one deleted: the next one held back comes in");
  cJSON_Delete(l); cJSON_Delete(d); }
/* addons on and off are a person's (2026-11-26): the device's values became main's, a profile made later copies its
   maker's, one made before takes main's on its first use, each profile's own, carried to its other devices */
static void test_addons(void) {
  fresh(); seed_account("acct0009aaaa"); store_set("adOn_com.a", "false"); profsync_init(); profiles_account_enter("acct0009aaaa"); /* (set before the account: today's device value) */
  CHECK(!strcmp(store_get("adOn_com.a", ""), "false") && !strcmp(store_root_get("adOn_com.a", ""), "false"), "the device's old value became main's");
  char b[12]; CHECK(profiles_add("Bea", 3, 1, b, sizeof b), "a profile made");
  profiles_use(b); wait_switch(); CHECK(!strcmp(store_get("adOn_com.a", ""), "false"), "a profile made later copied its maker's");
  store_set("adOn_com.a", "true"); CHECK(!strcmp(store_get("adOn_com.a", ""), "true") && !strcmp(store_root_get("adOn_com.a", ""), "false"), "on for B: main's untouched");
  profiles_use(PROF_MAIN); wait_switch(); CHECK(!strcmp(store_get("adOn_com.a", ""), "false"), "off for A (main), on for B");
  /* a profile from before this build (its file has no addons): main's on its first use */
  char c[12]; profiles_add("Cal", 4, 2, c, sizeof c); char cf[1200]; profiles_file_of(c, cf, sizeof cf); { FILE *f = fopen(cf, "wb"); fputs("{\"subsLang\":\"eng\"}", f); fclose(f); }
  store_set("adOn_com.b", "false"); profiles_use(c); wait_switch();
  CHECK(!strcmp(store_get("adOn_com.a", ""), "false") && !strcmp(store_get("adOn_com.b", ""), "false"), "an older profile takes main's values on first use");
  store_set("adOn_com.b", "true"); profiles_use(PROF_MAIN); wait_switch(); profiles_use(c); wait_switch(); CHECK(!strcmp(store_get("adOn_com.b", ""), "true"), "and only once: its own choice kept after");
  profiles_use(PROF_MAIN); wait_switch();
  /* carried: main's switch travels with a revision; a newer one from another device is taken, an older one not */
  store_set("adOn_com.a", "true"); store_set("adOn_com.a", "false");
  { cJSON *bb = profsync_bundle(PROF_MAIN); const cJSON *ad = cJSON_GetObjectItemCaseSensitive(bb, "addons"), *e = cJSON_GetObjectItemCaseSensitive(ad, "com.a");
    CHECK(cJSON_IsArray(e) && !strcmp(cJSON_GetArrayItem(e, 0)->valuestring, "false") && cJSON_GetArrayItem(e, 1)->valuedouble > 0, "main's switch in its bundle, with a revision"); cJSON_Delete(bb); }
  cJSON *nb = bundle_of("subsLang", "eng", 1, "phone001"); cJSON *ad = cJSON_AddObjectToObject(nb, "addons"), *t = cJSON_CreateArray();
  cJSON_AddItemToArray(t, cJSON_CreateString("true")); cJSON_AddItemToArray(t, cJSON_CreateNumber(900000)); cJSON_AddItemToArray(t, cJSON_CreateString("phone001")); cJSON_AddItemToObject(ad, "com.a", t);
  cJSON *m = msg_with(PROF_MAIN, nb); int rep = 0; profsync_take(m, &rep); cJSON_Delete(m);
  CHECK(!strcmp(store_get("adOn_com.a", ""), "true"), "switched back on elsewhere (newer): taken here");
  nb = bundle_of("subsLang", "eng", 1, "phone001"); ad = cJSON_AddObjectToObject(nb, "addons"); t = cJSON_CreateArray();
  cJSON_AddItemToArray(t, cJSON_CreateString("false")); cJSON_AddItemToArray(t, cJSON_CreateNumber(5)); cJSON_AddItemToArray(t, cJSON_CreateString("phone001")); cJSON_AddItemToObject(ad, "com.a", t);
  m = msg_with(PROF_MAIN, nb); rep = 0; profsync_take(m, &rep); cJSON_Delete(m);
  CHECK(!strcmp(store_get("adOn_com.a", ""), "true") && rep == 1, "an older switch: ours stays and is told back");
  /* another profile's switch over the link lands in its own file */
  nb = bundle_of("subsLang", "eng", 1, "phone001"); ad = cJSON_AddObjectToObject(nb, "addons"); t = cJSON_CreateArray();
  cJSON_AddItemToArray(t, cJSON_CreateString("false")); cJSON_AddItemToArray(t, cJSON_CreateNumber(950000)); cJSON_AddItemToArray(t, cJSON_CreateString("phone001")); cJSON_AddItemToObject(ad, "com.a", t);
  m = msg_with(b, nb); profsync_take(m, &rep); cJSON_Delete(m);
  CHECK(!strcmp(store_get("adOn_com.a", ""), "true"), "B's switch never lands on main");
  profiles_use(b); wait_switch(); CHECK(!strcmp(store_get("adOn_com.a", ""), "false"), "it reached B's own file");
  profiles_use(PROF_MAIN); wait_switch();
  /* through the account: B's bundle sealed as its entry, opened on another device, taken there */
  { cJSON *bb = profsync_bundle(b); char nm[64]; char en[40]; snprintf(en, sizeof en, "prefs:%s", b); cJSON *it = carry_wrap(en, bb, "2026-11-26T10:00:00.000Z"); cJSON *back = it ? carry_unwrap(it, nm, sizeof nm) : NULL;
    const cJSON *ad2 = back ? cJSON_GetObjectItemCaseSensitive(back, "addons") : NULL, *e2 = ad2 ? cJSON_GetObjectItemCaseSensitive(ad2, "com.a") : NULL;
    CHECK(e2 && !strcmp(cJSON_GetArrayItem(e2, 0)->valuestring, "false"), "B's switch sealed for the account and opened again");
    profiles_use(b); wait_switch(); store_set("adOn_com.a", "true"); profiles_use(PROF_MAIN); wait_switch(); /* (this device moves on) */
    int ch = back ? profsync_merge_bundle(b, back, NULL) : 0; profiles_use(b); wait_switch();
    CHECK(ch == 0 && !strcmp(store_get("adOn_com.a", ""), "true"), "an older entry from the account never undoes a newer switch here");
    cJSON_Delete(back); cJSON_Delete(it); cJSON_Delete(bb); profiles_use(PROF_MAIN); wait_switch(); } }
int main(void) {
  snprintf(dir, sizeof dir, "%s/sb-profiles-test-%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
  test_rule1(); test_routing(); test_lock(); test_merge(); test_parking(); test_recovery(); test_sync(); test_sets(); test_carry(); test_cap(); test_addons();
  char cmd[700]; snprintf(cmd, sizeof cmd, "rm -rf %s", dir); if (system(cmd)) {}
  printf(fails ? "%d of %d checks FAILED\n" : "all ok (%d checks)\n", fails ? fails : checks, checks); return fails ? 1 : 0;
}
