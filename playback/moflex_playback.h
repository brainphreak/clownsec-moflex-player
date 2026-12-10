/* Reusable native moflex (MobiClip 3D video + IMA-ADPCM audio) player.
 *
 * Drop-in: one call plays a .moflex to the top screen in stereoscopic 3D with
 * audio, returning when the file ends or the user backs out.
 *
 * Caller requirements (do these ONCE at app startup, not per file):
 *   gfxInitDefault();
 *   ndspInit();            // if you want audio; moflex_play uses channel 0
 * moflex_play() sets the top screen to RGB565 + enables 3D itself.
 */
#ifndef MOFLEX_PLAYBACK_H
#define MOFLEX_PLAYBACK_H

typedef enum {
    MOFLEX_QUIT_BACK = 0,   /* user pressed B/START -> return to your menu   */
    MOFLEX_QUIT_EXIT = 1,   /* aptMainLoop() ended -> your app should exit   */
    MOFLEX_EOF       = 2,   /* file played to the end                        */
    MOFLEX_QUIT_OPEN = 3,   /* user tapped OPEN -> host should open the browser */
    MOFLEX_QUIT_MAIN = 4,   /* (unused) kept for ABI stability                 */
    MOFLEX_QUIT_MANAGE = 5, /* user tapped MANAGE -> the manage browser        */
    MOFLEX_QUIT_ADD  = 6,   /* user tapped ADD VIDEO -> the add-video menu     */
    MOFLEX_ERROR     = -1   /* open/decode error                            */
} MoflexResult;

/* Plays path (e.g. "sdmc:/movie.moflex"). Blocking until done. Auto-resumes from
 * the saved position and checkpoints it as it plays. */
MoflexResult moflex_play(const char *path);

/* A video path the hook recognises (e.g. "bigtop:/...") is opened by it -- any FILE*, such as a
 * network stream; for anything else it returns NULL and the file is opened from the card. */
#include <stdio.h>
void moflex_set_open_hook(FILE *(*fn)(const char *path));
/* For a slow source's wait loop (httpfile_set_wait_hook): drops a seek the viewer moved on from. */
int  moflex_seek_wait_hook(int poll);

/* Saved resume position (microseconds) for a movie, or 0 if none. */
long long moflex_resume_get(const char *path);

/* Same, but for a specific embedded video inside a CIA (by its byte offset). */
long long moflex_resume_at(const char *path, long long off);

/* Forget the saved position (used by the "start from beginning" choice). */
void moflex_resume_clear(const char *path);
/* Settings > Screens off after: paused playback left alone this long turns both screens off (0 = never). */
void moflex_set_idle_off_ms(unsigned ms);
/* The player's battery menu changes that same setting through this: dir -1/+1 steps it (and saves
 * it), 0 only asks; returns the setting's name ("5 MIN", "NEVER"). */
void moflex_set_idle_step_hook(const char *(*fn)(int dir));
/* Big Top 2D to 3D: VIDEO > Format offers "2D -> 3D" (fmt 3). 0 = not, 1 = yes, 2 = yes but the
 * server tested too slow (shown with a warning). Set before playing a Big Top video, 0 after. */
void moflex_conv3d_set(int v);
void moflex_live_set(int on);   /* the next playback is a live picture (Big Top mirroring) */
/* Watching together (Big Top party): set before playing, NULL after. tick runs each frame with
 * where this 3DS is, whether it plays and whether it is loading (the party waits for it), and
 * answers MOFLEX_PARTY_* flags; local is told when the viewer here plays, pauses or seeks. */
#define MOFLEX_PARTY_PLAY 1   /* set playing to *play */
#define MOFLEX_PARTY_SEEK 2   /* go to *seek_us, then play or not as *play says */
void moflex_party_set(int (*tick)(long long cur_us, int playing, int loading, long long *seek_us, int *play),
                      void (*local)(int playing, long long pos_us));
/* Big Top mirroring: its own bottom screen (status, 2D / 2D->3D / SBS 3D) and the circle pad as the
 * computer's mouse. host/token from the server (token "" or mouse 0: no mouse). */
void mirror_setup(const char *host, const char *token, int mouse, int can_conv, const char *title);
void mirror_off(void);
int  mirror_active(void);
void mirror_set_mode(int fmt);
void mirror_stats(float fps, float buffered_s);
int  mirror_game(void);       /* the GAME button is on: least delay (stream asks game=1) */
int  mirror_pad(void);
long long mirror_server_now(int *rtt);   /* Big Top's clock (Unix ms) for Game mode's picture age; 0 = not synced */        /* PAD is on: every button is the virtual controller's (no L+R lock) */
int  mirror_cursor(void);     /* the MOUSE button is on: the stream asks for the pointer (cursor=1) */
void mirror_keyboard(void);   /* between stream runs: the keyboard, if asked for (START / TYPE) */
#include <3ds.h>
int  mirror_input(u32 kd, u32 kh, const touchPosition *tp, int *mode_out);   /* 1 stop, 2 mode */
int  moflex_conv3d_get(void);   /* a saved "2D -> 3D" counts only while this is non-zero */
/* A Big Top stream's first reads: B gives up (the app turns it on around the open; the engine turns
 * it off once the film is playing). moflex_open_cancelled() = B ended the open. */
