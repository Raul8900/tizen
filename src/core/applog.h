/* The app's own log: every line written to stderr (the existing fprintf calls, untouched) still goes where it
   went (the terminal on the Mac, /tmp/<appid>.log on the TV) and is also kept, scrubbed, in a small rotating
   file in the data folder plus the last lines in memory. Settings > About > Share logs seals that and shows the code that finds it. */
#ifndef SB_APPLOG_H
#define SB_APPLOG_H
#include <stddef.h>

/* the platform calls this once, as early as it knows the data folder */
void  applog_start(const char *dataDir);
/* the bundle as shared, before the sharing scrub: device lines and the last 400 app lines (malloc'd) */
char *applog_bundle(void);
/* Share logs: seals the bundle on a worker and leaves it on the relay (a share still running, or one made in
   the last 10 minutes, answers instead) */
int   applog_share_start(void);
/* what the viewer picked before sharing (crash, play, slow, subs, picture, menus, other) and the screen they were on
   (home, discover, library, detail, search, settings, player, live, other): set before applog_share_start; they go
   in the sealed text's first lines and with it to the relay */
void  applog_share_about(const char *reason, const char *screen);
void  applog_share_note(const char *note); /* the viewer's optional line (140 characters), before applog_share_start: the sealed text's first line, "note ..." */
/* 0 = still working, 1 = done (out: the 4-character code), -1 = failed (out: "net", "relay", "seal") */
int   applog_share_state(char *out, size_t cap);
void  applog_os_label(char *out, size_t cap); /* "webOS 6.3.1" (or the device), for the relay's list */
void  applog_heartbeat(int front); /* every pass of the main loop (front: drawing in front, not behind): 15 s without one while in front writes a freeze record */
void  applog_line(const char *line); /* a line into the log whatever holds stderr now (the Java side's, a library's thread) */
long long applog_bytes_written(void);
#endif
