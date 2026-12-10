/* Clownsec Big Top: the player's side of the moflex media server (github.com/brainphreak/
 * clownsec-bigtop). Finds a server on the network, lists its libraries / shows / episodes, and
 * gives the player a "bigtop:" path per video that opens as a stream from the server. */
#ifndef BIGTOP_H
#define BIGTOP_H

#include <stdio.h>

typedef struct {
    char url[128];       /* "http://192.168.1.20:32500" */
    char name[64];
    char id[24];         /* the server's own id: survives an address change */
    char client[32];     /* this console's id, for per-console watch progress */
    char key[40];        /* remote access key ("" at home): Big Top asks for it from outside */
} BtCfg;
int  bt_cfg_load(BtCfg *c);           /* 1 = a server is set up (also makes its key the one sent) */
/* The access key every Big Top request carries ("" = none); bt_add_key appends it to a URL. */
void bt_set_key(const char *key);
void bt_add_key(char *url, size_t cap);
/* the HTTP status of the last request (401: needs the key, 403: remote access off, 429: too many
 * wrong keys; -1: unreachable) */
long bt_last_code(void);
void bt_cfg_save(const BtCfg *c);

/* one row of a list: library, movie, show, season or episode */
typedef struct {
    char type[16];       /* "lib" "movie" "show" "season" "episode" "group" (a film + its extras;
                          * episodes = how many extras) */
    char id[40];
    char title[96];
    int  year, runtime, is3d, poster, season, episode, episodes, seen, watched, super;
    long long pos, size;          /* resume point (ms), file size */
    char genres[96];
    char summary[420];
    int  stream;                  /* not moflex (MP4/MKV/AVI...): the server transcodes it -> stream_play */
    long long dur;                /* stream: length in ms */
    char layout[8];               /* stream 3D: "hsbs" / "fsbs" */
    char fmt[8];                  /* the file's container: "MOFLEX", "MP4", "MKV", ... */
    char kind[16];                /* a movie's type: "movie" / "short" / "musicvideo" (shows: type "show") */
    int  conv3d;                  /* a 2D stream Big Top can convert to 3D as it plays (fmt 3) */
    int  live;                    /* mirroring: a live picture -- no end, no seeking, no resume point */
    int  mouse;                   /* mirroring: the 3DS can steer the computer's mouse ... */
    char token[40];               /* ... with this token (fresh from bt_item) */
    char party[8];                /* Watching together: the party's code (join it: play in step) */
} BtItem;

/* a streamed video's tracks (GET /api/items/<id>) */
typedef struct {
    int  n_audio, audio_def;
    char alang[8][8], aname[8][48];
    int  n_burn;                  /* picture subtitles the server can burn in */
    char bname[8][48];
    char err[160];                /* why it can't stream now ("needs FFmpeg..."), "" = it can */
} BtTracks;
int  bt_tracks(const BtCfg *c, const char *id, BtTracks *t);
/* a request from any thread (no buttons read, no shared state): method "GET" / "POST" / "DELETE",
 * body JSON or NULL; the reply in *out (free it). Returns the HTTP status, -1 unreachable. */
long bt_call(const BtCfg *c, const char *method, const char *path, const char *body, char **out);     /* 1 = read */
/* The transcoded stream from at_ms: MPEG-TS of H.264 + AAC. fmt = the player's layout (non-zero:
 * a 3D-sized frame); audio / burn = track indexes (-1 = default / none). */
#include "httpstream.h"
HttpStream *bt_stream_open(const BtCfg *c, const char *id, long long at_ms, int fmt, int audio, int burn);

typedef struct { char url[128]; char name[64]; char id[24]; char version[24];
                 int conv3d, conv3d_old, conv3d_new; /* 2D to 3D: can be asked for / recommended per 3DS kind */
} BtServer;

/* Ask the network who runs Big Top (UDP broadcast); answers collected for wait_ms. */
int  bt_discover(BtServer *out, int max, int wait_ms);
/* Is there a Big Top at url? Fills info. 1 = yes. */
int  bt_ping(const char *url, BtServer *info);
/* B cancels a request the screen is waiting on: fn returns 1 when it was pressed (main thread only).
 * bt_cancelled() says whether the last request on the main thread ended that way. */
void bt_set_cancel(int (*fn)(void));
int  bt_cancelled(void);

int  bt_libraries(const BtCfg *c, BtItem **out);                 /* count, or -1 (bt_error) */
/* path: "/api/libraries/<id>", "/api/shows/<id>" (its seasons), "/api/shows/<id>/seasons/<n>",
 * "/api/groups/<id>" (a film and its extras) */
int  bt_list(const BtCfg *c, const char *path, BtItem **out);
int  bt_item(const BtCfg *c, const char *id, BtItem *out);       /* fresh details (resume point) */
const char *bt_error(void);
/* the next request may take this long (seconds): a YouTube search, the first time Big Top fetches yt-dlp */
void bt_set_timeout(long sec);

void bt_poster_url(const BtCfg *c, const BtItem *it, int w, int h, char *out, int cap);

/* Where this console is in a video ("playing" / "paused" / "stopped"); blocking, call off the UI. */
void bt_progress(const BtCfg *c, const char *item_id, long long pos_ms, long long dur_ms, const char *state);
void bt_watched(const BtCfg *c, const char *item_id, int on);

/* sidecar subtitle files next to the video on the server ("Movie.en.srt" -> label "en") */
typedef struct { int n; char label[48]; char ext[8]; int forced; } BtSub;
int  bt_subs(const BtCfg *c, const char *item_id, BtSub *out, int max);   /* count, -1 */
int  bt_sub_download(const BtCfg *c, const char *item_id, int n, const char *dest);   /* 1 = saved */

/* The player's path for an item: "bigtop:/<server id>/<item id>/<title>.moflex" -- the title so
 * the playback screen and the per-video settings read right. */
void bt_media_path(const BtCfg *c, const BtItem *it, const char *title, char *out, int cap);
/* moflex_set_open_hook target: opens a bigtop: path as a stream from the server set up. */
FILE *bt_open_media(const char *path);
/* Live moflex (an MP4/MKV the server encodes as it plays, for an Old 3DS): until disarmed, opening
 * this item's bigtop: path opens /stream.moflex from start_ms instead of the file. fmt: 0 2D,
 * 1 full side-by-side, 2 half side-by-side. */
void bt_live_arm(const char *item_id, int fmt, long long dur_ms, long long start_ms);
void bt_live_disarm(void);
extern char bt_url_extra[64];
/* the item id inside a bigtop: path ("" if it isn't one) */
void bt_path_item(const char *path, char *id, int cap);

#endif