void moflex_open_cancellable(int on);
/* shown on the app's screen while a server video opens (step, and how long a read has waited) */
void moflex_set_status_hook(void (*fn)(const char *msg));
int  moflex_open_cancelled(void);

/* ---- shared with the MP4 player: one resume/volume/subtitle system across both formats ---- */
void  moflex_resume_save(const char *path, long long us);
float moflex_vol_get(void);          /* persisted playback volume (0.25..4.0) */
void  moflex_vol_set(float v);       /* clamp to 0.25..4.0 and persist */
void  moflex_subs_autoload(const char *moviepath);      /* load a sidecar/moviedata .srt if present */
void  moflex_sub_menu(const char *moviepath, int is3d); /* the CC options menu (bottom screen) */
void  moflex_sub_overlay(int is3d, long long us);       /* draw the active cue onto the top framebuffer */
int   moflex_subs_on(void);                             /* subtitles currently enabled? (CC button) */

/* Playback defaults: what a video that has NO saved settings of its own starts with. Once the
 * viewer changes something in a video's menus, that video keeps its own settings as before. */
#define MOFLEX_DEF_SUBS_AS_FOUND 0   /* the old behaviour: a sidecar .srt shows, built-in waits */
#define MOFLEX_DEF_SUBS_ON       1
#define MOFLEX_DEF_SUBS_OFF      2
#define MOFLEX_DEF_SUBS_FOREIGN  3   /* on when the audio is not in the subtitle language */
#define MOFLEX_DEF_SUBS_N        4
typedef struct {
    int alang;   /* preferred audio language, index into moflex_lang_*; 0 = file's first track */
    int subs;    /* MOFLEX_DEF_SUBS_* */
    int slang;   /* preferred built-in subtitle language; 0 = file's first track */
    int size;    /* 1..moflex_sub_size_max() */
    int pos;     /* px up from the bottom, 0..moflex_sub_pos_max() */
    int font;    /* 0 = system, 1 = pixel */
    int depth;   /* 3D depth -16..16 */
} MoflexDefaults;
void moflex_defaults_get(MoflexDefaults *d);
void moflex_defaults_set(const MoflexDefaults *d);         /* saves to the SD card */
void moflex_defaults_reset(MoflexDefaults *d);             /* the built-in values (not saved) */
int  moflex_defaults_from_movie(const char *path, MoflexDefaults *d);   /* 0 = no saved settings */
int  moflex_lang_count(void);
const char *moflex_lang_code(int i);                       /* "ENG", "JPN" ... ("" for 0) */
int  moflex_lang_match(const char *tag, int i);           /* "eng"/"zho"/"fra" vs a language index */
const char *moflex_lang_name(int i);                       /* "English", "Japanese" ... */
int  moflex_sub_size_max(void);
int  moflex_sub_pos_max(void);
void moflex_defaults_apply_subs(const char *alang);        /* MP4 path: after autoload */
int  moflex_subs_load_file(const char *path);              /* load + show a subtitle file (streams) */
int  moflex_subs_stream_begin(void);                      /* subtitles that will arrive while playing */
int  moflex_subs_append_srt(const char *text);            /* whole SRT blocks; returns cues added */
int  moflex_fmt_load_key(const char *key);                 /* a video's saved 3D Format choice, -1 = none */
void moflex_fmt_save_key(const char *key, int fmt);
/* Big Top live stream: its frame shape (0 2D, 1 SBS, 2 half SBS), shown and changeable in VIDEO;
 * -1 = not a live stream */
void moflex_live_fmt_set(int fmt);
int  moflex_live_fmt_get(void);
/* Would the player show subtitles for this video at start? Its own saved on/off if it has one,
 * else the Playback Defaults (As found = off: nothing is "found" until a track is drawn). */
int  moflex_subs_wanted(const char *key, const char *audio_lang);
void moflex_subs_set(int on);                              /* the player's subtitle switch */
/* Run the defaults screen with a live caption on the top screen, drawn by the player's own
 * renderer. frame() handles one frame of input and draws the bottom screen with ui_* as usual
 * (setting *drew when it repainted); a nonzero return ends the preview and is returned. Returns
 * -1 when the app is closing, -2 when the GPU could not start (run the screen without it).
 * The screens come back like after moflex_play(): re-init the console and the top branding. */
int  moflex_defaults_preview(const MoflexDefaults *d,
                             int (*frame)(void *ctx, unsigned kd, unsigned kh, unsigned ku,
                                          int tx, int ty, int *drew), void *ctx);

/* Watched registry: videos finished to the end. */
/* Auto-advance hook. The player normally STOPS on the last frame when a movie ends (A replays,
 * B leaves) and only returns once B is pressed -- so the host never sees MOFLEX_EOF and cannot
 * tell "finished" from "quit". Register a predicate and, for paths it accepts (a series episode
 * with another episode to follow), reaching the end returns MOFLEX_EOF instead of parking.
 * Films are untouched: with no callback, or a path it rejects, the stop-in-place stays. */
void moflex_set_autonext(int (*has_next)(const char *path));

int  moflex_watched(const char *path);
void moflex_watched_set(const char *path, int on);
/* Per-embedded-video (CIA) variants, keyed by the video's byte offset. */
int  moflex_watched_at(const char *path, long long off);
void moflex_watched_set_at(const char *path, long long off, int on);

#endif
