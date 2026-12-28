/* Continue Watching and addon renewal through the real Stremio helpers.
   Use only in-memory fixture state and a captured (never sent) request. */
#include "core/stremio.h"
#include "core/store.h"
#include "core/net.h"
#include "core/profiles.h"
#include "core/forcedsubs.h"
#include "cJSON.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define VID "tt123:1:2"
#define BASE "https://addon.test/config/manifest.json?test=1"
#define DIRECT "https://cdn.test/media.mkv?old"
#define NEW "https://cdn.test/media.mkv?new"
#define HINTS "\"behaviorHints\":{\"filename\":\"movie.mkv\",\"videoSize\":90000000000,\"videoHash\":\"fixture\"}"
#define CHOICE "{\"url\":\"" NEW "\"," HINTS "}"

static cJSON *state;
static const char *profile = "a";
static NetCb callback;
static void *context;
static Stream selected;
static int replies, disabled;

cJSON *store_node(const char *key) { return cJSON_GetObjectItemCaseSensitive(state, key); }
void store_set_node(const char *key, cJSON *v) {
  if (store_node(key) == v) return;
  cJSON_DeleteItemFromObjectCaseSensitive(state, key);
  cJSON_AddItemToObject(state, key, v);
}
const char *store_get(const char *key, const char *def) {
  return disabled && !strcmp(key, "adOn_fixture") ? "false" : def;
}
const char *profiles_active(void) { return profile; }
int forcedsubs_entry(const cJSON *e, const char *label) { (void)e; (void)label; return 0; }
cJSON *net_json(const unsigned char *p) { return cJSON_Parse((const char *)p); }
void net_json_free(cJSON *j) { cJSON_Delete(j); }
unsigned net_get_timeout(const char *url, int ms, NetCb cb, void *ud) {
  assert(!callback && ms == 12000);
  assert(!strcmp(url, "https://addon.test/config/stream/series/tt123%3A1%3A2.json?test=1"));
  callback = cb; context = ud; return 1;
}
unsigned net_get_source(const char *url, int ms, NetCb cb, void *ud) { (void)url; (void)ms; (void)cb; (void)ud; return 0; }
unsigned net_get_slow_cancel(const char *url, int ms, NetCb cb, void *ud) { (void)url; (void)ms; (void)cb; (void)ud; return 0; }
void net_cancel(unsigned id) { (void)id; }
void net_cur_timing(unsigned *waitMs, unsigned *runMs) { if (waitMs) *waitMs = 0; if (runMs) *runMs = 0; }
static void done(const Stream *renewed, void *tag) {
  assert(tag == &replies);
  replies++; memset(&selected, 0, sizeof selected);
  if (renewed) selected = *renewed;
}
static void complete(int status, const char *payload, int match) {
  int before = replies;
  assert(callback);
  callback(status, (const unsigned char *)payload, strlen(payload), context);
  callback = NULL; context = NULL;
  assert(replies == before + 1);
  if (match) assert(!strcmp(selected.url, NEW));
  else assert(!selected.url[0]);
}
static int renew(const Stream *s) {
  return sb_renew_stream("series", VID, s, done, &replies);
}

int main(void) {
  state = cJSON_Parse("{\"user\":{\"_id\":\"A\"},\"addons\":[{\"transportUrl\":\"" BASE
                      "\",\"manifest\":{\"id\":\"fixture\",\"name\":\"Fixture\",\"resources\":[\"stream\"],"
                      "\"types\":[\"series\"]}}]}");
  assert(state);
  Stream original = {0}, s, tmp;
  strcpy(original.addon, "Fixture"); strcpy(original.filename, "movie.mkv");
  strcpy(original.url, DIRECT); strcpy(original.hash, "fixture"); original.size = 90000000000.;
  sb_remember_stream("tt123", VID, &original);
  assert(!sb_resume_stream("tt123", "tt123:1:3", &tmp));
  assert(sb_resume_stream("tt123", VID, &s));
  assert(!strcmp(s.url, DIRECT) && !strcmp(s.filename, original.filename) && s.size == original.size);
  assert(!strcmp(sb_stream_transport(s.addon), BASE));
  const char *good = "{\"streams\":[" CHOICE "]}";
  assert(renew(&s)); complete(200, good, 1);
  sb_remember_stream("tt123", VID, &selected);
  assert(sb_resume_stream("tt123", VID, &tmp) && !strcmp(tmp.url, NEW));
  assert(renew(&tmp)); complete(200, good, 0);
  assert(renew(&s)); complete(200, "{\"streams\":[" CHOICE "," CHOICE "]}", 0);
  assert(renew(&s)); complete(200, "{\"streams\":[{\"url\":\"http://127.0.0.1/file\"," HINTS "}]}", 0);
  assert(renew(&s)); complete(200, "{\"streams\":[{\"url\":\"" NEW "\",\"behaviorHints\":{\"filename\":\"other\"}}]}", 0);
  assert(renew(&s)); complete(503, "", 0);
  assert(renew(&s)); profile = "kid"; complete(200, good, 0); profile = "a";
  assert(renew(&s)); disabled = 1; complete(200, good, 0);
  assert(!sb_resume_stream("tt123", VID, &tmp) && !renew(&s)); disabled = 0;
  assert(renew(&s)); store_set_node("user", cJSON_Parse("{\"_id\":\"B\"}")); complete(200, good, 0);
  assert(!sb_resume_stream("tt123", VID, &tmp));
  store_set_node("user", cJSON_Parse("{\"_id\":\"A\"}"));
  cJSON *a = sb_addons(), *ad = cJSON_GetArrayItem(a, 0);
  assert(renew(&s));
  cJSON_ReplaceItemInObjectCaseSensitive(ad, "transportUrl", cJSON_CreateString("https://different.test/manifest.json"));
  complete(200, good, 0);
  assert(!sb_resume_stream("tt123", VID, &tmp));
  cJSON_AddItemToArray(a, cJSON_Duplicate(ad, 1));
  cJSON_ReplaceItemInObjectCaseSensitive(ad, "transportUrl", cJSON_CreateString(BASE));
  assert(!sb_stream_transport("Fixture") && !renew(&s));
  cJSON_Delete(state);
  puts("passed Continue Watching selection, addon query, renewal, ambiguity and account/profile/config guards");
  return 0;
}
