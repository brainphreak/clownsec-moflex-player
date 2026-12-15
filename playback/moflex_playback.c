#include "moflex_playback.h"
#include "store.h"   /* gpu_park_program */

#include <3ds.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <dirent.h>
#include <math.h>

#include "moflex_demux.h"
#include "cia_moflex.h"
#include "mobicompat.h"
#include "adpcm_moflex.h"
#include "ui_gfx.h"
#include "y2r_video.h"
#include "httpfile.h"   /* Big Top files: how much is fetched ahead (start-up pre-roll) */
#include <citro2d.h>   /* Old-3DS GPU playback path (no CPU transpose) */

extern int    mobi_init(AVCodecContext *);
extern int    mobi_npic;              /* decoder frame-pool size, read at init (the Old-3DS frame queue) */
extern int    mobi_decode(AVCodecContext *, AVFrame *, int *, AVPacket *);
extern void   mobi_recon_par_exit(void);   /* join the New-3DS decode-pipeline worker thread */
extern void   mobi_flush(AVCodecContext *);
extern int    mobi_close(AVCodecContext *);
extern int    mobi_opt;   /* decode-path selector; 14 = prefetch|idct-skip|dc (bit-exact, ~6-8% faster) */
extern size_t mobi_ctx_size(void);

#define SCR_W 400
#define SCR_H 240

/* ---- software volume (persisted) ---- */
static float g_vol = 1.0f;
static int   g_old3d_warn = 0;   /* Old 3DS + 3D content: show the "unsupported / perf issues" notice */
static int   g_sw_bank = -1;     /* software-banking depth (pairs banked ahead); -1 = not the ring engine */
#define SR_NB 16                 /* software banking ring depth (defined early so panel_draw can show it) */
static int   g_lcd_ok = 0;       /* gsp::Lcd available -> bottom-screen-off feature usable */
static int   g_screen_off = 0;   /* bottom backlight is currently off (movie keeps playing on top) */
static int   g_touch_locked = 0; /* touch lock: L toggles it; buttons still work; touch shows a toast */
static int   g_lock_toast = 0;   /* frames left to show the "touch locked" toast after a locked touch */
static int   g_backlight_on = 1; /* actual bottom backlight state (reconciled from g_screen_off + toast) */
/* Paused and left alone for the Settings time ("Screens off after"): both screens go dark -- the
 * bottom through the dark-screen state above, so any button or touch wakes it (and that press does
 * nothing else), and the top with it. Never while a film plays. */
static u32   g_idle_off_ms = 5 * 60 * 1000;   /* 0 = never (set by the app: moflex_set_idle_off_ms) */
static int   g_idle_dark = 0;    /* the dark screen is the idle one: the top is off too */
static int   g_top_on = 1;       /* actual top backlight state */
void moflex_set_idle_off_ms(unsigned ms) { g_idle_off_ms = ms; }
/* HOME / sleep: the screens are lit on the way out (else the HOME Menu comes up dark). A dark
 * screen the viewer CHOSE (X / the moon, not the paused-idle one) is put back on the way in, and
 * the press that brought them back (A, a tap on Resume) is swallowed until released -- it would
 * otherwise wake the screen again at once, or flash the lock message. */
static int g_dark_resume = 0, g_wake_swallow = 0;
static void dark_on_suspend(void) { g_dark_resume = g_screen_off && !g_idle_dark; }
static void dark_on_restore(void) {
    if (g_dark_resume) { g_screen_off = 1; g_idle_dark = 0; g_wake_swallow = 1; }
    g_dark_resume = 0;
}
static void wake_swallow(u32 *kd, u32 *kh) {
    if (!g_wake_swallow) return;
    if (*kd | *kh) { *kd = 0; *kh = 0; } else g_wake_swallow = 0;
}
static const char *(*g_idle_step)(int dir) = NULL;   /* the app's Screens-off setting (battery menu) */
void moflex_set_idle_step_hook(const char *(*fn)(int dir)) { g_idle_step = fn; }
static void batt_refresh(void);
static void play_idle(int playing, u32 kd, u32 kh, int *dirty) {
    static u64 last, prev;
    u64 now = osGetTime();
    if (now - prev > 2000) last = now;              /* a new film, or back from HOME */
    prev = now;
    if (g_idle_dark && !g_screen_off) { g_idle_dark = 0; last = now; }   /* woken */
    if (playing || kd || (kh & KEY_TOUCH)) last = now;
    {   /* the 3D slider counts as being here: a real move restarts the timer (it doesn't wake a
         * dark screen -- buttons and touch do that) */
        static float sl0 = -1.0f;
        float sl = osGet3DSliderState();
        if (sl0 < 0.0f || fabsf(sl - sl0) >= 0.04f) { if (sl0 >= 0.0f && !g_screen_off) last = now; sl0 = sl; }
    }
    batt_refresh();                                 /* throttled: feeds the time-left estimate */
    if (g_lcd_ok && g_idle_off_ms && !playing && !g_screen_off && now - last >= g_idle_off_ms) {
        g_screen_off = 1; g_idle_dark = 1; *dirty = 1;
    }
    int top = !(g_idle_dark && g_screen_off) || g_lock_toast > 0;
    if (g_lcd_ok && top != g_top_on) {
        if (top) GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_TOP); else GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_TOP);
        g_top_on = top;
    }
}
static int   g_hq = 0;           /* Old-3DS: 24-bit HQ color on? default OFF (fast 16-bit); HQ button toggles */
static int   g_hq_avail = 0;     /* HQ button shown this playback? (Old-3DS only -- New-3DS is always 24-bit) */
static int   g_autolvl = 0;      /* 0 = off, 1 = LOW, 2 = HIGH (see al_update) -- global pref */
static void  al_reset(void);     /* defined with the leveller, used by the SOUND menu above it */
static int   g_hq_loaded = 0;    /* g_hq loaded from disk once */

/* ---- battery indicator (player panel) ---- */
static int   g_mcu_ok = 0;       /* mcu::HWC available -> exact 0-100% */
static int   g_batt_pct = -1;    /* cached level (-1 = unknown) */
static int   g_batt_chg = 0;     /* charging / plugged in */
static u64   g_batt_next = 0;    /* next refresh time (osGetTime ms) */
/* Time left on battery, measured: the level is a whole percent, so the clock starts the moment it
 * first ticks down and the rate is (percents dropped) / (time between those ticks) -- a count from
 * an exact edge, not from wherever inside a percent we happened to start. Needs the exact level
 * (mcu::HWC) and 2 percents over 4+ minutes; charging, a rising level, or a long gap in the
 * readings (sleep, a long stay in the menus) starts it over. */
static int be_seen = -1, be_p0 = -1, be_p1 = -1;
static u64 be_t0, be_t1, be_last;
static void batt_est_feed(u64 now) {
    if (be_last && now - be_last > 10 * 60 * 1000) be_seen = be_p0 = be_p1 = -1;
    be_last = now;
    if (!g_mcu_ok || g_batt_pct < 0 || g_batt_chg) { be_seen = be_p0 = be_p1 = -1; return; }
    int p = g_batt_pct;
    if (be_seen < 0 || p > be_seen) { be_seen = p; be_p0 = be_p1 = -1; return; }
    if (p == be_seen) return;
    be_seen = p;                                   /* it just ticked down: an exact edge */
    if (be_p0 < 0) { be_p0 = p; be_t0 = now; }
    else { be_p1 = p; be_t1 = now; }
}
/* minutes left, or -1 while still measuring (-2 charging, -3 no exact level) */
static int batt_minutes_left(void) {
    if (g_batt_chg) return -2;
    if (!g_mcu_ok) return -3;
    if (be_p0 < 0 || be_p1 < 0 || be_p0 - be_p1 < 2 || be_t1 - be_t0 < 4 * 60 * 1000) return -1;
    double ms_pp = (double)(be_t1 - be_t0) / (be_p0 - be_p1);
    double left = (be_p1 + 0.5) * ms_pp - (double)(osGetTime() - be_t1);
    return left > 0 ? (int)(left / 60000.0) : 0;
}
static void batt_refresh(void) {
    u64 now = osGetTime();
    if (g_batt_pct >= 0 && now < g_batt_next) return;   /* throttle: read every few seconds */
    g_batt_next = now + 4000;
    u8 v = 0;
    if (g_mcu_ok && R_SUCCEEDED(MCUHWC_GetBatteryLevel(&v))) g_batt_pct = v > 100 ? 100 : v;
    else { u8 lvl = 0; if (R_SUCCEEDED(PTMU_GetBatteryLevel(&lvl))) g_batt_pct = lvl * 20; }   /* 0-5 -> % */
    u8 c = 0; if (R_SUCCEEDED(PTMU_GetBatteryChargeState(&c))) g_batt_chg = c;
    batt_est_feed(now);
}
static void vol_load(void) {
    FILE *f = fopen("sdmc:/moflex_player/volume.txt", "rb");
    if (f) { float v; if (fscanf(f, "%f", &v) == 1 && v >= 0.25f && v <= 4.0f) g_vol = v; fclose(f); }
}
/* ring_stats: where the playback thread's UI time goes this playback (ticks / counts) */
static u64 g_t_pfull, g_t_pstrip, g_t_menu, g_t_rebake, g_t_vsave;
static u32 g_n_pfull, g_n_pstrip, g_n_menu, g_n_vsave;
static void vol_save_(void);
static void vol_save(void) { u64 t0 = svcGetSystemTick(); vol_save_(); g_t_vsave += svcGetSystemTick() - t0; g_n_vsave++; }
static void vol_save_(void) {
    mkdir("sdmc:/moflex_player", 0777);
    FILE *f = fopen("sdmc:/moflex_player/volume.txt", "wb");
    if (f) { fprintf(f, "%.2f\n", g_vol); fclose(f); }
}

/* ---- where a video's bytes come from: the SD card, or (via the app's hook) a server ---- */
static FILE *(*g_open_hook)(const char *path) = NULL;
void moflex_set_open_hook(FILE *(*fn)(const char *path)) { g_open_hook = fn; }
/* A seek over a slow source (a Big Top stream) can take a while, and it runs with the controls
 * dead. While its reads wait, the source asks moflex_seek_wait_hook: a new seek target (a touch, a
 * left/right step) or B drops the seek -- the press is then handled like any other, so the viewer
 * goes straight to the place they meant instead of waiting out the one they didn't. */
static volatile int g_seek_busy = 0, g_seek_cut = 0;
static u32 g_seek_cut_kd = 0;
static touchPosition g_seek_cut_tp;      /* where the touch that dropped a seek landed (a quick tap is
                                          * often lifted by the time the loop looks at the screen) */
/* Before the film starts (a Big Top stream's first reads): B gives up. The app turns this on
 * around the open; the ring engine turns it off once its loop runs (B is its own from there). */
static volatile int g_open_busy = 0, g_open_cut = 0;
void moflex_open_cancellable(int on) { g_open_busy = on; g_open_cut = 0; }
int  moflex_open_cancelled(void) { return g_open_cut; }
/* What the open is doing, on the app's screen, so a slow server doesn't look like a frozen
 * player: the step, and once a read has waited a while, for how long. Only until the engine takes
 * the screens over (g_status_ok goes to 0 before any gfx change). */
static void (*g_status_hook)(const char *msg) = NULL;
void moflex_set_status_hook(void (*fn)(const char *msg)) { g_status_hook = fn; }
static int g_status_ok = 0;
static const char *g_status_step = "Opening the video...";
static void open_status(const char *step) {
    g_status_step = step;
    if (g_status_ok && g_status_hook) {
        char b[160]; snprintf(b, sizeof b, "%s\n\nB: cancel", step); g_status_hook(b);
    }
}
static void status_off(void) { g_status_ok = 0; }
static void open_wait_tick(void) {     /* a read is waiting (called every ~60 ms while it does) */
    static u64 w0, wlast, drawn;
    u64 now = osGetTime();
    if (now - wlast > 400) { w0 = now; drawn = 0; }   /* a new wait */
    wlast = now;
    if (!g_status_ok || !g_status_hook || now - w0 < 2000 || now - drawn < 1000) return;
    drawn = now;
    char b[200];
    snprintf(b, sizeof b, "%s\n\nWaiting for Big Top... %llu s\n(B: cancel)", g_status_step,
             (unsigned long long)((now - w0) / 1000));
    g_status_hook(b);
}
int moflex_seek_wait_hook(int poll) {
    if (g_open_busy) {
        if (g_open_cut) return 1;
        if (!poll) return 0;
        open_wait_tick();
        hidScanInput();
        if (hidKeysDown() & KEY_B) { g_open_cut = 1; return 1; }
        return 0;
    }
    if (!g_seek_busy) return 0;
    if (g_seek_cut) return 1;
    if (!poll) return 0;
    hidScanInput();
    u32 kd = hidKeysDown();
    /* SELECT and a touch (CC / AUDIO / VIDEO) drop it too: the menu opens now, and the seek waits
     * until it closes instead of holding the controls until the video arrives */
    if (kd & (KEY_B | KEY_START | KEY_TOUCH | KEY_LEFT | KEY_RIGHT | KEY_SELECT)) {
        if (kd & KEY_TOUCH) hidTouchRead(&g_seek_cut_tp);
        g_seek_cut_kd |= kd; g_seek_cut = 1; return 1;
    }
    return 0;
}
/* diagnostics logs are opt-in: create sdmc:/moflex_player/debug_on.txt to turn them on. Normal use
 * never writes them -- no SD writes while a film plays, no logs that grow forever. */
#ifdef LAB_AUTOPLAY
static long long g_lab_av[40][3]; static int g_lab_avn;   /* lab: live picture clock vs sound position */
#endif
#ifdef LAB_AUTOPLAY
static long long g_lab_st[8][3]; static int g_lab_stn;   /* lab: where each stutter happened */
u64 g_lab_deadline;   /* lab build: playback stops on its own at this osGetTime() */
/* SYNC PROBE (sync=1, for the flash+click test clip): the true A/V offset on the console. Each click
 * is found in the decoded audio as it is queued (its sample number since the last flush); each flash
 * in the decoded picture. When a flash frame is put on screen, the DSP's real position is compared
 * with the nearest click: + = the sound came first. fskip=N forces a catch-up skip every N s. */
int g_lab_sync, g_lab_fskip, g_lab_ff, g_lab_ffp;   /* ff=N: tap fast-forward every N s of playback (4 taps), log where it lands; ffp=1: pause just before each tap */
static long long g_lab_ffl[8][5]; static u64 g_lab_land0, g_lab_landms; static int g_lab_ffn;
static long long sp_fed, sp_click[16]; static int sp_nc, sp_quiet = 1;
static int64_t sp_flash[16]; static volatile int sp_nf; static int64_t sp_last = -1;
#endif
static int dbg_on(void) {
#ifdef LAB_AUTOPLAY
    return 1;          /* lab build: always write ring_stats.txt */
#endif
    static int on = -1;
    if (on < 0) { FILE *m = fopen("sdmc:/moflex_player/debug_on.txt", "rb"); on = m ? 1 : 0; if (m) fclose(m); }
    return on;
}
static FILE *media_fopen(const char *path) {
    if (g_open_hook) { FILE *f = g_open_hook(path); if (f) return f; }
    return fopen(path, "rb");
}

/* ---- per-movie resume position, persisted to sdmc ---- */
/* sanitized basename + CIA embed suffix. off>=0 forces a specific embedded video;
 * off<0 uses the active selection (empty for a plain moflex). */
static void movie_key_off(const char *movie, long long off, char *out, size_t cap) {
    const char *base = strrchr(movie, '/'); base = base ? base + 1 : movie;
    char key[160]; size_t j = 0;
    for (const char *p = base; *p && j + 1 < sizeof(key); p++) {
        char c = *p;
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') || c == '-' || c == '.';
        key[j++] = ok ? c : '_';
    }
    key[j] = 0;
    char suf[24];
    if (off >= 0) snprintf(suf, sizeof suf, "_%llx", (unsigned long long)off);
    else cia_selection_suffix(movie, suf, sizeof suf);   /* per-embedded-video for multi-moflex CIAs */
    snprintf(out, cap, "%s%s", key, suf);
}
static void resume_path(const char *movie, char *out, size_t cap) {
    char kb[192]; movie_key_off(movie, -1, kb, sizeof kb);
    snprintf(out, cap, "sdmc:/moflex_player/resume/%s.pos", kb);
}
static int64_t resume_load(const char *movie) {
    char p[256]; resume_path(movie, p, sizeof(p));
    FILE *f = fopen(p, "rb"); if (!f) return 0;
    long long us = 0; int ok = (fscanf(f, "%lld", &us) == 1); fclose(f);
    return (ok && us > 0) ? (int64_t)us : 0;
}
static int g_live_mode;
static void resume_save_us(const char *movie, int64_t us) {
    if (g_live_mode) return;
    static int made = 0;   /* create the dir once, not on every checkpoint (each mkdir hits the SD/FS) */
    if (!made) { mkdir("sdmc:/moflex_player", 0777); mkdir("sdmc:/moflex_player/resume", 0777); made = 1; }
    char p[256]; resume_path(movie, p, sizeof(p));
    FILE *f = fopen(p, "wb"); if (f) { fprintf(f, "%lld\n", (long long)us); fclose(f); }
}
static void resume_clear(const char *movie) {
    char p[256]; resume_path(movie, p, sizeof(p));
    remove(p);
}

/* ---- HQ (24-bit color) preference: one global flag, remembered across launches. Only meaningful on
 * Old-3DS (New-3DS always runs 24-bit). Off by default -> the smooth 16-bit path out of the box; the
 * viewer opts into 24-bit with the on-screen HQ button when a movie can afford it. ---- */
/* ---- picture + panel, GLOBAL rather than per movie: these describe the room you are sitting in
 * and the screen you are looking at, not a property of the film. ---- */
static int g_pq_bright = 0;    /* -32..+32 display levels, added to the Y2R output offsets */
static int g_pq_con = 0;       /* -40..+40 percent on the luma coefficient */
static int g_pq_sat = 0;       /* -100..+100 percent on the chroma coefficients */
/* set on any change; the Y2R worker re-applies the coefficients between conversions (defined with
 * the rest of the Y2R plumbing below, declared here so the software VIEW menu can raise it) */
extern volatile int g_pq_dirty;
#define PQ_BRIGHT_MAX 32
#define PQ_CON_MAX 40
#define PQ_SAT_MAX 100
#define PQ_FILE "sdmc:/moflex_player/picture.cfg"
static void pq_load(void) {
    FILE *f = fopen(PQ_FILE, "rb"); if (!f) return;
    int b = 0, c = 0, sa = 0, al = 0;
    if (fscanf(f, "%d %d %d", &b, &c, &sa) == 3) {
        if (fscanf(f, "%d", &al) == 1 && al >= 0 && al <= 2) g_autolvl = al;
        if (b >= -PQ_BRIGHT_MAX && b <= PQ_BRIGHT_MAX) g_pq_bright = b;
        if (c >= -PQ_CON_MAX && c <= PQ_CON_MAX) g_pq_con = c;
        if (sa >= -PQ_SAT_MAX && sa <= PQ_SAT_MAX) g_pq_sat = sa;
    }
    fclose(f);
}
/* player_kit (MP4) defers the menus' SD writes to pause/exit: a write mid-playback stalls the card
 * the film is streaming from, and a 720p MP4 has too little decode headroom to absorb it. The
 * moflex engines never set g_kit_defer, so they save exactly as before. */
static int g_kit_defer = 0, g_kit_pq_pending = 0, g_kit_sub_pending = 0;
/* player_kit (streams): subtitles the server burns into the picture can be switched although no
 * subtitle text is loaded, so the CC menu's on/off row must work without g_nsubs. Never set by
 * the moflex engines. */
static int g_kit_subs_any = 0;
/* a stream's subtitle tracks (the server's): the CC menu's Track row; the stream code acts on a pick */
#define KSTRK_MAX 16
static char g_kstrk_name[KSTRK_MAX][40]; static int g_kstrk_n = 0, g_kstrk_sel = 0, g_kstrk_apply = 0;
static void pq_save(void) {
    if (g_kit_defer) { g_kit_pq_pending = 1; return; }
    mkdir("sdmc:/moflex_player", 0777);
    FILE *f = fopen(PQ_FILE, "wb"); if (!f) return;
    fprintf(f, "%d %d %d %d\n", g_pq_bright, g_pq_con, g_pq_sat, g_autolvl);
    fclose(f);
}
#define HQ_FILE "sdmc:/moflex_player/hq.cfg"
static void hq_load(void) {
    FILE *f = fopen(HQ_FILE, "rb"); if (!f) return;
    int v = 0; if (fscanf(f, "%d", &v) == 1) g_hq = !!v;
    fclose(f);
}
static void hq_save(void) {
    mkdir("sdmc:/moflex_player", 0777);
    FILE *f = fopen(HQ_FILE, "wb"); if (!f) return;
    fprintf(f, "%d\n", g_hq); fclose(f);
}

/* ---- watched registry: videos finished to the end (moflex_player/watched.txt) ---- */
#define WATCH_FILE "sdmc:/moflex_player/watched.txt"
#define WATCH_MAX  2048
static u64 g_watch[WATCH_MAX]; static int g_watch_n = -1;   /* -1 = not loaded yet */
static u64 watch_hash(const char *s) {
    u64 h = 1469598103934665603ull;
    while (*s) { h ^= (u8)*s++; h *= 1099511628211ull; }
    return h;
}
static void watch_load(void) {
    if (g_watch_n >= 0) return;
    g_watch_n = 0;
    FILE *f = fopen(WATCH_FILE, "rb");
    if (!f) return;
    char ln[600];
    while (g_watch_n < WATCH_MAX && fgets(ln, sizeof ln, f)) {
        char *nl = strchr(ln, '\n'); if (nl) *nl = 0;
        if (ln[0]) g_watch[g_watch_n++] = watch_hash(ln);
    }
    fclose(f);
}
/* watched key = full path + CIA embed suffix. A plain moflex gets no suffix, so the
 * on-disk key is identical to older builds (existing watched.txt entries still match);
 * embedded CIA videos are now tracked independently per offset. */
static void watched_key(const char *path, long long off, char *out, size_t cap) {
    char suf[24];
    if (off >= 0) snprintf(suf, sizeof suf, "_%llx", (unsigned long long)off);
    else cia_selection_suffix(path, suf, sizeof suf);
    snprintf(out, cap, "%s%s", path, suf);
}
static int watched_has_key(const char *key) {
    watch_load();
    u64 h = watch_hash(key);
    for (int i = 0; i < g_watch_n; i++) if (g_watch[i] == h) return 1;
    return 0;
}
static void watched_set_key(const char *key, int on) {
    watch_load();
    u64 h = watch_hash(key);
    int at = -1;
    for (int i = 0; i < g_watch_n; i++) if (g_watch[i] == h) { at = i; break; }
    if (on && at < 0) {
        if (g_watch_n < WATCH_MAX) g_watch[g_watch_n++] = h;
        mkdir("sdmc:/moflex_player", 0777);
        FILE *f = fopen(WATCH_FILE, "ab");
        if (f) { fprintf(f, "%s\n", key); fclose(f); }
    } else if (!on && at >= 0) {
        g_watch[at] = g_watch[--g_watch_n];
        FILE *f = fopen(WATCH_FILE, "rb");   /* rewrite the file without this key */
        if (f) {
            fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
            char *buf = sz > 0 ? malloc(sz + 1) : NULL;
            long rd = buf ? (long)fread(buf, 1, sz, f) : 0;
            fclose(f);
            if (buf) {
                buf[rd] = 0;
                FILE *o = fopen(WATCH_FILE, "wb");
                if (o) {
                    char *line = buf;
                    while (line && *line) {
                        char *nl = strchr(line, '\n'); if (nl) *nl = 0;
                        if (line[0] && strcmp(line, key)) fprintf(o, "%s\n", line);
                        line = nl ? nl + 1 : NULL;
                    }
                    fclose(o);
                }
                free(buf);
            }
        }
    }
}
int  moflex_watched(const char *path) { char k[600]; watched_key(path, -1, k, sizeof k); return watched_has_key(k); }
int  moflex_watched_at(const char *path, long long off) { char k[600]; watched_key(path, off, k, sizeof k); return watched_has_key(k); }
static int (*g_autonext_cb)(const char *path);
void moflex_set_autonext(int (*has_next)(const char *path)) { g_autonext_cb = has_next; }
/* End of movie: 1 = hand control back so the host can roll on to the next episode. */
static int autonext_wanted(const char *path) { return g_autonext_cb && g_autonext_cb(path); }

void moflex_watched_set(const char *path, int on) { if (g_live_mode && on) return; char k[600]; watched_key(path, -1, k, sizeof k); watched_set_key(k, on); }
void moflex_watched_set_at(const char *path, long long off, int on) { char k[600]; watched_key(path, off, k, sizeof k); watched_set_key(k, on); }

/* ---- per-movie subtitle encoding, persisted next to the resume file ---- */
static void subenc_path(const char *movie, char *out, size_t cap) {
    resume_path(movie, out, cap);                       /* .../<key>.pos */
    size_t L = strlen(out);
    if (L >= 4) snprintf(out + L - 4, cap - (L - 4), ".enc");   /* -> .../<key>.enc */
}
static int subenc_load(const char *movie) {             /* 0..4, or -1 if none saved */
    char p[256]; subenc_path(movie, p, sizeof p);
    FILE *f = fopen(p, "rb"); if (!f) return -1;
    int e = -1; if (fscanf(f, "%d", &e) != 1) e = -1; fclose(f);
    return (e >= 0 && e < 5) ? e : -1;
}
/* (subenc_save is gone -- the encoding is now written with the rest of the settings by subcfg_save;
 *  subenc_load stays as the read-side fallback for .enc files written by older builds.) */
long long moflex_resume_get(const char *path) { return (long long)resume_load(path); }
long long moflex_resume_at(const char *path, long long off) {   /* specific embedded video */
    char kb[192]; movie_key_off(path, off, kb, sizeof kb);
    char pp[256]; snprintf(pp, sizeof pp, "sdmc:/moflex_player/resume/%s.pos", kb);
    FILE *f = fopen(pp, "rb"); if (!f) return 0;
    long long us = 0; int ok = (fscanf(f, "%lld", &us) == 1); fclose(f);
    return (ok && us > 0) ? us : 0;
}
void moflex_resume_clear(const char *path) { resume_clear(path); }

/* ---- YUV->RGB565 LUTs ---- */
static int yl[256], rv[256], gu[256], gv[256], bu[256];
static u8  clamp8[1024];
static int luts_ready = 0;
static void init_luts(void) {
    if (luts_ready) return;
    for (int i = 0; i < 256; i++) {
        /* TV-RANGE BT.601 (16..235 -> 0..255). The content IS TV-range -- verified by histogramming the
 * decoded luma with the PADDING BARS EXCLUDED:
 *     Cash Machine   content 1..246   below 16: 0.10%   above 235: 0.79%
 *     Freaks & Geeks content 13..232  below 16: 0.00%   above 235: 0.00%
 * A brief v1.1/v1.2 experiment converted it as FULL-range on the strength of "38% of pixels are
 * below 16" -- but that 38% was 38.28% at EXACTLY Y=0: the pillarbox padding, which encoders write
 * as pure black regardless of range. It says nothing about the picture. Treating TV-range video as
 * full-range lifts the blacks and drops ~14% of the chroma gain, which is the washed-out, low-
 * contrast look users reported. The real bug was only ever RGB565 banding (fixed separately by the
 * 24-bit top screen). */
        yl[i] = 298 * (i - 16) + 128;
        rv[i] = 409 * (i - 128); gu[i] = -100 * (i - 128);
        gv[i] = -208 * (i - 128); bu[i] = 516 * (i - 128);
    }
    for (int i = 0; i < 1024; i++) { int v = i - 256; clamp8[i] = (u8)(v < 0 ? 0 : (v > 255 ? 255 : v)); }
    luts_ready = 1;
}
/* 24-BIT OUTPUT. The top screen used to be RGB565, which gives BLUE ONLY 5 BITS -- 32 levels --
 * so any smooth gradient could only ever land in ~32 hard steps. That is the banding users see
 * against the official player, and no colour-space fix can remove it: it is quantisation, not
 * mapping. (The full-range fix in v1.1 removed the 1.164x stretch that was AMPLIFYING it.)
 * The 3DS top screen takes GSP_BGR8_OES: 3 bytes per pixel, stored B,G,R -- the same byte order
 * Y2R's OUTPUT_RGB_24 produces, so the hardware path needs no swizzle. 8 bits per channel = 256
 * blue levels instead of 32. Costs 50% more framebuffer bandwidth on the blit. */
static inline void yuv2bgr8(int Y, int U, int V, u8 *px) {
    int y = yl[Y];
    px[0] = clamp8[((y + bu[U]) >> 8) + 256];               /* B */
    px[1] = clamp8[((y + gu[U] + gv[V]) >> 8) + 256];       /* G */
    px[2] = clamp8[((y + rv[V]) >> 8) + 256];               /* R */
}
/* Convert+rotate one eye into a specific framebuffer (used by the blit worker). */
static void blit_to(AVFrame *out, u8 *fb, int W, int H) {
    if (y2r_video_blit_fb(out, fb, W, H)) return;   /* hardware color conversion */
    /* software fallback (per-pixel YUV->BGR8 + rotate) */
    const uint8_t *Yp = out->data[0], *Up = out->data[1], *Vp = out->data[2];
    int ys = out->linesize[0], cs = out->linesize[1];
    int w = W < SCR_W ? W : SCR_W, h = H < SCR_H ? H : SCR_H;
    for (int x = 0; x < w; x++) {
        u8 *col = fb + (size_t)x * SCR_H * 3;
        int cx = x >> 1;
        for (int k = 0; k < h; k++) {
            int y = h - 1 - k;
            yuv2bgr8(Yp[y * ys + x], Up[(y >> 1) * cs + cx], Vp[(y >> 1) * cs + cx], col + k * 3);
        }
    }
}

static void blit_eye(AVFrame *out, gfx3dSide_t side, int W, int H) {
    blit_to(out, (u8 *)gfxGetFramebuffer(GFX_TOP, side, NULL, NULL), W, H);
}

/* ---- blit worker: runs the Y2R+transpose for both eyes on the 2nd CPU core so it
 * overlaps the (slow) MobiClip decode on the main core -> ~doubles Old-3DS throughput. */
typedef struct { AVFrame *l, *r; u8 *fbl, *fbr; int w, h; } BlitJob;
static volatile int bw_run = 0;
static LightEvent   bw_start, bw_done;
static BlitJob      bw_job;
static Thread       bw_thread = NULL;
static volatile u64 bw_ticks = 0;   /* last pair's blit time */

static void bw_fn(void *arg) {
    (void)arg;
    while (bw_run) {
        LightEvent_Wait(&bw_start);
        if (!bw_run) break;
        u64 t = svcGetSystemTick();
        blit_to(bw_job.l, bw_job.fbl, bw_job.w, bw_job.h);
        blit_to(bw_job.r, bw_job.fbr, bw_job.w, bw_job.h);
        bw_ticks = svcGetSystemTick() - t;
        LightEvent_Signal(&bw_done);
    }
}

static int bw_init(void) {
    bw_run = 1;
    LightEvent_Init(&bw_start, RESET_ONESHOT);
    LightEvent_Init(&bw_done, RESET_ONESHOT);
    bool isnew = false; APT_CheckNew3DS(&isnew);
    int core = isnew ? 2 : 1;                 /* New3DS: core2; Old3DS: syscore (core1) */
    if (!isnew) APT_SetAppCpuTimeLimit(80);   /* let our thread run on the syscore */
    s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    bw_thread = threadCreate(bw_fn, NULL, 32 * 1024, prio - 1, core, true);
    if (!bw_thread) { bw_run = 0; return 0; }
    return 1;
}

static void bw_exit(void) {
    if (!bw_thread) return;
    bw_run = 0;
    LightEvent_Signal(&bw_start);
    threadJoin(bw_thread, UINT64_MAX);
    threadFree(bw_thread);
    bw_thread = NULL;
}

/* ---- rewind / fast-forward: a tap jumps 5 s. Held, it repeats on the file lists' delay and the jump
 * grows the longer it is held -- 5 s, 30 s, 1 min, 2 min -- with the << / >> arrows changing colour
 * and showing the step, so you can see how fast you are going. The target only accumulates while
 * held; the seek lands once, on release. ---- */
#define SEEK_TAP_US 5000000LL
static const int64_t k_seek_step[5] = { 0, 5000000LL, 30000000LL, 60000000LL, 120000000LL };
static const char *const k_seek_lbl[5] = { "", "5s", "30s", "1m", "2m" };
static int g_seek_dir, g_seek_lvl;         /* while held: -1 / +1 and 1..4; 0 = not seeking */
typedef struct { u64 t0, next; int dir; } SeekRep;
/* The jump to add this call (signed us, 0 = none). dir = the direction held now (0 = none),
 * pressed = it went down this frame. */
static int64_t seek_hold(SeekRep *h, int dir, int pressed) {
    u64 now = osGetTime();
    if (!dir) { h->t0 = 0; g_seek_dir = 0; g_seek_lvl = 0; return 0; }
    if (pressed || !h->t0 || dir != h->dir) {
        h->t0 = now; h->dir = dir; h->next = now + 267;   /* the lists' first-repeat delay */
        g_seek_dir = dir; g_seek_lvl = 1;
        return dir * SEEK_TAP_US;
    }
    if (now < h->next) return 0;
    h->next = now + 100;
    u64 held = now - h->t0;
    g_seek_lvl = held < 1500 ? 1 : held < 3000 ? 2 : held < 5000 ? 3 : 4;
    return dir * k_seek_step[g_seek_lvl];
}
static u16 seek_col(int side) {             /* an arrow's colour: the theme's, or how fast it is going */
    if (g_seek_dir != side || !g_seek_lvl) return UI_NEONC;
    return g_seek_lvl == 1 ? UI_NEON : g_seek_lvl == 2 ? UI_RGB(255, 220, 60)
         : g_seek_lvl == 3 ? UI_RGB(255, 150, 40) : UI_RED;
}

/* ---- control panel layout (bottom screen, 320x240) ---- */
#define BAR_X 14
#define BAR_Y 60
#define BAR_W 292
#define BAR_H 10
#define PLAY_CX 160
#define PLAY_CY 118
#define RW_CX 108
#define FF_CX 212
#define VOL_X 298
#define VOL_Y 88
#define VOL_H 104
#define BACK_X 6
#define BACK_Y 220
/* bottom action buttons: BACK (home) / OPEN (new file) / EXIT (quit app) */
#define BTN_Y 208
#define BTN_H 28
#define BKB_X 8
#define BKB_W 96
#define OPB_X 112
#define OPB_W 96
#define EXB_X 216
#define EXB_W 96
/* CC (subtitles) toggle button -- between the FF control and the volume slider */
#define CC_X 244
#define CC_Y 104
#define CC_W 48
#define CC_H 28
/* AUDIO track toggle -- mirrors CC on the LEFT, same row (dual-audio files only) */
#define AUD_X 8
#define AUD_Y 104
#define AUD_W 48
#define AUD_H 28
/* ZOOM (framing) -- below AUDIO on the left, mirroring DIM below CC. Framing is not a subtitle
 * setting, so it gets its own button rather than a row in the CC menu. */
/* VIEW sits directly under AUDIO. It spent a while on row 3 (y=172) to dodge the Old-3DS HQ
 * button, but that row runs straight through the key-map line at y=190. Only one of the two can
 * have this slot, so HQ gives it up and becomes a row inside VIEW on the console that has it. */
#define ZM_X 8
#define ZM_Y 138   /* "VIDEO": zoom, convergence, ghost, picture -- pairs with AUDIO above it */
/* LVL: automatic loudness levelling, mirroring VIEW on the right, under the moon */
#define AL_X 244
#define AL_Y 172
#define AL_W 48
#define AL_H 28
#define ZM_W 48
#define ZM_H 28
/* DIM (bottom-screen-off) button -- below CC */
/* the battery on the panel's time row (icon at x 292, its % to the left): a tap opens BATTERY */
#define BATT_HIT(px, py) ((px) >= 250 && (py) >= 18 && (py) < 42)
#define DIM_X 244
#define DIM_Y 138
#define DIM_W 48
#define DIM_H 28
/* HQ (24-bit color) has no panel button any more: y=138 is VIEW's, and the row below collides
 * with the key map. It is a row inside VIEW instead, shown on Old-3DS only. */

static void fmt_time(int64_t us, char *o, int cap) {
    if (us < 0) us = 0;
    long t = (long)(us / 1000000);
    int h = t / 3600, m = (t / 60) % 60, s = t % 60;
    if (h > 0) snprintf(o, cap, "%d:%02d:%02d", h, m, s);
    else       snprintf(o, cap, "%d:%02d", m, s);
}

/* ---------- subtitles: external .srt (sidecar next to the movie, or in moviedata/) ---------- */
extern char font8x8_basic[128][8];   /* defined once in ui_gfx.c */
#include "font8x8_ext.h"             /* IBM-VGA-style Latin-1 + Greek + Turkish (matches font8x8_basic) */
#include "font16.h"                  /* 16x16 Hangul / kana / kanji (Nanum Gothic, Noto Sans JP) */
#include "font8x16.h"                /* 8x16 Latin / Greek / Cyrillic / Hebrew (Noto Sans) */
#include "font512.h"                 /* fallback for Cyrillic/Hebrew/other foreign scripts */
#include "subcp.h"                   /* 8-bit codepage -> Unicode maps (Turkish/Cyrillic/Greek/...) */

/* decode one UTF-8 codepoint from *ps and advance past it */
static uint32_t u8_next(const char **ps) {
    const unsigned char *s = (const unsigned char *)*ps; uint32_t cp; int n;
    if (s[0] < 0x80) { cp = s[0]; n = 1; }
    else if ((s[0] & 0xE0) == 0xC0 && s[1]) { cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F); n = 2; }
    else if ((s[0] & 0xF0) == 0xE0 && s[1] && s[2]) { cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); n = 3; }
    else if ((s[0] & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) { cp = ((uint32_t)(s[0] & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); n = 4; }
    else { cp = '?'; n = 1; }
    *ps += n; return cp;
}
static int u8_cplen(const char *s) { int n = 0; while (*s) { u8_next(&s); n++; } return n; }

static const char sub_note_glyph[8] = { 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E, 0x0F, 0x06 };  /* ♪ */

static const unsigned short *sub_glyph16(uint32_t cp);   /* 16x16 tables, defined below */
/* 8x8 bitmap for a Unicode codepoint; NULL if we have no glyph (e.g. CJK). */
static const char *sub_glyph(uint32_t cp) {
    if (cp == 0x266A || cp == 0x266B) return sub_note_glyph;             /* ♪ ♫ */
    if (cp < 0x80)                    return font8x8_basic[cp];          /* ASCII (IBM VGA) */
    if (cp >= 0xA0 && cp <= 0xFF)     return font8x8_ext_latin[cp - 0xA0]; /* Latin-1 (matching style) */
    if (cp >= 0x390 && cp <= 0x3C9)   return font8x8_greek[cp - 0x390];  /* Greek (matching style) */
    for (unsigned g = 0; g < sizeof font8x8_greek2_cp / sizeof font8x8_greek2_cp[0]; g++)
        if (font8x8_greek2_cp[g] == cp) return font8x8_greek2[g];        /* accented Greek, same weight */
    switch (cp) {                                                        /* Turkish Ext-A (composed to match) */
        case 0x011E: return font8x8_turk[0]; case 0x011F: return font8x8_turk[1];   /* Ğ ğ */
        case 0x0130: return font8x8_turk[2]; case 0x0131: return font8x8_turk[3];   /* İ ı */
        case 0x015E: return font8x8_turk[4]; case 0x015F: return font8x8_turk[5];   /* Ş ş */
    }
    if (cp >= 0x400 && cp <= 0x45F) {                                   /* Cyrillic, matching weight */
        const char *g = font8x8_cyr[cp - 0x400];
        int ink = 0; for (int r = 0; r < 8; r++) ink |= g[r];            /* row 1 is blank on
                                                                         * lowercase: test them all */
        if (ink) return g;
    }
    int lo = 0, hi = FONT512_MAP_N - 1;                                 /* Hebrew/other: 512_8 fallback */
    while (lo <= hi) {
        int mid = (lo + hi) >> 1; unsigned c = font512_map[mid].cp;
        if (c == cp) return (const char *)font512[font512_map[mid].idx];
        if (c < cp)  lo = mid + 1; else hi = mid - 1;
    }
    return NULL;                                                         /* CJK/etc: no glyph */
}

#define SUB_MAX 4000
#define SUB_TXT 256   /* bytes: UTF-8 cues run longer than their glyph count */
/* GPU draw budget. The caption is drawn with an 8-way black outline (9 passes a line) and again for
 * the SECOND eye in 3D -- ~18 textured quads per glyph -- and the whole frame (both eyes + the bottom
 * panel) batches into ONE citro2d object buffer before C3D_FrameEnd flushes it. A pathological cue
 * (e.g. High School DxD S02e12's "Boost! " x32 line) fills ~4 lines of text, which at the default
 * 4096-object cap tips the buffer over mid-frame: citro2d's auto-flush then fires between the two 3D
 * targets and HARD-LOCKS the GPU (a glitched frame, then a power-off). Two guards, belt and braces:
 *   - a roomier object cap so a normal frame never reaches the auto-flush ceiling, and
 *   - SUB_DRAW_MAX: a hard limit on the visible bytes of ONE block, so no single cue can exceed the
 *     budget however long it is. 200 B is well past any legible line; only a spam line is clipped. */
#define SUB_C2D_OBJECTS 8192
#define SUB_DRAW_MAX 200   /* bytes of one on-screen block actually drawn (the rest is dropped) */
/* What a cue carries besides its text. Plain SRT gets the defaults; ASS fills them from its style
 * and its leading override tags, and an SRT's own {\an8} / <i> are honoured the same way.
 *   top  -- drawn in the TOP block (signs, \an4-9, or positioned in the upper half), not the bottom
 *   ital -- slanted: the bitmap faces shear their rows, the console's font is sheared on the GPU
 *   bold -- emboldened: every face draws its fill twice, 1px apart (none of them has a bold cut)
 *   col  -- SUB_COL_SET | 0x00RRGGBB, or 0 for the usual white */
#define SUB_COL_SET 0x01000000u
typedef struct { int64_t s, e; u32 col; u16 ord; u8 top, ital, bold, sty; char t[SUB_TXT]; } SubCue;
static SubCue *g_subs = NULL;
static int  g_nsubs = 0;
static int  g_sub_on = 0;      /* enabled */
/* Vertical placement: pixels from the BOTTOM of the top screen to the bottom of the caption
 * block. One continuous number rather than a TOP/BOTTOM pair -- letterboxed encodes put the black
 * bar in a different place on every film, and a two-way switch can't sit a caption in it. */
static int  g_sub_pos = 10;
#define SUB_POS_MAX 216        /* 240 tall: still leaves a line's worth on screen at the top */
#define SUB_POS_DEF 10
/* The top (signs / \an8) block's distance DOWN from the top edge -- the mirror of g_sub_pos, so
 * someone who lifts the dialogue off the bottom edge can drop the signs the same amount and keep
 * the frame symmetrical. It was a fixed 4 px. Half the screen is plenty: past that it is no
 * longer a top block. */
static int  g_sub_tpos = SUB_POS_DEF;
#define SUB_TPOS_MAX 120
#define SUB_TPOS_DEF SUB_POS_DEF  /* same gap as the bottom out of the box: symmetrical until changed */
/* LINKED (the default): the top block mirrors g_sub_pos, so moving either row moves both and the
 * frame stays symmetrical. Unlinking freezes the top where it is and lets the two differ -- for a
 * letterbox that is not centred, where the bars top and bottom are different heights. */
static int  g_sub_link = 1;
static int sub_tpos(void) {
    if (!g_sub_link) return g_sub_tpos;
    return g_sub_pos > SUB_TPOS_MAX ? SUB_TPOS_MAX : g_sub_pos;
}
/* d is in the row's own direction: px UP for the bottom row, px DOWN for the top one. Linked, a
 * bigger top gap is the same thing as a bigger bottom gap, so both rows land on g_sub_pos. */
static void sub_nudge(int topblk, int d) {
    if (topblk && !g_sub_link) {
        g_sub_tpos += d;
        if (g_sub_tpos < 0) g_sub_tpos = 0;
        if (g_sub_tpos > SUB_TPOS_MAX) g_sub_tpos = SUB_TPOS_MAX;
        return;
    }
    g_sub_pos += d;
    if (g_sub_pos < 0) g_sub_pos = 0;
    if (g_sub_pos > SUB_POS_MAX) g_sub_pos = SUB_POS_MAX;
}
static void sub_link_toggle(void) {
    if (g_sub_link) g_sub_tpos = sub_tpos();   /* unlocking: the top stays exactly where it is */
    g_sub_link = !g_sub_link;
}
static int  g_sub_depth = 0;   /* 3D parallax: per-eye horizontal shift (-=out toward you, +=into screen) */
static int  g_sub_size = 1;    /* 1..SUB_SIZE_MAX; the step maps to a scale per font (see SUB_*_SC) */
#define SUB_SIZE_MAX 7
#define SUB_SIZE_OLD 4         /* the coarse 1..4 ladder this replaced (config compatibility) */
/* Which face draws a cue. The console's own font is proportional and anti-aliased and simply
 * looks better than an 8x16 bitmap -- but it only carries what the console's REGION shipped
 * (no Hangul outside Korean units, no kana/kanji outside Japanese ones). SYSTEM therefore means
 * "system font when it covers this cue, our tables when it does not"; PIXEL forces our tables. */
static int  g_sub_font = 0;    /* 0 = system (auto-fallback), 1 = pixel */
/* Framing: crop a letterboxed encode out to the panel edges. The zoom is MEASURED off the picture
 * (see lb_*), so this is one switch rather than a percentage to hand-tune, and it is deliberately
 * independent of the 3D slider -- the slider stays purely the console's 2D/3D control. */
static int  g_zoom = 100;      /* per movie: percent magnification, 100 = the encode untouched */
#define ZOOM_MIN 100
#define ZOOM_MAX 250
/* Convergence: per-eye horizontal shift in px (+ = eyes apart = the scene sits back behind the
 * glass, - = eyes together = it comes toward you). Relocates the depth window; does not compress
 * it -- nothing available to us compresses it except mixing the views. */
static int  g_conv = 0;
#define CONV_MAX 3             /* measured on hardware: past ~3px the barrier's crosstalk turns
                                * the doubled edges from "pushed back" into unwatchable */
/* Ghost cancellation: percent of the opposite eye subtracted before display, countering the
 * barrier's crosstalk. Off by default: it clips where the result would go below black, and the
 * right amount depends on where your head is. */
static int  g_ghost = 0;
#define GHOST_MAX 25
static float lb_fill_zoom(void);   /* measured fill factor, for the menu (defined below) */
static int64_t g_sub_off = 0;  /* timing offset in us (+ = show later, - = show earlier) */
/* Encoding for 8-bit (non-UTF-8) SRTs -- UTF-8 is auto-detected; the various legacy codepages
 * can't be told apart from the bytes, so the user picks. Index into sub_cp_hi[] (see subcp.h). */
static int  g_sub_enc = 0;     /* 0=Western 1=Turkish 2=Cyrillic 3=Greek 4=Central-Euro */
static int  g_sub_mode = -1;   /* resolved for the loaded file: -1 = UTF-8, else 0..4 codepage */
static const char *g_sub_enc_name[5] = { "Western", "Turkish", "Cyrillic", "Greek", "Central Eur" };
static char g_sub_file[512] = "";

static int sub_parse_ts(const char *p, int64_t *us) {
    int h, m, s, ms;
    if (sscanf(p, "%d:%d:%d,%d", &h, &m, &s, &ms) == 4 ||
        sscanf(p, "%d:%d:%d.%d", &h, &m, &s, &ms) == 4) {
        *us = ((int64_t)h * 3600 + m * 60 + s) * 1000000LL + (int64_t)ms * 1000; return 1;
    }
    return 0;
}
/* a stray high byte (non-UTF-8 SRT) -> Unicode, treating it as Windows-1252 / Latin-1 */
static uint32_t cp1252(unsigned char c) {
    switch (c) {
        case 0x91: case 0x92: return 0x2019;   /* curly ' */
        case 0x93: case 0x94: return 0x201C;   /* curly " */
        case 0x96: case 0x97: return 0x2013;   /* en/em dash */
        case 0x85: return 0x2026;              /* ellipsis */
        default: break;
    }
    return (c >= 0xA0) ? c : '?';              /* 0xA0-0xFF map 1:1 to Latin-1 Unicode */
}
/* strip HTML-ish tags; normalize smart punctuation to ASCII; KEEP renderable UTF-8 (Latin-1,
 * Greek, ♪) so foreign languages display; anything we have no glyph for becomes '?'. Accepts
 * both UTF-8 and CP1252/Latin-1 single-byte SRTs, and re-emits everything as UTF-8. */
static void sub_clean(const char *in, char *out, int cap) {
    const unsigned char *p = (const unsigned char *)in; int o = 0;
    while (*p && o < cap - 6) {
        unsigned char c = *p;
        if (c == '<') {                       /* <i>, <font ...> -- but "<3" and "2 < 5" are text */
            const char *q = (const char *)p + 1; if (*q == '/') q++;
            const char *e = ((*q | 0x20) >= 'a' && (*q | 0x20) <= 'z') ? strchr(q, '>') : NULL;
            if (e) { p = (const unsigned char *)e + 1; continue; }
        }
        if (c < 0x80) { out[o++] = (char)c; p++; continue; }
        uint32_t cp; int n;
        if (g_sub_mode >= 0) { cp = sub_cp_hi[g_sub_mode][c - 0x80]; n = 1; }   /* 8-bit codepage */
        else if ((c & 0xE0) == 0xC0 && p[1]) { cp = ((uint32_t)(c & 0x1F) << 6) | (p[1] & 0x3F); n = 2; }   /* UTF-8 */
        else if ((c & 0xF0) == 0xE0 && p[1] && p[2]) { cp = ((uint32_t)(c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); n = 3; }
        else if ((c & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) { cp = ((uint32_t)(c & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F); n = 4; }
        else { cp = cp1252(c); n = 1; }   /* stray high byte in an otherwise-UTF-8 file */
        if      (cp == 0x2018 || cp == 0x2019 || cp == 0x201B) out[o++] = '\'';
        else if (cp == 0x201C || cp == 0x201D)                 out[o++] = '"';
        else if (cp == 0x2013 || cp == 0x2014)                 out[o++] = '-';
        else if (cp == 0x00A0)                                 out[o++] = ' ';   /* nbsp */
        else if (cp == 0x2026) { if (o < cap - 3) { out[o++]='.'; out[o++]='.'; out[o++]='.'; } }
        else if (sub_glyph(cp) || sub_glyph16(cp)) {           /* renderable -> emit as UTF-8 */
            if (cp < 0x80) out[o++] = (char)cp;
            else if (cp < 0x800) { out[o++] = (char)(0xC0 | (cp >> 6)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
            else { out[o++] = (char)(0xE0 | (cp >> 12)); out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
        }
        else out[o++] = '?';                                  /* no glyph for this codepoint */
        p += n;
    }
    out[o] = 0;
}
/* Is the whole file valid UTF-8? (unambiguous, so we can auto-detect it). Rewinds the file. */
static int sub_is_utf8(FILE *f) {
    rewind(f);
    int c, cont = 0;
    while ((c = fgetc(f)) != EOF) {
        unsigned char b = (unsigned char)c;
        if (cont) { if ((b & 0xC0) != 0x80) { rewind(f); return 0; } cont--; }
        else if (b < 0x80) continue;
        else if ((b & 0xE0) == 0xC0) cont = 1;
        else if ((b & 0xF0) == 0xE0) cont = 2;
        else if ((b & 0xF8) == 0xF0) cont = 3;
        else { rewind(f); return 0; }
    }
    rewind(f);
    return cont == 0;
}
/* ---- override tags + escapes (ASS, and the ASS tags that turn up inside SRTs) ----------------
 * {\an8} is all over SRTs converted from ASS and used to be printed literally. Only tags BEFORE
 * the first visible character set the cue's look: one colour and one slant per cue is what the
 * renderers can draw. Text inside a drawing ({\p1}..{\p0}) is vector commands, not words. */
typedef struct { int an, pos, posy, ital, bold, draw, ci, cb; u32 col; } SubTags;   /* ci/cb: see sub_tags */
static void sub_tags_init(SubTags *tg) { memset(tg, 0, sizeof *tg); tg->ital = -1; tg->bold = -1; }
static u32 sub_rgb(u32 r, u32 g, u32 b);
/* &HAABBGGRR / &HBBGGRR (ASS) or a decimal BGR (SSA styles) -> SUB_COL_SET | 0x00RRGGBB */
static u32 ass_col(const char *p) {
    while (*p == ' ') p++;
    unsigned long v;
    if (p[0] == '&' && (p[1] == 'H' || p[1] == 'h')) v = strtoul(p + 2, NULL, 16);
    else v = strtoul(p, NULL, 10);
    return sub_rgb(v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF);
}
static u32 sub_rgb(u32 r, u32 g, u32 b) {
    /* a dark fill is for a style that draws its own box or glow -- with our plain black outline
     * it would vanish into the video, so anything that dim stays white */
    if (r * 299 + g * 587 + b * 114 < 50 * 1000) return 0;    /* luma < 50: pure red (76) stays */
    if (r == 0xFF && g == 0xFF && b == 0xFF) return 0;          /* white is the default anyway */
    return SUB_COL_SET | (r << 16) | (g << 8) | b;
}
/* SSA v4 \a / Alignment: 1-3 bottom, 5-7 top, 9-11 middle -> numpad 1-9 like \an */
static int ass_legacy_an(int a) {
    static const signed char m[12] = { 0, 1, 2, 3, 0, 7, 8, 9, 0, 4, 5, 6 };
    return (a >= 1 && a <= 11) ? m[a] : 0;
}
/* Styles switched on before the first word apply to the whole cue. One switched OFF with more
 * words still to come was only ever a span ("this is {\i1}really{\i0} bad") -- drawing the whole
 * line in italics would be wrong, so the cue goes plain instead. The pending close is kept in
 * tg (ci/cb), so an SRT's second line can still cancel a first line's <i>...</i>. */
#define SUB_OPEN(f, c)  do { if (!seen) { tg->f = 1; tg->c = 0; } } while (0)
#define SUB_CLOSE(f, c) do { if (!seen) tg->f = 0; else if (tg->f == 1) tg->c = 1; } while (0)
static void sub_tags(const char *in, char *out, int cap, SubTags *tg) {
    int o = 0, seen = 0;
    for (const char *p = in; *p && o < cap - 1; ) {
        if (*p == '{') {
            const char *e = strchr(p, '}');
            if (!e) break;                                     /* unterminated: drop the rest */
            for (const char *q = p + 1; q < e; q++) {
                if (*q != '\\') continue;
                q++;
                if (q[0] == 'a' && q[1] == 'n' && q[2] >= '1' && q[2] <= '9') tg->an = q[2] - '0';
                else if (q[0] == 'a' && q[1] >= '0' && q[1] <= '9') tg->an = ass_legacy_an(atoi(q + 1));
                else if (!strncmp(q, "pos(", 4) || !strncmp(q, "move(", 5)) {
                    const char *c = strchr(q, ',');           /* \pos(x,y) / \move(x1,y1,..): y */
                    tg->pos = 1; if (c && c < e) tg->posy = atoi(c + 1);
                }
                else if (q[0] == 'p' && q[1] >= '0' && q[1] <= '9') tg->draw = (q[1] != '0');
                else if (q[0] == 'i' && q[1] == '1') SUB_OPEN(ital, ci);
                else if (q[0] == 'i' && q[1] == '0') SUB_CLOSE(ital, ci);
                /* \b1 / \b0, or a font weight (\b700); \blur, \be and \bord are other tags */
                else if (q[0] == 'b' && q[1] >= '0' && q[1] <= '9') {
                    int w = atoi(q + 1);
                    if (w == 1 || w >= 600) SUB_OPEN(bold, cb); else SUB_CLOSE(bold, cb);
                }
                else if (q[0] == 'r' && (q + 1 == e || q[1] == '\\')) {   /* \r: back to the style */
                    if (seen) { if (tg->ital == 1) tg->ci = 1; if (tg->bold == 1) tg->cb = 1; } }
                else if (!seen && (!strncmp(q, "c&H", 3) || !strncmp(q, "1c&H", 4)))
                    tg->col = ass_col(q[0] == 'c' ? q + 1 : q + 2);
            }
            p = e + 1; continue;
        }
        if (tg->draw) { p++; continue; }                       /* vector commands, not text */
        if (p[0] == '<') {                                     /* SRT's HTML-ish tags */
            const char *q = p + 1; int close = (*q == '/'); if (close) q++;
            const char *e = ((*q | 0x20) >= 'a' && (*q | 0x20) <= 'z') ? strchr(q, '>') : NULL;
            if (e) {                                           /* a real tag: act on it, drop it */
                int n1 = (int)(e - q);
                if (n1 == 1 && (*q | 0x20) == 'i') { if (close) SUB_CLOSE(ital, ci); else SUB_OPEN(ital, ci); }
                else if (n1 == 1 && (*q | 0x20) == 'b') { if (close) SUB_CLOSE(bold, cb); else SUB_OPEN(bold, cb); }
                else if (!close && !seen && !strncasecmp(q, "font", 4)) {   /* <font color="#rrggbb"> */
                    const char *h = strchr(q, '#');
                    if (h && h < e) { unsigned long v = strtoul(h + 1, NULL, 16);
                                      tg->col = sub_rgb((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF); }
                }
                p = e + 1; continue;
            }                                                  /* else "<3": plain text */
        }
        if (p[0] == '\\' && p[1] == 'N') { out[o++] = '\n'; p += 2; continue; }
        if (p[0] == '\\' && (p[1] == 'n' || p[1] == 'h')) { out[o++] = ' '; p += 2; continue; }
        if (*p != ' ') {                                       /* a visible character */
            if (tg->ci) { tg->ital = 0; tg->ci = 0; }          /* a closed span had words after it */
            if (tg->cb) { tg->bold = 0; tg->cb = 0; }
            seen = 1;
        }
        out[o++] = *p++;
    }
    out[o] = 0;
}
#undef SUB_OPEN
#undef SUB_CLOSE

/* ---- load ---------------------------------------------------------------------------------- */
static int sub_cmp(const void *a, const void *b) {
    const SubCue *x = (const SubCue *)a, *y = (const SubCue *)b;
    if (x->s != y->s) return x->s < y->s ? -1 : 1;
    if (x->e != y->e) return x->e < y->e ? -1 : 1;
    return (int)x->ord - (int)y->ord;                         /* stable: file order breaks ties */
}
/* Shared tail of every loader: time order (ASS events need not be in it, and the block builder
 * relies on it), then drop exact repeats -- ASS draws one line several times over (fill, shadow,
 * glow) and every copy would otherwise stack up as another line. */
static void subs_finish(void) {
    qsort(g_subs, g_nsubs, sizeof(SubCue), sub_cmp);
    int w = 0;
    for (int i = 0; i < g_nsubs; i++) {
        int dup = 0;
        for (int j = w - 1; j >= 0 && g_subs[j].s == g_subs[i].s && g_subs[j].e == g_subs[i].e; j--)
            if (g_subs[j].top == g_subs[i].top && !strcmp(g_subs[j].t, g_subs[i].t)) { dup = 1; break; }
        if (!dup) { if (w != i) g_subs[w] = g_subs[i]; w++; }
    }
    g_nsubs = w;
}
/* Does this file start like ASS/SSA? Decided from the bytes, not the name: an embedded track is
 * stashed under a fixed .srt name whatever it holds. */
static int sub_is_ass(FILE *f) {
    char head[256]; size_t n = fread(head, 1, sizeof head - 1, f); head[n] = 0; rewind(f);
    const char *p = head;
    if ((u8)p[0] == 0xEF && (u8)p[1] == 0xBB && (u8)p[2] == 0xBF) p += 3;   /* UTF-8 BOM */
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return !strncasecmp(p, "[Script Info]", 13);
}
static char *sub_trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}
/* split on commas into at most max fields; the last takes the rest (ASS Text holds commas) */
static int ass_split(char *s, char **f, int max) {
    int n = 0;
    while (n < max - 1) { f[n++] = s; char *c = strchr(s, ','); if (!c) return n; *c = 0; s = c + 1; }
    f[n++] = s;
    return n;
}
static int ass_field(char **names, int n, const char *want) {
    for (int i = 0; i < n; i++) if (!strcasecmp(sub_trim(names[i]), want)) return i;
    return -1;
}
static int ass_ts(const char *p, int64_t *us) {
    int h, m, s, cs;
    if (sscanf(p, " %d:%d:%d.%d", &h, &m, &s, &cs) != 4) return 0;
    *us = ((int64_t)h * 3600 + m * 60 + s) * 1000000LL + (int64_t)cs * 10000;   /* centiseconds */
    return 1;
}
#define ASS_MAXSTY 64
/* An embedded subtitle section bigger than this is ignored. Raw fansub ASS with per-syllable
 * karaoke reaches 1.4 MB (High School DxD S04E02); it is copied out in chunks and filtered as
 * it loads, so the cap only guards against a corrupt length. */
#define TRA_SUB_MAX (8 * 1024 * 1024)
#define ASS_FX_SHORT 250000      /* us: per-frame karaoke is 40 ms, real dialogue never this short */
/* A fansub can animate a line in letter by letter, ~50 bytes of \alpha\t tags per LETTER: High School
 * DxD BorN's OP translation runs 2.5 KB a line, and at 2048 the last few letters were cut off
 * ("...again and agai"). 16 KB is room for 300+ such letters; anything longer is cut, and the
 * rest of it drained, not read as the next line. */
#define ASS_LINE 16384
typedef struct { char name[40]; u32 col; u8 ital, bold, an; } AssStyle;
/* ASS/SSA -> cues. Same filtering as the builder's ass_to_srt.py, so a raw fansub file loaded off
 * the SD card does not strobe its karaoke: drawings, events too short to read and whole styles
 * that are an effect layer (decided from the data -- names are unreliable) are dropped. Signs
 * are KEPT and routed to the top block with anything aligned or positioned in the upper half. */
static int subs_load_ass(FILE *f) {
    static AssStyle sty[ASS_MAXSTY];
    static int st_n[ASS_MAXSTY + 1], st_short[ASS_MAXSTY + 1], st_tiny[ASS_MAXSTY + 1];
    static char line[ASS_LINE], raw[ASS_LINE];
    int nsty = 0, sec = 0, legacy = 0, play_y = 288;          /* 288: the spec's PlayResY default */
    /* field indices from the Format lines (defaults = the standard V4+ order) */
    int sN = 0, sCol = 3, sBo = 7, sIt = 8, sAl = 18, sCnt = 23;
    int eSt = 1, eEn = 2, eSy = 3, eTx = 9, eCnt = 10;
    static u8 fx[ASS_MAXSTY + 1];
    memset(st_n, 0, sizeof st_n); memset(st_short, 0, sizeof st_short); memset(st_tiny, 0, sizeof st_tiny);
    /* Two passes. The first only counts, per style, to find the effect layers; the second
     * stores the cues that are not in one. Filtering after storing let a raw fansub file fill
     * all SUB_MAX slots with opening karaoke and cut the dialogue off at 2:08. */
    for (int pass = 0; pass < 2; pass++) {
    if (pass) {
        for (int k = 0; k <= ASS_MAXSTY; k++)
            fx[k] = st_n[k] >= 50 && (st_short[k] * 2 > st_n[k] || st_tiny[k] * 2 > st_n[k]);
        rewind(f);
        sec = 0;
    }
    while (fgets(line, sizeof line, f)) {
        if (!strchr(line, '\n')) { int ch; while ((ch = fgetc(f)) != EOF && ch != '\n') { } }   /* drain an over-long line */
        char *l = sub_trim(line);
        if ((u8)l[0] == 0xEF && (u8)l[1] == 0xBB && (u8)l[2] == 0xBF) l += 3;
        if (l[0] == '[') {
            sec = !strncasecmp(l, "[Script Info]", 13) ? 1
                : !strncasecmp(l, "[V4+ Styles]", 12) ? 2
                : !strncasecmp(l, "[V4 Styles]", 11) ? (legacy = 1, sAl = 12, 2)
                : !strncasecmp(l, "[Events]", 8) ? 3 : 0;
            continue;
        }
        char *colon = strchr(l, ':');
        if (!colon) continue;
        *colon = 0;
        char *key = sub_trim(l), *val = colon + 1;
        if (sec == 1 && !strcasecmp(key, "PlayResY")) { int y = atoi(val); if (y > 0) play_y = y; }
        else if ((sec == 2 || sec == 3) && !strcasecmp(key, "Format")) {
            char *nm[32]; int n = ass_split(val, nm, 32);
            if (sec == 2) {
                int a = ass_field(nm, n, "Name"), b = ass_field(nm, n, "PrimaryColour"),
                    c = ass_field(nm, n, "Italic"), d = ass_field(nm, n, "Alignment"),
                    g = ass_field(nm, n, "Bold");
                if (a >= 0) sN = a; if (b >= 0) sCol = b; if (c >= 0) sIt = c; if (d >= 0) sAl = d;
                if (g >= 0) sBo = g;
                sCnt = n;
            } else {
                int a = ass_field(nm, n, "Start"), b = ass_field(nm, n, "End"),
                    c = ass_field(nm, n, "Style"), d = ass_field(nm, n, "Text");
                if (a >= 0) eSt = a; if (b >= 0) eEn = b; if (c >= 0) eSy = c; if (d >= 0) eTx = d;
                eCnt = n;
            }
        }
        else if (sec == 2 && !strcasecmp(key, "Style") && nsty < ASS_MAXSTY && !pass) {
            char *fl[32]; int n = ass_split(val, fl, sCnt < 32 ? sCnt : 32);
            if (n <= sN) continue;
            AssStyle *s = &sty[nsty++];
            char *nm = sub_trim(fl[sN]); if (*nm == '*') nm++;
            snprintf(s->name, sizeof s->name, "%s", nm);
            s->col  = (sCol < n) ? ass_col(fl[sCol]) : 0;
            s->ital = (sIt < n) ? (atoi(fl[sIt]) != 0) : 0;
            { int w = (sBo < n) ? atoi(fl[sBo]) : 0;          /* -1 = bold; some write a weight */
              s->bold = (w == -1 || w == 1 || w >= 600); }
            int al  = (sAl < n) ? atoi(fl[sAl]) : 2;
            s->an   = legacy ? ass_legacy_an(al) : (al >= 1 && al <= 9 ? al : 2);
            if (!s->an) s->an = 2;
        }
        else if (sec == 3 && !strcasecmp(key, "Dialogue") && g_nsubs < SUB_MAX) {
            char *fl[32]; int n = ass_split(val, fl, eCnt < 32 ? eCnt : 32);
            if (n <= eTx || n <= eSt || n <= eEn) continue;
            int64_t s, e;
            if (!ass_ts(fl[eSt], &s) || !ass_ts(fl[eEn], &e) || e <= s) continue;
            int si = ASS_MAXSTY;                                /* unknown style -> its own bucket */
            if (eSy < n) { char *nm = sub_trim(fl[eSy]); if (*nm == '*') nm++;
                           for (int k = 0; k < nsty; k++) if (!strcasecmp(sty[k].name, nm)) { si = k; break; } }
            if (pass && fx[si]) continue;                       /* an effect layer */
            if (!pass) st_n[si]++;
            if (e - s < ASS_FX_SHORT) { if (!pass) st_short[si]++; continue; }
            SubTags tg; sub_tags_init(&tg);
            sub_tags(fl[eTx], raw, sizeof raw, &tg);
            char clean[SUB_TXT]; sub_clean(raw, clean, sizeof clean);
            char *t = sub_trim(clean);
            if (!*t) continue;                                  /* a drawing, or tags with no text */
            int cps = 0; for (const char *q = t; *q; ) { uint32_t cp = u8_next(&q); if (cp > ' ') cps++; }
            if (!pass) { if (cps <= 2) st_tiny[si]++; continue; }   /* pass 1 only counts */
            int san = (si < nsty ? sty[si].an : 2);            /* the style's own alignment */
            int an = tg.an ? tg.an : san;
            SubCue *c = &g_subs[g_nsubs];
            c->s = s; c->e = e; c->ord = (u16)g_nsubs; c->sty = (u8)si;
            c->top  = tg.pos ? (tg.posy < play_y / 2) : (an >= 4);
            /* Karaoke romaji is typically a TOP-aligned style (\an7-9) whose lines carry a
             * per-line \an1-3 nudge (a template artifact). In the player's two-band layout that
             * line still belongs in the TOP band, so a top style wins over a within-cue bottom
             * \an -- otherwise the romaji drops to the bottom, stacked above the English line. */
            if (!tg.pos && san >= 4 && tg.an >= 1 && tg.an <= 3) c->top = 1;
            c->ital = tg.ital >= 0 ? (u8)tg.ital : (si < nsty ? sty[si].ital : 0);
            c->bold = tg.bold >= 0 ? (u8)tg.bold : (si < nsty ? sty[si].bold : 0);
            c->col  = tg.col ? tg.col : (si < nsty ? sty[si].col : 0);
            snprintf(c->t, sizeof c->t, "%s", t);
            g_nsubs++;
        }
    }
    }
    /* (fx above) effect layers: a style with 50+ events, most of them too short to read or a
     * glyph or two long, is karaoke/typesetting animation, not subtitles -- the same rule as the
     * builder's ass_to_srt.karaoke_styles */
    return g_nsubs;
}
/* SRT cues from a file or from text in memory (a stream's subtitles arrive in pieces) */
typedef struct { FILE *f; const char *p; } SubSrc;
static char *sub_gets(char *buf, int n, SubSrc *s) {
    if (s->f) return fgets(buf, n, s->f);
    if (!s->p || !*s->p) return NULL;
    const char *nl = strchr(s->p, '\n');
    size_t len = nl ? (size_t)(nl - s->p) + 1 : strlen(s->p);
    if (len > (size_t)n - 1) len = (size_t)n - 1;
    memcpy(buf, s->p, len); buf[len] = 0; s->p += len;
    return buf;
}
static void subs_parse_srt(SubSrc *src) {
    char line[512];
    while (g_nsubs < SUB_MAX && sub_gets(line, sizeof line, src)) {
        if (!strstr(line, "-->")) continue;                   /* the timing line of a cue */
        char sb[40], eb[40]; int64_t s, e;
        if (sscanf(line, "%39s --> %39s", sb, eb) != 2) continue;
        if (!sub_parse_ts(sb, &s) || !sub_parse_ts(eb, &e)) continue;
        char txt[SUB_TXT]; txt[0] = 0;
        SubTags tg; sub_tags_init(&tg);
        while (sub_gets(line, sizeof line, src)) {                 /* text lines until a blank line */
            char *nl = strpbrk(line, "\r\n"); if (nl) *nl = 0;
            if (!line[0]) break;
            char tagless[512]; sub_tags(line, tagless, sizeof tagless, &tg);   /* {\an8}, <i> */
            char clean[256]; sub_clean(tagless, clean, sizeof clean);   /* tags + smart quotes/accents -> ASCII */
            size_t tl = strlen(txt);
            if (tl && tl + 1 < SUB_TXT) txt[tl++] = '\n';
            snprintf(txt + tl, SUB_TXT - tl, "%s", clean);
        }
        SubCue *c = &g_subs[g_nsubs]; c->s = s; c->e = e; c->ord = (u16)g_nsubs; c->sty = 0;
        c->top = tg.pos ? 0 : (tg.an >= 4);               /* SRT has no PlayRes: \pos stays put */
        c->ital = tg.ital > 0; c->bold = tg.bold > 0; c->col = tg.col;
        snprintf(c->t, sizeof c->t, "%s", txt);
        g_nsubs++;
    }
}
static int subs_load(const char *path) {
    FILE *f = fopen(path, "rb"); if (!f) return 0;
    if (!g_subs) g_subs = (SubCue *)malloc(sizeof(SubCue) * SUB_MAX);
    if (!g_subs) { fclose(f); return 0; }
    /* Auto-detect UTF-8; otherwise decode as the user-selected 8-bit codepage. */
    g_sub_mode = sub_is_utf8(f) ? -1 : g_sub_enc;
    g_nsubs = 0;
    if (sub_is_ass(f)) {
        subs_load_ass(f);
    } else {
        SubSrc src = { f, NULL };
        subs_parse_srt(&src);
    }
    fclose(f);
    subs_finish();
    snprintf(g_sub_file, sizeof g_sub_file, "%s", path);
    return g_nsubs;
}
/* ---- what is on screen now -------------------------------------------------------------------
 * Every cue live at this instant, in two blocks: dialogue at the bottom, signs at the top. ASS
 * overlaps events constantly (two speakers, a sign under a line) and SRT does it occasionally;
 * showing only the first match hid the rest. One colour and slant per block is what the
 * renderers can draw, so a block keeps a look only when all its cues share it. In the bottom
 * block the cue that started LATER sits higher, which is how ASS stacks colliding lines. */
typedef struct { char t[SUB_TXT]; u32 col; int ital, bold; } SubBlock;
static void sub_block_add(SubBlock *b, const SubCue *c) {
    size_t L = strlen(b->t), n = strlen(c->t);
    if (L == 0) { snprintf(b->t, sizeof b->t, "%s", c->t); b->col = c->col; b->ital = c->ital; b->bold = c->bold; return; }
    if (strstr(b->t, c->t)) return;                            /* the same words, layered again */
    if (L + 1 + n < sizeof b->t) { b->t[L] = '\n'; memcpy(b->t + L + 1, c->t, n + 1); }
    /* cues that disagree on their look leave the block plain: an upright line drawn in italics
     * (or a white one in a sign's yellow) reads as wrong; plain only reads as unstyled */
    if (b->col != c->col) b->col = 0;
    if (b->ital != c->ital) b->ital = 0;
    if (b->bold != c->bold) b->bold = 0;
}
/* Cap one block's drawn text at SUB_DRAW_MAX bytes so a spam cue can't blow the GPU object budget.
 * Cut on a space when there is one near the limit (don't split a word), and never inside a UTF-8
 * multi-byte glyph (back up over 10xxxxxx continuation bytes). A legible line is far shorter than
 * this, so nothing real is touched; the "Boost! x32" line loses only its tail. */
static void sub_block_clamp(SubBlock *b) {
    size_t n = strlen(b->t);
    if (n <= SUB_DRAW_MAX) return;
    size_t cut = SUB_DRAW_MAX;
    while (cut > 0 && ((unsigned char)b->t[cut] & 0xC0) == 0x80) cut--;   /* not mid-codepoint */
    for (size_t k = cut; k > SUB_DRAW_MAX - 24 && k > 0; k--)             /* prefer a word boundary */
        if (b->t[k] == ' ') { cut = k; break; }
    b->t[cut] = 0;
}
static int subs_view(int64_t us, SubBlock *bot, SubBlock *top) {
    bot->t[0] = 0; bot->col = 0; bot->ital = 0; bot->bold = 0;
    top->t[0] = 0; top->col = 0; top->ital = 0; top->bold = 0;
    if (!g_sub_on) return 0;
    int64_t u = us - g_sub_off;   /* +offset delays the cue window (subs appear later) */
    for (int i = g_nsubs - 1; i >= 0; i--) {                  /* latest start first: stacks highest */
        const SubCue *c = &g_subs[i];
        if (!c->top && u >= c->s && u < c->e) sub_block_add(bot, c);
    }
    for (int i = 0; i < g_nsubs && g_subs[i].s <= u; i++) {   /* sorted by start: stop past now */
        const SubCue *c = &g_subs[i];
        if (c->top && u < c->e) sub_block_add(top, c);
    }
    sub_block_clamp(bot); sub_block_clamp(top);   /* keep the GPU draw budget bounded (see SUB_DRAW_MAX) */
    return bot->t[0] || top->t[0];
}
/* ---- per-movie subtitle settings ----------------------------------------------------------
 * Everything the SUBTITLES menu exposes -- on/off, position, size, delay, 3D depth, encoding and
 * the chosen track -- is stored per movie in .../resume/<key>.sub, so reopening a film restores
 * exactly what the viewer set last time. (Previously only the encoding persisted, in <key>.enc;
 * that file is still read as a fallback so existing choices survive the upgrade.) Written once
 * when the menu closes -- never mid-playback, because an SD write stalls the FS service. */
static void subcfg_path(const char *movie, char *out, size_t cap) {
    resume_path(movie, out, cap);                                   /* .../<key>.pos */
    size_t L = strlen(out);
    if (L >= 4) snprintf(out + L - 4, cap - (L - 4), ".sub");       /* -> .../<key>.sub */
}
/* ---- CSXTRA trailer: extras appended PAST the last block (the official player never reads
 * there -- hardware-validated; in-band extra streams hang it or choke its demux queue).
 * Layout: [blocks][sections][u64 payload_off][8B "CSXTRA01"]; section [4cc][u32 len][data]:
 * 'SUB0' = srt bytes, 'AUD0' = u32 rate, u16 chn, u16 samples/pkt, fixed-size ADPCM packets
 * (in-band framing) -> packet k sits at k*pktbytes, time = k*pktsamp/rate: seek is arithmetic. */
#define TRA_AUD_MAX 7          /* + the in-band track = the 8 the audio menu holds */
#define TRA_VID_MAX 3
static struct {
    int present;               /* footer found on this file */
    s64 payload_off;           /* demux window ends here (blocks only) */
    s64 sub_off[16]; u32 sub_len[16]; char sub_lang[16][4]; int sub_n;   /* SUB0/SUB1 tracks */
    s64 aud_off; u32 aud_pkts; /* AUD0/AUD1 packet array */
    u32 aud_rate, aud_pktbytes;
    u16 aud_chn, aud_pktsamp;
    char lang_main[4], lang_alt[4];   /* LNG0 / AUD1 tags ("ENG"/"JPN"); empty = untagged */
    /* every AUD0/AUD1 section, in file order (Audio Track 2, 3, ...). The aud_* fields above are
     * the ACTIVE one -- tra_aud_select() copies a track in -- so the reader needs no changes. */
    struct { s64 off; u32 pkts, rate, pktbytes; u16 chn, pktsamp; char lang[4]; } taud[TRA_AUD_MAX];
    int taud_n;
    /* alternate VIDEO versions: 'VID1' = char label[8] + a complete moflex (blocks only), played
     * as its own demux window. 'VLB0' = char label[8] of the in-band (main) version. */
    struct { s64 off, len; char lbl[8]; } tvid[TRA_VID_MAX];
    int tvid_n;
    char vid_main[8];
    /* 'VAU0': each video version's default audio track, main first (1 = track 1 .. 8; 0 = none) */
    u8 vaud[TRA_VID_MAX + 1]; int vaud_n;
} g_tra;
/* alternate video versions (SUPER MOFLEX 'VID1'): the ring engine fills these per file */
static int g_vid_n = 0, g_vid_sel = 0, g_vid_pend = -1, g_vid_req = 0;
static int g_vid_switched = 0;              /* the viewer just picked another version: its default audio applies */
static char g_vid_for[256];                 /* the file g_vid_sel belongs to */
static void tra_aud_select(int k) {
    if (k < 0 || k >= g_tra.taud_n) return;
    g_tra.aud_off = g_tra.taud[k].off; g_tra.aud_pkts = g_tra.taud[k].pkts;
    g_tra.aud_rate = g_tra.taud[k].rate; g_tra.aud_pktbytes = g_tra.taud[k].pktbytes;
    g_tra.aud_chn = g_tra.taud[k].chn; g_tra.aud_pktsamp = g_tra.taud[k].pktsamp;
    memcpy(g_tra.lang_alt, g_tra.taud[k].lang, 4);
}
static void trailer_probe(FILE *f) {
    memset(&g_tra, 0, sizeof g_tra);
    if (fseeko(f, -16, SEEK_END)) return;
    s64 fsz = (s64)ftello(f) + 16;
    u8 ft[16];
    if (fread(ft, 1, 16, f) != 16 || memcmp(ft + 8, "CSXTRA01", 8)) return;
    s64 off = 0;
    for (int i = 7; i >= 0; i--) off = (off << 8) | ft[i];   /* le64 */
    if (off <= 0 || off >= fsz - 16) return;
    g_tra.payload_off = off;
    s64 p = off, end = fsz - 16;
    while (p + 8 <= end) {
        u8 h[8];
        fseeko(f, p, SEEK_SET);
        if (fread(h, 1, 8, f) != 8) break;
        u32 len = h[4] | (h[5] << 8) | ((u32)h[6] << 16) | ((u32)h[7] << 24);
        if (len == 0 || p + 8 + (s64)len > end) break;   /* zero/overrun = corrupt trailer: stop */
        if (!memcmp(h, "SUB0", 4) && len > 0 && len <= TRA_SUB_MAX && g_tra.sub_n < 16) {
            int k = g_tra.sub_n++;
            g_tra.sub_off[k] = p + 8; g_tra.sub_len[k] = len; g_tra.sub_lang[k][0] = 0;
        }
        else if (!memcmp(h, "SUB1", 4) && len > 4 && len <= TRA_SUB_MAX && g_tra.sub_n < 16) {
            u8 l[4]; int k = g_tra.sub_n++;
            if (fread(l, 1, 4, f) == 4) { memcpy(g_tra.sub_lang[k], l, 3); g_tra.sub_lang[k][3] = 0; }
            g_tra.sub_off[k] = p + 12; g_tra.sub_len[k] = len - 4;
        }
        else if (!memcmp(h, "LNG0", 4) && len >= 4) {
            u8 l[4];
            if (fread(l, 1, 4, f) == 4) { memcpy(g_tra.lang_main, l, 3); g_tra.lang_main[3] = 0; }
        }
        else if ((!memcmp(h, "AUD0", 4) || !memcmp(h, "AUD1", 4)) && len > 8 && g_tra.taud_n < TRA_AUD_MAX) {
            int v1 = !memcmp(h, "AUD1", 4);
            int ah = v1 ? 12 : 8;
            u8 a[12];
            if ((u32)len > (u32)ah && fread(a, 1, ah, f) == (size_t)ah) {
                u32 rate = a[0] | (a[1] << 8) | ((u32)a[2] << 16) | ((u32)a[3] << 24);
                u16 chn = (u16)(a[4] | (a[5] << 8)), ps = (u16)(a[6] | (a[7] << 8));
                if (rate >= 8000 && rate <= 48000 && chn >= 1 && chn <= 2 && ps >= 256) {
                    int k = g_tra.taud_n++;
                    g_tra.taud[k].rate = rate; g_tra.taud[k].chn = chn; g_tra.taud[k].pktsamp = ps;
                    g_tra.taud[k].pktbytes = 4u * chn + (u32)ps * chn / 2;
                    g_tra.taud[k].off = p + 8 + ah;
                    g_tra.taud[k].pkts = (len - ah) / g_tra.taud[k].pktbytes;
                    memset(g_tra.taud[k].lang, 0, 4);
                    if (v1) memcpy(g_tra.taud[k].lang, a + 8, 3);
                }
            }
        }
        else if (!memcmp(h, "VID1", 4) && len > 8 + 64 && g_tra.tvid_n < TRA_VID_MAX) {
            u8 l[8];
            if (fread(l, 1, 8, f) == 8) {
                int k = g_tra.tvid_n++;
                memcpy(g_tra.tvid[k].lbl, l, 7); g_tra.tvid[k].lbl[7] = 0;
                g_tra.tvid[k].off = p + 16; g_tra.tvid[k].len = (s64)len - 8;
            }
        }
        else if (!memcmp(h, "VAU0", 4) && len >= 1) {
            u8 v[TRA_VID_MAX + 1]; int n = len < sizeof v ? (int)len : (int)sizeof v;
            if (fread(v, 1, n, f) == (size_t)n) { memcpy(g_tra.vaud, v, n); g_tra.vaud_n = n; }
        }
        else if (!memcmp(h, "VLB0", 4) && len >= 8) {
            u8 l[8];
            if (fread(l, 1, 8, f) == 8) { memcpy(g_tra.vid_main, l, 7); g_tra.vid_main[7] = 0; }
        }
        p += 8 + len;
    }
    tra_aud_select(0);         /* Audio Track 2 until the viewer picks another */
    g_tra.present = 1;
}



/* Copy embedded subtitle track k to the scratch file (fresh handle: the demuxer owns f). */
static int g_trsub_sel = 0;
#define EMB_SRT "sdmc:/moflex_player/.embedded.srt"
/* `open`: the video's own FILE when nothing else is reading it (at the start): a Big Top video
 * then reads the track over the connection it already has. A second connection opened and
 * closed while the video started could stall the start for minutes on a 3DS. */
static int trsub_stash_f(FILE *open, const char *path, int k) {
    if (k < 0 || k >= g_tra.sub_n) return 0;
    off_t back = open ? ftello(open) : 0;
    FILE *sf = open ? open : media_fopen(path);
    if (!sf) return 0;
    /* in chunks: a raw fansub track can run to megabytes, and the heap is needed for video */
    static char buf[32 * 1024];
    int ok = 0;
    if (!fseeko(sf, g_tra.sub_off[k], SEEK_SET)) {
        mkdir("sdmc:/moflex_player", 0777);
        FILE *o = fopen(EMB_SRT, "wb");
        if (o) {
            u32 left = g_tra.sub_len[k];
            while (left) {
                size_t n = left < sizeof buf ? left : sizeof buf;
                if (fread(buf, 1, n, sf) != n || fwrite(buf, 1, n, o) != n) break;
                left -= (u32)n;
            }
            fclose(o);
            ok = (left == 0);
            if (!ok) remove(EMB_SRT);                   /* never leave half a track to load */
        }
    }
    if (open) fseeko(open, back, SEEK_SET);
    else fclose(sf);
    return ok;
}
static int trsub_stash(const char *path, int k) { return trsub_stash_f(NULL, path, k); }


/* ---- dual-audio track selection (e.g. English first for the official player, original
 * language second for ours). Filled at open from the stream table; persisted per movie
 * with the subtitle settings. ---- */
#define ATRK_MAX 8                                       /* moflex files fill 4 at most; streams more */
static int g_atrk_streams[ATRK_MAX]; static int g_atrk_n = 0;   /* audio stream indices in this file */
static char g_atrk_lbl[ATRK_MAX][4];                     /* button labels: "ENG"/"JPN"/"A1".. */
static char g_atrk_name[ATRK_MAX][40];                   /* a stream's own track names ("" = use the label) */
static int g_atrk_sel = 0;                               /* chosen track ordinal (0 = first) */
static volatile int g_atrk_apply = 0;                    /* menu changed the track: player re-locks */
/* ...once the choice has rested this long: the button shows each press at once, and stepping
 * through four languages costs one re-lock (a network stream buffers for each), not four */
static u64 g_atrk_apply_at = 0;
#define ATRK_SETTLE_MS 800
static void atrk_pick(void) { g_atrk_apply = 1; g_atrk_apply_at = osGetTime() + ATRK_SETTLE_MS; }
static int atrk_due(void) { return g_atrk_apply && osGetTime() >= g_atrk_apply_at; }

/* ---- playback defaults (sdmc:/moflex_player/defaults.cfg) ----
 * A video with no .sub of its own used to start from fixed values (size 1, 10 px, first audio
 * track, built-in subtitles off), so a viewer who watches everything in Japanese with size-3
 * subtitles re-set all of it on every new episode. These are what such a video starts from
 * instead; anything changed in the player's menus still saves per video and wins next time. */
#define DEF_FILE "sdmc:/moflex_player/defaults.cfg"
static const char *const LANG_CODE[] = { "", "ENG", "JPN", "SPA", "FRE", "GER", "ITA", "POR",
                                         "RUS", "KOR", "CHI", "DUT", "SWE", "POL", "ARA", "HIN" };
static const char *const LANG_NAME[] = { "First track", "English", "Japanese", "Spanish", "French",
                                         "German", "Italian", "Portuguese", "Russian", "Korean",
                                         "Chinese", "Dutch", "Swedish", "Polish", "Arabic", "Hindi" };
#define LANG_N ((int)(sizeof LANG_CODE / sizeof LANG_CODE[0]))
static MoflexDefaults g_def;
static int g_def_loaded = 0;
static int g_cfg_fresh = 0;    /* this video has no .sub: the defaults are in charge of it */

/* ISO 639-2 has two codes for some languages (fre/fra, ger/deu ...); files carry either */
static int lang_match(const char *tag, int li) {
    if (!tag || !tag[0] || li <= 0 || li >= LANG_N) return 0;
    if (!strcasecmp(tag, LANG_CODE[li])) return 1;
    static const char *const ALT[][2] = { { "FRE", "FRA" }, { "GER", "DEU" }, { "CHI", "ZHO" },
                                          { "DUT", "NLD" }, { "ENG", "EN" }, { "JPN", "JA" } };
    for (size_t i = 0; i < sizeof ALT / sizeof ALT[0]; i++)
        if (!strcasecmp(LANG_CODE[li], ALT[i][0]) && !strcasecmp(tag, ALT[i][1])) return 1;
    return 0;
}
void moflex_defaults_reset(MoflexDefaults *d) {
    d->alang = 0; d->subs = MOFLEX_DEF_SUBS_AS_FOUND; d->slang = 0;
    d->size = 1; d->pos = SUB_POS_DEF; d->font = 0; d->depth = 0;
}
static void def_load(void) {
    if (g_def_loaded) return;
    g_def_loaded = 1;
    moflex_defaults_reset(&g_def);
    FILE *f = fopen(DEF_FILE, "rb"); if (!f) return;
    int v = 0, a, s, sl, sz, p, fn, dp;
    if (fscanf(f, "%d %d %d %d %d %d %d %d", &v, &a, &s, &sl, &sz, &p, &fn, &dp) == 8 && v == 1) {
        if (a >= 0 && a < LANG_N) g_def.alang = a;
        if (s >= 0 && s < MOFLEX_DEF_SUBS_N) g_def.subs = s;
        if (sl >= 0 && sl < LANG_N) g_def.slang = sl;
        if (sz >= 1 && sz <= SUB_SIZE_MAX) g_def.size = sz;
        if (p >= 0 && p <= SUB_POS_MAX) g_def.pos = p;
        g_def.font = !!fn;
        if (dp >= -16 && dp <= 16) g_def.depth = dp;
    }
    fclose(f);
}
void moflex_defaults_get(MoflexDefaults *d) { def_load(); *d = g_def; }
void moflex_defaults_set(const MoflexDefaults *d) {
    g_def = *d; g_def_loaded = 1;
    mkdir("sdmc:/moflex_player", 0777);
    FILE *f = fopen(DEF_FILE, "wb"); if (!f) return;
    fprintf(f, "1 %d %d %d %d %d %d %d\n", g_def.alang, g_def.subs, g_def.slang,
            g_def.size, g_def.pos, g_def.font, g_def.depth);
    fclose(f);
}
int  moflex_lang_count(void) { return LANG_N; }
const char *moflex_lang_code(int i) { return i > 0 && i < LANG_N ? LANG_CODE[i] : ""; }
const char *moflex_lang_name(int i) { return i >= 0 && i < LANG_N ? LANG_NAME[i] : "?"; }
int  moflex_sub_size_max(void) { return SUB_SIZE_MAX; }
int  moflex_sub_pos_max(void) { return SUB_POS_MAX; }

/* fresh video: the preferred built-in subtitle language, before the track is stashed */
static void def_pick_subtrack(void) {
    if (!g_cfg_fresh) return;
    g_trsub_sel = 0;
    for (int k = 0; k < g_tra.sub_n; k++)
        if (lang_match(g_tra.sub_lang[k], g_def.slang)) { g_trsub_sel = k; break; }
}
/* fresh video: the preferred audio language, once the track labels are known */
static void def_pick_audio(void) {
    if (!g_cfg_fresh || g_def.alang <= 0) return;
    for (int t = 0; t < g_atrk_n && t < ATRK_MAX; t++)
        if (lang_match(g_atrk_lbl[t], g_def.alang)) { g_atrk_sel = t; return; }
}
/* fresh video: subtitles on/off, once both the subtitles and the audio language are settled */
static void def_apply_subs(const char *alang) {
    if (!g_cfg_fresh || g_nsubs == 0) return;
    switch (g_def.subs) {
        case MOFLEX_DEF_SUBS_ON:  g_sub_on = 1; break;
        case MOFLEX_DEF_SUBS_OFF: g_sub_on = 0; break;
        case MOFLEX_DEF_SUBS_FOREIGN:
            /* an untagged track ("A1", "A2") tells us nothing: leave it as found */
            if (alang && alang[0] && !(alang[0] == 'A' && alang[1] >= '0' && alang[1] <= '9'))
                g_sub_on = !lang_match(alang, g_def.slang > 0 ? g_def.slang : 1);
            break;
    }
}
void moflex_defaults_apply_subs(const char *alang) { def_apply_subs(alang); }

static void subcfg_save(const char *movie) {
    if (g_kit_defer) { g_kit_sub_pending = 1; return; }   /* written by kit_flush_saves */
    mkdir("sdmc:/moflex_player", 0777); mkdir("sdmc:/moflex_player/resume", 0777);
    char p[256]; subcfg_path(movie, p, sizeof p);
    FILE *f = fopen(p, "wb"); if (!f) return;
    /* Fields 2 and 4 keep their ORIGINAL coarse meaning (TOP/BOTTOM, size out of 4) so a
     * downgrade still lands somewhere sane; the exact placement, the fine 1..7 size and the
     * framing ride in trailing fields, which older builds never read. */
    int coarse = (g_sub_size * SUB_SIZE_OLD + SUB_SIZE_MAX - 1) / SUB_SIZE_MAX;
    if (coarse < 1) coarse = 1;
    fprintf(f, "1 %d %d %d %d %lld %d %d %d %d %d %d %d %d %d %d %d\n%s\n", g_sub_on, g_sub_pos > 120, coarse,
            g_sub_depth, (long long)g_sub_off, g_sub_enc, g_atrk_sel, g_sub_font, g_sub_pos,
            g_sub_size, g_zoom, g_conv, g_ghost, g_sub_tpos, g_sub_link,
            g_vid_for[0] && !strcmp(g_vid_for, movie) ? g_vid_sel : 0, g_sub_file);
    fclose(f);
}
/* the saved video version (field 17 of the first line; 0 when absent). Read on its own because the
 * ring needs it BEFORE it opens the demuxer, while subcfg_load runs later. */
static int vsel_peek(const char *movie) {
    char p[256]; subcfg_path(movie, p, sizeof p);
    FILE *f = fopen(p, "rb"); if (!f) return 0;
    char line[512]; int v = 0;
    if (fgets(line, sizeof line, f)) {
        int n = 0; char *t = strtok(line, " \r\n");
        while (t) { if (++n == 17) { v = atoi(t); break; } t = strtok(NULL, " \r\n"); }
    }
    fclose(f);
    return v >= 0 && v <= TRA_VID_MAX ? v : 0;
}
static void subcfg_load(const char *movie) {
    /* Appearance is PER MOVIE, so start from the defaults every time: without this a film with no
     * saved config inherits whatever the previously-played one left in these globals. */
    g_sub_font = 0;                     /* the console's own face */
    g_sub_size = 1;
    g_sub_pos  = SUB_POS_DEF;
    g_sub_tpos = SUB_TPOS_DEF;
    g_sub_link = 1;
    g_zoom = ZOOM_MIN; g_conv = 0; g_ghost = 0;
    char p[256]; subcfg_path(movie, p, sizeof p);
    FILE *f = fopen(p, "rb");
    g_cfg_fresh = !f;
    if (!f) {   /* nothing saved for this video: start from the viewer's defaults */
        def_load();
        g_sub_size = g_def.size; g_sub_pos = g_def.pos; g_sub_font = g_def.font; g_sub_depth = g_def.depth;
        int e = subenc_load(movie); if (e >= 0) g_sub_enc = e;   /* pre-.sub: encoding only */
        return;
    }
    int ver = 0, on = 0, top = 0, size = 1, depth = 0, enc = 0; long long off = 0;
    if (fscanf(f, "%d %d %d %d %d %lld %d", &ver, &on, &top, &size, &depth, &off, &enc) == 7 && ver == 1) {
        int asel = 0, fnt = 0, pos = -1;
        if (fscanf(f, "%d", &asel) == 1 && asel >= 0 && asel < ATRK_MAX) g_atrk_sel = asel;   /* newer files */
        /* written since 60803: a file without them predates the choice, so it gets the default
         * rather than whatever the previously-played movie left in the global */
        g_sub_font = (fscanf(f, "%d", &fnt) == 1) ? !!fnt : 0;
        if (fscanf(f, "%d", &pos) == 1 && pos >= 0 && pos <= SUB_POS_MAX) g_sub_pos = pos;
        else g_sub_pos = top ? SUB_POS_MAX - 20 : SUB_POS_DEF;   /* migrate the old TOP/BOTTOM flag */
        g_sub_on    = !!on;
        /* size: the coarse 1..4 field spreads onto the 1..7 ladder (2 -> 3, 3 -> 5, 4 -> 7, so
         * the ends stay the ends), then the fine field overrides when this build wrote the file */
        g_sub_size  = (size >= 1 && size <= SUB_SIZE_OLD)
                      ? 1 + (size - 1) * (SUB_SIZE_MAX - 1) / (SUB_SIZE_OLD - 1) : 1;
        { int fine = 0;
          if (fscanf(f, "%d", &fine) == 1 && fine >= 1 && fine <= SUB_SIZE_MAX) g_sub_size = fine;
          int z = 0, cv = 0, gh = 0;
          if (fscanf(f, "%d", &z) == 1 && z >= ZOOM_MIN && z <= ZOOM_MAX) g_zoom = z;
          if (fscanf(f, "%d", &cv) == 1 && cv >= -CONV_MAX && cv <= CONV_MAX) g_conv = cv;
          if (fscanf(f, "%d", &gh) == 1 && gh >= 0 && gh <= GHOST_MAX) g_ghost = gh;
          int tp = -1;                                  /* top-block position, since 61008 */
          if (fscanf(f, "%d", &tp) == 1 && tp >= 0 && tp <= SUB_TPOS_MAX) g_sub_tpos = tp;
          int lk = 1;
          if (fscanf(f, "%d", &lk) == 1) g_sub_link = !!lk; }
        g_sub_depth = depth < -16 ? -16 : (depth > 16 ? 16 : depth);
        g_sub_off   = (int64_t)off;
        g_sub_enc   = (enc >= 0 && enc < 5) ? enc : 0;
        char line[512];
        if (fgets(line, sizeof line, f)) {                  /* consume the tail of the numbers line */
            if (fgets(line, sizeof line, f)) {              /* the track path is on its own line */
                size_t L = strlen(line);
                while (L && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = 0;
                if (L) snprintf(g_sub_file, sizeof g_sub_file, "%s", line);
            }
        }
    }
    fclose(f);
}
/* Settings screen "copy from a video": that video's saved appearance as defaults. Called from
 * the home screen, never during playback, so borrowing the playback globals is safe -- the next
 * film reloads them all through subcfg_load anyway. */
int moflex_defaults_from_movie(const char *path, MoflexDefaults *d) {
    subcfg_load(path);
    if (g_cfg_fresh) return 0;
    d->subs  = g_sub_on ? MOFLEX_DEF_SUBS_ON : MOFLEX_DEF_SUBS_OFF;
    d->size  = g_sub_size; d->pos = g_sub_pos; d->font = g_sub_font; d->depth = g_sub_depth;
    return 1;
}

/* auto-load a matching track at playback start: "<movie>.srt" beside the file, else moviedata/;
 * then the same two places for .ass and .ssa. SRT first: where both exist it is the one someone
 * went to the trouble of making for this player. */
static void subs_autoload(const char *moviepath) {
    g_nsubs = 0; g_sub_on = 0; g_sub_off = 0; g_sub_file[0] = 0;   /* offset is per-movie */
    subcfg_load(moviepath);   /* this movie's saved settings (else the viewer's defaults) */
    def_pick_subtrack();      /* fresh video: the preferred built-in subtitle language */
    if (g_sub_file[0]) {      /* the exact track they were watching with -- keeps their on/off choice */
        char want[512]; snprintf(want, sizeof want, "%s", g_sub_file);   /* subs_load() rewrites g_sub_file */
        /* The embedded stash is a CACHE at a FIXED path. Rebuilding a movie rewrites the
         * subtitles inside it but never touches that file, so loading it blind replays the
         * subtitles the movie had the FIRST time it was opened -- re-timed subtitles looked like
         * they were being ignored, because they were. Re-extract before trusting it. */
        if (!strcmp(want, EMB_SRT) && g_tra.sub_n > 0) {
            if (g_trsub_sel < 0 || g_trsub_sel >= g_tra.sub_n) g_trsub_sel = 0;
            trsub_stash(moviepath, g_trsub_sel);
        }
        if (subs_load(want)) return;
        g_sub_file[0] = 0;    /* the saved track is gone -> fall through to the sidecar search */
    }
    const char *b = strrchr(moviepath, '/'); b = b ? b + 1 : moviepath;
    char stem[256]; snprintf(stem, sizeof stem, "%s", b);
    char *dot = strrchr(stem, '.'); if (dot) *dot = 0;
    static const char *const ext[3] = { "srt", "ass", "ssa" };
    char cand[600];
    for (int k = 0; k < 3; k++) {
        snprintf(cand, sizeof cand, "%.*s%s.%s", (int)(b - moviepath), moviepath, stem, ext[k]);   /* sidecar */
        if (subs_load(cand)) { g_sub_on = 1; return; }
        snprintf(cand, sizeof cand, "sdmc:/moflex_player/moviedata/%s.%s", stem, ext[k]);           /* moviedata */
        if (subs_load(cand)) { g_sub_on = 1; return; }
    }
}

/* draw the active cue straight onto the (rotated) TOP framebuffer, both eyes in 3D.
 * The top screen is now 24-bit BGR8, so subtitle colours (RGB565 constants shared with the UI)
 * are expanded to 8 bits per channel and packed B | G<<8 | R<<16 to match sub_fbpx. */
static inline u32 rgb565_bgr8(u16 c) {
    u32 r = (u32)(((c >> 11) & 0x1F) * 255 / 31);
    u32 g = (u32)(((c >> 5)  & 0x3F) * 255 / 63);
    u32 b = (u32)(( c        & 0x1F) * 255 / 31);
    return b | (g << 8) | (r << 16);
}
/* 16x16 bitmap for a codepoint (Hangul / kana / JIS X 0208 kanji), NULL if it is not one.
 * These scripts cannot be drawn in an 8x8 cell: Hangul stacks three jamo, kanji carry far more
 * strokes than 64 pixels hold. */
static const unsigned short *sub_glyph16(uint32_t cp) {
    if (cp >= FONT16_KANA_LO && cp <= FONT16_KANA_HI) return font16_kana[cp - FONT16_KANA_LO];
    if (cp >= 0xAC00 && cp <= 0xD7A3) {                  /* KS X 1001 syllables, indexed */
        int a = 0, b = FONT16_HANGUL_N - 1;
        while (a <= b) { int m = (a + b) >> 1; unsigned c = font16_hangul_cp[m];
            if (c == cp) return font16_hangul[m];
            if (c < cp) a = m + 1; else b = m - 1; }
        return NULL;
    }
    int lo = 0, hi = FONT16_CJK_N - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1; unsigned c = font16_cjk_cp[mid];
        if (c == cp) return font16_cjk[mid];
        if (c < cp)  lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}
/* 8x16: the alphabetic scripts at the same height as the wide ones, so a line mixing English
 * and Japanese has a single glyph height and accents have room (an 8x8 cedilla was a stub). */
static const unsigned char *sub_glyph8x16(uint32_t cp) {
    int lo = 0, hi = FONT8X16_N - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1; unsigned c = font8x16_cp[mid];
        if (c == cp) return font8x16[mid];
        if (c < cp)  lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}
/* Rows of a glyph cell that actually carry ink. A 16x16 kanji fills its cell, while an 8x16
 * Latin letter leaves ~5 rows of built-in padding -- packing lines by cell height therefore put a
 * near-blank line between Latin rows while Japanese looked right. Lines are spaced on ink. */
static void sub_cp_ink(uint32_t cp, int *top, int *bot) {
    const unsigned short *w = sub_glyph16(cp);
    if (w) { for (int r = 0; r < 16; r++) if (w[r]) { if (r < *top) *top = r; if (r > *bot) *bot = r; }
             return; }
    const unsigned char *n = sub_glyph8x16(cp);
    if (n) { for (int r = 0; r < 16; r++) if (n[r]) { if (r < *top) *top = r; if (r > *bot) *bot = r; }
             return; }
    const char *g = sub_glyph(cp);
    if (g) for (int r = 0; r < 8; r++) if (g[r]) {          /* 8x8 sits on the 16px baseline */
        int rr = r + 8; if (rr < *top) *top = rr; if (rr > *bot) *bot = rr; }
}
static void sub_line_ink(const char *s, int *top, int *bot) {
    *top = 16; *bot = -1;
    while (*s) sub_cp_ink(u8_next(&s), top, bot);
    if (*bot < 0) { *top = 0; *bot = 15; }                  /* blank line: keep a full row */
}
/* width of one codepoint in 8px cells: wide glyphs take two */
static int sub_cp_cells(uint32_t cp) { return sub_glyph16(cp) ? 2 : 1; }
/* cells a whole string occupies, and whether it contains any 16px glyph */
static int sub_str_cells(const char *s) {
    int n = 0; while (*s) n += sub_cp_cells(u8_next(&s)); return n;
}
/* PROPORTIONAL metrics for the bitmap face. The glyphs live in a fixed 8px cell but their ink
 * almost never fills it, so advancing a flat 8px spaced an 'i' like an 'm' and the result read as
 * a monospaced terminal rather than a subtitle. Measure the inked columns and advance by those.
 * Wide (16x16) glyphs keep their cell: CJK really is monospaced.
 *   *bear = first inked column (draw at x - *bear so the ink lands one column in)
 *   *adv  = pen movement to the next glyph (ink width + one blank column each side)  */
static void sub_cp_metrics(uint32_t cp, int *bear, int *adv) {
    *bear = 0;
    if (cp == ' ' || cp == '\t') { *adv = 5; return; }          /* no ink: a readable word space */
    if (sub_glyph16(cp)) { *adv = 16; return; }
    int lo = 99, hi = -1;
    const unsigned char *n = sub_glyph8x16(cp);
    if (n) { for (int r = 0; r < 16; r++) for (int c = 0; c < 8; c++)
                 if (n[r] & (1 << c)) { if (c < lo) lo = c; if (c > hi) hi = c; } }
    else {
        const char *g = sub_glyph(cp);
        if (!g) { *adv = 8; return; }                           /* unknown -> the '?' cell */
        for (int r = 0; r < 8; r++) for (int c = 0; c < 8; c++)
            if (g[r] & (1 << c)) { if (c < lo) lo = c; if (c > hi) hi = c; }
    }
    if (hi < 0) { *adv = 5; return; }                           /* inkless glyph in the table */
    *bear = lo - 1;                                             /* one blank column of side bearing */
    *adv  = (hi - lo + 1) + 2;
}
static int sub_cp_adv(uint32_t cp) { int b, a; sub_cp_metrics(cp, &b, &a); return a; }
static int sub_str_adv(const char *s) {
    int n = 0; while (*s) n += sub_cp_adv(u8_next(&s)); return n;
}
static int sub_line_tall(const char *s) {
    while (*s) if (sub_glyph16(u8_next(&s))) return 1;
    return 0;
}
static void sub_fbpx(u8 *fb, int x, int y, u32 c) {
    if ((unsigned)x < SCR_W && (unsigned)y < SCR_H) {
        u8 *p = fb + ((size_t)x * SCR_H + (SCR_H - 1 - y)) * 3;
        p[0] = (u8)(c & 0xFF); p[1] = (u8)((c >> 8) & 0xFF); p[2] = (u8)((c >> 16) & 0xFF);  /* B,G,R */
    }
}
/* ital: shear each row right by a quarter of its height above the baseline -- the bitmap faces
 * have no italic cut, and a 1-in-4 slant reads as one at every size */
/* bold: each lit pixel is also lit one column right -- the usual faux bold for a bitmap face */
static void sub_fbtext(u8 *fb, int x, int y, int sc, u32 col, const char *s, int ital, int bold) {
    int tall = sub_line_tall(s);            /* a 16px line drops the 8px glyphs to its baseline */
    int lh = (tall ? 16 : 8) * sc;          /* the line's height: the shear runs over all of it */
#define SH(ry) (ital ? (lh - 1 - (ry)) >> 2 : 0)
    while (*s) {
        uint32_t cp = u8_next(&s);                          /* one UTF-8 codepoint per glyph */
        const unsigned short *w = sub_glyph16(cp);
        if (w) {                                            /* 16x16: Hangul, kana, kanji */
            for (int row = 0; row < 16; row++) { unsigned bits = w[row];
                for (int c = 0; c < 16; c++) if (bits & (0x8000u >> c))
                    for (int a = 0; a < sc; a++) for (int b = 0; b < sc; b++)
                    { int px = x + c * sc + a + SH(row * sc + b), py = y + row * sc + b;
                      sub_fbpx(fb, px, py, col); if (bold) sub_fbpx(fb, px + 1, py, col); }
            }
            x += 16 * sc;
            continue;
        }
        const char *g = sub_glyph(cp); if (!g) g = font8x8_basic['?'];   /* no glyph -> '?' */
        int o8 = tall ? 8 * sc : 0, y8 = y + o8;            /* sit on the tall line's baseline */
        for (int row = 0; row < 8; row++) { char bits = g[row];
            for (int c = 0; c < 8; c++) if (bits & (1 << c))
                for (int a = 0; a < sc; a++) for (int b = 0; b < sc; b++)
                { int px = x + c * sc + a + SH(o8 + row * sc + b), py = y8 + row * sc + b;
                  sub_fbpx(fb, px, py, col); if (bold) sub_fbpx(fb, px + 1, py, col); }
        }
        x += 8 * sc;
    }
#undef SH
}
static void sub_fbfill(u8 *fb, u32 c) { int n = SCR_W * SCR_H; for (int i = 0; i < n; i++) sub_fbpx(fb, i / SCR_H, SCR_H - 1 - (i % SCR_H), c); }

#define SUB_MAXLN 4
#define SUB_LNW  160                        /* line buffer in BYTES (UTF-8: up to 3 per glyph) */
#define SUB_MARGIN 10                       /* px kept clear at each side of the top screen */
/* Set by every wrap: 1 when the cue needed more than SUB_MAXLN lines and the rest was dropped.
 * The renderers read it to step the size down until the whole cue fits. */
static int g_sub_wrap_cut = 0;
/* Width a caption may use: the screen less the margins, the outline, and the per-eye 3D shift --
 * a centred line as wide as the screen loses |dep| px off one edge in each eye. */
static int sub_budget_px(int dep) {
    if (dep < 0) dep = -dep;
    int w = SCR_W - 2 * (SUB_MARGIN + dep + 1);
    return w < 64 ? 64 : w;
}

/* Greedy-wrap ONE source line [seg,segend) at width maxw into out[]. Returns the line count, or
 * SUB_MAXLN + 1 when it needs more lines than out[] holds (out[] then has the first SUB_MAXLN).
 * `width` measures one codepoint in whatever unit `maxw` is given in: cells for the classic
 * framebuffer blit, PIXELS for the proportional texture path. The byte budget is enforced
 * separately (maxcp) so a pixel budget can be large without overrunning the line buffer.
 * *widest (when given) gets the widest word, which is as narrow as a balanced wrap may go. */
static int seg_wrap_u(const char *seg, const char *segend, char out[SUB_MAXLN][SUB_LNW], int maxw,
                      int (*width)(uint32_t), int *widest) {
    const int maxcp = (SUB_LNW - 1) / 3;         /* UTF-8 worst case: guard the byte buffer */
    int nl = 0;
    char cur[SUB_LNW]; int cb = 0, cw = 0, cn = 0;  /* current line: bytes, width, codepoints */
    if (widest) *widest = 0;
    for (const char *p = seg; p < segend; ) {
        while (p < segend && (*p == ' ' || *p == '\t' || *p == '\r')) p++;
        if (p >= segend) break;
        const char *w = p; int ww = 0, wn = 0;      /* word: byte range [w,p), ww wide, wn cps */
        while (p < segend && *p != ' ' && *p != '\t' && *p != '\r') {
            const char *q = p; uint32_t cp = u8_next(&q);
            if (ww > 0 && (ww + width(cp) > maxw || wn >= maxcp)) break;   /* CJK: no spaces to
                                                                  * break on, so break inside
                                                                  * the run rather than
                                                                  * truncating it */
            p = q; ww += width(cp); wn++;
        }
        if (widest && ww > *widest) *widest = ww;
        int wb = (int)(p - w), sp = width(' ');
        if (cw == 0) { memcpy(cur, w, wb); cb = wb; cw = ww; cn = wn; }
        else if (cw + sp + ww <= maxw && cn + 1 + wn <= maxcp) {
            cur[cb++] = ' '; memcpy(cur + cb, w, wb); cb += wb; cw += sp + ww; cn += 1 + wn; }
        else { if (nl >= SUB_MAXLN) return SUB_MAXLN + 1;
               cur[cb] = 0; snprintf(out[nl++], SUB_LNW, "%s", cur);
               memcpy(cur, w, wb); cb = wb; cw = ww; cn = wn; }
    }
    if (cb > 0) {
        if (nl >= SUB_MAXLN) return SUB_MAXLN + 1;   /* a pending line with nowhere to go */
        cur[cb] = 0; snprintf(out[nl++], SUB_LNW, "%s", cur);
    }
    return nl;
}
/* Wrap a cue into display lines: keep the SRT's own line breaks (dialogue dashes),
 * and word-wrap only within each of those lines. Returns line count.
 * BALANCED: a source line that needs k lines is re-wrapped at the narrowest width that still gives
 * k, so a cue one word too long becomes two even halves instead of a full-width line over a lone
 * word. The width never goes below the widest word, so balancing never splits a word. */
static int sub_wrap_u(const char *t, char lines[SUB_MAXLN][SUB_LNW], int maxw,
                      int (*width)(uint32_t)) {
    if (maxw < 1) maxw = 1;
    int nl = 0;
    g_sub_wrap_cut = 0;
    char tmp[SUB_MAXLN][SUB_LNW];
    for (const char *seg = t; *seg; ) {
        if (nl >= SUB_MAXLN) {                       /* out of lines: anything left with ink is lost */
            for (const char *q = seg; *q; q++) if (*q != ' ' && *q != '\t' && *q != '\r' && *q != '\n') { g_sub_wrap_cut = 1; break; }
            break;
        }
        const char *segend = seg; while (*segend && *segend != '\n') segend++;   /* one source line */
        int widest = 0;
        int k = seg_wrap_u(seg, segend, tmp, maxw, width, &widest);
        if (k >= 2 && k <= SUB_MAXLN && widest < maxw) {
            int lo = widest, hi = maxw;              /* line count only falls as width grows */
            while (lo < hi) {
                int mid = lo + (hi - lo) / 2;
                if (seg_wrap_u(seg, segend, tmp, mid, width, NULL) == k) hi = mid; else lo = mid + 1;
            }
            seg_wrap_u(seg, segend, tmp, hi, width, NULL);
        }
        for (int i = 0; i < k; i++) {
            if (nl >= SUB_MAXLN) { g_sub_wrap_cut = 1; break; }
            if (i >= SUB_MAXLN) { g_sub_wrap_cut = 1; break; }
            memcpy(lines[nl++], tmp[i], SUB_LNW);
        }
        seg = (*segend == '\n') ? segend + 1 : segend;
    }
    return nl;
}
static int sub_wrap(const char *t, char lines[SUB_MAXLN][SUB_LNW], int maxch) {
    return sub_wrap_u(t, lines, maxch, sub_cp_cells);
}
/* The classic framebuffer blit can only scale by whole numbers, so the four steps collapse to
 * two there; the GPU paths carry the finer ladder (SUB_SYS_SC / SUB_TEX_SC). */
static int sub_fb_scale(void) {
    int s = g_sub_size < 1 ? 1 : (g_sub_size > SUB_SIZE_MAX ? SUB_SIZE_MAX : g_sub_size);
    return s >= 5 ? 2 : 1;
}
/* draw the wrapped lines centered at cx (text + a thin black outline, no box). col is 0x00RRGGBB,
 * which is already the B|G|R byte order sub_fbpx writes. */
static void sub_draw_lines(u8 *fb, int cx, int y0, char lines[SUB_MAXLN][SUB_LNW], int nl, int sc,
                           u32 col, int ital, int bold) {
    int tall = 0;
    for (int i = 0; i < nl; i++) if (sub_line_tall(lines[i])) { tall = 1; break; }
    int lh = (tall ? 16 : 8) * sc + 4;
    int block = nl * lh;                       /* tall lines grow upward, not off the screen */
    y0 -= tall ? (block - (nl * (8 * sc + 4))) : 0;
    if (y0 < 1) y0 = 1;                        /* ...but never past the top (1: the outline row) */
    for (int i = 0; i < nl; i++) {
        const char *s = lines[i];
        int x = cx - sub_str_cells(s) * 8 * sc / 2, y = y0 + i * lh;   /* centre on real width */
        sub_fbtext(fb, x - 1, y, sc, 0, s, ital, bold); sub_fbtext(fb, x + 1, y, sc, 0, s, ital, bold);
        sub_fbtext(fb, x, y - 1, sc, 0, s, ital, bold); sub_fbtext(fb, x, y + 1, sc, 0, s, ital, bold);
        sub_fbtext(fb, x, y, sc, col, s, ital, bold);
    }
}
static u32 sub_col24(u32 col) { return (col & SUB_COL_SET) ? (col & 0x00FFFFFF) : 0x00FFFFFF; }
/* Lay out one block for the framebuffer: wrap to the width left after the 3D shift, dropping
 * from 2x to 1x when 2x would cut the cue short. Returns the line count; *sc gets the scale. */
static int sub_fb_layout(const char *t, char lines[SUB_MAXLN][SUB_LNW], int budget, int *sc) {
    int nl = sub_wrap(t, lines, budget / (8 * *sc));
    if (g_sub_wrap_cut && *sc > 1) { *sc = 1; nl = sub_wrap(t, lines, budget / 8); }   /* fit beats size */
    return nl;
}
static void sub_overlay(int is3d, int64_t us) {
    static SubBlock bot, top;
    if (!subs_view(us, &bot, &top)) return;
    int dep = is3d ? (g_sub_depth < 0 ? -g_sub_depth : g_sub_depth) : 0;
    char bl[SUB_MAXLN][SUB_LNW], tl[SUB_MAXLN][SUB_LNW];
    int bsc = sub_fb_scale(), tsc = bsc;
    /* + the slant's overhang (up to a quarter of a 2x tall line) and bold's extra column */
    int bn = bot.t[0] ? sub_fb_layout(bot.t, bl, sub_budget_px(dep + (bot.ital ? 8 : 0) + bot.bold), &bsc) : 0;
    int tn = top.t[0] ? sub_fb_layout(top.t, tl, sub_budget_px(dep + (top.ital ? 8 : 0) + top.bold), &tsc) : 0;
    int y0 = SCR_H - g_sub_pos - bn * (8 * bsc + 4);
    if (y0 < 0) y0 = 0;
    for (int eye = 0; eye < (is3d ? 2 : 1); eye++) {
        u8 *fb = (u8 *)gfxGetFramebuffer(GFX_TOP, eye ? GFX_RIGHT : GFX_LEFT, NULL, NULL);
        int dx = is3d ? ((eye == 0) ? -g_sub_depth : g_sub_depth) : 0;   /* parallax between eyes */
        if (tn) sub_draw_lines(fb, SCR_W / 2 + dx, sub_tpos(), tl, tn, tsc, sub_col24(top.col), top.ital, top.bold);
        if (bn) sub_draw_lines(fb, SCR_W / 2 + dx, y0, bl, bn, bsc, sub_col24(bot.col), bot.ital, bot.bold);
    }
}

/* debug timing overlay (per stereo pair), updated ~1x/sec from the loop */
static int g_dbg_fps = 0, g_dbg_dec10 = 0, g_dbg_blit10 = 0, g_dbg_aud10 = 0;

/* "touch is locked" toast box; drawn last so it sits on top of everything */
#define TOAST_W 184
#define TOAST_H 42
#define TOAST_X ((UI_W - TOAST_W) / 2)
#define TOAST_Y ((UI_H - TOAST_H) / 2)
static void panel_lock_toast(void) {
    if (g_lock_toast <= 0) return;
    int bw = TOAST_W, bh = TOAST_H, bx = TOAST_X, by = TOAST_Y;
    ui_fill_round(bx, by, bw, bh, 8, UI_BG2);
    ui_frame_round(bx, by, bw, bh, 8, UI_NEONC, 2);
    ui_text_center(UI_W / 2, by + 8, 1, UI_NEONC, "SCREEN IS LOCKED");
    ui_text_center(UI_W / 2, by + 24, 1, UI_INK, "Press L + R to unlock");
}

static int g_panel_cheap = 0;   /* Old-3DS: skip the CPU-heavy full-screen gradient + glow blurs in the
                                 * software-rendered panel -- they steal decode time on the single core. */
/* The parts of the panel that change while a film plays, each drawn into its own strip so the
 * once-a-second update can redraw just those strips (panel_update_partial) -- a full redraw takes
 * ~35 ms on Old 3DS, two refreshes, and pushed a film frame late every second. */
static int panel_title_scrolls(const char *title) { return ui_text_w(1, title) > VOL_X - 12 - 10; }
/* A long title's scroll position now: 1.5 s still at the start, a steady 30 px/s to the end, 1.5 s
 * still there, then back to the start. The panel repaints just the title strip whenever this moves
 * (g_panel_prep) -- it used to ride on the once-a-second clock update, so it jumped 25 px at a time. */
static int panel_title_off(const char *title) {
    int tw = ui_text_w(1, title), avail = VOL_X - 12 - 10;
    if (tw <= avail) return 0;
    static u64 t0; static const char *last;
    u64 now = osGetTime();
    if (last != title) { last = title; t0 = now; }
    int span = tw - avail + 8;
    u64 run = (u64)span * 1000 / 30;                  /* ms to scroll the whole span */
    u64 cyc = 1500 + run + 1500, t = (now - t0) % cyc;
    if (t < 1500) return 0;
    if (t >= 1500 + run) return span;
    return (int)((t - 1500) * 30 / 1000);
}
static void panel_title_row(const char *title) {
    if (!panel_title_scrolls(title)) ui_text(10, 8, 1, UI_NEON, title);
    else ui_text_clipped(10 - panel_title_off(title), 8, 1, UI_NEON, title, 10, VOL_X - 12);
}
static void panel_time_row(int64_t cur, int64_t dur) {
    char tc[16], td[16], line[40];
    fmt_time(cur, tc, sizeof(tc));
    fmt_time(dur, td, sizeof(td));
    snprintf(line, sizeof(line), "%s / %s", tc, td);
    ui_text(10, 26, 1, UI_NEONC, line);
}
static void panel_bar(int64_t cur, int64_t dur) {
    /* progress bar: rounded track + neon fill + glowing knob */
    double frac = dur > 0 ? (double)cur / (double)dur : 0.0;
    if (frac > 1) frac = 1;
    ui_fill_round(BAR_X, BAR_Y, BAR_W, BAR_H, BAR_H / 2, TH_TRACK);
    int fw = (int)(BAR_W * frac);
    if (fw > 0) ui_fill_round(BAR_X, BAR_Y, fw, BAR_H, BAR_H / 2, UI_NEON);
    int kx = BAR_X + fw, ky = BAR_Y + BAR_H / 2, kr = 8;
    if (!g_panel_cheap) ui_glow_round(kx - kr, ky - kr, 2 * kr, 2 * kr, kr, UI_NEON, 4, 26);
    ui_fill_round(kx - kr, ky - kr, 2 * kr, 2 * kr, kr, UI_WHITE);
}
/* strips (x0,y0)-(x1,y1), 8-aligned so they upload as whole texture tiles. Nothing else is drawn
 * inside them: the time row ends well left of the battery (x >= 256), the bar's knob stays in y 57-73. */
#define PT_TITLE_Y0 0
#define PT_TITLE_Y1 24
#define PT_TIME_X1 200
#define PT_TIME_Y0 24
#define PT_TIME_Y1 40
#define PT_BAR_Y0 56
#define PT_BAR_Y1 80
static void panel_vol(void) {
    /* volume slider (vertical, right) */
    ui_fill_round(VOL_X, VOL_Y, 12, VOL_H, 6, TH_TRACK);
    int vf = (int)(VOL_H * (g_vol / 4.0f));
    if (vf > 0) ui_fill_round(VOL_X, VOL_Y + VOL_H - vf, 12, vf, 6, UI_NEON);
    char vs[8]; snprintf(vs, sizeof(vs), "%d%%", (int)(g_vol * 100 + 0.5f));
    ui_text(VOL_X - 16, VOL_Y - 12, 1, UI_INK, vs);   /* label above the slider (frees the button row) */
}
/* volume strips: the % label (x 280-320, y 76-85; the bar's knob ends at 73) and the slider
 * (x 296-320, y 88-195; the CC/moon/AUTO buttons end at x 292) */
#define PT_VLBL_X0 280
#define PT_VLBL_Y0 76
#define PT_VLBL_Y1 86
#define PT_VSL_X0 296
#define PT_VSL_Y0 88
#define PT_VSL_Y1 196
static void panel_draw(const char *title, int64_t cur, int64_t dur, int playing) {
    ui_begin(GFX_BOTTOM);
    if (g_panel_cheap) ui_fill_round(0, 0, UI_W, UI_H, 0, UI_BG);          /* flat bg (cheap) */
    else               ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);

    panel_title_row(title);
    panel_time_row(cur, dur);

    /* battery: small icon + % at the far right of the time row (cyan while charging) */
    batt_refresh();
    if (g_batt_pct >= 0) {
        char bs[8]; snprintf(bs, sizeof bs, "%d%%", g_batt_pct);
        u16 bcol = g_batt_chg ? UI_NEONC : (g_batt_pct <= 15 ? UI_RED : g_batt_pct <= 30 ? UI_RGB(255,180,60) : UI_NEON);
        /* icon pinned to the right edge (nub ends 10px from the edge, mirroring the time at x=10);
           the number sits just left of it and grows leftward, so the battery never moves. */
        int bw = 16, bh = 10, bx = 292, by = 24;
        int tx = (bx - 4) - ui_text_w(1, bs);                 /* number right-aligned against the icon */
        ui_text(tx, 26, 1, bcol, bs);
        ui_frame_round(bx, by, bw, bh, 2, bcol, 1);           /* body */
        ui_fill(bx + bw, by + 3, 2, bh - 6, bcol);           /* terminal nub */
        int fw = (bw - 4) * g_batt_pct / 100; if (fw < 1 && g_batt_pct > 0) fw = 1;
        ui_fill_round(bx + 2, by + 2, fw, bh - 4, 1, bcol);  /* charge fill */
    }
    if (g_sw_bank >= 0) { /* banking engine: live bank depth -> confirms the engine + shows it working */
        char bk[24]; snprintf(bk, sizeof bk, "buf %d/%d", g_sw_bank, SR_NB);
        ui_text(10, 42, 1, g_sw_bank > 2 ? UI_NEON : UI_RGB(255,180,60), bk);
    } else if (g_old3d_warn)   /* Old 3DS can't keep up with 3D's doubled frame rate */
        ui_text(10, 42, 1, UI_RED, "3D Has Performance Issues on Old3DS");

    panel_bar(cur, dur);

    /* transport: RW (<<)   glowing play/pause   FF (>>) */
    ui_play_l(RW_CX - 5, PLAY_CY, 14, seek_col(-1)); ui_play_l(RW_CX + 6, PLAY_CY, 14, seek_col(-1));
    ui_play(FF_CX - 6, PLAY_CY, 14, seek_col(1));    ui_play(FF_CX + 5, PLAY_CY, 14, seek_col(1));
    if (g_seek_lvl) {                       /* the step under the arrow being held */
        int cx = g_seek_dir < 0 ? RW_CX : FF_CX; const char *l = k_seek_lbl[g_seek_lvl];
        ui_text(cx - ui_text_w(1, l) / 2, PLAY_CY + 14, 1, seek_col(g_seek_dir), l);
    }
    int R = 24;
    if (!g_panel_cheap) ui_glow_round(PLAY_CX - R, PLAY_CY - R, 2 * R, 2 * R, R, UI_NEON, 6, 22);
    if (g_panel_cheap) ui_fill_round(PLAY_CX - R, PLAY_CY - R, 2 * R, 2 * R, R, UI_BG2);
    else               ui_vgrad_round(PLAY_CX - R, PLAY_CY - R, 2 * R, 2 * R, R, UI_BG2, TH_BG1);
    ui_frame_round(PLAY_CX - R, PLAY_CY - R, 2 * R, 2 * R, R, UI_NEON, 2);
    if (playing) ui_pause(PLAY_CX, PLAY_CY, 22, UI_NEON);
    else         ui_play(PLAY_CX + 2, PLAY_CY, 22, UI_NEON);

    panel_vol();

    /* action buttons: SAME row as the home screen (OPEN VIDEO / MANAGE / ADD VIDEO) */
    ui_text(6, 190, 1, UI_INK, "Y=SUBS X=DARK A=PLAY L+R=LOCK");   /* key map (B=back is universal) */
    ui_button(BKB_X, BTN_Y, BKB_W, BTN_H, "OPEN VIDEO", 0, UI_NEON);
#ifdef SOLO_PLAYER   /* a film's own app: MANAGE -> SETTINGS, ADD VIDEO -> EXIT (same return codes) */
    ui_button(OPB_X, BTN_Y, OPB_W, BTN_H, "SETTINGS",   0, UI_NEON);
    ui_button(EXB_X, BTN_Y, EXB_W, BTN_H, "EXIT",       0, UI_NEON);
#else
    ui_button(OPB_X, BTN_Y, OPB_W, BTN_H, "MANAGE",     0, UI_NEON);
    ui_button(EXB_X, BTN_Y, EXB_W, BTN_H, "ADD VIDEO",  0, UI_NEON);
#endif

    if (g_touch_locked)   /* below the battery so a long movie title can't overlap it */
        ui_text(UI_W - 8 - ui_text_w(1, "LOCKED"), 38, 1, UI_NEONC, "LOCKED");
    /* subtitles: CC toggle/options (glows when on) */
    ui_button(CC_X, CC_Y, CC_W, CC_H, "CC", g_sub_on, g_sub_on ? UI_NEON : UI_DIM);
    /* dual audio: tap SELECTS the language (not a toggle -> never glow). A music note before
     * the code makes it unmistakably audio, distinct from CC subtitles. */
    {
        /* SOUND: was a dual-audio-only language cycler. It is now the door to everything audio --
         * track, levelling, whatever comes next -- so it is always present, and shows the current
         * language when there is a choice to make. */
        /* Plain "AUDIO", the same shape as VIEW next to it. The note glyph plus the current
         * language read as a language TOGGLE -- which is what this button used to be -- and so
         * people pressed it expecting the track to change rather than a menu to open. The label
         * says what the button is; what is selected belongs inside, where it can be chosen. */
        ui_button(AUD_X, AUD_Y, AUD_W, AUD_H, "AUDIO", 0, UI_NEONC);
    }
    /* VIEW: opens the picture settings. NOT a toggle, so it never glows -- a glow on this row
     * means "on", and there is nothing here to be on. */
    ui_button(ZM_X, ZM_Y, ZM_W, ZM_H, "VIDEO", 0, UI_NEONC);
    /* bottom-screen-off: a crescent-moon button (video keeps playing on top) */
    if (g_lcd_ok) {
        ui_button(DIM_X, DIM_Y, DIM_W, DIM_H, "", 0, UI_NEONP);
        int mx = DIM_X + DIM_W / 2, my = DIM_Y + DIM_H / 2, mr = 8;
        ui_fill_round(mx - mr, my - mr, 2 * mr, 2 * mr, mr, UI_NEONC);                 /* full disc */
        ui_fill_round(mx - mr + 6, my - mr - 2, 2 * mr, 2 * mr, mr, UI_BG2); /* carve -> crescent */
    }
    panel_lock_toast();   /* drawn LAST -> always on top of every control */
    ui_present();
}

/* ---- subtitle options (modal, bottom screen; top keeps showing the frozen frame) ---- */
static int sub_modal(const char *title, const char *const *items, int n, int start) {
    int sel = (start >= 0 && start < n) ? start : 0;
    const int VIS_MAX = 7;                                /* rows on screen; longer lists scroll */
    int vis = n < VIS_MAX ? n : VIS_MAX, off = 0;
    UiRep ru = {0}, rd = {0};
    int top = 40, step = (218 - top) / (vis > 0 ? vis : 1);
    if (step > 30) step = 30;
    int bh = step - 4; if (bh > 26) bh = 26; if (bh < 15) bh = 15;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld();
        if (k & KEY_B) return -1;
        sel = ui_list_nav(&ru, &rd, k, kh, sel, n);        /* hold to repeat, as the file lists */
        if (sel < off) off = sel;
        if (sel >= off + vis) off = sel - vis + 1;
        if (k & KEY_A) return sel;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH)
            for (int i = 0; i < vis; i++) { int by = top + i * step;
                if (tp.py >= by && tp.py < by + bh && tp.px >= 18 && tp.px < UI_W - 18) return off + i; }
        ui_begin(GFX_BOTTOM);
        ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
        ui_text_center(UI_W / 2, 14, 2, UI_NEON, title);
        for (int i = 0; i < vis; i++) { int by = top + i * step;
            ui_button(18, by, UI_W - 36, bh, items[off + i], off + i == sel, UI_NEONC); }
        if (n > vis) {   /* position hint for scrolled lists */
            char pg[24]; snprintf(pg, sizeof pg, "%d / %d", sel + 1, n);
            ui_text_center(UI_W / 2, 224, 1, UI_DIM, pg);
        }
        ui_present();
        gspWaitForVBlank();
    }
    return -1;
}
static void sub_msg(const char *msg) {
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & (KEY_A | KEY_B | KEY_TOUCH)) break;
        ui_begin(GFX_BOTTOM);
        ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
        char b[256]; snprintf(b, sizeof b, "%s", msg); int y = 90;
        for (char *p = b; p; ) { char *e = strchr(p, '\n'); if (e) *e = 0;
            ui_text_center(UI_W / 2, y, 1, UI_INK, p); y += 16; if (!e) break; p = e + 1; }
        ui_text_center(UI_W / 2, 210, 1, UI_DIM, "tap / A to continue");
        ui_present();
        gspWaitForVBlank();
    }
}
#define SRT_MAX 64
/* alphabetical order: episode SRTs (S01e01..S01e26) must list in watch order, and with more
 * files than rows the readdir order looked arbitrary */
static void sub_srt_sort(char names[][128], char paths[][512], int n) {
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && strcasecmp(names[j - 1], names[j]) > 0; j--) {
            char tn[128], tp[512];
            memcpy(tn, names[j - 1], 128); memcpy(names[j - 1], names[j], 128); memcpy(names[j], tn, 128);
            memcpy(tp, paths[j - 1], 512); memcpy(paths[j - 1], paths[j], 512); memcpy(paths[j], tp, 512);
        }
}
static int sub_srt_scan(const char *dir, char names[][128], char paths[][512], int start, int max) {
    DIR *d = opendir(dir); if (!d) return start;
    struct dirent *e; int n = start;
    while ((e = readdir(d)) && n < max) {
        size_t L = strlen(e->d_name);
        const char *x = L > 4 ? e->d_name + L - 4 : "";
        if (!strcasecmp(x, ".srt") || !strcasecmp(x, ".ass") || !strcasecmp(x, ".ssa")) {
            snprintf(names[n], 128, "%s", e->d_name);
            snprintf(paths[n], 512, "%s%s", dir, e->d_name);
            n++;
        }
    }
    closedir(d);
    return n;
}
static void sub_load_menu(const char *moviepath) {
    static char names[SRT_MAX][128]; static char paths[SRT_MAX][512];
    const char *b = strrchr(moviepath, '/');
    char dir[512]; int dl = b ? (int)(b - moviepath + 1) : 0;
    snprintf(dir, sizeof dir, "%.*s", dl, moviepath);        /* the movie's own folder */
    int nf = sub_srt_scan(dir, names, paths, 0, SRT_MAX);    /* was 5: a CIA season's SRTs vanished */
    nf = sub_srt_scan("sdmc:/moflex_player/moviedata/", names, paths, nf, SRT_MAX);
    sub_srt_sort(names, paths, nf);
    if (nf == 0) { sub_msg("No .srt/.ass files found in the\nmovie folder or moviedata."); return; }
    const char *items[SRT_MAX]; for (int i = 0; i < nf; i++) items[i] = names[i];
    int c = sub_modal("LOAD SUBTITLES", items, nf, 0);
    if (c < 0) return;
    if (subs_load(paths[c])) { g_sub_on = 1; sub_msg("Subtitles loaded."); }
    else sub_msg("Could not read that file.");
}
/* live depth (parallax) adjuster: sample caption previewed in 3D on the top screen */
static void sub_depth_menu(int is3d) {
    const char *sample = "Subtitle depth";
    int sc = sub_fb_scale();
    char lines[SUB_MAXLN][SUB_LNW]; int nl = sub_wrap(sample, lines, (SCR_W - 20) / (8 * sc));
    int hrep = 0;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld();
        if (k & (KEY_A | KEY_B)) break;
        int lr = (kh & KEY_LEFT) ? -1 : (kh & KEY_RIGHT) ? 1 : 0;   /* hold to repeat */
        if (!lr) hrep = 0;
        else { int fire = (k & (KEY_LEFT | KEY_RIGHT)) ? 1 : 0;
               if (!fire) { hrep++; if (hrep > 10 && hrep % 3 == 0) fire = 1; }
               if (fire) { g_sub_depth += lr; if (g_sub_depth < -16) g_sub_depth = -16; if (g_sub_depth > 16) g_sub_depth = 16; } }
        touchPosition tp; hidTouchRead(&tp);
        if ((k & KEY_TOUCH) && tp.py >= 150 && tp.py < 188) {
            if (tp.px >= 30 && tp.px < 150 && g_sub_depth > -16) g_sub_depth--;
            else if (tp.px >= 170 && tp.px < 290 && g_sub_depth < 16) g_sub_depth++;
        }
        /* top: neutral background + the sample caption at the current depth (both eyes) */
        for (int eye = 0; eye < (is3d ? 2 : 1); eye++) {
            u8 *fb = (u8 *)gfxGetFramebuffer(GFX_TOP, eye ? GFX_RIGHT : GFX_LEFT, NULL, NULL);
            sub_fbfill(fb, rgb565_bgr8(UI_BG2));
            int dx = is3d ? ((eye == 0) ? -g_sub_depth : g_sub_depth) : 0;
            sub_draw_lines(fb, SCR_W / 2 + dx, SCR_H - 48, lines, nl, sc, 0x00FFFFFF, 0, 0);
        }
        ui_begin(GFX_BOTTOM);
        ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
        ui_text_center(UI_W / 2, 20, 2, UI_NEON, "SUBTITLE DEPTH");
        char v[16]; snprintf(v, sizeof v, "%+d", g_sub_depth);
        ui_text_center(UI_W / 2, 74, 3, UI_NEONC, v);
        ui_button(30, 150, 120, 36, "< OUT", 0, UI_NEONP);
        ui_button(170, 150, 120, 36, "IN >", 0, UI_NEON);
        ui_present();
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
}
/* How far one repeat moves after the button has been down a while. 240 rows of screen at 1px a
 * step is a long walk, so the ramp opens up once it is clear you are not nudging. */
static int sub_ramp(int n) { return n > 40 ? 10 : n > 18 ? 5 : 1; }
/* vertical placement, 1px a step across the whole screen: anywhere from flush with the bottom
 * edge to up under the top one, so a caption can sit inside whatever letterbox this film has */
static void sub_position_menu(int topblk) {
    int hrep = 0;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld();
        if (k & (KEY_A | KEY_B)) break;
        touchPosition tp; hidTouchRead(&tp);
        int ud = (kh & (KEY_UP | KEY_RIGHT)) ? 1 : (kh & (KEY_DOWN | KEY_LEFT)) ? -1 : 0;
        if (!ud && (kh & KEY_TOUCH) && tp.py >= 150 && tp.py < 188) {   /* HELD, not just tapped */
            if (tp.px >= 20 && tp.px < 155) ud = -1;
            else if (tp.px >= 165 && tp.px < 300) ud = 1;
        }
        if (!ud) hrep = 0;
        else { int fire = (k & (KEY_LEFT | KEY_RIGHT | KEY_UP | KEY_DOWN | KEY_TOUCH)) ? 1 : 0;
               int step = 1;
               if (fire) hrep = 0;                       /* a fresh press restarts the ramp */
               else { hrep++; if (hrep > 8 && hrep % 2 == 0) { fire = 1; step = sub_ramp(hrep); } }
               /* HIGHER moves the block up the screen either way: for the top block that is
                * FEWER px down */
               if (fire) sub_nudge(topblk, (topblk ? -ud : ud) * step); }
        char v[24]; snprintf(v, sizeof v, topblk ? "%d px down" : "%d px up", topblk ? sub_tpos() : g_sub_pos);
        ui_begin(GFX_BOTTOM);
        ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
        ui_text_center(UI_W / 2, 20, 2, UI_NEON, topblk ? "TOP SUBTITLE POSITION" : "SUBTITLE POSITION");
        if (g_sub_link) ui_text_center(UI_W / 2, 118, 1, UI_INK, "Top & bottom linked: both move");
        ui_text_center(UI_W / 2, 74, 3, UI_NEONC, v);
        ui_button(20, 150, 135, 36, "< LOWER", 0, UI_NEONP);
        ui_button(165, 150, 135, 36, "HIGHER >", 0, UI_NEON);
        ui_present();
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
}
/* ---- VIEW for the SOFTWARE paths (2D / classic) ----
 * The citro2d VIEW screen belongs to the ring engine; the classic path has no citro2d at all, so
 * this is a blocking software-UI menu in the same style as its CC button.
 * Only the rows that MEAN something here: brightness/contrast/saturation are Y2R coefficients and
 * cost nothing on any path. Zoom is absent because Y2R writes the rotated frame straight into the
 * framebuffer with no scaling stage -- adding one is a whole extra pass per frame. Convergence and
 * ghost are absent because they are stereo-only. */
#define VSW_ROWS 3
static void view_menu_sw(void) {
    int sel = 0, hrep = 0;
    UiRep ru = {0}, rd = {0};
    u64 dbl_ms = 0; int dbl_row = -1;
    pq_load();
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld();
        if (k & (KEY_B | KEY_SELECT)) break;
        sel = ui_list_nav(&ru, &rd, k, kh, sel, VSW_ROWS);
        int lr = (kh & KEY_RIGHT) ? 1 : (kh & KEY_LEFT) ? -1 : 0;
        touchPosition tp; hidTouchRead(&tp);
        int top = 54, step = 34, bh = 28;
        if (k & KEY_TOUCH) {                              /* tap a row's half to step it */
            for (int i = 0; i < VSW_ROWS; i++)
                if (tp.py >= top + i * step && tp.py < top + i * step + bh && tp.px >= 18 && tp.px < UI_W - 18) {
                    sel = i; lr = tp.px < UI_W / 2 ? -1 : 1; hrep = 0; break;
                }
        }
        if (!lr) hrep = 0;
        else { int fire = (k & (KEY_LEFT | KEY_RIGHT | KEY_TOUCH)) ? 1 : 0;
               int mul = 1;
               if (!fire) { hrep++; if (hrep > 8 && hrep % 2 == 0) { fire = 1; mul = sub_ramp(hrep); } }
               if (fire) {
                   if (sel == 0) { g_pq_bright += lr * 2 * mul;
                                   if (g_pq_bright < -PQ_BRIGHT_MAX) g_pq_bright = -PQ_BRIGHT_MAX;
                                   if (g_pq_bright >  PQ_BRIGHT_MAX) g_pq_bright =  PQ_BRIGHT_MAX; }
                   else if (sel == 1) { g_pq_con += lr * 2 * mul;
                                   if (g_pq_con < -PQ_CON_MAX) g_pq_con = -PQ_CON_MAX;
                                   if (g_pq_con >  PQ_CON_MAX) g_pq_con =  PQ_CON_MAX; }
                   else { g_pq_sat += lr * 5 * mul;
                                   if (g_pq_sat < -PQ_SAT_MAX) g_pq_sat = -PQ_SAT_MAX;
                                   if (g_pq_sat >  PQ_SAT_MAX) g_pq_sat =  PQ_SAT_MAX; }
                   g_pq_dirty = 1;
               } }
        if (k & KEY_A) {                                  /* A twice on a row -> its default */
            u64 now = osGetTime();
            if (dbl_row == sel && now - dbl_ms < 400) {
                if (sel == 0) g_pq_bright = 0; else if (sel == 1) g_pq_con = 0; else g_pq_sat = 0;
                g_pq_dirty = 1; dbl_row = -1;
            } else { dbl_ms = now; dbl_row = sel; }
        }
        char r0[40], r1[40], r2[40];
        snprintf(r0, sizeof r0, "Brightness:  %+d", g_pq_bright);
        snprintf(r1, sizeof r1, "Contrast:  %+d", g_pq_con);
        snprintf(r2, sizeof r2, "Saturation:  %+d", g_pq_sat);
        const char *rows[VSW_ROWS] = { r0, r1, r2 };
        ui_begin(GFX_BOTTOM);
        ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
        ui_text_center(UI_W / 2, 16, 2, UI_NEON, "VIDEO");
        for (int i = 0; i < VSW_ROWS; i++)
            ui_button(18, top + i * step, UI_W - 36, bh, rows[i], i == sel, UI_NEONC);
        ui_text_center(UI_W / 2, 176, 1, UI_DIM, "left/right adjust   A A resets");
        ui_text(8, 226, 1, UI_DIM, "B - back");
        ui_present();
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    pq_save();
}
/* subtitle timing offset, in 0.25s steps (for lip-sync fine-tuning) */
static void sub_offset_menu(void) {
    int hrep = 0;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld();
        if (k & (KEY_A | KEY_B)) break;
        int lr = (kh & KEY_LEFT) ? -1 : (kh & KEY_RIGHT) ? 1 : 0;   /* hold to repeat */
        if (!lr) hrep = 0;
        else { int fire = (k & (KEY_LEFT | KEY_RIGHT)) ? 1 : 0;
               if (!fire) { hrep++; if (hrep > 10 && hrep % 3 == 0) fire = 1; }
               if (fire) { g_sub_off += (int64_t)lr * 250000;
                           if (g_sub_off < -60000000) g_sub_off = -60000000;
                           if (g_sub_off >  60000000) g_sub_off =  60000000; } }
        touchPosition tp; hidTouchRead(&tp);
        if ((k & KEY_TOUCH) && tp.py >= 150 && tp.py < 188) {
            if (tp.px >= 20 && tp.px < 155 && g_sub_off > -60000000) g_sub_off -= 250000;
            else if (tp.px >= 165 && tp.px < 300 && g_sub_off < 60000000) g_sub_off += 250000;
        }
        int64_t a = g_sub_off < 0 ? -g_sub_off : g_sub_off;   /* format without float printf */
        char v[24]; snprintf(v, sizeof v, "%c%d.%02d s", g_sub_off < 0 ? '-' : '+',
                             (int)(a / 1000000), (int)((a % 1000000) / 10000));
        ui_begin(GFX_BOTTOM);
        ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
        ui_text_center(UI_W / 2, 20, 2, UI_NEON, "SUBTITLE DELAY");
        ui_text_center(UI_W / 2, 74, 3, UI_NEONC, v);
        ui_button(20, 150, 135, 36, "< EARLIER", 0, UI_NEONP);
        ui_button(165, 150, 135, 36, "LATER >", 0, UI_NEON);
        ui_present();
        gspWaitForVBlank();
    }
}
static void sub_menu(const char *moviepath, int is3d) {
    int msel = 0;                       /* keep the cursor on the item you just changed */
    for (;;) {
        char i0[28], i2[28], i3[28], i4[28], i5[28], i6[28], i7[28], i8[40], i9[36], i10[28];
        snprintf(i0, sizeof i0, "Subtitles: %s", g_sub_on ? "ON" : "OFF");
        snprintf(i2, sizeof i2, "Size: %d / %d", g_sub_size, SUB_SIZE_MAX);
        int64_t da = g_sub_off < 0 ? -g_sub_off : g_sub_off;
        snprintf(i3, sizeof i3, "Delay: %c%d.%02d s", g_sub_off < 0 ? '-' : '+',
                 (int)(da / 1000000), (int)((da % 1000000) / 10000));
        snprintf(i5, sizeof i5, "Encoding: %s%s", g_sub_enc_name[g_sub_enc], g_sub_mode < 0 ? " (UTF-8)" : "");
        snprintf(i6, sizeof i6, "Font: %s", g_sub_font ? "PIXEL" : "SYSTEM");
        snprintf(i7, sizeof i7, "Position: %d px up", g_sub_pos);
        snprintf(i9, sizeof i9, "Top position: %d px down%s", sub_tpos(), g_sub_link ? " *" : "");
        snprintf(i10, sizeof i10, "Link top & bottom: %s", g_sub_link ? "ON" : "OFF");
        const char *items[12]; int act[12], n = 0;
        items[n] = i0; act[n++] = 0;
        items[n] = i7; act[n++] = 10;
        items[n] = i9; act[n++] = 11;
        items[n] = i10; act[n++] = 12;
        items[n] = i2; act[n++] = 2;
        items[n] = i6; act[n++] = 9;
        items[n] = i3; act[n++] = 3;
        items[n] = i5; act[n++] = 6;                         /* text encoding (for non-UTF-8 SRTs) */
        if (is3d) { snprintf(i4, sizeof i4, "Depth (3D): %+d", g_sub_depth); items[n] = i4; act[n++] = 4; }
        /* Built-in (SUPER MOFLEX) subtitles. This row did not exist here at all, so once an
         * external .srt was loaded there was no way back to the ones inside the file. */
        if (g_tra.sub_n > 0) {
            snprintf(i8, sizeof i8, "Built-in: %s (%d/%d)%s",
                     g_trsub_sel < g_tra.sub_n && g_tra.sub_lang[g_trsub_sel][0]
                         ? g_tra.sub_lang[g_trsub_sel] : "---",
                     g_trsub_sel + 1, g_tra.sub_n,
                     strcmp(g_sub_file, EMB_SRT) ? " (A)" : "");
            items[n] = i8; act[n++] = 8;
        }
        items[n] = "Load subtitle file..."; act[n++] = 5;
        int c = sub_modal("SUBTITLES", items, n, msel);
        if (c < 0) { subcfg_save(moviepath); return; }        /* B closes the menu -> persist for this movie */
        msel = c;                                            /* stay on this row after the action */
        int a = act[c];
        if (a == 0) { if (g_nsubs > 0) g_sub_on = !g_sub_on; else sub_msg("No subtitles loaded.\nUse 'Load subtitle file'."); }
        else if (a == 2) g_sub_size = g_sub_size >= SUB_SIZE_MAX ? 1 : g_sub_size + 1;
        else if (a == 3) sub_offset_menu();
        else if (a == 4) sub_depth_menu(is3d);
        else if (a == 5) sub_load_menu(moviepath);
        else if (a == 9) g_sub_font = !g_sub_font;
        else if (a == 10) sub_position_menu(0);
        else if (a == 11) sub_position_menu(1);
        else if (a == 12) sub_link_toggle();
        else if (a == 8 && g_tra.sub_n > 0) {   /* back to the file's own subtitles */
            if (!strcmp(g_sub_file, EMB_SRT) && g_tra.sub_n > 1)
                g_trsub_sel = (g_trsub_sel + 1) % g_tra.sub_n;   /* already showing: next language */
            if (trsub_stash(moviepath, g_trsub_sel)) { subs_load(EMB_SRT); g_sub_on = 1; }
        }
        else if (a == 6) { g_sub_enc = (g_sub_enc + 1) % 5;   /* re-decode the loaded SRT with the new codepage */
                           if (g_sub_file[0]) { char want[512]; snprintf(want, sizeof want, "%s", g_sub_file);
                                                subs_load(want); } }   /* saved with the rest when the menu closes */
    }
}

static void mp_wait_key(void) {
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & (KEY_A | KEY_B)) break;
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
}

/* seek to a target time (us); flush decoder so decode restarts at a keyframe */
static void do_seek(MfxDemux *m, AVCodecContext *ctx, int64_t target_us) {
    mfx_seek_time(m, target_us);
    mobi_flush(ctx);
}

/* After a seek the demuxer lands on a block boundary, but the video can't display
 * until the next decodable keyframe. Fast-scan there (video only, no audio, no
 * vblank pacing) and show that landing frame immediately, so seeking is responsive
 * and audio can then resume in sync instead of racing ahead of a frozen frame. */
static void prime_after_seek(MfxDemux *m, AVCodecContext *ctx, AVFrame *out, int W, int H,
                             int64_t *cur_us, int *vidx, int *left_ok, int *left_vidx, int is3d) {
    MfxPacket pkt;
    for (int guard = 0; guard < 4000; guard++) {           /* bound the scan */
        if (mfx_next_packet(m, &pkt) != 1) return;
        if (m->streams[pkt.stream_index].media_type != MFX_TYPE_VIDEO) continue;  /* skip audio */
        *cur_us = m->ts;
        AVPacket ap; ap.data = pkt.data; ap.size = pkt.size; int got = 0;
        int ok = (mobi_decode(ctx, out, &got, &ap) >= 0 && got);
        if (!is3d) {                                        /* 2D: first decodable frame is the landing */
            if (ok) { blit_eye(out, GFX_LEFT, W, H); sub_overlay(0, *cur_us); gfxFlushBuffers(); gfxSwapBuffers(); (*vidx)++; return; }
            (*vidx)++; continue;
        }
        if ((*vidx & 1) == 0) {                             /* left eye */
            if (ok) { blit_eye(out, GFX_LEFT, W, H); *left_ok = 1; *left_vidx = *vidx; }
            else *left_ok = 0;
        } else {                                            /* right eye: present a matched pair */
            if (ok && *left_ok && *vidx == *left_vidx + 1) {
                blit_eye(out, GFX_RIGHT, W, H);
                sub_overlay(1, *cur_us);                    /* subtitle on the landing frame */
                gfxFlushBuffers(); gfxSwapBuffers();
                (*vidx)++;
                return;                                     /* landing frame shown */
            }
            *left_ok = 0;
        }
        (*vidx)++;
    }
}

/* ===================== Old-3DS GPU playback path =====================
 * citro2d: Y2R (hardware color) -> GPU texture -> C2D draw (GPU does the 90-deg rotate, so the
 * CPU never touches the cache-thrashing transpose that stutters the Old 3DS). Bottom panel is
 * drawn with C2D too. Same controls/seek/resume as the classic path. */
#define NWB 16                 /* deeper audio buffer -> more slack against fps dips */
#define ABUF_SAMPLES (16 * 1024)
#define VLEAD_US 20000         /* show each frame ~20ms ahead of its audible audio position (lip-sync bias) */
#define GT_W 512
#define GT_H 256
static Handle g_y2r_done;
static int g_y2r_bpp = 2;   /* Y2R output bytes/pixel: 2 = RGB565 (16-bit), 4 = RGBA8 (true 24-bit color) */
static int g_y2r_up = 0;   /* y2rInit succeeded: guards every Y2RU call AND the exit. Calling
                            * y2rExit after a FAILED y2rInit drives libctru's refcount negative --
                            * from then on every y2rInit in the process "succeeds" without a live
                            * session and video is black until app restart. */
/* Brightness / contrast / saturation cost NOTHING: they are the YUV->RGB matrix that the Y2R
 * hardware already applies to every frame, so changing its coefficients is free where doing the
 * same arithmetic per pixel on the CPU would not be.
 *   R = rgb_Y*Y          + r_V*V + r_offset      (coefficients 0-4 unsigned 2.8,
 *   G = rgb_Y*Y - g_U*U  - g_V*V + g_offset       offsets 5-7 SIGNED 11.5)
 *   B = rgb_Y*Y + b_U*U          + b_offset
 * contrast   -> scale rgb_Y (and the offsets with it, or black drifts off zero)
 * saturation -> scale the chroma terms only
 * brightness -> add to the offsets; 32 units = one display level at 11.5
 * The base set is READ BACK from the standard coefficient rather than hardcoded, so this tracks
 * whatever conversion params the player asks for. */
static Y2RU_ColorCoefficients g_y2r_base; static int g_y2r_base_ok = 0;
volatile int g_pq_dirty = 1;
/* Brightness/contrast/saturation happen during the YUV->RGB CONVERSION, not the draw, so on a
 * paused frame the texture is already converted and nothing changes until playback resumes --
 * which makes them impossible to judge where you most want to. This asks the present loop to
 * re-convert the frame on screen. Zoom/convergence/ghost need none of it: they are draw-time. */
static volatile int g_pq_redo = 0;
static u16 pq_mul(u16 v, float f) {
    int r = (int)((float)v * f + 0.5f);
    if (r < 0) r = 0; if (r > 0x3FF) r = 0x3FF;         /* 2.8 unsigned tops out just under 4.0 */
    return (u16)r;
}
static u16 pq_off(u16 base, float con, int lift) {
    float b = (float)(s16)base * con;
    int v = (int)(b >= 0.0f ? b + 0.5f : b - 0.5f) + lift;
    if (v < -32768) v = -32768; if (v > 32767) v = 32767;
    return (u16)(s16)v;
}
static int pq_round(float v) { return (int)(v >= 0.0f ? v + 0.5f : v - 0.5f); }
static void pq_apply(void) {
    if (!g_y2r_base_ok) return;
    float con = 1.0f + (float)g_pq_con * 0.01f;
    float sat = 1.0f + (float)g_pq_sat * 0.01f;
    Y2RU_ColorCoefficients c;
    c.rgb_Y = pq_mul(g_y2r_base.rgb_Y, con);
    c.r_V   = pq_mul(g_y2r_base.r_V,   con * sat);
    c.g_V   = pq_mul(g_y2r_base.g_V,   con * sat);
    c.g_U   = pq_mul(g_y2r_base.g_U,   con * sat);
    c.b_U   = pq_mul(g_y2r_base.b_U,   con * sat);
    /* U and V arrive UNSIGNED with 128 meaning "no colour", so each base offset already cancels a
     * 128*coefficient term. Scale the chroma coefficients WITHOUT re-cancelling it and neutral
     * grey stops being neutral: that is a TINT -- pink one way, green the other -- which is what
     * scaling them alone produced. In 11.5 offset units the correction is
     *     32 * (coeff/256) * 128 * con * (1-sat)  ==  16 * coeff * con * (1-sat)
     * added for R and B, subtracted for G whose chroma terms are negative in the formula. */
    float k = 16.0f * con * (1.0f - sat);
    /* Contrast has to pivot about MID-GREY, not about black. Scaling the luma coefficient alone
     * is gain: it lifts the whole picture, which reads as brightness and made the two controls
     * feel swapped. out = con*in + 128*(1-con) keeps mid-grey put, so darks go down as brights go
     * up. In 11.5 offset units that pivot term is 128 * 32 * (1-con) = 4096 * (1-con). */
    int lift = g_pq_bright * 32 + pq_round(4096.0f * (1.0f - con));
    c.r_offset = pq_off(g_y2r_base.r_offset, con, lift + pq_round(k * (float)g_y2r_base.r_V));
    c.g_offset = pq_off(g_y2r_base.g_offset, con,
                        lift - pq_round(k * (float)(g_y2r_base.g_U + g_y2r_base.g_V)));
    c.b_offset = pq_off(g_y2r_base.b_offset, con, lift + pq_round(k * (float)g_y2r_base.b_U));
    Y2RU_SetCoefficients(&c);
}
static void g_yh_start(void); static void g_yh_stop(void);
static int g_y2r_init(int W, int H, int bpp) {
    g_y2r_up = R_SUCCEEDED(y2rInit());
    if (!g_y2r_up) return 0;               /* wedged driver: caller falls back to the classic path */
    /* Clear any conversion a previous video left in flight (exit/HOME mid-convert): against a
     * busy sysmodule StartConversion no-ops and the end event never fires -- lit-black video,
     * 300ms timeout per frame, audio fine. (DriverInitialize itself is done inside y2rInit.) */
    Y2RU_StopConversion();
    g_y2r_bpp = bpp;
    Y2RU_ConversionParams p; memset(&p, 0, sizeof p);
    p.input_format = INPUT_YUV420_INDIV_8;
    p.output_format = (bpp == 4) ? OUTPUT_RGB_32 : OUTPUT_RGB_16_565;   /* 4 -> 24-bit color, no gradient banding */
    p.rotation = ROTATION_NONE; p.block_alignment = BLOCK_8_BY_8;
    p.input_line_width = (s16)W; p.input_lines = (s16)H;
    p.standard_coefficient = COEFFICIENT_ITU_R_BT_601_SCALING; p.alpha = 0xFF;   /* TV range (content is 16..235) */
    Y2RU_SetConversionParams(&p);
    if (R_SUCCEEDED(Y2RU_GetCoefficients(&g_y2r_base))) g_y2r_base_ok = 1;   /* the standard set */
    g_pq_dirty = 1;                        /* re-applied by the worker before the next conversion */
    Y2RU_SetTransferEndInterrupt(true);
    if (g_y2r_done) { svcCloseHandle(g_y2r_done); g_y2r_done = 0; }   /* never leak a previous event handle */
    Y2RU_GetTransferEndEvent(&g_y2r_done);
    g_yh_start();
    return 1;   /* MUST be here: falling off the end returned the last call's status (0 = success,
                 * which reads as failure) and silently dropped every 3D video to the classic path */
}
/* Release Y2R AND the transfer-end event handle. Plain y2rExit() only closes the service
 * session -- the event grabbed by Y2RU_GetTransferEndEvent must be closed too, or every
 * video open leaks a kernel handle until the table fills (black video, audio still plays). */
static void g_y2r_exit(void) {
    if (!g_y2r_up) return;                    /* y2rExit after a failed init poisons the refcount */
    g_yh_stop();                              /* the helper first: it may be mid-start */
    Y2RU_StopConversion();                    /* never leave a conversion in flight behind */
    if (g_y2r_done) { svcCloseHandle(g_y2r_done); g_y2r_done = 0; }
    y2rExit();                                /* (DriverFinalize happens inside) */
    g_y2r_up = 0;
}
#ifdef LAB_AUTOPLAY
/* lab timers (ticks): Y2R start (input flush + setup), wait for the hardware, texture flush after;
 * queue conversion total; experiment switches read from sdmc:/lab/params.txt by main.c */
volatile u64 g_lt_ystart, g_lt_ywait, g_lt_yflush, g_lt_conv, g_lt_n;
int g_lab_noq, g_lab_noflush, g_lab_yqcap, g_lab_y2rsvc, g_lab_y2rthr = 1;   /* y2rthr=0: no Y2R helper (A/B) */
#define LT0 u64 _lt0 = svcGetSystemTick();
#define LT(v) v += svcGetSystemTick() - _lt0;
#else
#define LT0
#define LT(v)
#endif
#ifdef LAB_AUTOPLAY
/* Old 3DS (no L2): the whole 16 KB L1 data cache in ONE kernel call instead of walking the ~216 KB
 * frame line by line (~6,900 ops per eye). Luma's own svcFlushEntireDataCache (0x92). (svcBackdoor
 * with our own function crashed: the kernel may not execute the app's pages -- prefetch abort.) */
static inline void lab_flush_entire_dcache(void) {
    __asm__ volatile("svc 0x92" ::: "r0", "r1", "r2", "r3", "r12", "lr", "memory");
}
#endif
static void g_y2r_start_now(uint8_t *const d[3], C3D_Tex *tex, int W, int H) {
    LT0
    if (g_pq_dirty) { g_pq_dirty = 0; pq_apply(); }   /* between conversions: never mid-transfer */
    int cw = W / 2, ch = H / 2, bpp = g_y2r_bpp;
#ifdef LAB_AUTOPLAY
    if (g_lab_y2rsvc == 2) {   /* A/B: the whole (16 KB) data cache in one op -- Old 3DS only (no L2) */
        lab_flush_entire_dcache();
    } else if (g_lab_y2rsvc) {   /* A/B: the cache syscall directly, no round trip through the GSP service */
        svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)d[0], (u32)W * H);
        svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)d[1], (u32)cw * ch);
        svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)d[2], (u32)cw * ch);
    } else
#endif
    {
    GSPGPU_FlushDataCache(d[0], (u32)W * H);
    GSPGPU_FlushDataCache(d[1], (u32)cw * ch);
    GSPGPU_FlushDataCache(d[2], (u32)cw * ch);
    }
    Y2RU_SetSendingY(d[0], (u32)W * H, (s16)W, 0);
    Y2RU_SetSendingU(d[1], (u32)cw * ch, (s16)cw, 0);
    Y2RU_SetSendingV(d[2], (u32)cw * ch, (s16)cw, 0);
    Y2RU_SetReceiving(tex->data, (u32)W * H * bpp, (s16)(W * bpp * 8), (s16)((GT_W - W) * bpp * 8));
    svcClearEvent(g_y2r_done); Y2RU_StartConversion();
    LT(g_lt_ystart)
#ifdef LAB_AUTOPLAY
    g_lt_n++;
#endif
}

/* Y2R helper thread: starting a conversion is three cache flushes and five requests to the Y2R system
 * service (~1.9 ms an eye on Old 3DS), and the service runs on the syscore -- core 0 mostly WAITS.
 * The decoding thread hands the start to this thread and goes back to decoding; g_y2r_wait first waits
 * for the start to have been issued. Only one conversion is ever in flight (callers wait before the
 * next start), so one pending slot is enough. */
static Thread g_yh_th;
static LightEvent g_yh_go, g_yh_issued;
static volatile int g_yh_quit, g_yh_on;
static uint8_t *g_yh_d[3]; static C3D_Tex *g_yh_tex; static int g_yh_W, g_yh_H;
static void g_yh_fn(void *arg) {
    (void)arg;
    for (;;) {
        LightEvent_Wait(&g_yh_go);
        if (g_yh_quit) break;
        g_y2r_start_now(g_yh_d, g_yh_tex, g_yh_W, g_yh_H);
        LightEvent_Signal(&g_yh_issued);
    }
}
static void g_yh_stop(void) {
    if (!g_yh_th) return;
    LightEvent_Wait(&g_yh_issued);            /* never leave a start half-issued */
    g_yh_quit = 1; LightEvent_Signal(&g_yh_go);
    threadJoin(g_yh_th, U64_MAX); threadFree(g_yh_th); g_yh_th = NULL; g_yh_on = 0;
}
static void g_yh_start(void) {
    int want = 1;   /* Old 3DS JoJo 0-100 s: 30.45 -> 29.68 ms per 3D pair, busy 89 -> 85% */
#ifdef LAB_AUTOPLAY
    want = g_lab_y2rthr;
#endif
    if (!want || g_yh_th) return;
    LightEvent_Init(&g_yh_go, RESET_ONESHOT); LightEvent_Init(&g_yh_issued, RESET_STICKY);
    LightEvent_Signal(&g_yh_issued);          /* nothing pending */
    g_yh_quit = 0;
    s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    g_yh_th = threadCreate(g_yh_fn, NULL, 8 * 1024, prio - 2, 0, false);
    g_yh_on = g_yh_th != NULL;
}
static void g_y2r_start(AVFrame *o, C3D_Tex *tex, int W, int H) {
    if (g_yh_on) {
        g_yh_d[0] = o->data[0]; g_yh_d[1] = o->data[1]; g_yh_d[2] = o->data[2];
        g_yh_tex = tex; g_yh_W = W; g_yh_H = H;
        LightEvent_Clear(&g_yh_issued);
        LightEvent_Signal(&g_yh_go);
        return;
    }
    uint8_t *const d[3] = { o->data[0], o->data[1], o->data[2] };
    g_y2r_start_now(d, tex, W, H);
}
/* NOTE: uses the raw cache syscall, NOT C3D_TexFlush (which goes through the shared GSP session) --
 * this runs on the decode thread and must not touch GSP while the main thread renders. */
static void g_y2r_wait(C3D_Tex *tex) {
    LT0
    if (g_yh_on) LightEvent_Wait(&g_yh_issued);   /* the helper has issued this conversion */
    if (R_FAILED(svcWaitSynchronization(g_y2r_done, 300000000LL)))
        Y2RU_StopConversion();   /* timed out: clear the wedged conversion so the NEXT frame can
                                  * convert -- self-heals in-session instead of black-until-reopen */
    LT(g_lt_ywait)
#ifdef LAB_AUTOPLAY
    if (g_lab_noflush) return;
    _lt0 = svcGetSystemTick();
#endif
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)tex->data, tex->size);
    LT(g_lt_yflush)
}

/* draw an outlined button box (citro2d) + centered label */
static void gp_btn(int x, int y, int w, int h, C2D_Text *label, u32 col, int fill) {
    C2D_DrawRectSolid(x, y, 0, w, h, fill ? col : C2D_Color32(28, 28, 28, 255));
    if (!fill) {   /* outline */
        C2D_DrawRectSolid(x, y, 0, w, 2, col);           C2D_DrawRectSolid(x, y + h - 2, 0, w, 2, col);
        C2D_DrawRectSolid(x, y, 0, 2, h, col);           C2D_DrawRectSolid(x + w - 2, y, 0, 2, h, col);
    }
    if (label) {
        float tw = 0; C2D_TextGetDimensions(label, 0.5f, 0.5f, &tw, NULL);
        C2D_DrawText(label, C2D_WithColor, x + (w - tw) / 2, y + (h - 15) / 2, 0, 0.5f, 0.5f,
                     fill ? C2D_Color32(0, 0, 0, 255) : col);
    }
}
static void g_panel(C3D_RenderTarget *bot, C2D_Text *ttitle, C2D_Text *ttime, C2D_Text *thint,
                    int64_t cur, int64_t dur, int playing, float vol) {
    u32 wht = C2D_Color32(255, 255, 255, 255), gry = C2D_Color32(150, 150, 150, 255);
    u32 neon = C2D_Color32(80, 160, 255, 255), dim = C2D_Color32(90, 90, 90, 255), red = C2D_Color32(230, 70, 70, 255);
    /* fixed labels parsed once */
    static C2D_TextBuf lbuf; static C2D_Text tCC, tBACK, tOPEN, tEXIT; static int linit = 0;
    if (!linit) { lbuf = C2D_TextBufNew(64);
        C2D_TextParse(&tCC, lbuf, "CC");   C2D_TextOptimize(&tCC);
        C2D_TextParse(&tBACK, lbuf, "BACK"); C2D_TextOptimize(&tBACK);
        C2D_TextParse(&tOPEN, lbuf, "OPEN"); C2D_TextOptimize(&tOPEN);
        C2D_TextParse(&tEXIT, lbuf, "EXIT"); C2D_TextOptimize(&tEXIT); linit = 1; }
    static C2D_TextBuf bbuf; if (!bbuf) bbuf = C2D_TextBufNew(16);

    C2D_TargetClear(bot, C2D_Color32(0, 0, 0, 255));
    C2D_SceneBegin(bot);
    C2D_DrawText(ttitle, C2D_WithColor, 6, 4, 0, 0.6f, 0.6f, wht);
    C2D_DrawText(ttime,  C2D_WithColor, 6, 26, 0, 0.5f, 0.5f, gry);

    /* battery: icon + % pinned to the top-right */
    batt_refresh();
    if (g_batt_pct >= 0) {
        u32 bcol = g_batt_chg ? neon : (g_batt_pct <= 15 ? red :
                   g_batt_pct <= 30 ? C2D_Color32(255, 180, 60, 255) : C2D_Color32(80, 220, 120, 255));
        int bx = 292, by = 24, bw = 16, bh = 10;
        C2D_DrawRectSolid(bx, by, 0, bw, bh, bcol);
        C2D_DrawRectSolid(bx + 1, by + 1, 0, bw - 2, bh - 2, C2D_Color32(0, 0, 0, 255));   /* hollow body */
        int fw = (bw - 4) * g_batt_pct / 100; if (fw < 1 && g_batt_pct > 0) fw = 1;
        C2D_DrawRectSolid(bx + 2, by + 2, 0, fw, bh - 4, bcol);                            /* charge fill */
        C2D_DrawRectSolid(bx + bw, by + 3, 0, 2, bh - 6, bcol);                            /* terminal nub */
        char bs[8]; snprintf(bs, sizeof bs, "%d%%", g_batt_pct);
        C2D_Text tb; C2D_TextBufClear(bbuf); C2D_TextParse(&tb, bbuf, bs); C2D_TextOptimize(&tb);
        float tw = 0; C2D_TextGetDimensions(&tb, 0.45f, 0.45f, &tw, NULL);
        C2D_DrawText(&tb, C2D_WithColor, bx - 5 - tw, 25, 0, 0.45f, 0.45f, bcol);
    }

    /* seek bar */
    double frac = dur > 0 ? (double)cur / (double)dur : 0; if (frac > 1) frac = 1;
    C2D_DrawRectSolid(BAR_X, BAR_Y, 0, BAR_W, BAR_H, C2D_Color32(60, 60, 60, 255));
    C2D_DrawRectSolid(BAR_X, BAR_Y, 0, (float)(BAR_W * frac), BAR_H, wht);
    C2D_DrawRectSolid(BAR_X + (float)(BAR_W * frac) - 2, BAR_Y - 3, 0, 5, BAR_H + 6, neon);

    /* transport: RW (<<)   play/pause   FF (>>) */
    C2D_DrawTriangle(RW_CX + 7, PLAY_CY - 9, neon, RW_CX + 7, PLAY_CY + 9, neon, RW_CX - 3, PLAY_CY, neon, 0);
    C2D_DrawTriangle(RW_CX - 1, PLAY_CY - 9, neon, RW_CX - 1, PLAY_CY + 9, neon, RW_CX - 11, PLAY_CY, neon, 0);
    C2D_DrawTriangle(FF_CX - 7, PLAY_CY - 9, neon, FF_CX - 7, PLAY_CY + 9, neon, FF_CX + 3, PLAY_CY, neon, 0);
    C2D_DrawTriangle(FF_CX + 1, PLAY_CY - 9, neon, FF_CX + 1, PLAY_CY + 9, neon, FF_CX + 11, PLAY_CY, neon, 0);
    if (playing) { C2D_DrawRectSolid(PLAY_CX - 9, PLAY_CY - 13, 0, 6, 26, wht); C2D_DrawRectSolid(PLAY_CX + 3, PLAY_CY - 13, 0, 6, 26, wht); }
    else C2D_DrawTriangle(PLAY_CX - 8, PLAY_CY - 13, wht, PLAY_CX - 8, PLAY_CY + 13, wht, PLAY_CX + 12, PLAY_CY, wht, 0);

    /* volume: % label above the vertical slider */
    static C2D_TextBuf vbuf; if (!vbuf) vbuf = C2D_TextBufNew(16);
    { char vs[8]; snprintf(vs, sizeof vs, "%d%%", (int)(vol * 100 + 0.5f));
      C2D_Text tv; C2D_TextBufClear(vbuf); C2D_TextParse(&tv, vbuf, vs); C2D_TextOptimize(&tv);
      float tw = 0; C2D_TextGetDimensions(&tv, 0.45f, 0.45f, &tw, NULL);
      C2D_DrawText(&tv, C2D_WithColor, VOL_X + 6 - tw / 2, VOL_Y - 18, 0, 0.45f, 0.45f, wht); }
    C2D_DrawRectSolid(VOL_X, VOL_Y, 0, 12, VOL_H, C2D_Color32(60, 60, 60, 255));
    C2D_DrawRectSolid(VOL_X, VOL_Y + VOL_H * (1.0f - vol / 4.0f), 0, 12, VOL_H * (vol / 4.0f), neon);

    /* CC toggle (glows when subs on) */
    gp_btn(CC_X, CC_Y, CC_W, CC_H, &tCC, g_sub_on ? neon : dim, 0);

    /* bottom-screen-off: crescent moon (video keeps playing on top) */
    if (g_lcd_ok) {
        gp_btn(DIM_X, DIM_Y, DIM_W, DIM_H, NULL, C2D_Color32(120, 120, 200, 255), 0);
        int mx = DIM_X + DIM_W / 2, my = DIM_Y + DIM_H / 2, mr = 8;
        C2D_DrawCircleSolid(mx, my, 0, mr, C2D_Color32(200, 220, 255, 255));
        C2D_DrawCircleSolid(mx + 5, my - 2, 0, mr, C2D_Color32(28, 28, 28, 255));   /* carve -> crescent */
    }

    /* action buttons: BACK / OPEN / EXIT */
    gp_btn(BKB_X, BTN_Y, BKB_W, BTN_H, &tBACK, C2D_Color32(200, 120, 220, 255), 0);
    gp_btn(OPB_X, BTN_Y, OPB_W, BTN_H, &tOPEN, neon, 0);
    gp_btn(EXB_X, BTN_Y, EXB_W, BTN_H, &tEXIT, red, 0);

    C2D_DrawText(thint, C2D_WithColor, 8, 222, 0, 0.42f, 0.42f, gry);
}

/* ============ REUSE THE RELEASE PANEL/MENU: draw the app's software UI (panel_draw / sub_menu,
 * the exact look everyone already knows) onto the bottom screen as a citro2d texture. The UI renders
 * to an offscreen RGB565 buffer (ui_capture -> ui_pixels); we 8x8-tile that into a texture the same
 * way Y2R feeds the video textures (BLOCK_8_BY_8), so it lands upright with the shared sub-mapping.
 * This runs every frame the movie is playing, so subtitle size/depth/etc. preview live. ============ */
static C3D_Tex g_uitex; static C2D_Image g_uiimg; static int g_uitex_ok = 0;
static Tex3DS_SubTexture g_uisub;
static inline u32 r3_tile_off(u32 x, u32 y) {   /* 3DS 8x8 Morton (z-order) offset in a GT_W-wide tex */
    u32 m = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
    return ((y >> 3) * (GT_W >> 3) + (x >> 3)) * 64 + m;
}
static int ui_tex_init(void) {
    if (g_uitex_ok) return 1;
    if (!C3D_TexInit(&g_uitex, GT_W, GT_H, GPU_RGB565)) return 0;
    C3D_TexSetFilter(&g_uitex, GPU_LINEAR, GPU_LINEAR);
    g_uisub = (Tex3DS_SubTexture){ UI_W, UI_H, 0.0f, 1.0f, (float)UI_W / GT_W, 1.0f - (float)UI_H / GT_H };
    g_uiimg = (C2D_Image){ &g_uitex, &g_uisub };
    g_uitex_ok = 1; return 1;
}
static void ui_tex_free(void) { if (g_uitex_ok) { C3D_TexDelete(&g_uitex); g_uitex_ok = 0; } }

/* copy the offscreen UI buffer into the texture (the CPU-heavy 76800-pixel tiled copy) */
/* Walked one 8x8 texture tile at a time, 8 source columns at once: the source is column-major
 * (rotated framebuffer), so the old row-by-row walk missed the cache on nearly every one of the
 * 76800 reads -- long enough on Old 3DS to push the next film frame a refresh late, once a second. */
static u64 g_upl_max;   /* slowest panel/menu upload this playback (ticks), for ring_stats */
static int g_panel_buf_ok = 0;   /* the UI buffer holds a complete panel (the menu/dark screen draw into it too) */
static void ui_tiles(const u16 *src, u16 *dst, const u8 *mort, int x0, int y0, int x1, int y1) {
    for (int tx = x0; tx < x1; tx += 8)
        for (int ty = y0; ty < y1; ty += 8) {
            u16 *t = dst + ((ty >> 3) * (GT_W >> 3) + (tx >> 3)) * 64;
            for (int dx = 0; dx < 8; dx++) {
                const u16 *col = src + (tx + dx) * UI_H + (UI_H - 1 - ty);   /* y = ty.. walks down this column */
                const u8 *mo = mort + dx;
                for (int dy = 0; dy < 8; dy++) t[mo[dy * 8]] = col[-dy];
            }
        }
}
static void ui_tex_upload(void) {
    u64 t0 = svcGetSystemTick();
    ui_capture(0);
    const u16 *src = ui_pixels();                /* pixel (x,y) at [x*UI_H + (UI_H-1-y)] (rotated fb) */
    u16 *dst = (u16 *)g_uitex.data;
    static u8 mort[64]; static int mort_ok;
    if (!mort_ok) {
        for (u32 y = 0; y < 8; y++) for (u32 x = 0; x < 8; x++)
            mort[y * 8 + x] = (u8)((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3));
        mort_ok = 1;
    }
    ui_tiles(src, dst, mort, 0, 0, UI_W, UI_H);
    C3D_TexFlush(&g_uitex);
    u64 dt = svcGetSystemTick() - t0; if (dt > g_upl_max) g_upl_max = dt;
}
/* the tiles covering (x0,y0)-(x1,y1) only; the caller flushes the texture */
static void ui_tex_upload_rect(int x0, int y0, int x1, int y1) {
    static u8 mort[64]; static int mort_ok;
    if (!mort_ok) {
        for (u32 y = 0; y < 8; y++) for (u32 x = 0; x < 8; x++)
            mort[y * 8 + x] = (u8)((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3));
        mort_ok = 1;
    }
    ui_tiles(ui_pixels(), (u16 *)g_uitex.data, mort, x0 & ~7, y0 & ~7, x1, y1);
}
/* blit the (already-uploaded) UI texture onto the bottom screen -- cheap GPU only */
static void ui_tex_blit(C3D_RenderTarget *bot) {
    C2D_TargetClear(bot, C2D_Color32(0, 0, 0, 255));
    C2D_SceneBegin(bot);
    C2D_DrawImageAt(g_uiimg, 0, 0, 0, NULL, 1, 1);
}
static void ui_tex_present(C3D_RenderTarget *bot) { ui_tex_upload(); ui_tex_blit(bot); }

/* Drop-in for g_panel(): render the release panel to the offscreen buffer, then texture it.
 * The CPU-heavy work (panel_draw + the 76800-pixel tiled upload) only runs when a VISIBLE element
 * changed -- second tick, bar pixel, play state, volume, battery, or a forced event. The blit runs
 * every frame so the panel stays on screen with no flicker. This keeps the panel off the decode
 * critical path on Old-3DS (it was re-rendering + re-uploading every frame). */
static int g_sub_redraw = 1;   /* the CC menu must re-render into the shared UI texture */
static int g_sub_last = -1;    /* the menu screen the UI texture holds (-1: it holds the panel) */
static int g_panel_force = 1;   /* force a re-render next time (first frame, wake from dark, submenu exit) */
static int g_panel_age = 0;   /* presents since the panel was last brought up to date */
/* in-film menu background: the full-screen gradient is the costliest part of a menu redraw, and on
 * Old 3DS each arrow press redraws the menu while the film plays -- flat there, like the panel */
static void menu_bg(void) {
    if (g_panel_cheap) ui_fill_round(0, 0, UI_W, UI_H, 0, UI_BG);
    else               ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
}
static u64 g_panel_max;       /* slowest panel redraw (draw + upload) this playback, ticks */
static void g_panel_prep(const char *title, int64_t cur, int64_t dur, int playing);
static void g_panel_sw(C3D_RenderTarget *bot, const char *title, int64_t cur, int64_t dur, int playing) {
    if (!ui_tex_init()) return;
    g_panel_prep(title, cur, dur, playing);
    ui_tex_blit(bot);
}
/* Bring the panel texture up to date (software draw + tiled upload) when a visible element changed.
 * The ring engine calls this in the spare refreshes BETWEEN film frames: done inside a present it
 * pushed that frame a refresh late on Old 3DS -- a small hitch every second, when the clock ticked. */
static void mirror_prep(void);
static void mirror_pointer(const C2D_Image *im, float x0, float y0, float zm);
static void g_panel_prep(const char *title, int64_t cur, int64_t dur, int playing) {
    if (mirror_active()) { mirror_prep(); return; }   /* Big Top mirroring: its own screen */
    if (!ui_tex_init()) return;
    g_panel_age = 0;
    static int64_t l_sec = -1; static int l_bar = -1, l_play = -1, l_vol = -1, l_batt = -2, l_chg = -1, l_zm = -1;
    static const char *l_title; static int l_lock = -1, l_toast = -1, l_seek = 0, l_toff = -1;
    int tscroll = panel_title_scrolls(title), toff = tscroll ? panel_title_off(title) : 0;
    int seek = g_seek_dir * 8 + g_seek_lvl;     /* the arrows' colour / step label */
    int vw = g_zoom * 1000 + (g_conv + CONV_MAX) * 32 + g_ghost + (g_autolvl ? 1 << 20 : 0);   /* any VIEW change repaints */
    int sec = (int)(cur / 1000000);
    int bar = dur > 0 ? (int)((double)BAR_W * (double)cur / (double)dur) : 0;
    int vol = (int)(g_vol * 100 + 0.5f);
    batt_refresh();                             /* throttled inside; the partial path below skips panel_draw */
    int toast = g_lock_toast > 0;
    int full = g_panel_force || !g_panel_buf_ok || playing != l_play || g_batt_pct != l_batt
               || g_batt_chg != l_chg || vw != l_zm || title != l_title || g_touch_locked != l_lock || seek != l_seek;
    /* the "screen is locked" popup is a patch: the panel under it is kept and put back, two small
     * uploads -- it used to repaint the whole panel when it came AND when it went, ~20 ms each on an
     * Old 3DS, so every tap on a locked screen dropped frames */
    static u16 toast_under[TOAST_W * TOAST_H];
    int toast_chg = toast != l_toast;
    if (!full && !toast_chg && sec == l_sec && bar == l_bar && vol == l_vol && toff == l_toff) return;
    u64 pt0 = svcGetSystemTick();
    ui_capture(1);
    int wasfull = full || !g_panel_cheap;
    if (full || !g_panel_cheap) {               /* the gradient background (New 3DS) can't be patched by a flat fill */
        int lt = g_lock_toast;
        g_lock_toast = 0;                       /* the panel alone first: what goes back when the popup goes */
        panel_draw(title, cur, dur, playing);   /* fills g_buf; ui_present() is a no-op under capture */
        g_lock_toast = lt;
        ui_rect_save(TOAST_X, TOAST_Y, TOAST_W, TOAST_H, toast_under);
        if (toast) panel_lock_toast();
        ui_tex_upload();
        g_panel_buf_ok = 1; g_sub_last = -1;
    } else {
        /* only the clock/bar moved: redraw those strips (and a scrolling title) and upload their tiles */
        ui_begin(GFX_BOTTOM);
        if (sec != l_sec || bar != l_bar || vol != l_vol || toast_chg) {   /* not for a title step alone */
            ui_fill(8, PT_TIME_Y0, PT_TIME_X1 - 8, 12, UI_BG);   panel_time_row(cur, dur);
            ui_fill(0, PT_BAR_Y0, UI_W, 20, UI_BG);              panel_bar(cur, dur);   /* y 56-75: the volume label starts at 76 */
            ui_tex_upload_rect(0, PT_TIME_Y0, PT_TIME_X1, PT_TIME_Y1);
            ui_tex_upload_rect(0, PT_BAR_Y0, UI_W, PT_BAR_Y1);
        }
        if (vol != l_vol) {   /* volume: its label + slider strips */
            ui_fill(PT_VLBL_X0, PT_VLBL_Y0, UI_W - PT_VLBL_X0, PT_VLBL_Y1 - PT_VLBL_Y0, UI_BG);
            ui_fill(PT_VSL_X0, PT_VSL_Y0, UI_W - PT_VSL_X0, PT_VSL_Y1 - PT_VSL_Y0, UI_BG);
            panel_vol();
            ui_tex_upload_rect(PT_VLBL_X0, 72, UI_W, PT_VLBL_Y1 + 2);
            ui_tex_upload_rect(PT_VSL_X0, PT_VSL_Y0, UI_W, PT_VSL_Y1 + 4);
        }
        if (tscroll && toff != l_toff) {
            ui_fill(8, 6, VOL_X - 12 - 8 + 2, 12, UI_BG);   panel_title_row(title);
            ui_tex_upload_rect(0, PT_TITLE_Y0, VOL_X - 8, PT_TITLE_Y1);
        }
        if (toast_chg) {                        /* the popup on / off: its box only */
            if (toast) panel_lock_toast();
            else ui_rect_load(TOAST_X, TOAST_Y, TOAST_W, TOAST_H, toast_under);
            ui_tex_upload_rect(TOAST_X, TOAST_Y, TOAST_X + TOAST_W, TOAST_Y + TOAST_H);
        }
        C3D_TexFlush(&g_uitex);
        ui_capture(0);   /* as ui_tex_upload does: left on, the app's ui_present() stays a no-op after
                          * playback and its screens never appear (looked like a hang on exit) */
    }
    g_panel_force = 0; l_sec = sec; l_bar = bar; l_play = playing; l_vol = vol; l_batt = g_batt_pct; l_chg = g_batt_chg; l_zm = vw; l_title = title; l_lock = g_touch_locked; l_toast = g_lock_toast > 0; l_seek = seek; l_toff = toff;
    { u64 dt = svcGetSystemTick() - pt0; if (dt > g_panel_max) g_panel_max = dt;
      if (wasfull) { g_t_pfull += dt; g_n_pfull++; } else { g_t_pstrip += dt; g_n_pstrip++; } }
    g_sub_redraw = 1;                           /* the shared UI texture no longer holds the menu */
}

/* ==================== NON-BLOCKING SUBTITLE MENU (ring engine, live preview) ====================
 * The shipped sub_menu() is a blocking modal that draws to the framebuffer -- it can't run while
 * citro2d owns the GPU and the movie plays. This renders the same options to the offscreen buffer
 * every frame (textured onto the bottom like the panel) and takes one frame of input at a time, so
 * the movie keeps playing on top and size/position/depth/encoding changes preview live. ============ */
static int g_submenu = 0;      /* 0 = closed, 1 = options list, 2 = SRT file picker */
static int g_sub_sel = 0;      /* selected row in the options list */
static int g_sub_rep = 0;      /* left/right hold-repeat counter (delay/depth) */
static int g_srt_sel = 0, g_srt_n = 0, g_srt_off = 0;
static char g_srt_names[SRT_MAX][128], g_srt_paths[SRT_MAX][512];
#define SRT_VIS 7   /* picker rows on screen; longer lists scroll */

/* action codes per row, in display order (depth row only when 3D). Returns row count. */
static int submenu_actions(int is3d, int *act) {
    int n = 0;
    act[n++] = 0; act[n++] = 10; act[n++] = 11; act[n++] = 12; act[n++] = 2; act[n++] = 9; act[n++] = 3; act[n++] = 6;
    /* Shown whenever the file HAS a built-in track, not only when it has several. With one
     * track the row was hidden, so loading an external .srt was a one-way trip: nothing on
     * screen could put the built-in subtitles back. */
    if (g_tra.sub_n > 0) act[n++] = 8;   /* built-in subtitle track */
    if (g_kstrk_n > 1) act[n++] = 13;    /* a stream's tracks (the server's list) */
    if (is3d) act[n++] = 4;
    act[n++] = 5;
    return n;
}
/* row layout shared by render + touch hit-testing (mirrors sub_modal's adaptive rows) */
static void submenu_layout(int n, int *top, int *step, int *bh) {
    *top = 40; *step = (218 - *top) / (n > 0 ? n : 1); if (*step > 30) *step = 30;
    *bh = *step - 4; if (*bh > 26) *bh = 26; if (*bh < 15) *bh = 15;
}
static void submenu_label(int a, char *r, int cap) {
    switch (a) {
        case 0: snprintf(r, cap, "Subtitles:  %s", g_sub_on ? "ON" : "OFF"); break;
        case 2: snprintf(r, cap, "Size:  %d / %d   (left/right)", g_sub_size, SUB_SIZE_MAX); break;
        case 3: { int64_t da = g_sub_off < 0 ? -g_sub_off : g_sub_off;
                  snprintf(r, cap, "Delay:  %c%d.%02d s", g_sub_off < 0 ? '-' : '+', (int)(da / 1000000), (int)((da % 1000000) / 10000)); } break;
        case 6: snprintf(r, cap, "Encoding:  %s%s", g_sub_enc_name[g_sub_enc], g_sub_mode < 0 ? " (UTF-8)" : ""); break;
        case 9: snprintf(r, cap, "Font:  %s", g_sub_font ? "Pixel" : "System"); break;
        case 10: snprintf(r, cap, "Position:  %d px up   (left/right)", g_sub_pos); break;
        case 11: snprintf(r, cap, "Top position:  %d px down%s", sub_tpos(), g_sub_link ? "  (linked)" : ""); break;
        case 12: snprintf(r, cap, "Link top & bottom:  %s", g_sub_link ? "ON" : "OFF"); break;
        case 4: snprintf(r, cap, "Depth (3D):  %+d", g_sub_depth); break;
        case 7: snprintf(r, cap, "Audio:  Track %d / %d", g_atrk_sel + 1, g_atrk_n); break;
        case 13: snprintf(r, cap, "Track:  %.24s (%d/%d)", g_kstrk_name[g_kstrk_sel], g_kstrk_sel + 1, g_kstrk_n); break;
        case 8: snprintf(r, cap, "Built-in:  %s (%d/%d)%s",
                         g_trsub_sel < g_tra.sub_n && g_tra.sub_lang[g_trsub_sel][0]
                             ? g_tra.sub_lang[g_trsub_sel] : "---",
                         g_trsub_sel + 1, g_tra.sub_n,
                         /* say how to come back when an external file is what is showing */
                         strcmp(g_sub_file, EMB_SRT) ? "  (A loads)" : ""); break;
        default: snprintf(r, cap, "Load subtitle file..."); break;
    }
}
static void submenu_render(int is3d) {
    int act[16]; int n = submenu_actions(is3d, act);
    int top, step, bh; submenu_layout(n, &top, &step, &bh);
    ui_begin(GFX_BOTTOM);
    menu_bg();
    ui_text_center(UI_W / 2, 14, 2, UI_NEON, "SUBTITLES");
    for (int i = 0; i < n; i++) {
        char r[40]; submenu_label(act[i], r, sizeof r);
        ui_button(18, top + i * step, UI_W - 36, bh, r, i == g_sub_sel, UI_NEONC);
    }
}
static void srtpicker_render(void) {
    int vis = g_srt_n < SRT_VIS ? g_srt_n : SRT_VIS;
    int top, step, bh; submenu_layout(vis > 0 ? vis : 1, &top, &step, &bh);
    ui_begin(GFX_BOTTOM);
    menu_bg();
    ui_text_center(UI_W / 2, 14, 2, UI_NEON, "LOAD SUBTITLES");
    if (g_srt_n == 0) {   /* same two-line message as the released sub_load_menu */
        ui_text_center(UI_W / 2, 100, 1, UI_INK, "No .srt/.ass files found in the");
        ui_text_center(UI_W / 2, 118, 1, UI_INK, "movie folder or moviedata.");
    }
    for (int i = 0; i < vis; i++)
        ui_button(18, top + i * step, UI_W - 36, bh, g_srt_names[g_srt_off + i],
                  g_srt_off + i == g_srt_sel, UI_NEONC);
    if (g_srt_n > vis) {
        char pg[24]; snprintf(pg, sizeof pg, "%d / %d", g_srt_sel + 1, g_srt_n);
        ui_text_center(UI_W / 2, 224, 1, UI_DIM, pg);
    }
}
static int submenu_hit(int px, int py, int n, int *side);   /* row hit test, defined below */
/* ---- VIEW screen (opened from the panel button, NOT the CC menu) ----
 * Zoom, convergence and ghost are display settings, not subtitle ones. A submenu STATE rather
 * than a modal loop, so the film keeps playing above while you judge each change -- framing or
 * convergence against a frozen frame is guesswork. Rows reuse the CC menu's layout + hit test. */
/* Convergence and ghost are stereo-only: on a 2D file the list stops before them. */
#define VIEW_ROWS_3D 7
#define VIEW_ROWS_2D 5         /* Zoom, Fill, Brightness, Contrast, Saturation */
static int g_view_is3d = 1;
/* HQ (24-bit colour) is an Old-3DS-only choice and used to be a panel button; it lost its slot
 * to VIEW and lives here as a trailing row on that console. Kept OUT of the index remap below
 * by giving it its own action code, so the existing rows keep their numbers. */
#define VIEW_BASE (g_view_is3d ? VIEW_ROWS_3D : VIEW_ROWS_2D)
#define VIEW_ROWS (VIEW_BASE + (g_hq_avail ? 1 : 0) + g_kit_fmt_row + (g_vid_n > 1 ? 1 : 0))
#define VIEW_ACT_VER 97
#define VIEW_ACT_HQ 99
/* MP4 only (player_kit): a trailing "3D format" row -- 2D / SBS / Half SBS -- for files whose
 * frame shape cannot say which they are. The moflex engines never set g_kit_fmt_row, so for them
 * the menu is exactly what it was. */
#define VIEW_ACT_FMT 98
static int g_kit_fmt_row = 0, g_kit_fmt = 0, g_kit_fmt_changed = 0;
/* the Format being chosen in VIDEO (-1 = none): left/right move it, A (or closing the menu)
 * applies it -- applying restarts a stream, so each step must not */
static int g_kit_fmt_pend = -1;
/* a Big Top live stream (the server encodes the frame shape it is asked for): the ring engine
 * shows the Format row too, and a change re-opens the film in place in the new shape. -1 = none */
static int g_live_fmt = -1;
void moflex_live_fmt_set(int fmt) { g_live_fmt = fmt; }
/* 2D to 3D (a Big Top that converts as it plays): the Format row's 4th choice, fmt 3. 0 = not
 * offered, 1 = offered, 2 = offered but the server's test said it is too slow (a warning) */
static int g_fmt_conv = 0;
void moflex_conv3d_set(int v) { g_fmt_conv = v; }
/* a live picture (Big Top mirroring): no seeking, a short pre-roll, no resume point or watched mark */
void moflex_live_set(int on) { g_live_mode = on; }
static int  (*g_party_tick)(long long, int, int, long long *, int *);
static void (*g_party_local)(int, long long);
void moflex_party_set(int (*tick)(long long, int, int, long long *, int *), void (*local)(int, long long)) {
    g_party_tick = tick; g_party_local = local;
}
int  moflex_conv3d_get(void) { return g_fmt_conv; }
int  moflex_live_fmt_get(void) { return g_live_fmt; }
static int g_view_sel = 0, g_view_rep = 0;
static int g_hq_req = 0;
static char g_vid_lbl_buf[8];
static const char *vid_label(int v) {      /* the name the Version row shows for version v */
    const char *l = v <= 0 ? g_tra.vid_main : (v - 1 < g_tra.tvid_n ? g_tra.tvid[v - 1].lbl : "");
    if (l && l[0]) return l;
    if (v <= 0) return "MAIN";
    snprintf(g_vid_lbl_buf, sizeof g_vid_lbl_buf, "V%d", v + 1); return g_vid_lbl_buf;
}      /* set when the HQ row is toggled; the panel turns it into a replay */
/* display row -> action code (the 2D list skips convergence + ghost) */
static int view_act(int row) {
    if (g_hq_avail && row == VIEW_BASE) return VIEW_ACT_HQ;
    if (g_kit_fmt_row && row == VIEW_BASE + (g_hq_avail ? 1 : 0)) return VIEW_ACT_FMT;
    if (g_vid_n > 1 && row == VIEW_BASE + (g_hq_avail ? 1 : 0) + g_kit_fmt_row) return VIEW_ACT_VER;
    if (!g_view_is3d && row >= 2) row += 2;
    return row;
}
static void view_label(int row, char *r, int cap) {
    int i = view_act(row);
    if (i == VIEW_ACT_HQ) {
        snprintf(r, cap, "HQ color:  %s   (A toggles)", g_hq ? "32-bit" : "16-bit");
        return;
    }
    if (i == VIEW_ACT_VER) {
        int v = g_vid_pend >= 0 ? g_vid_pend : g_vid_sel;
        if (g_vid_pend >= 0 && g_vid_pend != g_vid_sel)
            snprintf(r, cap, "Version:  < %s >   (A applies)", vid_label(v));
        else
            snprintf(r, cap, "Version:  < %s >  (%d/%d)", vid_label(v), v + 1, g_vid_n);
        return;
    }
    if (i == VIEW_ACT_FMT) {
        static const char *const F[4] = { "2D", "3D SBS", "3D Half SBS", "2D -> 3D" };
        int f = g_kit_fmt_pend >= 0 ? g_kit_fmt_pend : g_kit_fmt;
        if (f < 0 || f > 3 || (f == 3 && !g_fmt_conv)) f = 0;
        const char *warn = f == 3 && g_fmt_conv == 2 ? " (may stutter)" : "";
        if (g_kit_fmt_pend >= 0 && g_kit_fmt_pend != g_kit_fmt)
            snprintf(r, cap, "Format:  < %s >%s  (A)", F[f], warn);
        else
            snprintf(r, cap, "Format:  < %s >%s", F[f], warn);
        return;
    }
    switch (i) {
        case 0: snprintf(r, cap, "Zoom:  %d%%   (left/right)", g_zoom); break;
        case 1: { int z = (int)(lb_fill_zoom() * 100.0f + 0.5f);
                  if (z <= ZOOM_MIN)    snprintf(r, cap, "Fill screen:  no bars found");
                  else if (g_zoom == z) snprintf(r, cap, "Fill screen:  applied (A resets)");
                  else                  snprintf(r, cap, "Fill screen:  %d%%   (A applies)", z); } break;
        case 2: snprintf(r, cap, "Convergence:  %+d   (left/right)", g_conv); break;
        case 3: if (g_ghost) snprintf(r, cap, "Ghost fix:  %d%%   (left/right)", g_ghost);
                else         snprintf(r, cap, "Ghost fix:  OFF   (left/right)"); break;
        case 4: snprintf(r, cap, "Brightness:  %+d   (left/right)", g_pq_bright); break;
        case 5: snprintf(r, cap, "Contrast:  %+d   (left/right)", g_pq_con); break;
        default: snprintf(r, cap, "Saturation:  %+d   (left/right)", g_pq_sat); break;
    }
}
/* A second A within this window resets the row -- every one of these has a natural default, and
 * walking a value back by hand is tedious when you have overshot. */
#define VIEW_DBL_MS 400
static void view_reset_row(int row) {
    int i = view_act(row);
    switch (i) {
        case 0: g_zoom = ZOOM_MIN; break;
        case 2: g_conv = 0; break;
        case 3: g_ghost = 0; break;
        case 4: g_pq_bright = 0; g_pq_dirty = 1; g_pq_redo = 1; break;
        case 5: g_pq_con = 0; g_pq_dirty = 1; g_pq_redo = 1; break;
        case 6: g_pq_sat = 0; g_pq_dirty = 1; g_pq_redo = 1; break;
        default: break;                                  /* row 1 is the preset, nothing to reset */
    }
}
static void view_render(void) {
    int top, step, bh; submenu_layout(VIEW_ROWS, &top, &step, &bh);
    ui_begin(GFX_BOTTOM);
    menu_bg();
    ui_text_center(UI_W / 2, 14, 2, UI_NEON, "VIDEO");
    for (int i = 0; i < VIEW_ROWS; i++) {
        char r[44]; view_label(i, r, sizeof r);
        ui_button(18, top + i * step, UI_W - 36, bh, r, i == g_view_sel, UI_NEONC);
    }
    ui_text(8, 226, 1, UI_DIM, "B - back");
}
/* One frame of VIEW input. Returns 1 when the screen should close. */
static int view_input(u32 kd, u32 kh, touchPosition tp) {
    if (kd & (KEY_B | KEY_SELECT)) {
        if (g_kit_fmt_pend >= 0 && g_kit_fmt_pend != g_kit_fmt) { g_kit_fmt = g_kit_fmt_pend; g_kit_fmt_changed = 1; }
        g_kit_fmt_pend = -1;   /* a Format chosen but not applied: closing the menu applies it */
        if (g_vid_pend >= 0 && g_vid_pend != g_vid_sel) { g_vid_sel = g_vid_pend; g_vid_req = 1; }
        g_vid_pend = -1;       /* same for a Version */
        return 1;
    }
    {   static UiRep ru, rd;   /* hold to repeat, as the file lists */
        g_view_sel = ui_list_nav(&ru, &rd, kd, kh, g_view_sel, VIEW_ROWS); }
    int t_side = 0, t_row = (kd & KEY_TOUCH) ? submenu_hit(tp.px, tp.py, VIEW_ROWS, &t_side) : -1;
    if (t_row >= 0) g_view_sel = t_row;
    int i = view_act(g_view_sel);
    int press = (kd & KEY_A) ? 1 : 0;
    int held = (kh & KEY_RIGHT) ? 1 : (kh & KEY_LEFT) ? -1 : 0;
    int th_side = 0, th_row = (kh & KEY_TOUCH) ? submenu_hit(tp.px, tp.py, VIEW_ROWS, &th_side) : -1;
    if (!held && i != 1 && th_row == i) held = th_side;   /* stylus held on a row's half repeats */
    int rep = 0;
    if (!held) g_view_rep = 0;
    else { rep = (kd & (KEY_LEFT | KEY_RIGHT | KEY_TOUCH)) ? held : 0;
           if (rep) g_view_rep = 0;
           else { g_view_rep++; if (g_view_rep > 8 && g_view_rep % 2 == 0) rep = held; } }
    if (i == VIEW_ACT_FMT) {   /* left/right or a tap on a half: choose; A applies */
        int d = (kd & KEY_LEFT) ? -1 : (kd & KEY_RIGHT) ? 1
              : (t_row >= 0 && t_row == g_view_sel && (kd & KEY_TOUCH)) ? t_side : 0;
        if (d) {
            int f = g_kit_fmt_pend >= 0 ? g_kit_fmt_pend : g_kit_fmt;
            int nf = g_fmt_conv ? 4 : 3;   /* 2D -> 3D only where Big Top can convert */
            g_kit_fmt_pend = (f + nf + d) % nf;
        }
        if (press && g_kit_fmt_pend >= 0) {
            if (g_kit_fmt_pend != g_kit_fmt) { g_kit_fmt = g_kit_fmt_pend; g_kit_fmt_changed = 1; }
            g_kit_fmt_pend = -1;
        }
        return 0;
    }
    if (i == VIEW_ACT_VER) {   /* left/right or a tap on a half: choose; A applies (it re-opens the film) */
        int d = (kd & KEY_LEFT) ? -1 : (kd & KEY_RIGHT) ? 1
              : (t_row >= 0 && t_row == g_view_sel && (kd & KEY_TOUCH)) ? t_side : 0;
        if (d && g_vid_n > 1) {
            int v = g_vid_pend >= 0 ? g_vid_pend : g_vid_sel;
            g_vid_pend = (v + g_vid_n + d) % g_vid_n;
        }
        if (press && g_vid_pend >= 0) {
            if (g_vid_pend != g_vid_sel) { g_vid_sel = g_vid_pend; g_vid_req = 1; g_vid_pend = -1; return 1; }
            g_vid_pend = -1;
        }
        return 0;
    }
    if (i == VIEW_ACT_HQ) {
        if (press || (t_row >= 0 && t_row == g_view_sel && (kd & KEY_TOUCH))) {
            g_hq_req = 1;                                 /* panel re-opens the film in the new depth */
            return 1;
        }
        return 0;
    }
    if (t_row == 1) press = 1;                            /* the preset row activates on tap */
    if (press && i != 1) {                                /* A twice in a row -> back to default */
        static u64 last_ms = 0; static int last_row = -1;
        u64 now = osGetTime();
        if (last_row == i && now - last_ms < VIEW_DBL_MS) { view_reset_row(i); last_row = -1; return 0; }
        last_ms = now; last_row = i;
    }
    switch (i) {
        case 0: if (rep) { g_zoom += rep * 2 * sub_ramp(g_view_rep);
                           if (g_zoom < ZOOM_MIN) g_zoom = ZOOM_MIN;
                           if (g_zoom > ZOOM_MAX) g_zoom = ZOOM_MAX; } break;
        case 1: if (press) { int z = (int)(lb_fill_zoom() * 100.0f + 0.5f);
                             g_zoom = (z > ZOOM_MIN && g_zoom != z) ? z : ZOOM_MIN; } break;
        case 2: if (rep) { g_conv += rep;
                           if (g_conv < -CONV_MAX) g_conv = -CONV_MAX;
                           if (g_conv >  CONV_MAX) g_conv =  CONV_MAX; } break;
        case 3: if (rep) { g_ghost += rep;
                           if (g_ghost < 0) g_ghost = 0;
                           if (g_ghost > GHOST_MAX) g_ghost = GHOST_MAX; } break;
        case 4: if (rep) { g_pq_bright += rep * 2;
                           if (g_pq_bright < -PQ_BRIGHT_MAX) g_pq_bright = -PQ_BRIGHT_MAX;
                           if (g_pq_bright >  PQ_BRIGHT_MAX) g_pq_bright =  PQ_BRIGHT_MAX;
                           g_pq_dirty = 1; g_pq_redo = 1; } break;
        case 5: if (rep) { g_pq_con += rep * 2;
                           if (g_pq_con < -PQ_CON_MAX) g_pq_con = -PQ_CON_MAX;
                           if (g_pq_con >  PQ_CON_MAX) g_pq_con =  PQ_CON_MAX;
                           g_pq_dirty = 1; g_pq_redo = 1; } break;
        default: if (rep) { g_pq_sat += rep * 5;
                            if (g_pq_sat < -PQ_SAT_MAX) g_pq_sat = -PQ_SAT_MAX;
                            if (g_pq_sat >  PQ_SAT_MAX) g_pq_sat =  PQ_SAT_MAX;
                            g_pq_dirty = 1; g_pq_redo = 1; } break;
    }
    return 0;
}
/* Shifting an eye exposes a sliver at one screen edge only that eye can see; the eyes disagree
 * about what is there, which shimmers. Trim both to what they share. Not needed once zoomed --
 * the magnified picture already overflows the panel. */
static void r3_mask_edges(int m, u32 col) {
    if (m <= 0) return;
    if (m > SCR_W / 2) m = SCR_W / 2;
    C2D_DrawRectSolid(0.0f, 0.0f, 0.0f, (float)m, (float)SCR_H, col);
    C2D_DrawRectSolid((float)(SCR_W - m), 0.0f, 0.0f, (float)m, (float)SCR_H, col);
}
/* ---- 3D strength, on the slider ----
 * The one lever that genuinely changes perceived depth: show each eye a blend of both frames and
 * the disparity signal weakens with it. Geometry cannot do this -- a 2D transform changes
 * disparity by screen POSITION, and depth needs it changed by distance in the scene.
 * Capped well below 0.5 (which would be flat 2D) because the opposite eye's copy shows as a
 * double edge, worst exactly where disparity is largest. Top of the slider = untouched. */
/* Crosstalk cancellation, properly: (own - k*other) / (1 - k).
 * Subtracting alone is only HALF of it -- the two eyes are mostly the same picture, so
 * own - k*other is roughly own*(1-k) across flat areas and the whole frame dims by k. The divide
 * is what puts the level back, and it is a multiply by 1/(1-k), which factors into one extra
 * draw: subtract g*other, then add g*own, with g = k/(1-k). Then
 *     own + g*own - g*other  ==  own/(1-k) - k*other/(1-k)  ==  (own - k*other)/(1-k).
 * Subtract BEFORE adding: in a bright area both eyes are high, so subtracting first keeps the
 * intermediate below clipping and highlights survive. The GPU still clamps at zero, which is the
 * honest limit of the technique -- where the correction wants to go below black, it crushes.
 * The blend state belongs to C2D, so flush around it and put it back exactly as found. */
static void r3_ghost(C2D_Image own, float ownx, C2D_Image other, float otherx, float y, float sc) {
    float k = (float)g_ghost * 0.01f;
    if (k <= 0.0f || k >= 0.5f) return;
    float g = k / (1.0f - k);
    C2D_ImageTint t;
    C2D_PlainImageTint(&t, C2D_Color32(0, 0, 0, 255), 1.0f - g);   /* -> g * texel */
    C2D_Flush();
    C3D_AlphaBlend(GPU_BLEND_REVERSE_SUBTRACT, GPU_BLEND_ADD, GPU_ONE, GPU_ONE,
                   GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
    C2D_DrawImageAt(other, otherx, y, 0, &t, sc, sc);              /* dst -= g*other */
    C2D_Flush();
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE,
                   GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
    C2D_DrawImageAt(own, ownx, y, 0, &t, sc, sc);                  /* dst += g*own  -> level back */
    C2D_Flush();
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                   GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
}
#define R3_MIX_MAX 0.40f       /* how flat the bottom of the travel gets. Raised from 0.30 on
                                * hardware: 0.30 stopped short of a useful reduction. Past ~0.40
                                * the opposite eye's copy reads as a double edge before it reads
                                * as less depth, so this is about the practical ceiling. */
/* At the very bottom the console drops the parallax barrier and shows flat 2D on its own -- the
 * doubled lines reported there were a stale second buffer, not the eyes (see dirty2). Matching
 * the eyes at the detent anyway costs nothing and states the intent: mono means mono, whatever
 * the hardware is doing. Substituting the LEFT image, note, rather than blending to 50/50 -- an
 * average of two offset views is itself a doubled picture, never a clean one. */
#define R3_MONO_AT 0.005f      /* the detent only: the console really does handle 2D there, so
                                * do not eat usable travel -- this is belt-and-braces */
static int r3_stereo(int is3d) {
    if (!is3d) return 0;
    return osGet3DSliderState() > R3_MONO_AT;
}
static float r3_mix(int stereo) {
    if (!stereo) return 0.0f;
    float sl = osGet3DSliderState();
    if (sl > 1.0f) sl = 1.0f;
    return (1.0f - sl) * R3_MIX_MAX;
}
/* ---- SOUND screen (the note button on the panel) ----
 * Audio track selection used to be a bare cycle-on-tap with no affordance for anything else.
 * Everything to do with sound now lives behind one button. */
#define SND_ROWS_MAX 2
static int g_snd_sel = 0;
static int snd_rows(int *act) {
    int n = 0;
    if (g_atrk_n > 1) act[n++] = 0;          /* language: only when the file has a choice */
    act[n++] = 1;                            /* auto level */
    return n;
}
static void snd_label(int a, char *r, int cap) {
    if (a == 0) {
        const char *l = (g_atrk_sel < ATRK_MAX && g_atrk_lbl[g_atrk_sel][0]) ? g_atrk_lbl[g_atrk_sel] : "A?";
        if (g_atrk_sel < ATRK_MAX && g_atrk_name[g_atrk_sel][0])
            snprintf(r, cap, "%.26s  (%d/%d)", g_atrk_name[g_atrk_sel], g_atrk_sel + 1, g_atrk_n);
        else snprintf(r, cap, "Language:  %s  (%d/%d)", l, g_atrk_sel + 1, g_atrk_n);
    } else {
        static const char *N[3] = { "OFF", "LOW", "HIGH" };
        snprintf(r, cap, "Auto level:  %s", N[g_autolvl < 0 || g_autolvl > 2 ? 0 : g_autolvl]);
    }
}
static void snd_render(void) {
    int act[SND_ROWS_MAX]; int n = snd_rows(act);
    int top, step, bh; submenu_layout(n, &top, &step, &bh);
    ui_begin(GFX_BOTTOM);
    menu_bg();
    ui_text_center(UI_W / 2, 14, 2, UI_NEON, "SOUND");
    for (int i = 0; i < n; i++) {
        char r[44]; snd_label(act[i], r, sizeof r);
        ui_button(18, top + i * step, UI_W - 36, bh, r, i == g_snd_sel, UI_NEONC);
    }
    ui_text_center(UI_W / 2, 200, 1, UI_DIM,
                   g_autolvl == 2 ? "HIGH: loudest, flattens dynamics"
                 : g_autolvl == 1 ? "LOW: audible, keeps most dynamics"
                                  : "Lifts quiet films without clipping");
    ui_text(8, 226, 1, UI_DIM, "B - back");
}
/* One frame of SOUND input. Returns 1 when the screen should close. */
static int snd_input(u32 kd, u32 kh, touchPosition tp) {
    int act[SND_ROWS_MAX]; int n = snd_rows(act);
    if (g_snd_sel >= n) g_snd_sel = n - 1;
    if (g_snd_sel < 0) g_snd_sel = 0;
    if (kd & (KEY_B | KEY_SELECT)) return 1;
    {   static UiRep ru, rd;
        g_snd_sel = ui_list_nav(&ru, &rd, kd, kh, g_snd_sel, n); }
    int side = 0, row = (kd & KEY_TOUCH) ? submenu_hit(tp.px, tp.py, n, &side) : -1;
    if (row >= 0) g_snd_sel = row;
    int press = (kd & (KEY_A | KEY_LEFT | KEY_RIGHT)) ? 1 : (row >= 0 ? 1 : 0);
    if (!press) return 0;
    int dir = (kd & KEY_LEFT) ? -1 : 1;
    if (act[g_snd_sel] == 0) {
        if (g_atrk_n > 1) {
            g_atrk_sel = (g_atrk_sel + g_atrk_n + dir) % g_atrk_n;
            atrk_pick();                         /* the loop swaps the source in place, once it rests */
        }
    } else {
        g_autolvl = (g_autolvl + 3 + dir) % 3;   /* off -> low -> high, and back with LEFT */
        al_reset();                              /* start from unity, not mid-ramp */
        pq_save();
    }
    return 0;
}
/* The menu is re-rendered (software draw + the 76800-pixel tiled upload) only when it changed: input,
 * a different screen, the lock toast, or the shared UI texture having been used by the panel. It used
 * to redo all of that every frame while open -- on Old 3DS that runs on the decode core above the
 * decoder and starved it: the film went choppy with the CC menu open, and the drained ring kept it
 * choppy for a while after closing. */
static int g_sub_toast = -1;
#define BATT_ROWS 3
static void batt_label(int row, char *r, int cap);
static void batt_render(void);
static u32  batt_sig(void);
static u32  g_batt_sig_drawn = 0;
static int  g_batt_sel = 0;
static int g_submenu_stale(void) {
    return g_sub_redraw || g_submenu != g_sub_last || (g_lock_toast > 0) != g_sub_toast
        || (g_submenu == 5 && batt_sig() != g_batt_sig_drawn);   /* the level / time left moved on */
}
/* ---- menu band cache ----
 * Moving the highlight changes only the rows next to the old and new one, so those rows' bands are
 * redrawn under a vertical clip (ui_clip_y: pixel-identical to a full redraw, proven on the host)
 * and kept: with the labels unchanged a band can only look 4 ways -- its row highlighted, the row
 * above or below highlighted (their glow and 2 px of their face reach in), or none -- so after a
 * pass through the list a move is a few memcpys and a small upload instead of a full ~21 ms render
 * (13 of those a second starved Old-3DS 3D: ring_stats menu=270/5760ms in 21 s). Anything else --
 * another menu, a label changed (left/right on a value), the lock popup -- renders in full and
 * starts the cache over. */
#define MB_ROWS 16
#define MB_MARGIN 6                         /* the selected row's glow spreads 5 px */
static u16 *g_mb[MB_ROWS][4];
static int  g_mb_menu = -1, g_mb_n = 0, g_mb_sel = -1, g_mb_ok = 0;
static u32  g_mb_sig = 0;
static void mb_drop(void) {
    for (int i = 0; i < MB_ROWS; i++) for (int k = 0; k < 4; k++) { free(g_mb[i][k]); g_mb[i][k] = NULL; }
    g_mb_ok = 0;
}
/* the current menu's rows: labels hashed with everything else it draws; -1 = not a row menu */
static int mb_rows(int is3d, int *sel, u32 *sig) {
    char lab[48]; int n; u32 h = 2166136261u;
    #define MB_H(v) (h = (h ^ (u32)(v)) * 16777619u)
    #define MB_HS(str) do { for (const char *q_ = (str); *q_; q_++) MB_H((u8)*q_); MB_H(0); } while (0)
    if (g_submenu == 4) {
        int act[SND_ROWS_MAX]; n = snd_rows(act);
        for (int i = 0; i < n; i++) { snd_label(act[i], lab, sizeof lab); MB_HS(lab); }
        MB_H(g_autolvl); *sel = g_snd_sel;
    } else if (g_submenu == 5) {
        n = BATT_ROWS;
        for (int i = 0; i < n; i++) { batt_label(i, lab, sizeof lab); MB_HS(lab); }
        *sel = g_batt_sel;
    } else if (g_submenu == 3) {
        n = VIEW_ROWS;
        for (int i = 0; i < n; i++) { view_label(i, lab, sizeof lab); MB_HS(lab); }
        *sel = g_view_sel;
    } else if (g_submenu == 1) {
        int act[16]; n = submenu_actions(is3d, act);
        for (int i = 0; i < n; i++) { submenu_label(act[i], lab, sizeof lab); MB_HS(lab); }
        *sel = g_sub_sel;
    } else return -1;                      /* the SRT picker scrolls and pages: always in full */
    MB_H(g_submenu); MB_H(n); MB_H(g_lock_toast > 0);
    #undef MB_H
    #undef MB_HS
    *sig = h;
    return n;
}
static void mb_render(int is3d) {
    if (g_submenu == 5) batt_render(); else if (g_submenu == 4) snd_render(); else if (g_submenu == 3) view_render(); else if (g_submenu == 2) srtpicker_render(); else submenu_render(is3d);
}
static void g_submenu_prep(int is3d) {
    if (!ui_tex_init() || !g_submenu_stale()) return;
    u64 mt0 = svcGetSystemTick();
    int had = (g_sub_last == g_submenu);   /* the UI buffer still holds this menu */
    g_sub_redraw = 0; g_sub_last = g_submenu; g_panel_buf_ok = 0; g_sub_toast = g_lock_toast > 0;
    ui_capture(1);
    int sel = -1; u32 sig = 0; int n = mb_rows(is3d, &sel, &sig);
    int top, step, bh; submenu_layout(n > 0 ? n : 1, &top, &step, &bh);
    /* the 4-case rule holds while nothing from two rows away -- its face or its 5 px glow -- reaches a
     * band. Neighbours' labels may (tight lists like CC): labels are in the signature, so any change
     * to one starts the cache over. Up to ~13 rows; checked rather than assumed. */
    int geo_ok = n > 0 && n <= MB_ROWS && 2 * step >= bh + MB_MARGIN + 5;
    int partial = had && geo_ok && g_mb_ok && g_mb_menu == g_submenu && g_mb_n == n && g_mb_sig == sig
                  && sel >= 0 && sel < n && g_mb_sel >= 0;
    if (!partial) {
        mb_drop();
        mb_render(is3d);
        ui_tex_upload();
        if (geo_ok) {
            g_mb_ok = 1; g_mb_menu = g_submenu; g_mb_n = n; g_mb_sig = sig; g_mb_sel = sel;
            for (int i = 0; i < n; i++) {       /* the full render holds every band in its current look */
                int c = sel == i ? 0 : sel == i - 1 ? 1 : sel == i + 1 ? 2 : 3;
                int y0 = top + i * step - MB_MARGIN, y1 = top + i * step + bh + MB_MARGIN;
                if (y0 < 0) y0 = 0; if (y1 > UI_H) y1 = UI_H;
                g_mb[i][c] = (u16 *)malloc((size_t)UI_W * (y1 - y0) * 2);
                if (g_mb[i][c]) ui_rect_save(0, y0, UI_W, y1 - y0, g_mb[i][c]);
            }
        }
    } else if (sel != g_mb_sel) {
        int old = g_mb_sel, rows[6], nr = 0;
        for (int d = -1; d <= 1; d++) {
            int a = old + d, b = sel + d;
            if (a >= 0 && a < n) rows[nr++] = a;
            if (b >= 0 && b < n) rows[nr++] = b;
        }
        for (int k = 0; k < nr; k++) {
            int i = rows[k], dup = 0;
            for (int q = 0; q < k; q++) if (rows[q] == i) dup = 1;
            if (dup) continue;
            int was = old == i ? 0 : old == i - 1 ? 1 : old == i + 1 ? 2 : 3;
            int now = sel == i ? 0 : sel == i - 1 ? 1 : sel == i + 1 ? 2 : 3;
            if (was == now) continue;           /* this band looks the same as before */
            int y0 = top + i * step - MB_MARGIN, y1 = top + i * step + bh + MB_MARGIN;
            if (y0 < 0) y0 = 0; if (y1 > UI_H) y1 = UI_H;
            int bhh = y1 - y0;
            if (g_mb[i][now]) ui_rect_load(0, y0, UI_W, bhh, g_mb[i][now]);
            else {
                ui_clip_y(y0, y1); mb_render(is3d); ui_clip_reset();
                g_mb[i][now] = (u16 *)malloc((size_t)UI_W * bhh * 2);   /* no memory: just not kept */
                if (g_mb[i][now]) ui_rect_save(0, y0, UI_W, bhh, g_mb[i][now]);
            }
            ui_tex_upload_rect(0, y0, UI_W, y1);
        }
        C3D_TexFlush(&g_uitex);
        ui_capture(0);
        g_mb_sel = sel;
    } else ui_capture(0);                   /* nothing visible changed (a moved stylus, a stale flag) */
    g_t_menu += svcGetSystemTick() - mt0; g_n_menu++;
}
static void g_submenu_sw(C3D_RenderTarget *bot, int is3d) {
    if (!ui_tex_init()) return;
    g_submenu_prep(is3d);
    ui_tex_blit(bot);
}
/* dark bottom screen: pure black -- with ONLY the lock toast when it flashes on (never the panel) */
static void g_dark_sw(C3D_RenderTarget *bot) {
    if (!ui_tex_init()) return;
    ui_capture(1); g_panel_buf_ok = 0; g_sub_last = -1;
    ui_begin(GFX_BOTTOM);
    ui_clear(0);          /* black */
    panel_lock_toast();
    ui_tex_present(bot);
    g_sub_redraw = 1;
}

/* open the SRT picker: scan the movie folder + moviedata for .srt files */
static void submenu_open_srt(const char *moviepath) {
    const char *b = strrchr(moviepath, '/');
    char dir[512]; int dl = b ? (int)(b - moviepath + 1) : 0;
    snprintf(dir, sizeof dir, "%.*s", dl, moviepath);
    g_srt_n = sub_srt_scan(dir, g_srt_names, g_srt_paths, 0, SRT_MAX);   /* was 8: episode SRTs vanished */
    g_srt_n = sub_srt_scan("sdmc:/moflex_player/moviedata/", g_srt_names, g_srt_paths, g_srt_n, SRT_MAX);
    sub_srt_sort(g_srt_names, g_srt_paths, g_srt_n);
    g_srt_sel = 0; g_srt_off = 0; g_submenu = 2;
}

/* return the row a touch at (px,py) hit, or -1; also reports which half (left/right) was tapped */
static int submenu_hit(int px, int py, int n, int *side) {
    int top, step, bh; submenu_layout(n, &top, &step, &bh);
    for (int i = 0; i < n; i++) { int by = top + i * step;
        if (py >= by && py < by + bh && px >= 18 && px < UI_W - 18) { *side = px < UI_W / 2 ? -1 : 1; return i; } }
    return -1;
}
/* ---- BATTERY: tap the battery on the panel. The level, the time it should last, and the
 * Screens-off timer (the app's setting, through g_idle_step) ---- */
static void batt_label(int row, char *r, int cap) {
    batt_refresh();
    if (row == 0) {
        if (g_batt_pct < 0) snprintf(r, cap, "Battery:  unknown");
        else snprintf(r, cap, "Battery:  %d%%%s", g_batt_pct, g_batt_chg ? "   (charging)" : "");
    } else if (row == 1) {
        int m = batt_minutes_left();
        if (m >= 0)       snprintf(r, cap, "Time left:  about %dh %dm", m / 60, m % 60);
        else if (m == -2) snprintf(r, cap, "Time left:  charging");
        else if (m == -3) snprintf(r, cap, "Time left:  not available");
        else              snprintf(r, cap, "Time left:  measuring...");
    } else
        snprintf(r, cap, "Screens off after:  < %s >", g_idle_step ? g_idle_step(0) : "5 MIN");
}
static u32 batt_sig(void) {
    char a[48], b[48];
    batt_label(0, a, sizeof a); batt_label(1, b, sizeof b);
    u32 h = 2166136261u;
    for (const char *q = a; *q; q++) h = (h ^ (u8)*q) * 16777619u;
    for (const char *q = b; *q; q++) h = (h ^ (u8)*q) * 16777619u;
    return h;
}
static void batt_render(void) {
    int top, step, bh; submenu_layout(BATT_ROWS, &top, &step, &bh);
    ui_begin(GFX_BOTTOM);
    menu_bg();
    ui_text_center(UI_W / 2, 14, 2, UI_NEON, "BATTERY");
    for (int i = 0; i < BATT_ROWS; i++) {
        char r[48]; batt_label(i, r, sizeof r);
        ui_button(18, top + i * step, UI_W - 36, bh, r, i == g_batt_sel, UI_NEONC);
    }
    int y = top + BATT_ROWS * step + 10;
    /* 8 px a character: 36 at most, with a margin */
    ui_text_center(UI_W / 2, y,      1, UI_DIM, "Time left is measured as the");
    ui_text_center(UI_W / 2, y + 12, 1, UI_DIM, "level drops (a few minutes).");
    ui_text_center(UI_W / 2, y + 32, 1, UI_DIM, "Screens off: no input this long");
    ui_text_center(UI_W / 2, y + 44, 1, UI_DIM, "while paused or in the menus.");
    ui_text(8, 226, 1, UI_DIM, "B - back");
    g_batt_sig_drawn = batt_sig();
}
/* one frame of BATTERY input; 1 = close */
static int batt_input(u32 kd, u32 kh, touchPosition tp) {
    if (kd & (KEY_B | KEY_SELECT)) return 1;
    {   static UiRep ru, rd;
        g_batt_sel = ui_list_nav(&ru, &rd, kd, kh, g_batt_sel, BATT_ROWS); }
    int t_side = 0, t_row = (kd & KEY_TOUCH) ? submenu_hit(tp.px, tp.py, BATT_ROWS, &t_side) : -1;
    if (t_row >= 0) g_batt_sel = t_row;
    if (g_batt_sel == 2 && g_idle_step) {
        int d = (kd & KEY_LEFT) ? -1 : (kd & (KEY_RIGHT | KEY_A)) ? 1 : t_row == 2 ? t_side : 0;
        if (d) g_idle_step(d);
    }
    return 0;
}
/* one frame of menu input; returns 1 when the whole menu should close (config persisted). */
static int submenu_input(u32 kd, u32 kh, touchPosition tp, int is3d, const char *moviepath) {
    if (g_submenu == 5) {   /* BATTERY */
        if (batt_input(kd, kh, tp)) { g_submenu = 0; return 1; }
        return 0;
    }
    if (g_submenu == 4) {   /* SOUND screen */
        if (snd_input(kd, kh, tp)) { subcfg_save(moviepath); g_submenu = 0; return 1; }
        return 0;
    }
    if (g_submenu == 3) {   /* VIEW screen: closes straight back to the film */
        if (view_input(kd, kh, tp)) { subcfg_save(moviepath); pq_save(); g_submenu = 0; return 1; }
        return 0;
    }
    if (g_submenu == 2) {   /* SRT file picker (scrolls: SRT_VIS rows of up to SRT_MAX files) */
        if (kd & KEY_B) { g_submenu = 1; return 0; }
        if (g_srt_n > 0) {
            static UiRep ru, rd;   /* hold to repeat through long episode lists */
            g_srt_sel = ui_list_nav(&ru, &rd, kd, kh, g_srt_sel, g_srt_n);
            int vis = g_srt_n < SRT_VIS ? g_srt_n : SRT_VIS;
            if (g_srt_sel < g_srt_off) g_srt_off = g_srt_sel;
            if (g_srt_sel >= g_srt_off + vis) g_srt_off = g_srt_sel - vis + 1;
            /* touch: drag the list to scroll it; a tap (touch and let go without moving) loads a file */
            static int tdown, tx0, ty0, toff0, tmoved;
            int side, hit = -1;
            if (kd & KEY_TOUCH) { tdown = 1; tx0 = tp.px; ty0 = tp.py; toff0 = g_srt_off; tmoved = 0; }
            else if ((kh & KEY_TOUCH) && tdown) {
                int dy = tp.py - ty0; if (dy > 6 || dy < -6) tmoved = 1;
                if (tmoved && g_srt_n > vis) {
                    int top, step, bh; submenu_layout(vis, &top, &step, &bh);
                    int maxs = g_srt_n - vis, ns = toff0 - dy / step;
                    if (ns < 0) ns = 0; if (ns > maxs) ns = maxs;
                    if (ns != g_srt_off) { g_srt_off = ns;   /* keep the selection on screen */
                        if (g_srt_sel < g_srt_off) g_srt_sel = g_srt_off;
                        if (g_srt_sel > g_srt_off + vis - 1) g_srt_sel = g_srt_off + vis - 1; }
                }
            } else if (tdown) { tdown = 0; if (!tmoved) hit = submenu_hit(tx0, ty0, vis, &side); }
            if (hit >= 0) g_srt_sel = g_srt_off + hit;
            if ((kd & KEY_A) || hit >= 0) { if (subs_load(g_srt_paths[g_srt_sel])) g_sub_on = 1; g_submenu = 1; }
        }
        return 0;
    }
    int act[16]; int n = submenu_actions(is3d, act);
    if (g_sub_sel >= n) g_sub_sel = n - 1;
    if (g_sub_sel < 0)  g_sub_sel = 0;
    if (kd & KEY_B) { subcfg_save(moviepath); g_submenu = 0; return 1; }
    {   static UiRep ru, rd;
        g_sub_sel = ui_list_nav(&ru, &rd, kd, kh, g_sub_sel, n); }

    int t_side = 0, t_row = (kd & KEY_TOUCH) ? submenu_hit(tp.px, tp.py, n, &t_side) : -1;
    if (t_row >= 0) g_sub_sel = t_row;
    int a = act[g_sub_sel];
    int val_row = (a == 2 || a == 3 || a == 4 || a == 10 || a == 11);   /* size/delay/depth/position: -/+ */
    int press = (kd & KEY_RIGHT) ? 1 : (kd & KEY_LEFT) ? -1 : 0;   /* single tap: toggles/cycles */
    if (kd & KEY_A) press = 1;
    int held = (kh & KEY_RIGHT) ? 1 : (kh & KEY_LEFT) ? -1 : 0;    /* hold-repeat: delay/depth */
    /* KEEPING the stylus down on a value row repeats it too -- a row you can only step by tapping
     * takes forever to walk from one end of its range to the other. */
    int th_side = 0, th_row = (kh & KEY_TOUCH) ? submenu_hit(tp.px, tp.py, n, &th_side) : -1;
    if (!held && val_row && th_row == g_sub_sel) held = th_side;
    int rep = 0;
    if (!held) g_sub_rep = 0;
    else { rep = (kd & (KEY_LEFT | KEY_RIGHT | KEY_TOUCH)) ? held : 0;
           if (rep) g_sub_rep = 0;                     /* a fresh press restarts the ramp */
           else { g_sub_rep++; if (g_sub_rep > 10 && g_sub_rep % 3 == 0) rep = held; } }
    if (t_row >= 0 && !val_row) press = 1;             /* toggle/cycle/encoding/load: activate */
    switch (a) {
        case 0: if (press) { if (g_nsubs > 0 || g_kit_subs_any) g_sub_on = !g_sub_on; } break;
        case 2: {   /* a step, not a cycle: left/right (or the row's halves) nudge one level */
            int d = rep ? rep : press;
            if (d > 0) { if (g_sub_size < SUB_SIZE_MAX) g_sub_size++; }
            else if (d < 0) { if (g_sub_size > 1) g_sub_size--; }
            break;
        }
        case 3: if (rep) { g_sub_off += (int64_t)rep * 250000;
                           if (g_sub_off < -60000000) g_sub_off = -60000000;
                           if (g_sub_off >  60000000) g_sub_off =  60000000; } break;
        case 4: if (rep) { g_sub_depth += rep; if (g_sub_depth < -16) g_sub_depth = -16; if (g_sub_depth > 16) g_sub_depth = 16; } break;
        case 6: if (press) { g_sub_enc = (g_sub_enc + (press < 0 ? 4 : 1)) % 5;
                             if (g_sub_file[0]) { char w[512]; snprintf(w, sizeof w, "%s", g_sub_file); subs_load(w); } } break;
        case 7: if (press && g_atrk_n > 1) {
                    g_atrk_sel = (g_atrk_sel + g_atrk_n + (press < 0 ? -1 : 1)) % g_atrk_n;
                    atrk_pick();        /* the player loop retunes + re-locks at the current spot */
                } break;
        case 9: if (press) g_sub_font = !g_sub_font; break;
        case 10: if (rep) sub_nudge(0, rep * sub_ramp(g_sub_rep)); break;   /* left/down lower, right/up higher */
        case 11: if (rep) sub_nudge(1, rep * sub_ramp(g_sub_rep)); break;   /* left/right: closer/further from the top edge */
        case 12: if (press) sub_link_toggle(); break;
        case 13: if (press && g_kstrk_n > 1) {
                    g_kstrk_sel = (g_kstrk_sel + g_kstrk_n + (press < 0 ? -1 : 1)) % g_kstrk_n;
                    g_kstrk_apply = 1;  /* the stream loop fetches it (or restarts to burn it) */
                    g_sub_on = 1;       /* picking a track implies wanting it shown */
                } break;
        case 8: if (press && g_tra.sub_n > 0) {
                    /* A on this row means "show the built-in subtitles". Only advance the
                     * language when they are ALREADY what is showing -- otherwise the first
                     * press after loading an external file would skip a language on the way
                     * back in, and with a single track there would be nothing to skip to. */
                    if (!strcmp(g_sub_file, EMB_SRT) && g_tra.sub_n > 1)
                        g_trsub_sel = (g_trsub_sel + g_tra.sub_n + (press < 0 ? -1 : 1)) % g_tra.sub_n;
                    if (trsub_stash(moviepath, g_trsub_sel)) {
                        subs_load(EMB_SRT);
                        g_sub_on = 1;   /* picking a language implies wanting it shown */
                    }
                } break;
        default: if (press) submenu_open_srt(moviepath); break;   /* Load subtitle file... */
    }
    return 0;
}

/* ---- audio worker: runs on core 1, owns ndsp, reads its OWN file handle so it feeds the DSP
 * at real time completely decoupled from the video decode on core 0 (this is what the official
 * player does -- one worker thread -- and why its audio never stutters). ---- */
static volatile int   g_aw_stop, g_aw_paused, g_aw_seek;
static volatile int64_t g_aw_seek_us;
static volatile int64_t g_aud_play_us;   /* content timestamp the DSP is actually playing now */
static volatile int64_t g_aud_start = -1;/* audio timeline anchor (astart) -> video compares RELATIVE time */
static volatile int64_t g_vid_us;        /* content timestamp the video has reached (main thread) */
static volatile u64     g_aud_upd_tick;  /* svcGetSystemTick() when g_aud_play_us last moved */
static void audio_worker(void *arg) {
    const char *path = (const char *)arg;
    FILE *af = media_fopen(path);
    if (!af) return;
    MfxDemux am;
    /* SUPER MOFLEX: stop at the trailer, same as the video side, so it's never read as audio */
    if ((g_tra.present ? mfx_open_window(&am, af, 0, g_tra.payload_off) : mfx_open_auto(&am, af, path)) != 0) { fclose(af); return; }
    am.audio_only = 1;   /* skip video chunks entirely -> minimal core-1 work, less contention */
    int ai = -1;
    for (int i = 0; i < am.nb_streams; i++) if (am.streams[i].media_type == MFX_TYPE_AUDIO && ai < 0) ai = i;
    if (ai < 0) { mfx_close(&am); fclose(af); return; }
    int arate = am.streams[ai].sample_rate, chn = am.streams[ai].channels;
    ndspChnReset(0); ndspChnSetInterp(0, NDSP_INTERP_POLYPHASE); ndspChnSetRate(0, (float)arate);
    ndspChnSetFormat(0, chn == 2 ? NDSP_FORMAT_STEREO_PCM16 : NDSP_FORMAT_MONO_PCM16);
    float mix[12]; memset(mix, 0, sizeof mix); mix[0] = mix[1] = 1.0f; ndspChnSetMix(0, mix);
    ndspWaveBuf wbuf[NWB]; int16_t *abuf[NWB]; memset(wbuf, 0, sizeof wbuf);
    for (int i = 0; i < NWB; i++) { abuf[i] = (int16_t *)linearAlloc(ABUF_SAMPLES * chn * 2); wbuf[i].data_vaddr = abuf[i]; wbuf[i].status = NDSP_WBUF_DONE; }
    int wb_idx = 0, was_paused = 0;
    int64_t astart = -1; long long played = 0; int slot_ns[NWB]; memset(slot_ns, 0, sizeof slot_ns);
    MfxPacket pkt;
    while (!g_aw_stop) {
        if (g_aw_seek) {
            mfx_seek_time(&am, g_aw_seek_us);
            ndspChnWaveBufClear(0);
            for (int i = 0; i < NWB; i++) wbuf[i].status = NDSP_WBUF_DONE;
            wb_idx = 0; g_aw_seek = 0;
            /* leave g_aud_play_us = -1 (offline); the first decoded audio packet below sets astart and
             * brings the clock online at the real landing position -> video holds until audio truly flows. */
            astart = -1; played = 0; memset(slot_ns, 0, sizeof slot_ns); g_aud_play_us = -1; g_aud_start = -1;
        }
        if (g_aw_paused) { if (!was_paused) { ndspChnSetPaused(0, true); was_paused = 1; } svcSleepThread(8000000); continue; }
        if (was_paused) { ndspChnSetPaused(0, false); was_paused = 0; }
        if (mfx_next_packet(&am, &pkt) != 1) { g_aw_paused = 1; continue; }   /* EOF -> idle */
        if (am.streams[pkt.stream_index].media_type != MFX_TYPE_AUDIO) continue;   /* skip video */
        ndspWaveBuf *wb = &wbuf[wb_idx];
        while (wb->status != NDSP_WBUF_FREE && wb->status != NDSP_WBUF_DONE) {
            if (g_aw_stop || g_aw_seek || g_aw_paused) break;
            svcSleepThread(3000000);   /* 3ms: buffers are deep, so poll lazily -> far fewer syscore
                                        * wakeups fighting the memory-bound video decoder on core 0 */
        }
        if (g_aw_stop || g_aw_seek || g_aw_paused) continue;
        int fr = adpcm_moflex_decode(pkt.data, pkt.size, chn, abuf[wb_idx]);
        if (fr > 0 && fr <= ABUF_SAMPLES) {
            if (astart < 0) { astart = am.ts; g_aud_start = am.ts; }   /* anchor the audio timeline */
            played += slot_ns[wb_idx]; slot_ns[wb_idx] = fr;   /* the slot we're reusing has finished */
            g_aud_play_us = astart + (int64_t)(played * 1000000LL / arate);
            g_aud_upd_tick = svcGetSystemTick();
            float v = g_vol;
            if (v != 1.0f) { int16_t *s = abuf[wb_idx]; int ns = fr * chn;
                for (int i = 0; i < ns; i++) { int t = (int)(s[i] * v); s[i] = (int16_t)(t > 32767 ? 32767 : (t < -32768 ? -32768 : t)); } }
            DSP_FlushDataCache(abuf[wb_idx], fr * chn * 2);
            memset(wb, 0, sizeof *wb); wb->data_vaddr = abuf[wb_idx]; wb->nsamples = fr;
            ndspChnWaveBufAdd(0, wb); wb_idx = (wb_idx + 1) % NWB;
            /* audio is the MASTER clock: it always plays at natural 1.0x pitch. The video
             * thread slaves to g_aud_play_us (below). No rate-matching -> no pitch artifacts. */
        }
    }
    ndspChnWaveBufClear(0); ndspChnReset(0);
    for (int i = 0; i < NWB; i++) if (abuf[i]) linearFree(abuf[i]);
    mfx_close(&am); fclose(af);
}

static MoflexResult moflex_play_gpu(const char *path) {
    vol_load();
    FILE *f = media_fopen(path);
    if (!f) return MOFLEX_ERROR;
    MfxDemux m;
    if (mfx_open_auto(&m, f, path) != 0) { fclose(f); return MOFLEX_ERROR; }
    int vi = -1, ai = -1;
    memset(g_atrk_name, 0, sizeof g_atrk_name); g_kstrk_n = 0;
    g_atrk_n = 0; g_atrk_sel = 0;   /* re-filled per file; subcfg_load below restores a saved choice */
    for (int i = 0; i < m.nb_streams; i++) {
        if (m.streams[i].media_type == MFX_TYPE_VIDEO && vi < 0) vi = i;
        if (m.streams[i].media_type == MFX_TYPE_AUDIO) {
            if (ai < 0) ai = i;
            if (g_atrk_n < 4) g_atrk_streams[g_atrk_n++] = i;
        }
    }
    if (vi < 0) { mfx_close(&m); fclose(f); return MOFLEX_ERROR; }
    int W = m.streams[vi].width, H = m.streams[vi].height;
    int arate = ai >= 0 ? m.streams[ai].sample_rate : 44100, chn = ai >= 0 ? m.streams[ai].channels : 2;
    int have_audio = (ai >= 0);
    int is3d = mfx_detect_stereo(&m);   /* 3D interleaved vs flat 2D (2D = half the frames -> Old 3DS keeps up) */
    /* per-frame display cadence from the stream timebase -- the container block timestamps are coarse
     * (carried-forward, many frames share one), so pacing per-frame off them makes the video hang then
     * burst. Packets are mono eyes, so a stereo PAIR spans 2 frames. Clamp sane; default 25 pairs/s. */
    int64_t pair_dur = 40000;
    if (m.streams[vi].tb_den > 0) {
        /* the stream timebase IS the per-displayed-frame period (e.g. 1001/24000 = 23.976fps).
         * Do NOT double it -- the earlier x2 made the video play at half speed. */
        int64_t pd = (int64_t)m.streams[vi].tb_num * 1000000 / m.streams[vi].tb_den;
        if (pd >= 16000 && pd <= 100000) pair_dur = pd;
    }
    if (is3d && m.tb_is_eye) pair_dur *= 2;   /* Nintendo declares the EYE rate: a pair lasts 2x */

    AVCodecContext ctx; memset(&ctx, 0, sizeof ctx);
    ctx.width = W; ctx.height = H; ctx.priv_data = calloc(1, mobi_ctx_size());
    if (!ctx.priv_data || mobi_init(&ctx) != 0) { free(ctx.priv_data); mfx_close(&m); fclose(f); return MOFLEX_ERROR; }
    mobi_opt = 14;
    AVFrame *fL = av_frame_alloc(), *fR = av_frame_alloc();

    const char *bn = strrchr(path, '/'); bn = bn ? bn + 1 : path;
    char title[200];
    const char *cia_title = cia_selection_title(path);   /* movie title if playing inside a CIA */
    if (cia_title) snprintf(title, sizeof title, "%s", cia_title);
    else {
        snprintf(title, sizeof title, "%s", bn);
        size_t L = strlen(title);
        if (L > 7 && !strcasecmp(title + L - 7, ".moflex")) title[L - 7] = 0;
        else if (L > 4 && !strcasecmp(title + L - 4, ".zip")) title[L - 4] = 0;
        else if (L > 4 && !strcasecmp(title + L - 4, ".cia")) title[L - 4] = 0;
    }

    /* citro2d presents in 24-bit; the app had the screens in RGB565 (software UI) -> switch to the
     * gfxInitDefault default so the display reads citro2d's output correctly (restored on exit). */
    gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);
    gfxSetScreenFormat(GFX_BOTTOM, GSP_BGR8_OES);
    gfxSet3D(is3d);
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE); C2D_Init(SUB_C2D_OBJECTS); C2D_Prepare();
    C3D_RenderTarget *topL = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    C3D_RenderTarget *topR = C2D_CreateScreenTarget(GFX_TOP, GFX_RIGHT);
    C3D_RenderTarget *bot  = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    #define NTB 12           /* decode-ahead ring: decode banks ready pairs here during calm scenes
                              * (1.55x real time) so busy scenes (0.87x) coast on them -> no drift.
                              * ~0.5s of video; each pair is one step late so R-eye Y2R overlaps next L. */
    C3D_Tex texL[NTB], texR[NTB];
    Tex3DS_SubTexture sub = { (u16)W, (u16)H, 0.0f, 1.0f, (float)W / GT_W, 1.0f - (float)H / GT_H };
    C2D_Image imgL[NTB], imgR[NTB];
    for (int i = 0; i < NTB; i++) {
        C3D_TexInit(&texL[i], GT_W, GT_H, GPU_RGB565); C3D_TexSetFilter(&texL[i], GPU_LINEAR, GPU_LINEAR);
        C3D_TexInit(&texR[i], GT_W, GT_H, GPU_RGB565); C3D_TexSetFilter(&texR[i], GPU_LINEAR, GPU_LINEAR);
        imgL[i] = (C2D_Image){ &texL[i], &sub }; imgR[i] = (C2D_Image){ &texR[i], &sub };
    }
    g_y2r_init(W, H, 2);   /* this path uses RGB565 textures above */
    C2D_TextBuf sbuf = C2D_TextBufNew(128), tmbuf = C2D_TextBufNew(48);
    C2D_Text ttitle, thint, ttime;
    C2D_TextParse(&ttitle, sbuf, title); C2D_TextOptimize(&ttitle);
    C2D_TextParse(&thint, sbuf, "A pause <>seek ^v vol  L/R=A/V sync  B back"); C2D_TextOptimize(&thint);
    char last_ts[64] = "";
    C2D_TextParse(&ttime, tmbuf, " "); C2D_TextOptimize(&ttime);
    u32 black = C2D_Color32(0, 0, 0, 255);

    MoflexResult result = MOFLEX_QUIT_BACK;
    int vidx = 0, left_ok = 0, left_vidx = -2, playing = 1, dirty = 1;
    /* decode-ahead ring: wr = pairs decoded-in (monotonic), rd = pairs presented; slot = idx % NTB.
     * last_rp = slot whose R-eye Y2R is still in flight (waited before the next L start). */
    int wr = 0, rd = 0, last_rp = -1, shown_landing = 0, last_shown = -1;
    int64_t ring_ts[NTB], ring_bts[NTB]; int ring_ready[NTB] = { 0 };   /* synthetic + raw block ts */
    int64_t cur_show_ts = 0, cur_show_bts = 0, next_vts = 0, v_anchor = 0; int have_anchor = 0;
    int64_t cal_aud0 = -1; int cal_frames = 0;                    /* calibrate pair_dur from the AUDIO clock */
    int g_vlead_ms = 20, qmin = 99;                               /* DIAG: live A/V trim (L/R) + min ring depth */
    int64_t ce_prev = 0; u64 ce_wall = 0; int ce_have = 0;        /* outer rate lock: drive drift->0 via pair_dur */
    u64 t0_wall = 0; int64_t t0_us_base = 0;   /* real-time clock to keep video locked to audio */
    /* capacity HUD: time spent purely in mobi_decode vs content-time produced -> decode capacity
     * (mono fps the CPU can sustain) vs demand (mono fps the content needs). cap>=need => banking wins. */
    u64 dec_ticks = 0; int dec_frames = 0; int64_t win_us0 = -1; u64 win_w0 = 0; int hud_cap = 0, hud_need = 0;
    int64_t cur_us = 0, dur_us = m.duration_us, seek_to_us = 0; int want_seek = 0, shold = 0;
    int64_t rpos = resume_load(path), last_save = 0;
    if (rpos > 3000000 && (dur_us <= 0 || rpos < dur_us - 10000000)) { seek_to_us = rpos; want_seek = 1; last_save = rpos; }
    MfxPacket pkt;

    /* audio on a WORKER thread (core 1) with its OWN file handle -> fed in real time, decoupled
     * from the video decode on core 0. This is the stutter fix (what the official player does). */
    Thread awt = NULL;
    if (have_audio) {
        g_aw_stop = 0; g_aw_paused = 0;
        g_aud_play_us = -1;                                 /* "audio not started yet" -> video won't race */
        g_aw_seek = want_seek; g_aw_seek_us = seek_to_us;   /* worker seeks to the resume pos too */
        APT_SetAppCpuTimeLimit(30);                          /* light audio worker on the syscore */
        s32 aprio = 0x30; svcGetThreadPriority(&aprio, CUR_THREAD_HANDLE);
        awt = threadCreate(audio_worker, (void *)path, 16 * 1024, aprio - 1, 1, false);
        if (!awt) have_audio = 0;
    }

    while (aptMainLoop()) {
        hidScanInput();
        u32 kd = hidKeysDown(), kh = hidKeysHeld();
        touchPosition tp; hidTouchRead(&tp);
        if (kd & KEY_B) { result = MOFLEX_QUIT_BACK; break; }
        if (kd & KEY_A) { playing = !playing; if (have_audio) g_aw_paused = !playing; t0_wall = 0; dirty = 1; }
        if (kd & KEY_UP)   { if (g_vol < 4.0f) g_vol += 0.25f; vol_save(); dirty = 1; }
        if (kd & KEY_DOWN) { if (g_vol > 0.25f) g_vol -= 0.25f; vol_save(); dirty = 1; }
        /* DIAG: L/R shoulders trim A/V sync live. R = video shown earlier (fixes audio-early),
         * L = video later. Find where lips match, then read 'o' off the HUD. */
        if (kd & KEY_R) { if (g_vlead_ms <  400) g_vlead_ms += 15; dirty = 1; }
        if (kd & KEY_L) { if (g_vlead_ms > -400) g_vlead_ms -= 15; dirty = 1; }
        /* DIAG: X/Y fine-tune the frame rate (pair_dur). If video drifts BEHIND audio, frames are too
         * slow -> Y shrinks pair_dur; if it races AHEAD, X grows it. Dial until it holds sync, read 'pd'. */
        if (kd & KEY_Y) { if (pair_dur > 16000) pair_dur -= 250; dirty = 1; }
        if (kd & KEY_X) { if (pair_dur < 100000) pair_dur += 250; dirty = 1; }
        { int sdir = (kh & KEY_RIGHT) ? 1 : ((kh & KEY_LEFT) ? -1 : 0);
          if (!sdir) shold = 0;
          else { int fire = (kd & (KEY_RIGHT | KEY_LEFT)) ? 1 : 0;
                 if (!fire) { shold++; if (shold > 14 && (shold % 6 == 0)) fire = 1; }
                 if (fire) { seek_to_us = cur_us + (int64_t)sdir * SEEK_TAP_US; want_seek = 1; } } }
        if ((kd | kh) & KEY_TOUCH) {
            int px = tp.px, py = tp.py;
            if (py >= BAR_Y - 8 && py <= BAR_Y + BAR_H + 8 && px >= BAR_X && px <= BAR_X + BAR_W) {
                if (kd & KEY_TOUCH) { seek_to_us = (int64_t)((double)(px - BAR_X) / BAR_W * dur_us); want_seek = 1; }
            } else if (px >= VOL_X - 6 && px <= VOL_X + 18 && py >= VOL_Y && py <= VOL_Y + VOL_H) {
                float nv = (float)(VOL_Y + VOL_H - py) / VOL_H * 4.0f; if (nv < 0.25f) nv = 0.25f; if (nv > 4.0f) nv = 4.0f;
                g_vol = nv; vol_save(); dirty = 1;
            } else if (kd & KEY_TOUCH) {
                if (py >= PLAY_CY - 20 && py <= PLAY_CY + 20) {
                    if (px >= PLAY_CX - 20 && px <= PLAY_CX + 20) { playing = !playing; if (have_audio) g_aw_paused = !playing; t0_wall = 0; dirty = 1; }
                    else if (px >= RW_CX - 18 && px <= RW_CX + 18) { seek_to_us = cur_us - SEEK_TAP_US; want_seek = 1; }
                    else if (px >= FF_CX - 18 && px <= FF_CX + 18) { seek_to_us = cur_us + SEEK_TAP_US; want_seek = 1; }
                } else if (py >= BTN_Y && py < BTN_Y + BTN_H) {   /* BACK / OPEN / EXIT */
                    if      (px >= BKB_X && px < BKB_X + BKB_W) { result = MOFLEX_QUIT_OPEN; break; }   /* OPEN VIDEO */
                    else if (px >= OPB_X && px < OPB_X + OPB_W) { result = MOFLEX_QUIT_MANAGE; break; }   /* MANAGE VIDEOS */
                    else if (px >= EXB_X && px < EXB_X + EXB_W) { result = MOFLEX_QUIT_ADD; break; }   /* ADD VIDEO */
                }
            }
        }
        if (want_seek) {
            do_seek(&m, &ctx, seek_to_us);
            vidx = 0; left_ok = 0; playing = 1;
            wr = 0; rd = 0; last_rp = -1; shown_landing = 0; last_shown = -1;   /* drop the whole ring */
            for (int i = 0; i < NTB; i++) ring_ready[i] = 0;
            have_anchor = 0; cal_aud0 = -1; cal_frames = 0; qmin = 99; ce_have = 0;   /* re-anchor; reset diag */
            if (have_audio) { g_aud_play_us = -1;   /* audio clock offline until worker re-locks at new pos */
                              g_aw_seek_us = seek_to_us; g_aw_seek = 1; g_aw_paused = 0; }
            t0_wall = 0; g_vid_us = seek_to_us;   /* reset the pace clock so it re-locks at the new position */
            want_seek = 0; dirty = 1;
        }

        /* ---- DECODE: fill the ring full-tilt whenever there's space. In calm scenes the decoder runs
         * 1.55x real time, so this BANKS ready pairs; in busy scenes (0.87x) the display coasts on them.
         * This is what turns the raw surplus into smooth, drift-free playback. ---- */
        int decoded = 0;
        if (playing && (wr - rd) < NTB - 2) {
            decoded = 1;
            if (mfx_next_packet(&m, &pkt) != 1) { playing = 0; if (have_audio) g_aw_paused = 1; dirty = 1; }
            else {
                cur_us = m.ts; if (cur_us < 0) cur_us = 0; if (dur_us > 0 && cur_us > dur_us) cur_us = dur_us;
                if (cur_us - last_save > 15000000 || cur_us < last_save) { resume_save_us(path, cur_us); last_save = cur_us; }
                int mt = m.streams[pkt.stream_index].media_type;
                if (mt == MFX_TYPE_VIDEO && !is3d) {            /* 2D: one full frame per ring slot */
                    int got = 0, fill = wr % NTB;
                    AVPacket ap; ap.data = pkt.data; ap.size = pkt.size;
                    u64 _dt = svcGetSystemTick();
                    int ok = (mobi_decode(&ctx, fL, &got, &ap) >= 0 && got);
                    dec_ticks += svcGetSystemTick() - _dt; dec_frames++;
                    if (ok) {
                        if (last_rp >= 0) { g_y2r_wait(&texL[last_rp]); ring_ready[last_rp] = 1; last_rp = -1; }
                        g_y2r_start(fL, &texL[fill], W, H);
                        if (!have_anchor) { next_vts = cur_us; v_anchor = cur_us; have_anchor = 1; }
                        ring_ts[fill] = next_vts; ring_bts[fill] = cur_us; next_vts += pair_dur;
                        ring_ready[fill] = 0; last_rp = fill; wr++;
                    }
                    vidx++;
                } else if (mt == MFX_TYPE_VIDEO) {              /* 3D: pair L+R into one ring slot */
                    int eye = vidx & 1; AVFrame *dst = eye ? fR : fL; int got = 0, fill = wr % NTB;
                    AVPacket ap; ap.data = pkt.data; ap.size = pkt.size;
                    u64 _dt = svcGetSystemTick();
                    int ok = (mobi_decode(&ctx, dst, &got, &ap) >= 0 && got);
                    dec_ticks += svcGetSystemTick() - _dt; dec_frames++;
                    if (eye == 0) {
                        if (ok) {
                            left_ok = 1; left_vidx = vidx;
                            /* the previous pair's R-eye conversion overlapped THIS L decode -> its wait is
                             * free now; do it BEFORE starting this L (one Y2R engine/event) and mark it ready. */
                            if (last_rp >= 0) { g_y2r_wait(&texR[last_rp]); ring_ready[last_rp] = 1; last_rp = -1; }
                            g_y2r_start(fL, &texL[fill], W, H);
                        } else left_ok = 0;
                    } else {
                        if (ok && left_ok && vidx == left_vidx + 1) {
                            g_y2r_wait(&texL[fill]); g_y2r_start(fR, &texR[fill], W, H);
                            /* even, smooth per-frame timestamp from the synthetic clock, re-anchored to the
                             * coarse block ts so it can't drift off the true content time. */
                            /* Pure synthetic frame clock: anchor + k*pair_dur. Do NOT steer it toward the
                             * block ts here -- that ts is throttled to our present rate, so steering to it
                             * fights the outer rate lock. pair_dur is corrected ONLY by the rate lock (which
                             * uses the audio-drift signal). ring_bts keeps the raw block ts for that signal. */
                            if (!have_anchor) { next_vts = cur_us; v_anchor = cur_us; have_anchor = 1; }
                            ring_ts[fill] = next_vts; ring_bts[fill] = cur_us;
                            next_vts += pair_dur;
                            ring_ready[fill] = 0; last_rp = fill; wr++;
                        }
                        left_ok = 0;
                    }
                    vidx++;
                    /* NOTE: measuring the frame rate at runtime is a trap -- when the ring fills, decode
                     * is throttled to the present rate, so any measurement just re-measures whatever
                     * (possibly wrong) rate we're already using and reinforces it. The container's declared
                     * timebase (pair_dur, set once from tb) is the ground truth; X/Y fine-tunes it. */
                    (void)cal_aud0; (void)cal_frames;
                }
            }
        }

        /* ---- clock = elapsed audio time since AUDIO started; video uses elapsed time since VIDEO started.
         * Comparing RELATIVE times cancels any offset between the two demuxes' timelines (they disagreed by
         * seconds, which froze the video at startup). No audio -> real-time wall clock. ---- */
        int64_t arel;   /* audio content elapsed (us), or -1 if audio not flowing yet */
        if (have_audio) {
            arel = (g_aud_play_us >= 0 && g_aud_start >= 0) ? (g_aud_play_us - g_aud_start) : -1;
        } else {
            if (!t0_wall && (wr - rd) > 0 && ring_ready[rd % NTB]) { t0_wall = osGetTime(); }
            arel = t0_wall ? (int64_t)(osGetTime() - t0_wall) * 1000 : -1;
        }

        /* ---- PRESENT: show each ready frame when the audio's elapsed time reaches that frame's elapsed
         * time (+ a small constant lead). Pinned to audio -> cannot drift; no frame-rate estimation. ---- */
        int show_slot = -1;
        if (playing && (wr - rd) > 0 && ring_ready[rd % NTB]) {
            int slot = rd % NTB;
            int64_t vrel = ring_bts[slot] - v_anchor;   /* this frame's elapsed video time */
            if (arel < 0) { if (!shown_landing) show_slot = slot; }   /* audio not started: show landing frame */
            else if (arel + (int64_t)g_vlead_ms * 1000 >= vrel) show_slot = slot;
            if (show_slot >= 0) { rd++; shown_landing = 1; last_shown = show_slot; cur_show_bts = ring_bts[slot];
                                  g_vid_us = cur_show_bts; dirty = 1; if ((wr - rd) < qmin) qmin = wr - rd; }
        }
        /* if we neither decoded nor have a frame to show, don't spin the CPU */
        if (!decoded && show_slot < 0 && !dirty) gspWaitForVBlank();

        if (dirty && last_shown >= 0) {
            int64_t ptime = cur_show_bts;
            char tc[16], ts[64];
            fmt_time(ptime, tc, sizeof tc);
            /* DIAG HUD: e = video-audio error ms (pinned per-frame, so it should stay ~CONSTANT now, not
             * grow); q = ring depth now/worst; sp = ring content span ms (coarse-ts check); o = lead (L/R). */
            int aerr = (have_audio && g_aud_play_us >= 0 && g_aud_start >= 0)
                       ? (int)(((cur_show_bts - v_anchor) - (g_aud_play_us - g_aud_start)) / 1000) : 0;
            int span = (wr > rd) ? (int)((ring_bts[(wr - 1) % NTB] - ring_bts[rd % NTB]) / 1000) : 0;
            snprintf(ts, sizeof ts, "%s e%d q%d/%d sp%d o%d",
                     tc, aerr, wr - rd, qmin == 99 ? 0 : qmin, span, g_vlead_ms);
            if (strcmp(ts, last_ts)) { strncpy(last_ts, ts, sizeof last_ts - 1);
                C2D_TextBufClear(tmbuf); C2D_TextParse(&ttime, tmbuf, ts); C2D_TextOptimize(&ttime); }
            C3D_FrameBegin(0);
            C2D_TargetClear(topL, black); C2D_SceneBegin(topL); C2D_DrawImageAt(imgL[last_shown], 0, 0, 0, NULL, 1, 1);
            C2D_TargetClear(topR, black); C2D_SceneBegin(topR); C2D_DrawImageAt(is3d ? imgR[last_shown] : imgL[last_shown], 0, 0, 0, NULL, 1, 1);
            g_panel(bot, &ttitle, &ttime, &thint, ptime, dur_us, playing, g_vol);
            C3D_FrameEnd(0);
            dirty = 0;
        }
    }
    if (!aptMainLoop() && result == MOFLEX_QUIT_BACK) result = MOFLEX_QUIT_EXIT;
gdone:
    if (dur_us > 0 && cur_us >= dur_us - 10000000) { resume_clear(path); moflex_watched_set(path, 1); }
    else if (cur_us > 3000000) resume_save_us(path, cur_us);
    /* These paths have no "finished" branch -- they fall out of the loop at end of stream and
     * return QUIT_BACK, so end-of-file looks exactly like B. Position tells them apart: within
     * two seconds of the end, and with no button having set another result, this was the end of
     * the movie. Two seconds rather than ten so quitting near the end is still quitting. */
    if (result == MOFLEX_QUIT_BACK && dur_us > 0 && cur_us >= dur_us - 2000000 &&
        autonext_wanted(path)) result = MOFLEX_EOF;
    if (awt) { g_aw_stop = 1; threadJoin(awt, 2000000000LL); threadFree(awt); }   /* stop audio worker */
    C2D_TextBufDelete(sbuf); C2D_TextBufDelete(tmbuf);
    for (int i = 0; i < NTB; i++) { C3D_TexDelete(&texL[i]); C3D_TexDelete(&texR[i]); }
    gspWaitForVBlank(); gspWaitForVBlank();
    gpu_park_program(); C2D_Fini(); C3D_Fini(); g_y2r_exit();
    /* restore the software-UI framebuffer format for the home/browser screens */
    gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);      /* 24-bit: RGB565 gave blue only 5 bits -> banding */
    gfxSetScreenFormat(GFX_BOTTOM, GSP_RGB565_OES);   /* UI panel stays 16-bit */
    gfxSet3D(false);
    av_frame_free(&fL); av_frame_free(&fR);
    mobi_close(&ctx); free(ctx.priv_data); mfx_close(&m); fclose(f);
    return result;
}

/* ================= DECODE-AHEAD RING PLAYER (3D) ==========================================
 * Banks decoded pairs during calm scenes (decoder runs ~1.55x real time there) and coasts on
 * them through busy bursts, presented on an AUDIO-MASTER clock. This is the avtest engine, wired
 * to the player's citro2d UI / seek / resume / subtitles.
 *
 *  - SINGLE demuxer: the interleaved audio packets are fed inline to ndsp (no second file handle,
 *    so the two never thrash the SD seeking against each other).
 *  - NOSKIP catch-up: the decoder NEVER skips, so no reference is ever corrupted (always a clean
 *    picture). When decode falls behind in heavy action, the present loop simply discards the
 *    stale banked pairs -- they were still decoded, so the reference chain stays perfect -- and
 *    re-locks to audio. Cost is a little lip-sync slip during sustained action, recovered in calm.
 *  - ATOMIC pair: both eyes are drawn inside ONE C3D_FrameEnd, joined by explicit ring slot, so a
 *    left/right pair can never split, tear across a flip, or show reversed.
 *
 * NOT YET ROUTED. Textures are RGB565 here (reusing g_y2r_*). Before this replaces the classic 3D
 * path, the Y2R + textures must move to 24-bit (OUTPUT_RGB_24 + GPU_RGB8) or 3D gradients would
 * band again (the classic path blits 24-bit to the software framebuffer). See task list. */

/* internal sentinel: the ring couldn't allocate on this console -> caller runs the classic path */
#define MOFLEX_FALLBACK ((MoflexResult)100)
#define MOFLEX_REPLAY   ((MoflexResult)101)   /* HQ toggled mid-playback -> dispatcher re-opens (new color depth) */

/* --- single-demux audio bank for the ring player (r3_ = ring-3d, kept separate from the classic
 *     inline wbuf[] and the gpu-path audio_worker so nothing clashes). Sized SMALL: on the Old 3DS
 *     the linear heap is tight, and an oversized reserve here starves the video ring to zero (which
 *     then faults on `wr % NB`). 24 x 2048 stereo = 192KB is ~1.1s of read-ahead, plenty. --- */
#define R3_AWB  48            /* wavebufs: deep audio read-ahead so audio rides through decode dips */
#define R3_ABUF 4096          /* max samples/ch per audio packet: Nintendo's ~2k; Big Top's live
                                 * encoder bundles a picture's worth (44100/20 = 2205 at 20 a second) --
                                 * at 2048 those were DROPPED, live 3D's sound ran at ~0.46x and the
                                 * picture, timed by it, at ~7 a second */
static ndspWaveBuf r3_wb[R3_AWB]; static int16_t *r3_ab[R3_AWB];
static int16_t *r3_raw;            /* R3_AWB x R3_ABUF x channels unscaled samples, or NULL */
/* AUDIO TRIM after a seek: the reader rewinds to the landing block, whose audio starts before the
 * picture's first frame (up to ~1 s). That gap was past the A/V skew bound, so the offset was taken
 * as 0 and the sound ran that far ahead. Instead the samples before the picture are cut, exactly:
 * the reader gives each in-band packet's content start (block ts + the packets before it in the
 * block), and the first packets are trimmed to r3_trim_from. The audio origin is then exact. */
static int64_t r3_trim_from = -1;  /* drop audio before this content time (us); -1 = none */
static int64_t r3_pkt_start = -1;  /* content start of the packet being fed (us), -1 = unknown */
static int     r3_last_fr = 0;     /* frames the last fed packet decoded to (before any trim) */
static float r3_bal[R3_AWB];       /* the levelling factor each buffer was baked with */
static float r3_bvol[R3_AWB];      /* the volume each buffer was baked with (a change re-bakes it) */
static int r3_awi, r3_nawb, r3_arate, r3_achn, r3_aok, r3_acnt[R3_AWB];
static long long r3_aplayed; static int64_t r3_apos;   /* elapsed audible us, -1 = not started */
static volatile u32 g_r3_last_present;   /* osGetTime() of the last shown frame -- elision starving-guard */
/* A/V seek anchor: audio restarts at the first audio packet after the landing (content r3_audio_t0),
 * which can differ from the video landing by up to one packet. We capture BOTH once, right after the
 * audio re-locks, into a CONSTANT r3_av_skew (bounded), and add it to apos in the present compare.
 * Captured once (never re-derived from the drifting bts-rts) so it can't grow -> no runaway. */
static int64_t r3_audio_t0 = -1;   /* content ts of the first audio sample after (re)start */
static int64_t r3_av_skew = 0;     /* constant apos offset = audio_origin - video_origin */
/* VIDEO ORIGIN: the content time of the pair with rts 0 (the landing, or the film's first pair),
 * set where that pair is placed; -1 = not known yet (the worker sets it from pair 0's timestamp).
 * It was derived as bts - rts of whichever pair was up when the sound started -- but bts is the
 * BLOCK's timestamp, carried over every pair in a block, so that was late by the pair's place in
 * its block: one pair (~42 ms) at the very start, up to a second after some landings, and the
 * picture ran that far ahead of the sound until the next seek (lab sync probe: -30 ms from 0:00). */
static int64_t r3_vorigin = -1;
static int     r3_av_ready = 0;    /* r3_av_skew has been captured for this segment */
static u64 r3_last;   /* last poll tick, for the phase-locked clock */
/* DISPLAY LOCK: the audio's playback speed (1.0 = as recorded). The present loop trims it a hair
 * (23.976 fps on the 59.83 Hz LCD: 0.18% slower) so frames land on an exact 3,2,3,2 refresh pattern,
 * and nudges it to hold A/V sync; the smoothed clock below advances at this speed. */
static float r3_aspeed = 1.0f;
/* a live picture (Big Top mirroring) that fell behind the computer -- the sound queue grew -- plays a
 * little fast until it is back (see the ring loop); 1 otherwise */
static float g_live_k = 1.0f;
static void r3_set_aspeed(float sp) { r3_aspeed = sp; ndspChnSetRate(0, (float)r3_arate * sp * g_live_k); }
/* READER ON CORE 1: file reading + audio feeding run on their own thread, so the decode core never
 * waits on the SD card / network. These locks guard what both sides touch. */
static LightLock g_vqlk;     /* compressed-video backlog + keyframe list */
static LightLock g_alk;      /* audio wavebuf bookkeeping (feed on the reader, poll on the UI thread) */
static LightLock g_rdlk;     /* held by the reader for each read; WORKER_LOCK takes it to pause reading for a seek */
/* Set while the UI thread waits in WORKER_LOCK. The reader re-took g_rdlk the instant it let go, so
 * after a seek -- while it refilled ~3 s of audio and the video backlog -- a second seek could not get
 * the lock until the refill was done: scrubbing again (or rewinding) looked stuck until playback
 * reached the first target. With this set, both threads step aside instead of re-locking. */
static volatile int g_wl_req = 0;
static int g_locks_init;
static void r3_locks_init(void) { if (!g_locks_init) { LightLock_Init(&g_vqlk); LightLock_Init(&g_alk); LightLock_Init(&g_rdlk); g_locks_init = 1; } }
__attribute__((constructor)) static void r3_locks_ctor(void) { r3_locks_init(); }   /* every engine uses the queue */
static void r3_audio_close(void);   /* used by the setup failure path below */
static void r3_audio_setup(int arate, int chn) {
    r3_arate = arate; r3_achn = chn; r3_awi = 0; r3_aplayed = 0; r3_apos = -1; r3_last = 0;
    r3_audio_t0 = -1; r3_av_skew = 0; r3_av_ready = 0; r3_aspeed = 1.0f;
#ifdef LAB_AUTOPLAY
    sp_fed = 0; sp_nc = 0; sp_quiet = 1;
#endif
    ndspChnReset(0); ndspChnSetInterp(0, NDSP_INTERP_POLYPHASE); ndspChnSetRate(0, (float)arate);
    ndspChnSetFormat(0, chn == 2 ? NDSP_FORMAT_STEREO_PCM16 : NDSP_FORMAT_MONO_PCM16);
    float mix[12]; memset(mix, 0, sizeof mix); mix[0] = mix[1] = 1.0f; ndspChnSetMix(0, mix);
    memset(r3_wb, 0, sizeof r3_wb); memset(r3_acnt, 0, sizeof r3_acnt);
    for (r3_nawb = 0; r3_nawb < R3_AWB; r3_nawb++) {
        r3_ab[r3_nawb] = (int16_t *)linearAlloc(R3_ABUF * chn * 2);
        if (!r3_ab[r3_nawb]) break;
        r3_wb[r3_nawb].status = NDSP_WBUF_DONE;
    }
    if (r3_nawb < 8) { r3_audio_close(); return; }   /* leaking these bricked later C2D_Init -> dark screens */
    free(r3_raw); r3_raw = (int16_t *)malloc((size_t)R3_AWB * R3_ABUF * chn * 2);   /* NULL: volume just lags */
    for (int i = 0; i < R3_AWB; i++) r3_bal[i] = 1.0f;
    ndspChnSetPaused(0, true);   /* paused: bank audio during pre-roll, unpause aligned to content-0 */
    r3_aok = 1;
}
/* advance the audio clock from ACTUAL DSP playback. Counting only FINISHED wavebufs makes the clock
 * jump ~one audio packet (~23-46ms) at a time -- comparable to a frame period, so the video-present
 * decision fires in coarse chunks and frames show for uneven refresh counts (judder). Add the DSP's
 * live sample position WITHIN the playing wavebuf so the clock advances smoothly (per-sample), which
 * paces the video evenly. Kept monotonic so the wavebuf boundary never nudges it backward. */
static void r3_audio_poll(void) {
    if (!r3_aok) return;
    int adv = 0;
    LightLock_Lock(&g_alk);
    for (int i = 0; i < r3_nawb; i++)
        if (r3_wb[i].status == NDSP_WBUF_DONE && !r3_acnt[i] && r3_wb[i].nsamples > 0) { r3_aplayed += r3_wb[i].nsamples; r3_acnt[i] = 1; adv = 1; }
    LightLock_Unlock(&g_alk);
    (void)adv;
    if (r3_apos < 0) return;
    /* PHASE-LOCKED clock: advance purely on smooth real time (monotonic tick) EVERY poll -- never steps
     * or jumps -> even video cadence. Then GENTLY pull toward the true audio position (a small fraction
     * per poll) to stay in A/V sync, instead of snapping. `audio` (last completed wavebuf) is a lower
     * bound on the true position; keep apos in [audio, audio+~100ms] with soft corrections. */
    u64 now = svcGetSystemTick();
    if (r3_last == 0) r3_last = now;
    int64_t dt = (int64_t)((now - r3_last) * 1000000LL / SYSCLOCK_ARM11);
    r3_last = now;
    r3_apos += (int64_t)(dt * r3_aspeed * g_live_k);                           /* smooth free-run, at the audio's speed */
    int64_t audio = (int64_t)(r3_aplayed * 1000000LL / r3_arate);
    if (r3_apos < audio)                 r3_apos += (audio - r3_apos) / 8;               /* fell behind -> ease up */
    else if (r3_apos > audio + 100000)   r3_apos -= (r3_apos - audio - 100000) / 8;      /* too far ahead -> ease back */
}
/* buffer one audio packet. 1 = consumed, 0 = no free wavebuf (hold the packet and retry). */
/* ---- automatic loudness levelling ----
 * Films are mastered for a cinema, not a handheld. Measured across this library they sit near
 * -27 LUFS -- roughly 10 dB under what a small speaker needs -- which is why even 400% volume is
 * not enough on a quiet film. A fixed boost cannot fix that: some films are already loud and
 * would only clip. So follow the signal instead. Raise quiet material toward a target, leave
 * loud material alone, and LIMIT what is left rather than clamping it, so peaks bend instead of
 * turning into square waves.
 * Cheap by construction: the level is tracked once per PACKET (~23 ms), and only the gain
 * multiply and a rarely-taken soft-limit branch run per sample -- the same loop that already
 * applies g_vol. */
/* Two strengths, because levelling trades loudness against dynamics and the right point differs
 * per film and per room. Measured on Avatar S01E01 (-26.6 LUFS, 13.7 LU as authored):
 *   LOW   -> -19.5 LUFS, 5.2 LU   (+3.4 dB) -- audible on the 3DS, keeps some light and shade
 *   HIGH  -> -15.5 LUFS, 3.9 LU   (+7.4 dB) -- loudest, noticeably flatter
 * Neither clips: peaks are bent by al_soft() rather than squared off. */
static const float AL_TARGET_[3]  = { 0.0f, 2200.0f, 3400.0f };
static const float AL_MAXGAIN_[3] = { 1.0f,    3.0f,    8.0f };
#define AL_TARGET   AL_TARGET_[g_autolvl]
#define AL_MAXGAIN  AL_MAXGAIN_[g_autolvl]
#define AL_GATE     120.0f             /* below this the packet is silence -- hold, do not chase */
#define AL_KNEE     26000              /* soft-limit above here */
static float al_env = 0.0f, al_gain = 1.0f;
static void al_reset(void) { al_env = 0.0f; al_gain = 1.0f; }
static inline int al_soft(int v) {
    int a = v < 0 ? -v : v;
    if (a <= AL_KNEE) return v;
    /* hyperbolic knee: approaches 32767 without ever crossing it, one divide per loud sample */
    int d = a - AL_KNEE, span = 32767 - AL_KNEE;
    int y = AL_KNEE + (int)((float)span * d / (float)(d + span));
    return v < 0 ? -y : y;
}
/* VOLUME, applied the moment it changes. The gain is baked into the samples (so loud boosts bend
 * softly through al_soft instead of clipping), but ~3 s of audio sits queued ahead -- a change used
 * to be heard only once that had played. Each queued buffer keeps its unscaled samples (heap) and
 * its levelling factor, and a volume change re-bakes every buffer still waiting to play. */
static void r3_bake(int16_t *dst, const int16_t *src, int ns, float g) {
    if (g == 1.0f) { if (dst != src) memcpy(dst, src, (size_t)ns * 2); return; }
    /* fixed point (Q10): a float convert + multiply + convert per sample was most of the cost of
     * re-baking after a volume change on an Old 3DS (gains stay far below the 64x int32 limit) */
    int gq = (int)(g * 1024.0f + 0.5f);
    for (int i = 0; i < ns; i++) {
        int t = (src[i] * gq) >> 10;
        t = al_soft(t);                       /* bend the peaks rather than square them */
        dst[i] = (int16_t)(t > 32767 ? 32767 : (t < -32768 ? -32768 : t));
    }
}
/* A volume change re-bakes the queued audio a few buffers per loop, the ones heard next first.
 * Re-baking the whole ~2 s queue at once was 10-20 ms of an Old 3DS's frame on the playback
 * thread, under the audio lock -- every step of a slider drag or a held D-pad dropped a frame and
 * stalled the audio feed. Returns 1 while buffers are still at an old volume. */
static int r3_rebake_step(int max) {
    if (!r3_aok || !r3_raw) return 0;
    int done = 0, left = 0, seen = 0; u64 rt0 = svcGetSystemTick();
    for (int j = 0; j < r3_nawb; j++) {
        int i = (r3_awi + j) % r3_nawb;             /* oldest queued first = the next to be heard */
        if (r3_wb[i].status != NDSP_WBUF_QUEUED || r3_wb[i].nsamples == 0) continue;
        /* only the next ~0.4 s: while a slider moves the volume keeps changing, and re-baking the
         * whole ~2 s queue each time was 12% of an Old 3DS (ring_stats rebake=4491ms in 36 s). The
         * rest is re-baked as it comes within reach, still before it is heard. */
        if (++seen > 8) break;
        if (r3_bvol[i] == g_vol) continue;
        if (done >= max) { left = 1; break; }
        LightLock_Lock(&g_alk);
        if (r3_wb[i].status == NDSP_WBUF_QUEUED) {  /* not started while we looked */
            int ns = (int)r3_wb[i].nsamples * r3_achn;
            r3_bake(r3_ab[i], r3_raw + (size_t)i * R3_ABUF * r3_achn, ns, g_vol * r3_bal[i]);
            DSP_FlushDataCache(r3_ab[i], ns * 2);
        }
        r3_bvol[i] = g_vol;
        LightLock_Unlock(&g_alk);
        done++;
    }
    if (done) g_t_rebake += svcGetSystemTick() - rt0;
    return left;
}
static float al_update(const int16_t *s, int ns) {
    double sq = 0.0;
    for (int i = 0; i < ns; i += 4) sq += (double)s[i] * s[i];   /* every 4th sample is plenty */
    float rms = (float)sqrt(sq / ((ns + 3) / 4));
    al_env = al_env <= 0.0f ? rms : al_env * 0.90f + rms * 0.10f;
    float want = al_gain;
    if (al_env > AL_GATE) {
        want = AL_TARGET / al_env;
        if (want > AL_MAXGAIN) want = AL_MAXGAIN;
        if (want < 1.0f) want = 1.0f;              /* never turn a loud film DOWN */
    }
    /* down fast (a loud scene must not clip while the gain catches up), up slowly (a boost that
     * chases every pause is audible as breathing) */
    al_gain += (want < al_gain) ? (want - al_gain) * 0.25f : (want - al_gain) * 0.02f;
    return al_gain;
}
static int r3_audio_feed_raw(const uint8_t *data, int size) {
    if (!r3_aok) return 1;
    ndspWaveBuf *w = &r3_wb[r3_awi];
    if (w->status != NDSP_WBUF_FREE && w->status != NDSP_WBUF_DONE) return 0;   /* full -> hold */
    LightLock_Lock(&g_alk);
    if (w->status == NDSP_WBUF_DONE && !r3_acnt[r3_awi] && w->nsamples > 0) { r3_aplayed += w->nsamples; r3_acnt[r3_awi] = 1; }
    LightLock_Unlock(&g_alk);
    int fr = adpcm_moflex_decode(data, size, r3_achn, r3_ab[r3_awi]);
    if (fr <= 0 || fr > R3_ABUF) { r3_last_fr = 0; return 1; }                   /* bad -> drop */
    r3_last_fr = fr;
    if (r3_trim_from >= 0 && r3_pkt_start >= 0) {
        int64_t st = r3_pkt_start, en = st + (int64_t)fr * 1000000 / r3_arate;
        if (en <= r3_trim_from) return 1;                    /* wholly before the picture: consumed, not queued */
        if (st < r3_trim_from) {                             /* straddles it: cut the head */
            int n = (int)((r3_trim_from - st) * r3_arate / 1000000);
            if (n > 0 && n < fr) { memmove(r3_ab[r3_awi], r3_ab[r3_awi] + n * r3_achn, (size_t)(fr - n) * r3_achn * 2); fr -= n; }
            st = r3_trim_from;
        }
        r3_trim_from = -1;
        if (r3_audio_t0 < 0) r3_audio_t0 = st;               /* the exact origin */
    }
#ifdef LAB_AUTOPLAY
    if (g_lab_sync) { const int16_t *q = r3_ab[r3_awi]; int hit = -1;
        for (int i = 0; i < fr; i++) { int v = q[i * r3_achn]; if (v > 12000 || v < -12000) { hit = i; break; } }
        if (hit >= 0 && sp_quiet) { sp_click[sp_nc % 16] = sp_fed + hit; sp_nc++; }
        sp_quiet = hit < 0; sp_fed += fr; }
#endif
    { int16_t *s = r3_ab[r3_awi]; int ns = fr * r3_achn;
      float al = (g_autolvl > 0 && g_autolvl <= 2) ? al_update(s, ns) : 1.0f;
      LightLock_Lock(&g_alk);
      if (r3_raw) memcpy(r3_raw + (size_t)r3_awi * R3_ABUF * r3_achn, s, (size_t)ns * 2);
      r3_bal[r3_awi] = al; r3_bvol[r3_awi] = g_vol;
      r3_bake(s, s, ns, g_vol * al);
      DSP_FlushDataCache(r3_ab[r3_awi], fr * r3_achn * 2);
      memset(w, 0, sizeof *w); w->data_vaddr = r3_ab[r3_awi]; w->nsamples = fr;
      ndspChnWaveBufAdd(0, w); r3_acnt[r3_awi] = 0;
      LightLock_Unlock(&g_alk); }
    r3_awi = (r3_awi + 1) % r3_nawb;
    return 1;
}
static int r3_audio_feed(MfxPacket *pkt) { return r3_audio_feed_raw(pkt->data, pkt->size); }
static void r3_audio_flush(void) {   /* on seek: drop everything queued, clock offline until re-lock */
    if (!r3_aok) return;
    ndspChnWaveBufClear(0);
    for (int i = 0; i < r3_nawb; i++) { r3_wb[i].status = NDSP_WBUF_DONE; r3_acnt[i] = 1; }
    r3_awi = 0; r3_aplayed = 0; r3_apos = -1; r3_last = 0;
    r3_audio_t0 = -1; r3_av_skew = 0; r3_av_ready = 0;   /* re-anchor A/V on the next lock */
    r3_trim_from = -1;
#ifdef LAB_AUTOPLAY
    sp_fed = 0; sp_nc = 0; sp_quiet = 1;
#endif
    ndspChnSetPaused(0, true);
}
static void r3_audio_close(void) {   /* safe to call in ANY state: frees partial allocations too */
    ndspChnWaveBufClear(0); ndspChnReset(0);
    for (int i = 0; i < R3_AWB; i++) if (r3_ab[i]) { linearFree(r3_ab[i]); r3_ab[i] = NULL; }
    free(r3_raw); r3_raw = NULL;
    r3_nawb = 0; r3_aok = 0;
}

/* ---- compressed-video BACKLOG. Phase 1 stashes video packets here while feeding audio ahead, so
 * audio is NEVER throttled by the (slow) video decode -- the whole point. Phase 2 drains it one
 * frame at a time into the pair ring. Each entry keeps the packet's absolute movie time (m.ts). ---- */
/* Compressed-video backlog (avtest's model): each entry carries its container ts (for the seek bar /
 * subtitles / time display) and its keyframe flag. The pacing clock is dpair*pair_dur (smooth,
 * advances on decode AND skip), NOT the container ts (which is coarse/carried-forward and freezes the
 * picture if used for pacing). Keyframe PAIR positions are tracked separately (r3_kfp) so catch-up can
 * skip to the nearest keyframe at/before the audio clock. */
#define R3_VQ 256
static uint8_t *r3_vq[R3_VQ]; static int r3_vqn[R3_VQ]; static int64_t r3_vqts[R3_VQ]; static uint8_t r3_vqkf[R3_VQ];
static int r3_vqh, r3_vqt, r3_vqc;
#define R3_KFPN 256
static int r3_kfp[R3_KFPN]; static int r3_kfph, r3_kfpt, r3_kfpc;   /* buffered keyframe PAIR positions */
static int r3_pushv;                                                /* video packets pushed (pair = /r3_vq_pair) */
static int r3_vq_pair = 2;                                          /* video packets per displayed pair: 2 = 3D, 1 = 2D */
static void r3_kfp_enq(int pos) {
    if (r3_kfpc >= R3_KFPN) { r3_kfph = (r3_kfph + 1) % R3_KFPN; r3_kfpc--; }
    r3_kfp[r3_kfpt] = pos; r3_kfpt = (r3_kfpt + 1) % R3_KFPN; r3_kfpc++;
}
static int r3_vq_push(const uint8_t *d, int n, int64_t ts, int kf) {
    if (r3_vqc >= R3_VQ) return 0;
    uint8_t *p = (uint8_t *)malloc(n); if (!p) return 0;
    memcpy(p, d, n);
    LightLock_Lock(&g_vqlk);
    r3_vq[r3_vqt] = p; r3_vqn[r3_vqt] = n; r3_vqts[r3_vqt] = ts; r3_vqkf[r3_vqt] = (uint8_t)kf;
    r3_vqt = (r3_vqt + 1) % R3_VQ; r3_vqc++;
    if (kf && (r3_pushv % r3_vq_pair) == 0) r3_kfp_enq(r3_pushv / r3_vq_pair);   /* keyframe on a left eye (3D) -> its pair pos */
    r3_pushv++;
    LightLock_Unlock(&g_vqlk);
    return 1;
}
static int  r3_vq_head_is_kf(void) { LightLock_Lock(&g_vqlk); int r = r3_vqc > 0 && r3_vqkf[r3_vqh]; LightLock_Unlock(&g_vqlk); return r; }
static uint8_t *r3_vq_pop(int *n, int64_t *ts, int *kf) {
    LightLock_Lock(&g_vqlk);
    if (r3_vqc <= 0) { LightLock_Unlock(&g_vqlk); return NULL; }
    uint8_t *p = r3_vq[r3_vqh]; *n = r3_vqn[r3_vqh]; *ts = r3_vqts[r3_vqh]; if (kf) *kf = r3_vqkf[r3_vqh];
    r3_vqh = (r3_vqh + 1) % R3_VQ; r3_vqc--;
    LightLock_Unlock(&g_vqlk);
    return p;
}
/* DECODED-FRAME QUEUE (Old 3DS). The texture ring holds only ~1 s (26 pairs) of finished textures in
 * scarce linear memory; heavy stretches longer than that drained it into stutters. Decoded pairs now
 * wait as YUV in the decoder's own (enlarged) frame pool -- no copy -- and are converted into the
 * ring as it frees: the cushion becomes ring + queue (~2 s more) using ordinary heap. */
#define YQ_MAX 64
typedef struct { AVFrame L, R; int64_t rts, bts; int swap; } R3YQ;
static R3YQ g_yq[YQ_MAX];
static volatile int g_yq_h, g_yq_n;
static int g_yq_cap;                     /* 0 = off (New 3DS, or not enough memory) */
/* 3D queue conversion, overlapped: the head pair's LEFT eye converts while the producer decodes the
 * next pair's first eye; then the right eye is started (r3_yq_mid) and converts during the second.
 * Converting both eyes back to back left the CPU idle on the Y2R wait -- ~13% of an Old 3DS
 * (Spider Noir S01e01 1:48-2:08: 10 stutters with the queue vs 1 without, before this). */
static int g_yq_lf;                      /* the head pair's left eye is converting */
static C3D_Tex *g_yq_lfA, *g_yq_lfB;     /* its left / right target textures */
static int g_yq_lfslot, g_yq_lfW, g_yq_lfH;
#ifdef LAB_AUTOPLAY
int g_lab_noov;                          /* lab: back-to-back conversion (the old way) */
#endif
static void r3_vq_clear(void) { int n, kf; int64_t ts; while (r3_vqc > 0) free(r3_vq_pop(&n, &ts, &kf));
    if (g_yq_lf) { g_y2r_wait(g_yq_lfA); g_yq_lf = 0; }   /* never drop a conversion mid-flight */
    g_yq_h = g_yq_n = 0;                 /* the queued frames go with any seek / reset */
    LightLock_Lock(&g_vqlk);
    r3_vqh = r3_vqt = r3_vqc = 0; r3_kfph = r3_kfpt = r3_kfpc = 0; r3_pushv = 0;
    LightLock_Unlock(&g_vqlk); }

#define R3_NB_MAX 40           /* ring bound; real depth grown at runtime from the linear heap */
static C3D_Tex r3_texL[R3_NB_MAX], r3_texR[R3_NB_MAX];
static C2D_Image r3_imgL[R3_NB_MAX], r3_imgR[R3_NB_MAX];
/* ring bookkeeping kept OFF the stack: moflex_play_ring's frame stacks on top of moflex_play's, and
 * the decoder's VLC init (ff_vlc_init_from_lengths) needs a lot of stack -- together they overflowed
 * the main-thread stack (data abort in VLC init). Static here + a thin dispatcher (below) fix it. */
static int     r3_ready[R3_NB_MAX];
static int64_t r3_rts[R3_NB_MAX];   /* pacing time (relative, resets on seek) */
static int64_t r3_bts[R3_NB_MAX];   /* absolute movie time (m.ts) for subs/seekbar/display */

/* draw the active cue onto the CURRENT citro2d scene (one eye), centred, with a 1px outline for
 * legibility. dx = per-eye horizontal shift for 3D subtitle depth. Uses the same g_sub_* settings
 * (size / top-vs-bottom / on) as the software path, so the SUBTITLES menu drives both. */
/* ---- cue -> texture ------------------------------------------------------------------------
 * The ring path used to draw subtitles with citro2d and the SYSTEM font, which is why Korean
 * showed as '?' on a non-Korean console and why small sizes looked thin: coverage and weight
 * were whatever the console shipped. It now rasterises the cue with OUR glyph tables into a
 * texture -- once per cue, not per frame -- and draws that as a quad. Both eyes reuse the same
 * texture with an x offset, so 3D depth costs nothing extra.
 * The cue is always rasterised at 1x and scaled on the GPU, which keeps the texture small and
 * makes any size (not just 1/2/3) a matter of the draw call. */
#define ST_W 512                 /* must stay GT_W: r3_tile_off() assumes that stride */
#define ST_H 128                 /* four 16px lines + gaps need ~77: at 64 the 4th line was dropped */
/* Two slots: the bottom (dialogue) block and the top (signs) block are on screen together and
 * each needs its own texture. A slot remembers what it holds, so an unchanged cue costs nothing. */
typedef struct {
    C3D_Tex tex; Tex3DS_SubTexture sub; C2D_Image img;
    int ok, w, h, cells, ital, bold; u32 col; char txt[SUB_TXT];
} SubTexSlot;
static SubTexSlot g_stx[2];                  /* [0] bottom, [1] top */

static int subtex_init(SubTexSlot *t) {
    if (t->ok) return 1;
    if (!C3D_TexInit(&t->tex, ST_W, ST_H, GPU_RGBA8)) return 0;
    C3D_TexSetFilter(&t->tex, GPU_NEAREST, GPU_NEAREST);   /* crisp at integer scales */
    t->ok = 1; t->txt[0] = 0; t->cells = -1;
    return 1;
}
static void subtex_free(void) {
    for (int i = 0; i < 2; i++) if (g_stx[i].ok) { C3D_TexDelete(&g_stx[i].tex); g_stx[i].ok = 0; }
}

/* one pixel into the tiled RGBA8 texture. NOTE: byte order here is A,B,G,R in memory, which is
 * what citro3d expects for GPU_RGBA8; if text ever comes out with swapped colours this u32 is
 * the single place to flip. */
static inline void subtex_px(SubTexSlot *t, u32 x, u32 y, u32 rgba) {
    if (x >= ST_W || y >= ST_H) return;
    ((u32 *)t->tex.data)[r3_tile_off(x, y)] = rgba;
}
/* ital: each row shifts right by a quarter of its height above the 16px baseline (0..3 px).
 * bold: every lit pixel is lit again one column right. */
static void subtex_glyph(SubTexSlot *t, uint32_t cp, int x, int y, u32 rgba, int ital, int bold) {
#define SH(r) (ital ? (15 - (r)) >> 2 : 0)
#define PX(xx, yy) do { subtex_px(t, (xx), (yy), rgba); if (bold) subtex_px(t, (xx) + 1, (yy), rgba); } while (0)
    const unsigned short *w = sub_glyph16(cp);
    if (w) { for (int r = 0; r < 16; r++) for (int c = 0; c < 16; c++)
                 if (w[r] & (0x8000u >> c)) PX(x + c + SH(r), y + r);
             return; }
    const unsigned char *n = sub_glyph8x16(cp);
    if (n) { for (int r = 0; r < 16; r++) for (int c = 0; c < 8; c++)
                 if (n[r] & (1 << c)) PX(x + c + SH(r), y + r);
             return; }
    const char *g = sub_glyph(cp); if (!g) g = font8x8_basic['?'];   /* last resort, half height */
    for (int r = 0; r < 8; r++) for (int c = 0; c < 8; c++)
        if (g[r] & (1 << c)) PX(x + c + SH(r + 8), y + r + 8);   /* baseline of a 16px line */
#undef PX
#undef SH
}
/* Rasterise a block into its slot. col: SUB_COL_SET|0x00RRGGBB or 0 (white).
 * Returns 1 when the slot holds it (and sets its w/h). */
static int subtex_build(SubTexSlot *t, const char *text, int maxpx, u32 col, int ital, int bold) {
    if (!subtex_init(t)) return 0;
    if (t->cells == maxpx && t->col == col && t->ital == ital && t->bold == bold && !strcmp(t->txt, text)) return 1;   /* unchanged */
    snprintf(t->txt, sizeof t->txt, "%s", text); t->cells = maxpx; t->col = col; t->ital = ital; t->bold = bold;
    u32 fill = (col & SUB_COL_SET) ? ((col & 0x00FFFFFF) << 8) | 0xFF : 0xFFFFFFFF;   /* RRGGBBAA */

    char lines[SUB_MAXLN][SUB_LNW];
    int nl = sub_wrap_u(text, lines, maxpx, sub_cp_adv);   /* proportional: wrap on real widths */
    if (nl <= 0) return 0;
    /* space the lines on their INK, so a Latin pair sits as close as a Japanese pair */
    const int GAP = 4;                                        /* blank rows between lines */
    int itop[SUB_MAXLN], ibot[SUB_MAXLN], ypos[SUB_MAXLN], yy = 1;   /* 1: room for the outline */
    for (int i = 0; i < nl; i++) {
        sub_line_ink(lines[i], &itop[i], &ibot[i]);
        ypos[i] = yy - itop[i];                               /* draw offset: ink lands at yy */
        yy += (ibot[i] - itop[i] + 1) + GAP;
    }
    while (nl > 1 && yy - GAP + 1 > ST_H) { nl--; yy = ypos[nl - 1] + ibot[nl - 1] + 1 + GAP; }
    int wmax = 0, slant = (ital ? 4 : 0) + (bold ? 1 : 0);    /* shear widens a line by up to 3, bold by 1 */
    for (int i = 0; i < nl; i++) { int w = sub_str_adv(lines[i]); if (w > wmax) wmax = w; }
    if (wmax > ST_W - 2 - slant) wmax = ST_W - 2 - slant;
    t->w = wmax + 2 + slant; t->h = yy - GAP + 1;             /* +1/+2: room for the outline */
    if (t->h > ST_H) t->h = ST_H;

    memset(t->tex.data, 0, ST_W * ST_H * 4);                  /* transparent */
    for (int i = 0; i < nl; i++) {
        int lw = sub_str_adv(lines[i]);
        int x0 = (t->w - slant - lw) / 2, y0 = ypos[i];
        for (int pass = 0; pass < 2; pass++) {                /* black outline, then the fill */
            const char *s = lines[i];
            int x = x0;
            while (*s) {
                uint32_t cp = u8_next(&s);
                int bear, adv; sub_cp_metrics(cp, &bear, &adv);
                int gx = x - bear;
                if (pass == 0) {                              /* 8-way outline: the system font's
                                                               * ring, so bright video can't eat a
                                                               * glyph corner. BRACED -- an else on
                                                               * the bare for/if binds to (ox||oy)
                                                               * and paints the text black. */
                    for (int oy = -1; oy <= 1; oy++) for (int ox = -1; ox <= 1; ox++)
                        if (ox || oy) subtex_glyph(t, cp, gx + ox, y0 + oy, 0x000000FF, ital, bold);
                } else subtex_glyph(t, cp, gx, y0, fill, ital, bold);
                x += adv;
            }
        }
    }
    C3D_TexFlush(&t->tex);
    t->sub = (Tex3DS_SubTexture){ (u16)t->w, (u16)t->h, 0.0f, 1.0f,
                                  (float)t->w / ST_W, 1.0f - (float)t->h / ST_H };
    t->img = (C2D_Image){ &t->tex, &t->sub };
    return 1;
}
/* Size steps. Both faces have to land on the same on-screen height for a given step, and every
 * step has to be usable -- doubling the bitmap at step 2 put four lines across the screen. The
 * system font is ~30px tall at 1.0, the bitmap cell is 16px, hence the two ladders. */
static const float SUB_SYS_SC[SUB_SIZE_MAX] = { 0.50f, 0.57f, 0.64f, 0.71f, 0.78f, 0.85f, 0.92f };
/* The bitmap face carries 2px stems and ink-tight line packing, so it READS heavier than the
 * system font at the same cap height -- its top steps need to sit below the matching ones. */
static const float SUB_TEX_SC[SUB_SIZE_MAX] = { 1.00f, 1.09f, 1.18f, 1.27f, 1.37f, 1.46f, 1.55f };
static int sub_step(void) {
    int s = g_sub_size < 1 ? 1 : (g_sub_size > SUB_SIZE_MAX ? SUB_SIZE_MAX : g_sub_size);
    return s - 1;
}
/* ---- letterbox measurement ----
 * Measure the bars off the decoded picture instead of asking for a percentage. The one rule that
 * matters: only ever record a BIGGER picture, never a smaller one. A fade, a night exterior or a
 * title card is legitimately black to the edges, and believing any single frame would zoom the
 * whole film to fit its darkest shot. Bars start wide and only shrink, so the measurement
 * converges on the widest content the film ever shows and then stays put.
 * It only ever feeds the "Fill screen" preset -- nothing moves on its own. */
static int g_lb_top, g_lb_bot, g_lb_left, g_lb_right, g_lb_w, g_lb_h, g_lb_have;
static void lb_reset(void) {
    g_lb_top = g_lb_bot = g_lb_left = g_lb_right = 1 << 20;
    g_lb_w = g_lb_h = 0; g_lb_have = 0;
}
#define LB_BLACK 30            /* Y at or below this is bar, not picture */
static void lb_sample(const AVFrame *f, int W, int H) {
    if (!f || !f->data[0] || W < 32 || H < 32) return;
    const uint8_t *Y = f->data[0]; int ls = f->linesize[0];
    int t, b, l, r, x, y;
    for (y = 0; y < H / 2; y++) {                        /* bar rows at the top */
        const uint8_t *row = Y + (size_t)y * ls; int lit = 0;
        for (x = 0; x < W; x += 4) if (row[x] > LB_BLACK) { lit = 1; break; }
        if (lit) break;
    }
    t = y;
    for (y = 0; y < H / 2; y++) {                        /* ...and at the bottom */
        const uint8_t *row = Y + (size_t)(H - 1 - y) * ls; int lit = 0;
        for (x = 0; x < W; x += 4) if (row[x] > LB_BLACK) { lit = 1; break; }
        if (lit) break;
    }
    b = y;
    if (t >= H / 2 - 1 && b >= H / 2 - 1) return;         /* wholly black frame: tells us nothing */
    for (x = 0; x < W / 2; x++) {                        /* pillar columns, within the live rows */
        int lit = 0;
        for (y = t; y < H - b; y += 4) if (Y[(size_t)y * ls + x] > LB_BLACK) { lit = 1; break; }
        if (lit) break;
    }
    l = x;
    for (x = 0; x < W / 2; x++) {
        int lit = 0;
        for (y = t; y < H - b; y += 4) if (Y[(size_t)y * ls + (W - 1 - x)] > LB_BLACK) { lit = 1; break; }
        if (lit) break;
    }
    r = x;
    if (t < g_lb_top)   g_lb_top = t;
    if (b < g_lb_bot)   g_lb_bot = b;
    if (l < g_lb_left)  g_lb_left = l;
    if (r < g_lb_right) g_lb_right = r;
    g_lb_w = W; g_lb_h = H; g_lb_have = 1;
}
/* The zoom that would put the measured content exactly on the panel. */
static float lb_fill_zoom(void) {
    if (!g_lb_have || g_lb_w <= 0) return 1.0f;
    int cw = g_lb_w - g_lb_left - g_lb_right, ch = g_lb_h - g_lb_top - g_lb_bot;
    if (cw < g_lb_w / 2 || ch < g_lb_h / 2) return 1.0f;   /* implausible: leave it alone */
    float zw = (float)SCR_W / (float)cw, zh = (float)SCR_H / (float)ch;
    float z = zw > zh ? zw : zh;
    if (z < 1.0f) z = 1.0f;
    if (z > (float)ZOOM_MAX * 0.01f) z = (float)ZOOM_MAX * 0.01f;
    return z;
}
/* Zoom + offset for the draw. Centring on the measured CONTENT rather than on the frame is what
 * makes uneven bars come out even; with no measurement it falls back to the frame centre. */
static void r3_frame(float *z, float *ox, float *oy) {
    float sc = (float)g_zoom * 0.01f;
    if (sc < 1.0f) sc = 1.0f;
    if (sc <= 1.0f) { *z = 1.0f; *ox = 0.0f; *oy = 0.0f; return; }   /* 100% = untouched, full stop:
                                                                     * centring on measured content
                                                                     * would nudge a film with
                                                                     * uneven bars by a pixel or
                                                                     * two even at 1:1 */
    float cx = SCR_W * 0.5f, cy = SCR_H * 0.5f;
    if (g_lb_have && g_lb_w > 0) {
        int cw = g_lb_w - g_lb_left - g_lb_right, ch = g_lb_h - g_lb_top - g_lb_bot;
        if (cw >= g_lb_w / 2 && ch >= g_lb_h / 2) {
            cx = (float)(g_lb_left + (g_lb_w - g_lb_right)) * 0.5f;
            cy = (float)(g_lb_top  + (g_lb_h - g_lb_bot))   * 0.5f;
        }
    }
    *z = sc; *ox = SCR_W * 0.5f - cx * sc; *oy = SCR_H * 0.5f - cy * sc;
}
/* top: the signs block, hung from the top edge; otherwise the bottom block on g_sub_pos */
static void r3_draw_sub_tex(SubTexSlot *t, int dx, float scale, int top) {
    if (!t->ok || t->w <= 0) return;
    /* NEAREST keeps whole-number scales crisp; a fractional step needs LINEAR or the doubled
     * columns land unevenly and the stems come out ragged. */
    int whole = (scale == (float)(int)scale);
    C3D_TexSetFilter(&t->tex, whole ? GPU_NEAREST : GPU_LINEAR,
                              whole ? GPU_NEAREST : GPU_LINEAR);
    float w = t->w * scale, h = t->h * scale;
    float x = (SCR_W - w) * 0.5f + (float)dx;
    float y = top ? (float)sub_tpos() : (float)(SCR_H - g_sub_pos) - h;
    if (y < 0.0f) y = 0.0f;
    if (whole) { x = (float)(int)(x + 0.5f); y = (float)(int)(y + 0.5f); }   /* texel-aligned */
    C2D_DrawImageAt(t->img, x, y, 0.0f, NULL, scale, scale);
}
/* Can the console's own font draw every glyph in this cue? Coverage is whatever the unit's REGION
 * shipped, so this is a runtime question, not a script question: a Japanese 3DS answers yes to
 * kanji and a European one does not. Asked once per cue, not per frame. */
static int sysfont_covers(const char *s) {
    CFNT_s *fnt = fontGetSystemFont();
    if (!fnt) return 0;
    int alt = fnt->finf.alterCharIndex;
    while (*s) {
        uint32_t cp = u8_next(&s);
        if (cp < 0x80) continue;                       /* ASCII: every region has it */
        int gi = fontGlyphIndexFromCodePoint(fnt, cp);
        if (gi < 0 || gi == alt) return 0;
    }
    return 1;
}
/* Width of one line exactly as citro2d will draw it. MEASURED rather than estimated: the advances
 * live in the console's font file and differ by region, and an estimate drifts on a long cue. */
static C2D_TextBuf g_sub_mbuf;
static float sys_line_w(const char *s, float sc) {
    if (!g_sub_mbuf) g_sub_mbuf = C2D_TextBufNew(SUB_LNW);
    if (!g_sub_mbuf) return 0.0f;
    C2D_Text t; float w = 0.0f;
    C2D_TextBufClear(g_sub_mbuf);
    C2D_TextParse(&t, g_sub_mbuf, s);
    C2D_TextGetDimensions(&t, sc, sc, &w, NULL);
    return w;
}
/* Word-wrap ONE source line for the system font on measured widths, splitting INSIDE a word only
 * when the word alone is wider than a line (CJK runs have no spaces). Same contract as seg_wrap_u:
 * the line count, or SUB_MAXLN + 1 when out[] cannot hold it; *widest gets the widest word. */
static int sys_seg_wrap(const char *seg, const char *segend, char out[SUB_MAXLN][SUB_LNW],
                        float maxw, float sc, float *widest) {
    int nl = 0;
    char cur[SUB_LNW]; int cb = 0;
#define SYS_EMIT() do { if (nl >= SUB_MAXLN) return SUB_MAXLN + 1; \
                        cur[cb] = 0; memcpy(out[nl++], cur, cb + 1); cb = 0; } while (0)
    if (widest) *widest = 0.0f;
    for (const char *p = seg; p < segend; ) {
        while (p < segend && (*p == ' ' || *p == '\t' || *p == '\r')) p++;
        if (p >= segend) break;
        const char *w = p;
        while (p < segend && *p != ' ' && *p != '\t' && *p != '\r') p++;
        int wb = (int)(p - w), at = cb ? cb + 1 : 0;
        if (widest && wb < SUB_LNW) {
            char wd[SUB_LNW]; memcpy(wd, w, wb); wd[wb] = 0;
            float ww = sys_line_w(wd, sc);
            if (ww > *widest) *widest = ww;
        }
        if (at + wb < SUB_LNW) {                          /* the whole word on this line? */
            char cand[SUB_LNW];
            memcpy(cand, cur, cb); if (cb) cand[cb] = ' ';
            memcpy(cand + at, w, wb); cand[at + wb] = 0;
            if (sys_line_w(cand, sc) <= maxw) { memcpy(cur, cand, at + wb + 1); cb = at + wb; continue; }
        }
        if (cb) SYS_EMIT();                               /* no: close this line first */
        for (const char *q = w; q < p; ) {                /* lay the word down, splitting it at
                                                           * codepoints only if it must */
            const char *r = q; u8_next(&r);
            int cl = (int)(r - q);
            if (cb + cl < SUB_LNW) {
                memcpy(cur + cb, q, cl); cur[cb + cl] = 0;
                if (cb == 0 || sys_line_w(cur, sc) <= maxw) { cb += cl; q = r; continue; }
            }
            SYS_EMIT();
        }
    }
    if (cb) SYS_EMIT();
#undef SYS_EMIT
    return nl;
}
/* Word-wrap a cue for the system font. This path used to split on the SRT's own line breaks and
 * nothing else, so a long single-line cue was drawn as one line wider than the panel and lost both
 * ends. Keeps those breaks and wraps inside each on measured widths, BALANCED like sub_wrap_u: the
 * narrowest width (never below the widest word) that keeps the same line count. Sets
 * g_sub_wrap_cut like sub_wrap_u when the cue needs more than SUB_MAXLN lines. Runs once per cue,
 * not per frame. */
static int sys_wrap(const char *t, char lines[SUB_MAXLN][SUB_LNW], float maxw, float sc) {
    int nl = 0;
    g_sub_wrap_cut = 0;
    char tmp[SUB_MAXLN][SUB_LNW];
    for (const char *seg = t; *seg; ) {
        const char *segend = seg; while (*segend && *segend != '\n') segend++;   /* one source line */
        float widest = 0.0f;
        int k = sys_seg_wrap(seg, segend, tmp, maxw, sc, &widest);
        if (k >= 2 && k <= SUB_MAXLN && widest < maxw) {
            float lo = widest, hi = maxw;                 /* 8 halvings: well under a pixel */
            for (int it = 0; it < 8 && hi - lo > 1.0f; it++) {
                float mid = (lo + hi) * 0.5f;
                if (sys_seg_wrap(seg, segend, tmp, mid, sc, NULL) == k) hi = mid; else lo = mid;
            }
            sys_seg_wrap(seg, segend, tmp, hi, sc, NULL);
        }
        for (int i = 0; i < k; i++) {
            if (nl >= SUB_MAXLN || i >= SUB_MAXLN) { g_sub_wrap_cut = 1; return nl; }
            memcpy(lines[nl++], tmp[i], SUB_LNW);
        }
        seg = (*segend == '\n') ? segend + 1 : segend;
    }
    return nl;
}
/* Lay a cue out so it FITS: wrap to the width left after the margins, the outline and the 3D
 * shift, and when the wrapped cue still needs more lines than we draw, step the size down until it
 * does. A smaller caption beats one missing its ends or its last line. Returns the line count and
 * the scale it used; at the smallest size whatever overflows four lines is all that is lost. */
static int sys_layout(const char *cue, char lines[SUB_MAXLN][SUB_LNW], int dep, float *out_sc) {
    float maxw = (float)sub_budget_px(dep);
    int step = sub_step(), nl = 0;
    for (;;) {
        nl = sys_wrap(cue, lines, maxw, SUB_SYS_SC[step]);
        if (!g_sub_wrap_cut || step == 0) break;
        step--;
    }
    *out_sc = SUB_SYS_SC[step];
    return nl;
}
/* The pixel-font texture path, same rule: the largest step at or below the chosen one whose wrap
 * keeps the whole cue. Only the wrap is tried per step; the texture is rasterised once, after. */
static int tex_fit_step(const char *cue, int dep) {
    char tmp[SUB_MAXLN][SUB_LNW];
    int budget = sub_budget_px(dep), step = sub_step();
    for (; step > 0; step--) {
        sub_wrap_u(cue, tmp, (int)((float)budget / SUB_TEX_SC[step]), sub_cp_adv);
        if (!g_sub_wrap_cut) break;
    }
    return step;
}
/* One C2D_Text PER LINE, drawn on our own pitch: letting citro2d stack a '\n' uses the font's
 * line feed, which carries the leading meant for body text and left a near-blank row between
 * caption lines. AlignCenter centres each line on x (block positioning made 2-line cues read as
 * left-aligned), so x is the centre, not the left edge. sc is the scale sys_layout() fitted. */
/* Italic slant for the console's font, as a citro2d view shear: x moves by this much per px of
 * height. Negative leans the tops RIGHT given citro2d's y-down screen space; if italics ever come
 * out leaning backwards on hardware, this sign is the one thing to flip. */
#define SUB_ITAL_SHEAR (-0.2f)
static void r3_draw_sub(C2D_Text *t, int n, int dx, u32 col, u32 outline, float sc, int top,
                        int ital, int bold) {
    if (n <= 0) return;
    float w = 0, lh = 0; C2D_TextGetDimensions(&t[0], sc, sc, &w, &lh);
    float pitch = lh * 0.75f;
    float total = pitch * (float)(n - 1) + lh;
    float x = SCR_W * 0.5f + (float)dx;
    float y0 = top ? (float)sub_tpos() : (float)(SCR_H - g_sub_pos) - total;
    if (y0 < 0.0f) y0 = 0.0f;
    int b = bold ? 1 : 0;                       /* faux bold: the fill twice, 1px apart */
    for (int i = 0; i < n; i++) {
        float y = y0 + pitch * (float)i;
        C3D_Mtx saved; float ox0 = 0.0f, oy0 = 0.0f;
        if (ital) {   /* shear about the line's middle, so the slant leaves it centred */
            C2D_ViewSave(&saved);
            ox0 = x; oy0 = y + lh * 0.5f;
            C2D_ViewTranslate(ox0, oy0); C2D_ViewShear(SUB_ITAL_SHEAR, 0.0f);
        }
        float lx = x - ox0, ly = y - oy0;      /* in the sheared frame when italic, else as-is */
        for (int oy = -1; oy <= 1; oy++) for (int ox = -1; ox <= 1 + b; ox++)
            if (ox || oy) C2D_DrawText(&t[i], C2D_WithColor | C2D_AlignCenter, lx + ox, ly + oy, 0, sc, sc, outline);
        C2D_DrawText(&t[i], C2D_WithColor | C2D_AlignCenter, lx, ly, 0, sc, sc, col);
        if (b) C2D_DrawText(&t[i], C2D_WithColor | C2D_AlignCenter, lx + 1, ly, 0, sc, sc, col);
        if (ital) C2D_ViewRestore(&saved);
    }
}

/* One on-screen block (bottom dialogue or top signs) as the ring path keeps it between frames:
 * which face drew it, the layout it was fitted at, and what it held -- so a cue is wrapped,
 * parsed or rasterised once, and again only when its text, look, size or 3D depth changes. */
typedef struct {
    C2D_TextBuf buf; SubTexSlot *tex; int top;
    C2D_Text t[SUB_MAXLN]; int n, valid, sys, was_tex, lay_step, lay_dep, ital, bold;
    float sys_sc, tex_sc; u32 col; char last[SUB_TXT];
} RingSub;
static void ring_sub_init(RingSub *r, C2D_TextBuf buf, SubTexSlot *tex, int top) {
    memset(r, 0, sizeof *r);
    r->buf = buf; r->tex = tex; r->top = top; r->was_tex = 1; r->lay_step = r->lay_dep = -1;
    r->sys_sc = SUB_SYS_SC[0]; r->tex_sc = SUB_TEX_SC[0];
}
static void ring_sub_prep(RingSub *r, const SubBlock *blk, int ldep) {
    const char *cue = blk->t;
    if (!cue[0]) { r->valid = 0; r->last[0] = 0; return; }
    /* The console's own face is proportional and anti-aliased, so it wins whenever it covers the
     * cue; our tables exist for what it does not ship (Hangul, kana/kanji off a JP/KR unit).
     * Decided per cue, so one Japanese line in an English track falls back on its own. Italic is
     * not a reason to switch: a font change mid-film is worse than an upright line. */
    r->sys = (g_sub_font == 0) && sysfont_covers(cue);
    /* the slant overhangs both ends of a centred line and bold adds a column: budget for them
     * as extra 3D shift, which sub_budget_px already takes off both sides. Before the relayout
     * test, so a styled cue compares like with like and is not re-wrapped every frame. */
    ldep += (blk->ital ? 3 : 0) + (blk->bold ? 1 : 0);
    int relayout = (r->lay_step != sub_step() || r->lay_dep != ldep);
    int changed = strcmp(cue, r->last) || r->col != blk->col || r->ital != blk->ital || r->bold != blk->bold;
    r->lay_step = sub_step(); r->lay_dep = ldep;
    if (r->sys) {
        if (!r->valid || r->was_tex || relayout || changed) {
            char lines[SUB_MAXLN][SUB_LNW];
            int nl = sys_layout(cue, lines, ldep, &r->sys_sc);
            C2D_TextBufClear(r->buf); r->n = 0;
            for (int i = 0; i < nl; i++) {
                C2D_TextParse(&r->t[r->n], r->buf, lines[i]);
                C2D_TextOptimize(&r->t[r->n]); r->n++;
            }
        }
        r->valid = r->n > 0;
    } else {
        if (!r->valid || !r->was_tex || relayout || changed)
            r->tex_sc = SUB_TEX_SC[tex_fit_step(cue, ldep)];   /* fit once per cue */
        r->valid = subtex_build(r->tex, cue, (int)((float)sub_budget_px(ldep) / r->tex_sc),
                                blk->col, blk->ital, blk->bold);
    }
    r->was_tex = !r->sys;
    if (r->valid) { snprintf(r->last, sizeof r->last, "%s", cue); r->col = blk->col; r->ital = blk->ital; r->bold = blk->bold; }
}
static void ring_sub_draw(const RingSub *r, int dx, u32 white, u32 outline) {
    if (!r->valid) return;
    if (r->sys) {
        u32 c = (r->col & SUB_COL_SET)
              ? C2D_Color32((r->col >> 16) & 0xFF, (r->col >> 8) & 0xFF, r->col & 0xFF, 255) : white;
        r3_draw_sub((C2D_Text *)r->t, r->n, dx, c, outline, r->sys_sc, r->top, r->ital, r->bold);
    } else r3_draw_sub_tex(r->tex, dx, r->tex_sc, r->top);
}

/* HOME/sleep handling for the GPU ring path. Without releasing Y2R before the applet takes the GPU,
 * the transition hard-locks the GSP ("won't close from HOME"). Release Y2R + pause audio on the way
 * out; re-acquire + resume on the way back. citro3d's own gfx state is restored by libctru's hook. */
static aptHookCookie g_ring_apt_cookie;
static volatile int g_ring_apt_audio = 0, g_ring_apt_playing = 1, g_ring_apt_redraw = 0;
static int g_ring_apt_w = 0, g_ring_apt_h = 0, g_ring_apt_bpp = 2;
/* The decode thread does Y2R while holding its lock; the hook (main thread) must not y2rExit()
 * mid-conversion. On suspend it sets g_ring_susp so the worker parks, then briefly takes the lock to
 * drain any in-flight produce before releasing Y2R. On restore it clears the flag and wakes it. */
static volatile int g_ring_susp = 0;
static LightLock  *g_ring_lock  = NULL;   /* &s.lock  when threaded, else NULL (Y2R on main thread) */
static LightEvent *g_ring_wake  = NULL;   /* &s.wake  when threaded */
static void r3_retire_any(void);   /* finish the producer's in-flight Y2R conversion (defined below) */
static void mp_ring_apt_hook(APT_HookType hook, void *param) {
    (void)param;
    switch (hook) {
        case APTHOOK_ONSUSPEND:
        case APTHOOK_ONSLEEP:
            /* Hand back EVERY video-only hardware resource before the HOME/sleep applet takes the
             * GPU. Menus don't hold Y2R or gsp::Lcd; keeping them open across the transition
             * hard-locks the GSP (needs a power-off). Release them here, re-acquire on restore. */
            if (g_ring_apt_audio) ndspChnSetPaused(0, true);
            g_ring_susp = 1;                            /* stop the worker from starting a new Y2R... */
            if (g_ring_lock) { LightLock_Lock(g_ring_lock); r3_retire_any(); LightLock_Unlock(g_ring_lock); }  /* ...and drain any in flight */
            else r3_retire_any();
            dark_on_suspend();
            if (g_screen_off) { GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH); g_screen_off = 0; g_idle_dark = 0; g_top_on = 1; } g_backlight_on = 1;
            if (g_lcd_ok) gspLcdExit();                 /* release gsp::Lcd (else HOME hard-locks) */
            if (g_ring_apt_w) g_y2r_exit();             /* release Y2R + its event (only if it's up yet) */
            gfxSet3D(false);
            break;
        case APTHOOK_ONRESTORE:
        case APTHOOK_ONWAKEUP:
            if (g_ring_apt_w) g_y2r_init(g_ring_apt_w, g_ring_apt_h, g_ring_apt_bpp);   /* re-acquire Y2R */
            if (g_lcd_ok) gspLcdInit();                                  /* re-acquire gsp::Lcd */
            g_backlight_on = 1;                                          /* applet left the backlight on */
            dark_on_restore();                                           /* the loop's reconcile darkens it */
            if (g_ring_apt_audio && g_ring_apt_playing) ndspChnSetPaused(0, false);
            g_ring_susp = 0;                            /* let the worker produce again */
            if (g_ring_wake) LightEvent_Signal(g_ring_wake);
            g_ring_apt_redraw = 1;
            break;
        default: break;
    }
}

/* ============================ THREADED RING ENGINE ============================
 * A DECODE THREAD produces pairs into the texture ring (read packets -> feed audio -> decode -> Y2R),
 * and the MAIN THREAD presents them on a steady tick cadence. Decoupling present from decode is what
 * keeps the frame cadence even through heavy scenes (fixes the single-threaded loop's action judder),
 * and lets decode run ahead to build a cushion. Producer/consumer, like the official player. */
typedef struct {
    MfxDemux *m; AVCodecContext *ctx; AVFrame *fL, *fR;
    int W, H, is3d, NB, have_audio, old3ds, aidx; int64_t pair_dur, dur_us;
    FILE *trf; volatile u32 tr_cur; int tr_active;   /* CSXTRA trailer audio source */
    volatile int eye_swap;               /* 3D: stream at the seek landing starts on a RIGHT eye ->
                                            route the first of each popped pair to the R texture */
    volatile int wr, rd;                 /* ring: worker advances wr, main advances rd (both atomic ints) */
    volatile long long dpair;            /* decode content position (pairs) */
    volatile long long cur_us;           /* last decoded movie-time (us), for resume/HUD */
    volatile int skipping;               /* catch-up: dropping toward a keyframe */
    volatile int done;                   /* demux hit EOF */
    volatile int run;                    /* worker loop control */
    volatile int paused;                 /* playback paused OR seeking: worker idles */
    volatile int audio_pre_full;         /* worker's audio bank filled before pre-roll (audio-front-loaded) */
    volatile long long wk_dec; volatile int wk_n; volatile long long wk_dmax;   /* worker decode ticks / pairs / max (HUD) */
    int has_pending; MfxPacket pending;  /* a demuxed packet held across produce calls (audio bank was full) */
    LightLock lock;                      /* held by worker while touching demux/decoder/ring; by main during seek */
    LightEvent wake;                     /* main -> worker: slot freed / unpaused / seek finished */
    /* SEEK PREVIEW: while a seek control is held the worker makes stills instead of playing. Main posts
     * the newest target (pv_req/pv_req_seq); the worker decodes that landing's keyframe pair into a spare
     * ring slot and publishes it (pv_done_*). Stale targets are skipped: it always takes the latest. */
    volatile int pv_mode, pv_req_seq, pv_done_seq, pv_done_slot;
    volatile long long pv_req, pv_done_T;
    int pv_handled, pv_slot; long long pv_mark;
    /* LANDING (on release): the worker runs the real seek too -- keyframe landing, 3D eye parity,
     * prime pair -- so the UI never waits on it; a new touch cancels it (land_cancel). */
    volatile int land_seq, land_done_seq, land_ok, land_slot, land_cancel;
    volatile long long land_T, land_lts;
    volatile int land_exact;         /* one 5 s tap: decode on from the keyframe to the exact target */
    volatile long long land_floor;   /* forward seek: where it started (the landing must pass it), else -1 */
    int land_handled;
    volatile int land_active;            /* a landing (not a preview) is running: land_cancel applies */
    volatile int vskip;                  /* reader: drop this many video packets (already decoded by the prime) */
    int lastop_ok, lastop_slot; long long lastop_T, lastop_lts;   /* the worker's last r3_land: reusable on release */
    long long a_blk, a_acc;              /* reader: current block ts, content start of its next audio packet */
} R3S;

/* Y2R OVERLAP: the last conversion of a pair is started but not waited for; it runs while the next
 * pair decodes and is retired (waited + published) just before the next conversion starts, before the
 * producer sleeps, and by WORKER_LOCK. While it is in flight its slot is not yet counted in s->wr. */
static int r3_pend = -1;                 /* ring slot whose last conversion is in flight, -1 = none */
static C3D_Tex *r3_pend_tex;
static int64_t r3_pend_rts, r3_pend_bts;
/* finish the overlapped conversion's first half: left eye done -> start the right eye (pending) */
static void r3_yq_mid(void) {
    if (!g_yq_lf) return;
    R3YQ *e = &g_yq[g_yq_h];
    g_y2r_wait(g_yq_lfA);
    g_y2r_start(&e->R, g_yq_lfB, g_yq_lfW, g_yq_lfH);
    r3_pend = g_yq_lfslot; r3_pend_tex = g_yq_lfB; r3_pend_rts = e->rts; r3_pend_bts = e->bts;
    g_yq_h = (g_yq_h + 1) % YQ_MAX; g_yq_n = g_yq_n - 1;
    g_yq_lf = 0;
}
static void r3_retire(R3S *s) {
    if (g_yq_lf) r3_yq_mid();             /* a half-done conversion completes first, always */
    if (r3_pend < 0) return;
    g_y2r_wait(r3_pend_tex);
    r3_rts[r3_pend] = r3_pend_rts; r3_bts[r3_pend] = r3_pend_bts;
    __sync_synchronize(); r3_ready[r3_pend] = 1; s->wr = s->wr + 1;   /* publish AFTER the data is ready */
    r3_pend = -1;
}
static inline int r3_inflight(void) { return r3_pend >= 0; }

static R3S *g_ring_s;                    /* the live ring state, for the suspend hook */
/* ring_stats: frames the producer never delivered (they don't show as drops or starvation) and how busy
 * the producer was -- decode + conversion ticks */
static volatile u32 g_st_elide, g_st_yqstale, g_st_skipped;
static volatile u64 g_st_busy;
static void r3_retire_any(void) { if (g_ring_s) r3_retire(g_ring_s); }

static void r3_yq_push(R3S *s, const AVFrame *L, const AVFrame *R, int64_t rts, int64_t bts) {
    R3YQ *e = &g_yq[(g_yq_h + g_yq_n) % YQ_MAX];
    e->L = *L; if (R) e->R = *R;
    for (int i = 0; i < 4; i++) { e->L._own[i] = 0; e->R._own[i] = 0; }   /* the decoder owns the buffers */
    e->rts = rts; e->bts = bts; e->swap = s->eye_swap;
    __sync_synchronize(); g_yq_n = g_yq_n + 1;
}
/* the oldest queued pair -> the next ring slot (the second eye's conversion is left in flight) */
/* 3D: start the head pair's left eye and return (r3_yq_mid starts the right). 0 = nothing started */
static int r3_yq_begin(R3S *s) {
    R3YQ *e = &g_yq[g_yq_h];
    if (s->old3ds && r3_apos >= 0) {   /* already behind the audio: present would discard it unseen */
        int stale = (e->rts + s->pair_dur < r3_apos);
        int starving = ((u32)osGetTime() - g_r3_last_present) >= 100;
        if (stale && !starving) { g_yq_h = (g_yq_h + 1) % YQ_MAX; g_yq_n = g_yq_n - 1; g_st_yqstale++; return 0; }
    }
    r3_retire(s);
    int slot = s->wr % s->NB;
    g_yq_lfA = e->swap ? &r3_texR[slot] : &r3_texL[slot]; g_yq_lfB = e->swap ? &r3_texL[slot] : &r3_texR[slot];
    g_yq_lfslot = slot; g_yq_lfW = s->W; g_yq_lfH = s->H;
    g_y2r_start(&e->L, g_yq_lfA, s->W, s->H);
    g_yq_lf = 1;
    return 1;
}
static void r3_yq_convert(R3S *s) {
#ifdef LAB_AUTOPLAY
    u64 _lc0 = svcGetSystemTick();
#endif
    R3YQ *e = &g_yq[g_yq_h];
    if (s->old3ds && r3_apos >= 0) {   /* already behind the audio: present would discard it unseen */
        int stale = (e->rts + s->pair_dur < r3_apos);
        int starving = ((u32)osGetTime() - g_r3_last_present) >= 100;
        if (stale && !starving) { g_yq_h = (g_yq_h + 1) % YQ_MAX; g_yq_n = g_yq_n - 1; g_st_yqstale++; return; }
    }
    r3_retire(s);
    int slot = s->wr % s->NB;
    if (!s->is3d) {
        g_y2r_start(&e->L, &r3_texL[slot], s->W, s->H); r3_pend_tex = &r3_texL[slot];
    } else {
        C3D_Tex *tA = e->swap ? &r3_texR[slot] : &r3_texL[slot], *tB = e->swap ? &r3_texL[slot] : &r3_texR[slot];
        g_y2r_start(&e->L, tA, s->W, s->H); g_y2r_wait(tA);
        g_y2r_start(&e->R, tB, s->W, s->H); r3_pend_tex = tB;
    }
    r3_pend = slot; r3_pend_rts = e->rts; r3_pend_bts = e->bts;
    g_yq_h = (g_yq_h + 1) % YQ_MAX; g_yq_n = g_yq_n - 1;
#ifdef LAB_AUTOPLAY
    g_lt_conv += svcGetSystemTick() - _lc0;
#endif
}

/* Decode+bank ONE pair into ring slot wr%NB (or drop a pair while catching up). Runs under s->lock. */
/* PHASE 0 + 1: trailer audio, then fill the video backlog and feed the DSP bank. Runs on the reader
 * thread (core 1) when it exists, else at the top of r3_produce. maxpk bounds one call so a seek never
 * waits long for the reader to let go. Returns the number of packets handled. */
static int r3_read_some(R3S *s, int maxpk) {
    int handled = 0;
    /* PHASE 0: trailer audio (Audio Track 2 of official-compatible files) -- fixed-size ADPCM
     * packets read from past the last block on a private FILE handle; in-band audio is skipped
     * entirely (s->aidx = -2 matches no stream). */
    if (s->tr_active) {
        static uint8_t trbuf[8 + 2048];
        while (s->tr_cur < g_tra.aud_pkts && g_tra.aud_pktbytes <= sizeof trbuf) {
            if (fseeko(s->trf, g_tra.aud_off + (s64)s->tr_cur * g_tra.aud_pktbytes, SEEK_SET)) break;
            if (fread(trbuf, 1, g_tra.aud_pktbytes, s->trf) != g_tra.aud_pktbytes) break;
            if (r3_audio_t0 < 0)
                r3_audio_t0 = (s64)s->tr_cur * g_tra.aud_pktsamp * 1000000LL / g_tra.aud_rate;
            if (!r3_audio_feed_raw(trbuf, (int)g_tra.aud_pktbytes)) { s->audio_pre_full = 1; break; }
            s->tr_cur = s->tr_cur + 1; handled++;
        }
        if (s->tr_cur >= g_tra.aud_pkts) s->audio_pre_full = 1;   /* short track: don't gate forever */
    }
    /* PHASE 1: keep the video backlog full + feed audio to the DSP bank */
    while (!s->done && r3_vqc < R3_VQ && handled < maxpk) {
        if (!s->has_pending) { if (mfx_next_packet(s->m, &s->pending) != 1) { s->done = 1; break; } s->has_pending = 1; handled++; }
        int mt = s->m->streams[s->pending.stream_index].media_type;
        if (mt == MFX_TYPE_AUDIO && s->have_audio && s->pending.stream_index != s->aidx) {
            s->has_pending = 0;   /* a NON-selected audio track (dual audio): skip it entirely --
                                   * feeding every audio stream to one DSP channel garbles both */
        } else if (mt == MFX_TYPE_AUDIO && s->have_audio) {
            if (s->m->ts != s->a_blk) { s->a_blk = s->m->ts;   /* where this block's audio REALLY starts (mfx_detect_stereo) */
                                        s->a_acc = mfx_audio_start(s->m, s->m->ts); }
            r3_pkt_start = s->a_acc;
            if (r3_audio_feed(&s->pending)) {
                if (r3_last_fr > 0 && r3_arate > 0) s->a_acc += (int64_t)r3_last_fr * 1000000 / r3_arate;
                /* audio origin -- unless a trim is pending: packets wholly before it are consumed
                 * unplayed, and taking THEIR start as the origin put it at the block's start, up to
                 * a second before the sound really began (a resume stops mid-block: the picture then
                 * ran ~0.4 s behind the sound until a seek). The trim sets the exact origin itself. */
                if (r3_audio_t0 < 0 && r3_trim_from < 0) { int64_t at = r3_pkt_start; r3_audio_t0 = at < 0 ? 0 : at; }
                s->has_pending = 0;
            }
            else { s->audio_pre_full = 1; break; }        /* bank full: hold packet, let main unpause audio */
        } else if (mt == MFX_TYPE_VIDEO && s->vskip > 0) {
            s->vskip--; s->has_pending = 0;        /* already decoded by the seek's prime */
        } else if (mt == MFX_TYPE_VIDEO) {
            int64_t vts = s->m->ts; if (vts < 0) vts = 0; if (s->dur_us > 0 && vts > s->dur_us) vts = s->dur_us;
            if (!r3_vq_push(s->pending.data, s->pending.size, vts, s->pending.keyframe)) break;
            s->has_pending = 0;
        } else s->has_pending = 0;
    }
    return handled;
}

static volatile int g_reader_on;          /* the core-1 reader thread is running */
static void r3_produce(R3S *s) {
    if (g_yq_lf) r3_yq_mid();                     /* (a previous call left a left eye converting) */
    if (g_yq_cap > 0) {                           /* the ring takes a queued pair as soon as it has room */
        if (g_yq_n > 0 && (s->wr + r3_inflight() - s->rd) < s->NB - 1) {
            /* 3D with a pair to decode as well: start the left eye and decode while it converts */
            int ov = s->is3d && g_yq_n < g_yq_cap && r3_vqc >= 2 && !s->skipping;
#ifdef LAB_AUTOPLAY
            if (g_lab_noov) ov = 0;
#endif
            if (!ov) { r3_yq_convert(s); return; }
            r3_yq_begin(s);
        }
        else if (g_yq_n >= g_yq_cap) return;      /* ring and queue both full */
    }
    if (!g_reader_on) r3_read_some(s, 1 << 30);   /* no reader thread: read inline, as before */
    if (r3_vqc < 2) return;   /* not enough for a pair yet */

    /* ================= CATCH-UP MODE (current: SKIP+FLUSH = avtest "mode 2") =================
     * Documented so it can be changed deliberately later. The mode ONLY matters when the video has
     * fallen behind the audio clock (drift > DRIFT_MAX); when decode keeps up, none of it runs.
     * Per-frame decode cost is identical across all three -- they differ only in how a fall-behind
     * recovers, and in how much decode work is discarded to do it:
     *
     *   0 NOSKIP  : never skip. Decode EVERY pair, elide only the DISPLAY of stale ones. No freeze,
     *               no artifacts, but audio drifts ahead during sustained-heavy scenes (sync slip).
     *               MOST decode-intensive under load (never drops decode work; can't out-run the
     *               decoder). Select by never setting s->skipping (delete the drift test below).
     *   1 SKIP    : drop undecoded packets to the next keyframe, NO flush. LESS decode work when
     *               behind (resyncs to real time) and no freeze -- but the skipped refs are stale, so
     *               ghosting persists until the next NATURAL keyframe (rare here -> looks bad on this
     *               content). Select by removing the mobi_flush() call below (keep the skip logic).
     *   2 SKIP+FL : (CURRENT) drop undecoded packets to the keyframe, THEN flush -> clean picture at
     *               the cost of a brief freeze per resync. Best-looking on keyframe-sparse content.
     *
     * avtest (avtest/source/main.c, `int mode`) cycles all three LIVE with Y for on-hardware A/B.
     * NOTE: no mode speeds up steady-state decode. The real per-frame levers are elsewhere -- 16-bit
     * color (HQ off) + bottom-screen-off cut the Y2R/present cost every mode pays on every shown frame.
     * ==========================================================================================
     * CATCH-UP: if video has fallen > DRIFT_MAX pairs behind the audio clock, skip GOPs to the nearest
     * buffered keyframe at/before the audio position (never past it -> no freeze). */
    long long dpair = s->dpair;
    int apos_pair = (r3_apos >= 0) ? (int)(r3_apos / s->pair_dur) : -1;
    LightLock_Lock(&g_vqlk);
    while (r3_kfpc > 0 && r3_kfp[r3_kfph] < (int)dpair) { r3_kfph = (r3_kfph + 1) % R3_KFPN; r3_kfpc--; }
    int target  = (r3_kfpc > 0) ? r3_kfp[r3_kfph] : -1;
    LightLock_Unlock(&g_vqlk);
    int canskip = (apos_pair >= 0) && (target > (int)dpair) && (target <= apos_pair);
    int drift   = (apos_pair >= 0) ? apos_pair - (int)dpair : 0;
    const int DRIFT_MAX = s->old3ds ? 6 : 20;   /* Old-3DS: resync early+often (short ghost, avtest's value).
                                 * New-3DS: let the present drop-loop absorb spikes (it rarely skips anyway). */
    if (!s->skipping && canskip && drift > DRIFT_MAX) s->skipping = 1;
#ifdef LAB_AUTOPLAY
    { static u64 fs_t; if (g_lab_fskip > 0 && !s->skipping && r3_apos > 0 && r3_vqc > 2) {
        u64 now = osGetTime(); if (!fs_t) fs_t = now;
        if (now - fs_t > (u64)g_lab_fskip * 1000) { fs_t = now; s->skipping = 1; } } }
#endif
    if (s->skipping) {
        /* CLEAN catch-up: discard packets WITHOUT decoding until the queue head is a KEYFRAME, then
         * flush and resume decoding there. Never decode a P-frame against references we skipped --
         * that corrupts the whole GOP and the blockiness bleeds into the following calm scenes. The
         * cost is a brief freeze on the last clean frame, resolved the instant a keyframe lands. */
        if (r3_vqc == 0) { s->dpair = dpair + 1; return; }                 /* nothing buffered yet -> hold */
        if (r3_vq_head_is_kf()) { s->skipping = 0; r3_retire(s); g_yq_h = g_yq_n = 0; mobi_flush(s->ctx); }   /* FLUSH on resync (avtest mode 2,
                             * "looked best": clean picture + rare freezes, vs no-flush's persistent ghosting on
                             * this keyframe-sparse content). Matches the avtest degradation the user prefers. */
        else {
            /* one PAIR per step: two packets in 3D, one in 2D (2D dropped two frames per step but
             * counted one, so after a catch-up the picture ran ahead of its timestamps -- and of the sound) */
            int n, kf; int64_t ts; free(r3_vq_pop(&n, &ts, &kf)); if (s->is3d && r3_vqc > 0) free(r3_vq_pop(&n, &ts, &kf));
            s->dpair = dpair + 1; g_st_skipped++;
            return;
        }
    }

    /* PHASE 2: decode a pair, Y2R into the ring slot (inline -- off the present path now). */
    u64 _pt = svcGetSystemTick();
    int slot = (s->wr + r3_inflight()) % s->NB, n, kf, gotL = 0, gotR = 0; int64_t vts;
    AVPacket ap;
    uint8_t *p = r3_vq_pop(&n, &vts, &kf); ap.data = p; ap.size = n;
    int okL = (mobi_decode(s->ctx, s->fL, &gotL, &ap) >= 0 && gotL); free(p);
    if (dpair == 0 && r3_vorigin < 0) r3_vorigin = vts;
#ifdef LAB_AUTOPLAY
    if (g_lab_sync && okL) { const uint8_t *y = s->fL->data[0]; int ls = s->fL->linesize[0], sum = 0;
        for (int k = 0; k < 8; k++) sum += y[(20 + k * 25) * ls + 30 + k * 40];
        if (sum > 8 * 200) { sp_flash[sp_nf % 16] = vts; sp_nf = sp_nf + 1; } }
#endif
    if (g_yq_lf) r3_yq_mid();                     /* left eye converted meanwhile: the right converts during eye 2 */
    s->cur_us = vts;
    /* Old-3DS catch-up ELISION: a pair already behind the audio clock will be discarded unseen by
     * present, so decode it (references must stay perfect) but skip the Y2R + ring publish. Force a real
     * display if nothing's shown for 100ms so the picture keeps moving (~10fps) while catching up. */
    int elide = 0;
    if (s->old3ds && r3_apos >= 0) {
        int64_t this_ts = dpair * s->pair_dur;
        int stale = (this_ts + s->pair_dur < r3_apos);
        int starving = ((u32)osGetTime() - g_r3_last_present) >= 100;
        elide = stale && !starving;
        if (elide) g_st_elide++;
    }
    /* keep measuring all through the film: a scope feature can open on a 16:9 logo card, and
     * since bars only ever shrink, a wider shot arriving later corrects an early guess */
    { static int lbn = 0; if (okL && ++lbn >= 12) { lbn = 0; lb_sample(s->fL, s->W, s->H); } }
    if (g_yq_cap > 0) {                           /* queue mode: decode the pair, convert later */
        if (!s->is3d) { if (okL && !elide) r3_yq_push(s, s->fL, NULL, dpair * s->pair_dur, vts); }
        else if (r3_vqc > 0) {
            int64_t vts2; p = r3_vq_pop(&n, &vts2, &kf); ap.data = p; ap.size = n;
            int gotR = 0; int okR = (mobi_decode(s->ctx, s->fR, &gotR, &ap) >= 0 && gotR); free(p);
            if (okL && okR && !elide) r3_yq_push(s, s->fL, s->fR, dpair * s->pair_dur, vts);
        }
    } else if (!s->is3d) {
        if (okL && !elide) { r3_retire(s); slot = s->wr % s->NB;
                   g_y2r_start(s->fL, &r3_texL[slot], s->W, s->H);
                   r3_pend = slot; r3_pend_tex = &r3_texL[slot]; r3_pend_rts = dpair * s->pair_dur; r3_pend_bts = vts; }
    } else if (r3_vqc > 0) {
        /* eye routing: normally (first,second) = (L,R); after a seek that landed on a RIGHT
         * eye (pairs span block boundaries in some Nintendo muxes) the stream runs R,L,R,L --
         * route the first frame to the R texture so depth stays correct. */
        int startedA = 0;
        C3D_Tex *tA = NULL, *tB = NULL;
        if (okL && !elide) {             /* convert the first eye WHILE the second one decodes */
            r3_retire(s); slot = s->wr % s->NB;
            tA = s->eye_swap ? &r3_texR[slot] : &r3_texL[slot];
            tB = s->eye_swap ? &r3_texL[slot] : &r3_texR[slot];
            g_y2r_start(s->fL, tA, s->W, s->H); startedA = 1;
        }
        int64_t vts2; p = r3_vq_pop(&n, &vts2, &kf); ap.data = p; ap.size = n;
        int gotR = 0; int okR = (mobi_decode(s->ctx, s->fR, &gotR, &ap) >= 0 && gotR); free(p);
        if (startedA) {
            g_y2r_wait(tA);
            if (okR) {                    /* second eye: started now, retired later (overlaps the next pair) */
                g_y2r_start(s->fR, tB, s->W, s->H);
                r3_pend = slot; r3_pend_tex = tB; r3_pend_rts = dpair * s->pair_dur; r3_pend_bts = vts;
            }
        }
    }
    { long long _pd = svcGetSystemTick() - _pt; s->wk_dec += _pd; if (_pd > s->wk_dmax) s->wk_dmax = _pd; s->wk_n++; }
    s->dpair = dpair + 1;
}

static volatile u32 g_st_rdmax, g_st_rdslow;   /* reader: slowest read (ms), reads > 100 ms -- ring_stats */
static void r3_reader_thread(void *arg) {
    R3S *s = (R3S *)arg;
    while (s->run) {
        if (s->paused || g_ring_susp || s->done) { svcSleepThread(5000000LL); continue; }
        if (g_wl_req) { svcSleepThread(1000000LL); continue; }   /* a seek is waiting for the lock */
        LightLock_Lock(&g_rdlk);
        u64 _rt0 = svcGetSystemTick();
        int got = s->run && !s->paused ? r3_read_some(s, 8) : 0;
        {   u32 ms = (u32)((svcGetSystemTick() - _rt0) / (SYSCLOCK_ARM11 / 1000));   /* a read stall (network) */
            if (ms > g_st_rdmax) g_st_rdmax = ms;
            if (ms > 100) g_st_rdslow++; }
        LightLock_Unlock(&g_rdlk);
        if (!got) svcSleepThread(2000000LL);   /* queue/bank full: let the decoder and DSP catch up */
    }
}

#define LAND_CUT ((s->land_active && s->land_cancel) || g_wl_req)
static int r3_land(R3S *s, int64_t T, int slot, int64_t *lts_out) {
    MfxDemux *m = s->m; AVCodecContext *ctx = s->ctx;
    int64_t land_tgt = T;
    int exact = s->land_exact;
    do_seek(m, ctx, T);
    {   MfxPacket pk; int direct_kf = 0;
        for (int g = 0; g < 200 && !LAND_CUT; g++) {
            if (mfx_next_packet(m, &pk) != 1) break;
            if (m->streams[pk.stream_index].media_type != MFX_TYPE_VIDEO) continue;
            direct_kf = pk.keyframe; break;
        }
        if (!direct_kf && !LAND_CUT) {             /* sparse keyframes: last keyframe within 20 s before T */
            int64_t back = T - 20000000; if (back < 0) back = 0;
            do_seek(m, ctx, back);
            int64_t kf_marker = -1, cur_marker = m->ts;
            for (long g = 0; g < 60000 && !LAND_CUT; g++) {
                if (mfx_next_packet(m, &pk) != 1) break;
                if (m->ts != cur_marker) { if (m->ts > T) break; cur_marker = m->ts; }
                if (m->streams[pk.stream_index].media_type != MFX_TYPE_VIDEO) continue;
                if (pk.keyframe) kf_marker = cur_marker;
            }
            if (kf_marker >= 0) land_tgt = kf_marker;
            /* a forward skip whose keyframe is at/behind where it started would jump BACK (the 5 s
             * >> on a film with keyframes ~25 s apart): take the first keyframe after the target */
            if (kf_marker >= 0 && !exact && s->land_floor >= 0 && kf_marker <= s->land_floor && !LAND_CUT) {   /* one tap: exact below instead */
                do_seek(m, ctx, T);
                int64_t cm = m->ts; exact = 1;     /* none ahead (the film's last stretch): decode on to T */
                for (long g = 0; g < 60000 && !LAND_CUT; g++) {
                    if (mfx_next_packet(m, &pk) != 1) break;
                    if (m->ts != cm) { if (m->ts > T + 40000000) break; cm = m->ts; }
                    if (m->streams[pk.stream_index].media_type != MFX_TYPE_VIDEO) continue;
                    if (pk.keyframe) { land_tgt = cm; exact = 0; break; }
                }
            }
        }
    }
    if (LAND_CUT) return 0;
    do_seek(m, ctx, land_tgt);
    int64_t prime_from = land_tgt;
    s->eye_swap = 0;
    if (s->is3d) {                                  /* 3D eye parity: see the UI-thread seek */
        int64_t tgt = land_tgt; int rfirst = 0;
        double eye = (double)s->pair_dur * 0.5;
        for (int attempt = 0; ; attempt++) {
            int64_t land_ts = m->ts;
            MfxPacket pk; int64_t bt = m->ts; long cnt = 0; int nb = 0;
            int okc = 1, decided = 0;
            rfirst = 0;
            for (long g = 0; g < 1500 && nb < 4 && !decided && okc && !LAND_CUT; g++) {
                if (mfx_next_packet(m, &pk) != 1) break;
                if (m->streams[pk.stream_index].media_type != MFX_TYPE_VIDEO) continue;
                if (m->ts != bt) {
                    double fx = (double)(m->ts - bt) / eye;
                    long F = (long)(fx + 0.5);
                    double d = fx - (double)F; if (d < 0) d = -d;
                    if (d > 0.02) okc = 0;
                    else {
                        int step = (int)(cnt - F);
                        if (step == 1 || step == -1) { if (step == -1) rfirst = 1; decided = 1; }
                        else if (step != 0) okc = 0;
                    }
                    nb++; bt = m->ts; cnt = 0;
                }
                cnt++;
            }
            if (!rfirst || attempt >= 3 || LAND_CUT) break;
            tgt = land_ts - 1; if (tgt < 0) tgt = 0;
            do_seek(m, ctx, tgt);
        }
        if (LAND_CUT) return 0;
        s->eye_swap = rfirst;
        do_seek(m, ctx, tgt);
        prime_from = tgt;
    }
    /* prime: the landing keyframe pair into `slot`. Its time is exact: the block ts plus the video
     * packets before it in the block (a keyframe mid-block was stamped with the block start, and the
     * sound -- trimmed to this time -- would then start early) */
    MfxPacket pk; int64_t lts = T; int vseen = 0;
    int64_t vb_ts = -1; int vb_cnt = 0, eyes = s->is3d ? 2 : 1;
    for (int guard = 0; guard < 4000 && !LAND_CUT; guard++) {
        if (mfx_next_packet(m, &pk) != 1) break;
        if (m->streams[pk.stream_index].media_type != MFX_TYPE_VIDEO) continue;
        if (m->ts != vb_ts) { vb_ts = m->ts; vb_cnt = 0; }
        int in_blk = vb_cnt++;
        vseen++;
        if (s->is3d && !(vseen & 1)) continue;
        if (!pk.keyframe && vseen < 30) continue;
        lts = m->ts + (int64_t)(in_blk / eyes) * s->pair_dur;
        AVPacket ap; ap.data = pk.data; ap.size = pk.size; int gL = 0;
        if (!(mobi_decode(ctx, s->fL, &gL, &ap) >= 0 && gL)) continue;
        if (s->is3d) {
            int haveR = 0; MfxPacket pr;
            for (int g2 = 0; g2 < 8; g2++) { if (mfx_next_packet(m, &pr) != 1) break;
                if (m->streams[pr.stream_index].media_type == MFX_TYPE_VIDEO) { haveR = 1; vseen++;
                    if (m->ts != vb_ts) { vb_ts = m->ts; vb_cnt = 0; } vb_cnt++; break; } }
            int gR = 0;
            if (!haveR || !(mobi_decode(ctx, s->fR, &gR, &(AVPacket){ .data = pr.data, .size = pr.size }) >= 0 && gR)) continue;
        }
        /* EXACT (one 5 s tap, or nothing to land on ahead): the keyframe can be up to ~30 s before T --
         * decode on (references live, nothing shown) to the pair at T. ~0.6 s per second of film on an
         * Old 3DS in 3D; a new press cancels it. */
        if (exact) {
            while (lts + s->pair_dur <= T && !LAND_CUT) {
                int okp = 1; int64_t plts = -1;
                for (int e = 0; e < eyes && okp; e++) {
                    MfxPacket q;
                    for (;;) {
                        if (mfx_next_packet(m, &q) != 1) { okp = 0; break; }
                        if (m->streams[q.stream_index].media_type != MFX_TYPE_VIDEO) continue;
                        if (m->ts != vb_ts) { vb_ts = m->ts; vb_cnt = 0; }
                        int ib = vb_cnt++; vseen++;
                        if (e == 0) plts = m->ts + (int64_t)(ib / eyes) * s->pair_dur;
                        int gf = 0; mobi_decode(ctx, e ? s->fR : s->fL, &gf, &(AVPacket){ .data = q.data, .size = q.size });
                        break;
                    }
                }
                if (!okp) break;
                lts = plts;
            }
            if (LAND_CUT) return 0;
        }
        if (s->is3d) {
            C3D_Tex *tA = s->eye_swap ? &r3_texR[slot] : &r3_texL[slot];
            C3D_Tex *tB = s->eye_swap ? &r3_texL[slot] : &r3_texR[slot];
            g_y2r_start(s->fL, tA, s->W, s->H); g_y2r_wait(tA);
            g_y2r_start(s->fR, tB, s->W, s->H); g_y2r_wait(tB);
        } else { g_y2r_start(s->fL, &r3_texL[slot], s->W, s->H); g_y2r_wait(&r3_texL[slot]); }
        *lts_out = lts;
        /* the prime skipped this block's audio packets on its way to the pair: rewind the demuxer (no
         * decoder flush -- its references are the pair just decoded) so the reader feeds the audio
         * from here, and have it drop the video packets the prime already used. Without this the sound
         * started up to a block (~1 s) after the picture. */
        if (exact && lts > prime_from) {           /* decoded on: restart the reader at the landing's block,
                                                    * not ~30 s back at the keyframe (that replayed all its
                                                    * sound through the trim and the picture started late) */
            mfx_seek_time(m, vb_ts);
            s->vskip = vb_cnt;
        } else {
            mfx_seek_time(m, prime_from);
            s->vskip = vseen;
        }
        return 1;
    }
    return 0;
}
/* a preview still: the keyframe pair at the target's index landing -- fast (no keyframe hunt, no
 * eye-parity peek: those read seconds of file and made stills appear only after a long hold) */
static void r3_preview_one(R3S *s) {
    int seq = s->pv_req_seq; int64_t T = s->pv_req;   /* the newest target right now */
    s->pv_handled = seq;
    do_seek(s->m, s->ctx, T);
    int64_t mark = s->m->ts;
    if (mark == s->pv_mark) return;                   /* same landing as the still on screen */
    int slot = (s->pv_slot + 1) % 3;                  /* never the slot being shown */
    MfxPacket pk; int vseen = 0, got = 0;
    for (int g = 0; g < 600 && !got && !g_wl_req; g++) {
        if (mfx_next_packet(s->m, &pk) != 1) break;
        if (s->m->streams[pk.stream_index].media_type != MFX_TYPE_VIDEO) continue;
        vseen++;
        if (s->is3d && !(vseen & 1)) continue;
        if (!pk.keyframe) continue;
        AVPacket ap; ap.data = pk.data; ap.size = pk.size; int gL = 0;
        if (!(mobi_decode(s->ctx, s->fL, &gL, &ap) >= 0 && gL)) continue;
        if (s->is3d) {
            MfxPacket pr; int haveR = 0, gR = 0;
            for (int g2 = 0; g2 < 8; g2++) { if (mfx_next_packet(s->m, &pr) != 1) break;
                if (s->m->streams[pr.stream_index].media_type == MFX_TYPE_VIDEO) { haveR = 1; break; } }
            if (!haveR || !(mobi_decode(s->ctx, s->fR, &gR, &(AVPacket){ .data = pr.data, .size = pr.size }) >= 0 && gR)) break;
            g_y2r_start(s->fL, &r3_texL[slot], s->W, s->H); g_y2r_wait(&r3_texL[slot]);
            g_y2r_start(s->fR, &r3_texR[slot], s->W, s->H); g_y2r_wait(&r3_texR[slot]);
        } else { g_y2r_start(s->fL, &r3_texL[slot], s->W, s->H); g_y2r_wait(&r3_texL[slot]); }
        got = 1;
    }
    clearerr(s->m->f); s->m->eof = 0;
    if (got) {
        s->pv_mark = mark; s->pv_slot = slot; s->pv_done_slot = slot; s->pv_done_T = T;
        __sync_synchronize(); s->pv_done_seq++;
    }
}
static void r3_dec_thread(void *arg) {
    R3S *s = (R3S *)arg;
    while (s->run) {
        if (g_wl_req) { svcSleepThread(1000000LL); continue; }   /* a seek is waiting for the lock */
        if (s->pv_mode) {                                        /* seeking: stills, not playback */
            LightLock_Lock(&s->lock);
            int land = s->pv_mode && s->land_handled != s->land_seq;
            int landed = s->land_done_seq == s->land_seq && s->land_seq != 0 && !s->land_cancel;   /* waiting for main */
            int todo = land || (s->pv_mode && !landed && s->pv_handled != s->pv_req_seq);
            if (land) {
                int seq = s->land_seq; s->land_handled = seq;
                /* previews still queued from before the release are void: one running after the
                 * landing moved the demuxer back to the drag target (the sound then started there,
                 * seconds from the picture) and clobbered the decoder's references */
                s->pv_handled = s->pv_req_seq;
                int slot, ok; int64_t lts;
                if (s->lastop_ok && s->lastop_T == s->land_T) {      /* released on the still: already landed */
                    slot = s->lastop_slot; lts = s->lastop_lts; ok = 1;
                } else {
                    slot = (s->pv_slot + 1) % s->NB; lts = s->land_T;   /* the still (pv_slot) stays behind rd */
                    s->land_active = 1;
                    ok = r3_land(s, s->land_T, slot, &lts);
                    s->land_active = 0;
                    clearerr(s->m->f); s->m->eof = 0;
                    s->lastop_ok = 0;
                }
                s->land_ok = ok && !s->land_cancel; s->land_slot = slot; s->land_lts = lts;
                s->pv_handled = s->pv_req_seq;
                __sync_synchronize(); s->land_done_seq = seq;
            } else if (todo) r3_preview_one(s);
            LightLock_Unlock(&s->lock);
            if (!todo) LightEvent_Wait(&s->wake);
            continue;
        }
        LightLock_Lock(&s->lock);
        int ring_full = (s->wr + r3_inflight() - s->rd >= s->NB - 1);
        int wait = s->paused || g_ring_susp || (ring_full && (g_yq_cap == 0 || g_yq_n >= g_yq_cap))
                   || (s->done && r3_vqc == 0 && (g_yq_n == 0 || ring_full));
        int conv = g_yq_n > 0 && !ring_full;                 /* a queued pair can go into the ring */
        int starved = !wait && !conv && g_reader_on && r3_vqc < 2;    /* waiting on the reader, not on the ring */
        if (!wait && !starved) { u64 _b0 = svcGetSystemTick(); r3_produce(s); if (!s->paused) g_st_busy += svcGetSystemTick() - _b0; }
        else r3_retire(s);                     /* going idle: publish the in-flight frame first */
        LightLock_Unlock(&s->lock);
        if (starved) { svcSleepThread(1000000LL); continue; }
        if (wait) LightEvent_Wait(&s->wake);   /* nothing to do -> sleep until main pokes us */
    }
}

/* Embedded subtitles: a DATA stream beyond the seek index whose head frame is an SRT
 * (the remuxer packs the whole .srt as one frame). Found by scanning the first packets;
 * stashed to a scratch file and loaded through the normal SRT path -- sidecar files still
 * win, and the CC menu / encodings / toggle all behave exactly as with external tracks. */
static int g_emb_sub_found = 0;
static void embsub_scan(MfxDemux *m) {
    g_emb_sub_found = 0;
    int vid_seen = 0; MfxPacket pk;
    for (int guard = 0; guard < 400 && vid_seen < 40; guard++) {   /* subs live at the head */
        if (mfx_next_packet(m, &pk) != 1) break;
        int mt = m->streams[pk.stream_index].media_type;
        if (mt == MFX_TYPE_VIDEO) { vid_seen++; continue; }
        if (mt != MFX_TYPE_DATA || pk.size < 16) continue;
        int is_srt = 0, lim = pk.size < 300 ? pk.size : 300;
        for (int i = 0; i + 2 < lim; i++)
            if (pk.data[i] == '-' && pk.data[i + 1] == '-' && pk.data[i + 2] == '>') { is_srt = 1; break; }
        if (!is_srt) continue;                       /* e.g. the seek index frame */
        mkdir("sdmc:/moflex_player", 0777);
        FILE *o = fopen("sdmc:/moflex_player/.embedded.srt", "wb");
        if (o) { fwrite(pk.data, 1, pk.size, o); fclose(o); g_emb_sub_found = 1; }
        break;
    }
}

/* Rewind to the start of the block timestamped `blk` and say how many video packets to skip from
 * there to stand right after the `vin`-th video packet of that block. A seek by time can land a block
 * early (Nintendo muxes round block times) -- the packets of the blocks before it are counted in --
 * or late, then it starts further back. 0 = couldn't (the reader is left at blk's landing). */
static int rb_rewind(MfxDemux *m, int64_t blk, int vin, int *skip) {
    static const int64_t back[3] = { 0, 2000000, 6000000 };
    for (int a = 0; a < 3; a++) {
        int64_t from = blk - back[a]; if (from < 0) from = 0;
        mfx_seek_time(m, from);
        MfxPacket q; int pre = 0, ok = 0;
        for (int g = 0; g < 20000; g++) {
            if (mfx_next_packet(m, &q) != 1) break;
            if (m->ts == blk) { ok = 1; break; }        /* the block's first packet */
            if (m->ts > blk) break;                      /* landed past it */
            if (m->streams[q.stream_index].media_type == MFX_TYPE_VIDEO) pre++;
        }
        if (ok) { mfx_seek_time(m, from); *skip = pre + vin; return 1; }   /* the same landing again */
    }
    mfx_seek_time(m, blk); *skip = vin;
    return 0;
}

static MoflexResult moflex_play_ring(const char *path) {
    vol_load();
    FILE *f = media_fopen(path);
    if (!f) return MOFLEX_ERROR;
    trailer_probe(f);
    /* video version: the in-band one, or an alternate stored in the trailer (VID1). The choice
     * survives the in-place re-open a switch does (same path), and is saved per movie. */
    if (strcmp(g_vid_for, path)) { snprintf(g_vid_for, sizeof g_vid_for, "%s", path); g_vid_sel = vsel_peek(path); }
    g_vid_n = g_tra.present && g_tra.tvid_n > 0 ? 1 + g_tra.tvid_n : 0;
    if (g_vid_sel < 0 || g_vid_sel >= (g_vid_n > 0 ? g_vid_n : 1)) g_vid_sel = 0;
    g_vid_pend = -1; g_vid_req = 0;
    s64 vwin_base = 0, vwin_size = g_tra.payload_off;
    if (g_vid_sel > 0) { vwin_base = g_tra.tvid[g_vid_sel - 1].off; vwin_size = g_tra.tvid[g_vid_sel - 1].len; }
    MfxDemux m;
    int mo = g_tra.present ? mfx_open_window(&m, f, vwin_base, vwin_size)
                           : mfx_open_auto(&m, f, path);
    if (mo != 0 && g_vid_sel > 0) {      /* a broken alternate: fall back to the main version */
        g_vid_sel = 0; vwin_base = 0; vwin_size = g_tra.payload_off;
        mo = mfx_open_window(&m, f, vwin_base, vwin_size);
    }
    if (mo != 0) { fclose(f); return MOFLEX_ERROR; }
    int vi = -1, ai = -1;
    memset(g_atrk_name, 0, sizeof g_atrk_name); g_kstrk_n = 0;
    g_atrk_n = 0; g_atrk_sel = 0;   /* re-filled per file; subcfg_load below restores a saved choice */
    for (int i = 0; i < m.nb_streams; i++) {
        if (m.streams[i].media_type == MFX_TYPE_VIDEO && vi < 0) vi = i;
        if (m.streams[i].media_type == MFX_TYPE_AUDIO) {
            if (ai < 0) ai = i;
            if (g_atrk_n < ATRK_MAX) g_atrk_streams[g_atrk_n++] = i;
        }
    }
    if (vi < 0) { mfx_close(&m); fclose(f); return MOFLEX_ERROR; }
    int W = m.streams[vi].width, H = m.streams[vi].height;
    int arate = ai >= 0 ? m.streams[ai].sample_rate : 44100, chn = ai >= 0 ? m.streams[ai].channels : 2;
    int have_audio = (ai >= 0);
    if (!g_tra.present) embsub_scan(&m);   /* consumes head packets -> reopen for a clean start */
    else g_emb_sub_found = 0;
    mfx_close(&m);
    mo = g_tra.present ? mfx_open_window(&m, f, vwin_base, vwin_size)
                       : mfx_open_auto(&m, f, path);
    if (mo != 0) { fclose(f); return MOFLEX_ERROR; }
    int is3d = mfx_detect_stereo(&m);

    int64_t pair_dur = 40000;   /* per-displayed-frame period from the stream timebase */
    if (m.streams[vi].tb_den > 0) {
        int64_t pd = (int64_t)m.streams[vi].tb_num * 1000000 / m.streams[vi].tb_den;
        if (pd >= 16000 && pd <= 100000) pair_dur = pd;
    }
    if (is3d && m.tb_is_eye) pair_dur *= 2;   /* Nintendo declares the EYE rate: a pair lasts 2x */

    AVCodecContext ctx; memset(&ctx, 0, sizeof ctx);
    ctx.width = W; ctx.height = H; ctx.priv_data = calloc(1, mobi_ctx_size());
    g_yq_cap = 0; g_yq_h = g_yq_n = 0;
    {   bool isn = false; APT_CheckNew3DS(&isn);
        /* A/B TEST: queue off for Big Top streams (Killer Klowns fails on Old 3DS only, curl 27 + a
         * citro2d overflow; New 3DS -- no queue -- plays it). Local files keep the queue. */
#ifdef LAB_AUTOPLAY
        if (g_lab_noq) isn = true;   /* lab: run without the frame queue */
#endif
        if (!isn && strncmp(path, "bigtop:", 7)) {   /* Old 3DS: a frame queue in free heap, as deep as fits with room to spare */
            int fpp = is3d ? 2 : 1, cap = is3d ? 24 : 48;
#ifdef LAB_AUTOPLAY
            if (g_lab_yqcap >= 8) cap = g_lab_yqcap;   /* lab: try a deeper queue (the pool caps 3D at 58) */
            if (6 + fpp * (cap + 2) > 128) cap = (128 - 6) / fpp - 2;
#endif
            size_t fb = (size_t)W * H * 3 / 2 + 3 * 1024;
            /* a Big Top stream also needs heap for curl's requests: with 6 MB spare, curl failed with
             * CURLE_OUT_OF_MEMORY (bigtop_log) and playback starved -- streams keep 12 MB */
            size_t spare = (size_t)(strncmp(path, "bigtop:", 7) ? 6 : 12) * 1024 * 1024;
            while (cap >= 8) {
                void *probe = malloc((size_t)fpp * (cap + 2) * fb + spare);
                if (probe) { free(probe); break; }
                cap /= 2;
            }
            if (cap >= 8) { g_yq_cap = cap; mobi_npic = 6 + fpp * (cap + 2); }
        } }
    if (!ctx.priv_data || mobi_init(&ctx) != 0) { mobi_npic = 6; g_yq_cap = 0; free(ctx.priv_data); mfx_close(&m); fclose(f); return MOFLEX_ERROR; }
    mobi_npic = 6;                       /* read at init only; other engines keep the plain pool */
    mobi_opt = 0x1BDA5E | 0x08000000;   /* shipped fast path + missing-ref tolerance + SIMD residual (0x40) + FUSED
                             * transpose-free IDCT (0x08000000, bit-exact, ~3% faster decode -- binary-guided). NOTE: no pipeline --
                            * the decode THREAD gives the headroom the New-3DS pipeline used to, and the
                            * threaded producer decodes plain sequential frames (no L/R lag bookkeeping). */
    bool r3_isnew = false; APT_CheckNew3DS(&r3_isnew);
    if (!g_hq_loaded) { hq_load(); g_hq_loaded = 1; }   /* remember the viewer's HQ choice across launches */
    g_hq_avail = !r3_isnew;               /* the HQ button appears on Old-3DS only (New-3DS is always 24-bit) */
    /* Color depth. New-3DS: always 24-bit RGBA8 (kills gradient banding, decode has the headroom).
     * Old-3DS: 16-bit RGB565 by default -- half the texture size keeps the decode-ahead cushion deep and
     * Y2R fast, so strugglers stay smooth. The on-screen HQ button flips it to 24-bit RGBA8 when the
     * viewer wants the cleaner gradients on a movie that can afford it. */
    int r3_bpp = 4; GPU_TEXCOLOR r3_tf = GPU_RGBA8;
    if (!r3_isnew && !g_hq) { r3_bpp = 2; r3_tf = GPU_RGB565; }
    g_ring_apt_bpp = r3_bpp;
    AVFrame *fL = av_frame_alloc(), *fR = av_frame_alloc();

    const char *bn = strrchr(path, '/'); bn = bn ? bn + 1 : path;
    char title[200];
    const char *cia_title = cia_selection_title(path);
    if (cia_title) snprintf(title, sizeof title, "%s", cia_title);
    else {
        snprintf(title, sizeof title, "%s", bn);
        size_t L = strlen(title);
        if (L > 7 && !strcasecmp(title + L - 7, ".moflex")) title[L - 7] = 0;
        else if (L > 4 && !strcasecmp(title + L - 4, ".zip")) title[L - 4] = 0;
        else if (L > 4 && !strcasecmp(title + L - 4, ".cia")) title[L - 4] = 0;
    }
    subs_autoload(path);
    if (g_trsub_sel < 0 || g_trsub_sel >= g_tra.sub_n) g_trsub_sel = 0;
    if (g_nsubs == 0) {                                  /* sidecars win over embedded */
        if (g_tra.sub_n > 0) { open_status("Reading the subtitles..."); if (trsub_stash_f(f, path, g_trsub_sel)) subs_load(EMB_SRT); }
        else if (g_emb_sub_found) subs_load(EMB_SRT);
    }

    /* CLEAN gfx re-init, exactly like the standalone avtest that renders smoothly on Old 3DS. The app
     * leaves the screens configured for its SOFTWARE UI (console on the bottom + a custom framebuffer
     * format); citro2d rendering into that garbled state is what produced the comb/doubled screens.
     * Tear it all down and gfxInitDefault() fresh so citro2d owns a known-good state (the app re-inits
     * its own console after moflex_play() returns, so this is safe). Restored the same way on exit. */
    status_off();
    gfxExit();
    gfxInitDefault();
    /* Freshly allocated framebuffers hold GARBAGE, and the GPU setup below takes long enough for it
     * to flash on screen (the brief bottom-screen glitch on open). Black out both buffers of both
     * screens FIRST, before anything slow runs. */
    for (int fb = 0; fb < 2; fb++) {
        u16 fw = 0, fh = 0; u8 *p;
        p = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fw, &fh);  if (p) memset(p, 0, (size_t)fw * fh * 3);
        p = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &fw, &fh); if (p) memset(p, 0, (size_t)fw * fh * 3);
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();   /* paced: unpaced swaps here crashed gsp */
    }
    /* Register the suspend hook NOW, before the seconds-long GPU/Y2R/audio setup: HOME or sleep
     * during that window used to suspend with our state half-built (black screens / gsp faults).
     * The hook's fields start disarmed (w=0 -> no Y2R handling) and are armed as resources come up. */
    g_ring_apt_w = 0; g_ring_apt_audio = 0; g_ring_apt_playing = 1;
    aptHook(&g_ring_apt_cookie, mp_ring_apt_hook, NULL);
    /* GPU setup. On the Old 3DS the (unpinned) linear heap can be too small for citro3d's command
     * buffer or the screen targets -- and a FAILED C3D_Init followed by C2D drawing is a write to an
     * unmapped target (the "data abort / write / translation section" crash). Check every step and
     * fall back to the classic (no-GPU) path instead of faulting. */
    gfxSet3D(is3d);
    if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE)) {
        aptUnhook(&g_ring_apt_cookie);
        gfxSet3D(false); av_frame_free(&fL); av_frame_free(&fR);
        mobi_close(&ctx); free(ctx.priv_data); mfx_close(&m); fclose(f);
        return MOFLEX_FALLBACK;
    }
    if (!C2D_Init(SUB_C2D_OBJECTS)) {   /* unchecked before: silent no-op draws = dark screens */
        aptUnhook(&g_ring_apt_cookie);
        gpu_park_program(); C3D_Fini();
        gfxSet3D(false); av_frame_free(&fL); av_frame_free(&fR);
        mobi_close(&ctx); free(ctx.priv_data); mfx_close(&m); fclose(f);
        return MOFLEX_FALLBACK;
    }
    C2D_Prepare();
    C3D_RenderTarget *topL = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    C3D_RenderTarget *topR = C2D_CreateScreenTarget(GFX_TOP, GFX_RIGHT);
    C3D_RenderTarget *bot  = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    if (!topL || !topR || !bot) {
        aptUnhook(&g_ring_apt_cookie);
        gpu_park_program(); C2D_Fini(); C3D_Fini(); gfxSet3D(false);
        av_frame_free(&fL); av_frame_free(&fR);
        mobi_close(&ctx); free(ctx.priv_data); mfx_close(&m); fclose(f);
        return MOFLEX_FALLBACK;
    }

    /* services for the panel controls (same as the classic path): battery level + bottom-screen backlight */
    ptmuInit(); g_mcu_ok = R_SUCCEEDED(mcuHwcInit()); g_batt_pct = -1; g_batt_next = 0;
    g_lcd_ok = R_SUCCEEDED(gspLcdInit()); g_screen_off = 0;
    pq_load();               /* picture settings are global, not per movie */

    /* grow the pair ring until the linear heap is nearly spent (reserve audio bank + GPU slack) */
    Tex3DS_SubTexture sub = { (u16)W, (u16)H, 0.0f, 1.0f, (float)W / GT_W, 1.0f - (float)H / GT_H };
    const size_t R3_RESERVE = (size_t)(R3_AWB * R3_ABUF * chn * 2) + (2u << 20);
    int NB = 0;
    for (; NB < R3_NB_MAX; NB++) {   /* 2D: one texture per slot -> twice the bank depth */
        if (linearSpaceFree() < (size_t)((is3d ? 2 : 1) * GT_W * GT_H * r3_bpp) + R3_RESERVE) break;
        if (!C3D_TexInit(&r3_texL[NB], GT_W, GT_H, r3_tf)) break;
        if (is3d) {
            if (!C3D_TexInit(&r3_texR[NB], GT_W, GT_H, r3_tf)) { C3D_TexDelete(&r3_texL[NB]); break; }
            C3D_TexSetFilter(&r3_texR[NB], GPU_LINEAR, GPU_LINEAR);
            r3_imgR[NB] = (C2D_Image){ &r3_texR[NB], &sub };
        } else r3_imgR[NB] = (C2D_Image){ &r3_texL[NB], &sub };   /* never drawn flat, but never dangling */
        C3D_TexSetFilter(&r3_texL[NB], GPU_LINEAR, GPU_LINEAR);
        r3_imgL[NB] = (C2D_Image){ &r3_texL[NB], &sub };
    }
    /* Not enough linear heap for a usable ring on this console -> tear down and let the caller run the
     * classic path (which needs no GPU ring). This is what prevented the `wr % NB` divide-by-zero fault. */
    if (NB < 2) {
        aptUnhook(&g_ring_apt_cookie);
        for (int i = 0; i < NB; i++) { C3D_TexDelete(&r3_texL[i]); if (is3d) C3D_TexDelete(&r3_texR[i]); }
        subtex_free();
    subtex_free();
        gpu_park_program(); C2D_Fini(); C3D_Fini();
        gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES); gfxSetScreenFormat(GFX_BOTTOM, GSP_RGB565_OES); gfxSet3D(false);
        av_frame_free(&fL); av_frame_free(&fR);
        mobi_close(&ctx); free(ctx.priv_data); mfx_close(&m); fclose(f);
        return MOFLEX_FALLBACK;
    }
    if (!g_y2r_init(W, H, r3_bpp)) {   /* y2r wedged/unavailable: classic path has a software blit */
        aptUnhook(&g_ring_apt_cookie);
        for (int i = 0; i < NB; i++) { C3D_TexDelete(&r3_texL[i]); if (is3d) C3D_TexDelete(&r3_texR[i]); }
        subtex_free();
    subtex_free();
        gpu_park_program(); C2D_Fini(); C3D_Fini();
        gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES); gfxSetScreenFormat(GFX_BOTTOM, GSP_RGB565_OES); gfxSet3D(false);
        av_frame_free(&fL); av_frame_free(&fR);
        mobi_close(&ctx); free(ctx.priv_data); mfx_close(&m); fclose(f);
        return MOFLEX_FALLBACK;
    }
    for (int t = 0; t < g_atrk_n && t < ATRK_MAX; t++) snprintf(g_atrk_lbl[t], 4, "A%d", t + 1);
    if (g_atrk_n > 0 && g_tra.lang_main[0]) snprintf(g_atrk_lbl[0], 4, "%s", g_tra.lang_main);
    for (int k = 0; g_tra.present && k < g_tra.taud_n && g_atrk_n < ATRK_MAX; k++) {
        if (g_tra.taud[k].pkts == 0) continue;
        if (g_tra.taud[k].lang[0]) snprintf(g_atrk_lbl[g_atrk_n], 4, "%s", g_tra.taud[k].lang);
        else snprintf(g_atrk_lbl[g_atrk_n], 4, "A%d", g_atrk_n + 1);
        g_atrk_streams[g_atrk_n++] = -1 - k;    /* -1-k = trailer track k (Audio Track 2, 3, ...) */
    }
    def_pick_audio();     /* no saved track: the viewer's preferred language, when the file has it */
    /* the builder's default audio for this video version ('VAU0'): on a file's first play and right
     * after the viewer switches versions -- their own pick in SOUND stays free after that */
    if ((g_cfg_fresh || g_vid_switched) && g_vid_n > 1 && g_vid_sel < g_tra.vaud_n) {
        int t = (int)g_tra.vaud[g_vid_sel] - 1;
        if (t >= 0 && t < g_atrk_n) g_atrk_sel = t;
    }
    g_vid_switched = 0;
    def_apply_subs(g_atrk_n > 0 && g_atrk_sel < ATRK_MAX ? g_atrk_lbl[g_atrk_sel] : g_tra.lang_main);
    if (g_atrk_n > 1) {   /* dual audio: honor this movie's saved track (subcfg, loaded above) */
        if (g_atrk_sel < 0 || g_atrk_sel >= g_atrk_n) g_atrk_sel = 0;
        if (g_atrk_streams[g_atrk_sel] >= 0) {
            ai = g_atrk_streams[g_atrk_sel];
            arate = m.streams[ai].sample_rate; chn = m.streams[ai].channels;
        } else {                            /* trailer track selected: audio reads from the tail */
            tra_aud_select(-1 - g_atrk_streams[g_atrk_sel]);
            arate = (int)g_tra.aud_rate; chn = g_tra.aud_chn;
            have_audio = 1;
        }
    }
    int use_trailer_audio = (g_atrk_n > 0 && g_atrk_sel < g_atrk_n && g_atrk_streams[g_atrk_sel] < 0);
    if (have_audio) { r3_audio_setup(arate, chn); if (!r3_aok) have_audio = 0; }   /* alloc failed -> wall-clock */
    /* the hook was registered right after gfx init; now that Y2R/audio are up, arm its fields */
    g_ring_apt_w = W; g_ring_apt_h = H; g_ring_apt_bpp = r3_bpp;
    g_ring_apt_audio = have_audio; g_ring_apt_playing = 1;
    lb_reset();                          /* bars are a property of THIS film */

    C2D_TextBuf sbuf = C2D_TextBufNew(256), tmbuf = C2D_TextBufNew(48);
    C2D_Text ttitle, thint, ttime;
    C2D_TextParse(&ttitle, sbuf, title); C2D_TextOptimize(&ttitle);
    C2D_TextParse(&thint, sbuf, "A pause  <>seek  ^v vol  SELECT subs  B back"); C2D_TextOptimize(&thint);
    C2D_TextParse(&ttime, tmbuf, " "); C2D_TextOptimize(&ttime);
    C2D_TextBuf subbuf = C2D_TextBufNew(512), subbufT = C2D_TextBufNew(512);
    u32 black = C2D_Color32(0, 0, 0, 255), subcol = C2D_Color32(255, 255, 255, 255), subout = C2D_Color32(0, 0, 0, 255);

    MoflexResult result = MOFLEX_QUIT_BACK;
    /* ring: wr = pairs banked (monotonic), rd = pairs presented; slot = idx % NB.
     * rts[slot] = that pair's content-time (us) for the audio-master present. */
    int rd = 0;
    int *ready = r3_ready; int64_t *rts = r3_rts, *bts = r3_bts;   /* off-stack (see decl) */
    memset(ready, 0, sizeof r3_ready);
    int64_t last_bts = 0;
    int playing = 1, gated = 0, last_shown = -1, dirty = 1;
    /* citro3d double-buffers each render target, so ONE repaint refreshes one of the two buffers
     * and the other still holds the previous pair. Playing hides this -- every frame repaints
     * both in turn -- but a PAUSED repaint leaves the display alternating between the new picture
     * and the stale one, which the panel interleaves as doubled lines. Every dirty repaint
     * therefore runs twice. */
    int dirty2 = 0;
    /* pre-roll depth, clamped to a small ring. A Big Top stream banks the ring nearly full first
     * (~1 s on an Old 3DS): starting on 8 pairs (a third of a second) let the first network
     * stalls -- up to 1.2 s in ring_stats -- show as skips until the bank caught up */
    const int PRIME = g_live_mode && NB > 6 ? 6           /* live: about a third of a second */
                    : !strncmp(path, "bigtop:", 7) && NB > 4 ? NB - 2
                    : (NB >= 16) ? 8 : (NB > 2 ? NB / 2 : 1);
    int64_t cur_us = 0, dur_us = m.duration_us, seek_to_us = 0; int want_seek = 0;
    int scrubbing = 0; int64_t scrub_us = 0;   /* touch-drag on the bar: preview while held, seek on release */
    int tseek = 0, tseek_hold = 0;             /* touch rewind (-1) / fast-forward (+1) held */
    /* SEEK PREVIEW (the official player's feel): from the moment a seek control is touched until it is
     * let go nothing plays -- the decoder, reader and audio are held once, and the top screen shows a
     * still of the nearest keyframe to the target, refreshed as the target moves. The UI never waits
     * on a seek; the real seek runs once, on release, with the threads already held. */
    int pv_hold = 0, pv_seen = 0, landing = 0, pv_had_still = 0; int64_t pv_tgt = -1;
    int64_t pv_disp = 0;   /* where the seek is going: the panel shows this from first touch to playback */
    int pv_wait = 0;       /* landed, waiting for sound + picture to start: still show pv_disp */
    /* seek sync log (sdmc:/moflex_player/seek_debug.txt): per seek, the landing and the A/V error
     * measured ~3 s into playback -- to find a sync offset after seeks */
    int64_t sd_lts = 0, sd_T = 0; u64 sd_at = 0; int sd_pend = 0, sd_kind = 0;
    u64 sd_land_t = 0; long sd_shown0 = 0; int sd_stuck_logged = 0;   /* "no new frame 2 s after a landing" */
    int vol_drag = 0;                           /* touch-drag on the volume slider (applies live) */
    int resume_exact = 0;                       /* resume only: decode forward to the EXACT saved second */
    int seek_user = 0;                          /* the pending seek is the viewer's (watching together: the party's too) */
    g_submenu = 0; g_sub_sel = 0;               /* subtitle menu starts closed */
    g_kit_fmt_row = g_live_fmt >= 0;            /* live stream: VIDEO gets the Format row */
    if (g_kit_fmt_row) { g_kit_fmt = g_live_fmt; g_kit_fmt_changed = 0; }
    if (g_live_mode) mirror_set_mode(g_live_fmt < 0 ? 0 : g_live_fmt);
    u64 mir_t = 0; int mir_n = 0;               /* mirroring: pictures shown per second */
    g_kit_fmt_pend = -1;
    g_touch_locked = 0; g_lock_toast = 0; g_backlight_on = 1;   /* touch unlocked, backlight on */
    int64_t rpos = resume_load(path), last_save = 0;
    if (rpos > 3000000 && (dur_us <= 0 || rpos < dur_us - 10000000)) { seek_to_us = rpos; want_seek = 1; last_save = rpos; resume_exact = 1; }
    int vol_dirty = 0, save_pend = 0, save_delay = 0;
    float vol_applied = g_vol; u64 vol_changed_at = 0;
    char last_ts[64] = "";
    u64 r3_wall0 = 0; int r3_wallset = 0;                 /* fallback real-time clock when no audio */
    u64 pause_wall = 0;                                   /* when the pause began (clock re-anchor on resume) */
    RingSub rsb, rst;                                     /* the bottom (dialogue) and top (signs) blocks */
    ring_sub_init(&rsb, subbuf, &g_stx[0], 0);
    ring_sub_init(&rst, subbufT, &g_stx[1], 1);

    /* profiler + CADENCE METER (v2/v3 = frames held 2/3 refreshes = good; bad = held 1 or 4+ = judder) */
    u64 pf_dec = 0, pf_y2r = 0, pf_gpu = 0, pf_idle = 0, pf_rd = 0, pf_dmax = 0, pf_rdmax = 0; int pf_n = 0; char pf_str[80] = "";
    #define PF_MS(t) ((double)(t) * 1000.0 / SYSCLOCK_ARM11)
    u64 cad_last = 0; int cad_v2 = 0, cad_v3 = 0, cad_vx = 0;
    /* DISPLAY LOCK. Frames are scheduled by counting LCD refreshes (C3D_FrameCounter), not by
     * comparing a clock to their timestamps: the clock read wobbles by the draw time (worse on Old
     * 3DS), and the LCD runs at 59.83 Hz, so 23.976 fps is 2.4954 refreshes a frame, not 2.5 -- the
     * 3,2 pattern slipped every ~9 s. Both showed as a hitch in long smooth pans. When the frame rate
     * is within 0.6% of a whole or half number of refreshes, that number is used and the audio speed
     * is trimmed to match; otherwise (25 fps) the true ratio, spread as evenly as refreshes allow.
     * A/V sync is held by nudging the audio speed (at most +-0.4%, inaudible). */
    const double VL_HZ = 59.8261;
    double vl_k = VL_HZ * (double)pair_dur / 1e6, vl_vk = vl_k;
    {   double h = floor(vl_k * 2.0 + 0.5) / 2.0;
        if (h >= 1.0 && fabs(vl_k / h - 1.0) < 0.006) vl_vk = h; }
    const float vl_speed = (float)(vl_k / vl_vk);   /* audio speed that matches the locked video rate */
    if (have_audio) r3_set_aspeed(vl_speed);        /* once, before any sound: no rate change mid-play */
    int vl_on = 0; u32 vl_base_vb = 0; int64_t vl_base_n = 0; double vl_err = 0; int vl_cnt = 0;
    int vl_prevhold = 0; long st_slip = 0;
    long st_drop = 0; u64 st_starve_ticks = 0, st_starve_t0 = 0; g_st_rdmax = 0; g_st_rdslow = 0;
    g_st_elide = g_st_yqstale = g_st_skipped = 0; g_st_busy = 0;
    g_panel_max = 0; g_upl_max = 0;
    mb_drop(); g_mb_menu = -1;
    g_t_pfull = g_t_pstrip = g_t_menu = g_t_rebake = g_t_vsave = 0; g_n_pfull = g_n_pstrip = g_n_menu = g_n_vsave = 0;
    /* session totals, written to sdmc:/moflex_player/ring_stats.txt when playback ends */
    long st_v2 = 0, st_v3 = 0, st_vx = 0, st_stut = 0, st_shown = 0, st_decn = 0; long long st_dec = 0, st_dmax = 0;
    u64 st_maxgap = 0, st_t0 = osGetTime();
    const double VS_MS = 1000.0 / 59.834;   /* 3DS top-screen refresh period (~16.71ms) */

    /* ---- start the DECODE THREAD (producer). It fills the ring; this (main) thread only presents. ---- */
    R3S s; memset(&s, 0, sizeof s);
    s.m = &m; s.ctx = &ctx; s.fL = fL; s.fR = fR;
    r3_vq_pair = is3d ? 2 : 1; r3_vorigin = -1;
    s.W = W; s.H = H; s.is3d = is3d; s.NB = NB; s.have_audio = have_audio; s.old3ds = !r3_isnew;
    s.aidx = ai;
    s.trf = NULL; s.tr_cur = 0; s.tr_active = 0;
    if (use_trailer_audio) {
        s.trf = media_fopen(path);
        if (s.trf) { s.tr_active = 1; s.aidx = -2; }   /* -2: no in-band stream feeds the DSP */
    }
    g_panel_cheap = !r3_isnew;   /* lighten the software panel on Old-3DS to free decode CPU */
    s.pair_dur = pair_dur; s.dur_us = dur_us; s.run = 1;
    s.paused = want_seek ? 1 : 0;   /* if resuming, stay paused until the seek/prime below sets us up */
    LightLock_Init(&s.lock); LightEvent_Init(&s.wake, RESET_ONESHOT);
    /* THREAD ONLY ON NEW-3DS. Old-3DS is memory-bandwidth-bound (proven): a second core decoding while
     * the main core presents just contends on the bus and DOUBLES decode time (d52 -> d91). So Old-3DS
     * decodes INLINE on the main thread (single-threaded, like before) -- no worker. */
    /* ONE STRUCTURE FOR BOTH CONSOLES: a producer thread decodes, this thread presents + runs the UI.
     * New-3DS: producer on the free core 2, above us. Old-3DS: producer on core 0 BELOW us -- the UI
     * thread sleeps on the refresh between presents, so the producer gets every spare cycle on the SAME
     * core (no second-core bus contention, the old reason Old-3DS decoded inline), and a due frame is
     * always presented on time instead of waiting for a whole pair to decode (measured in the lab:
     * Kung Fury 15.6 -> 24 pairs/s together with the Y2R overlap and synced draw). */
    int threaded = 1;
    r3_pend = -1;
    r3_locks_init();
    Thread dthr = 0, rthr = 0;
    g_reader_on = 0;
    {   /* reader on core 1 (the syscore) FIRST, so the producer never reads inline alongside it;
         * never lower a core-1 limit the Big Top fetcher already raised */
        u32 lim = 0; APT_GetAppCpuTimeLimit(&lim);
        if (lim < 30) APT_SetAppCpuTimeLimit(30);
        rthr = threadCreate(r3_reader_thread, &s, 32 * 1024, 0x18, 1, false);
        g_reader_on = rthr ? 1 : 0;
    }
    {
        s32 dprio = 0x30; svcGetThreadPriority(&dprio, CUR_THREAD_HANDLE);
        dthr = r3_isnew ? threadCreate(r3_dec_thread, &s, 128 * 1024, dprio - 1, 2, false)
                        : threadCreate(r3_dec_thread, &s, 128 * 1024, dprio + 1, 0, false);
        if (!dthr) threaded = 0;   /* couldn't create the thread -> fall back to inline decode */
    }
    g_ring_susp = 0;
    g_ring_lock = threaded ? &s.lock : NULL;   /* the suspend hook drains the worker through these */
    g_ring_s = &s;
    g_ring_wake = threaded ? &s.wake : NULL;
    #define WORKER_LOCK()   do { g_wl_req = 1; if (threaded) LightLock_Lock(&s.lock); LightLock_Lock(&g_rdlk); g_wl_req = 0; r3_retire(&s); } while (0)   /* pause the worker + reader for a seek (and finish the in-flight conversion) */
    #define WORKER_UNLOCK() do { LightLock_Unlock(&g_rdlk); if (threaded) { LightLock_Unlock(&s.lock); LightEvent_Signal(&s.wake); } } while (0)
    /* play or pause as the party says (the same bookkeeping as A) */
    #define RING_SET_PLAY(p) do { if ((p) != playing) { \
            playing = (p); if (have_audio) ndspChnSetPaused(0, !playing); \
            if (!playing) pause_wall = osGetTime(); \
            else { r3_last = 0; if (r3_wallset) r3_wall0 += osGetTime() - pause_wall; } \
            s.paused = !playing; if (playing) LightEvent_Signal(&s.wake); \
            save_pend = !playing; save_delay = 30; } } while (0)

    /* paint a clean loading screen NOW: the ring build + pre-roll take a few seconds on Old 3DS, and
     * without this the freshly gfxInitDefault'd framebuffers show garbage (the "corrupt bottom, looks
     * hung on open"). Black video + the UI panel so it reads as loading, not crashed. */
    for (int fpre = 0; fpre < 2; fpre++) {   /* both back buffers */
        C3D_FrameBegin(0);
        C2D_TargetClear(topL, black); C2D_SceneBegin(topL);
        C2D_TargetClear(topR, black); C2D_SceneBegin(topR);
        g_panel_sw(bot, title, 0, dur_us, 1);   /* release-style panel via texture (matches the shipped UI) */
        C3D_FrameEnd(0);
    }

    u32 cut_kd = 0;                       /* the press that dropped a seek, handled this frame */
    g_open_busy = 0;                      /* the film is open: B is the loop's own from here */
    u64 st_play_ms = 0, st_play_t = 0;   /* time actually playing (not loading/seeking/paused) */
    while (aptMainLoop()) {
        {   u64 now_ = osGetTime();                 /* count wall time only while frames are flowing */
            if (playing && gated && st_play_t) st_play_ms += now_ - st_play_t;
            st_play_t = now_; }
        hidScanInput();
        u32 kd = hidKeysDown() | cut_kd, kh = hidKeysHeld();
        touchPosition tp; hidTouchRead(&tp);
        if (cut_kd & KEY_TOUCH) { tp = g_seek_cut_tp; kh |= KEY_TOUCH; }   /* the tap that dropped a seek */
        cut_kd = 0;
#ifdef LAB_AUTOPLAY
        {   static u64 ff_t0, ff_next, ff_log; static int64_t ff_before;
            if (g_lab_ff > 0 && g_lab_ffn < 4 && (gated || ff_t0)) {
                u64 nw = osGetTime();
                if (!ff_t0) { ff_t0 = nw; ff_next = nw + (u64)g_lab_ff * 1000; ff_log = 0; }
                if (g_lab_ffp && !ff_log && playing && gated && nw + 1000 >= ff_next) { kd |= KEY_A; kh |= KEY_A; }
                else if (!ff_log && nw >= ff_next && gated) { ff_before = cur_us; kd |= KEY_RIGHT; kh |= KEY_RIGHT; ff_log = nw + 12000; }
                else if (ff_log && nw >= ff_log) {
                    g_lab_ffl[g_lab_ffn][0] = ff_before / 1000; g_lab_ffl[g_lab_ffn][1] = cur_us / 1000;
                    g_lab_ffl[g_lab_ffn][2] = dur_us / 1000; g_lab_ffl[g_lab_ffn][3] = playing; g_lab_ffl[g_lab_ffn][4] = g_lab_landms; g_lab_ffn++;
                    if (g_lab_ffp && !playing) { kd |= KEY_A; kh |= KEY_A; }   /* resume for the next round */
                    ff_log = 0; ff_next = nw + (u64)g_lab_ff * 1000;
                } } }
#endif
        /* Lid watchdog: with sleep denied (background downloads) closing the lid doesn't sleep --
         * the movie keeps playing dark -- and reopening fires NO wake event, so a missed system
         * relight leaves both LCDs black with the audio running. Force them on at closed->open. */
        {
            static u64 s_lid_t; static int s_lid_closed = -1;
            u64 lnow = osGetTime();
            if (lnow - s_lid_t >= 500) {
                s_lid_t = lnow;
                u8 shell = 1;
                if (R_SUCCEEDED(ptmuInit())) { PTMU_GetShellState(&shell); ptmuExit(); }
                if (s_lid_closed == 1 && shell != 0) {
                    if (g_lcd_ok) GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH);
                    else if (R_SUCCEEDED(gspLcdInit())) { GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH); gspLcdExit(); }
                    g_screen_off = 0; g_backlight_on = 1; g_idle_dark = 0; g_top_on = 1; dirty = 1;
                }
                s_lid_closed = (shell == 0) ? 1 : 0;
            }
        }
        g_ring_apt_playing = playing;   /* so the suspend hook resumes audio only if we were playing */
        if (g_ring_apt_redraw) {        /* back from HOME/sleep: the suspend hook turned 3D OFF for the
                                         * applet -- re-enable it (this was never consumed: 3D stayed
                                         * flat after lid close/HOME until the movie was re-entered) */
            g_ring_apt_redraw = 0;
            gfxSet3D(is3d);
            dirty = 1;
        }

        /* L+R together toggles the FULL lock: touch AND every button are dead while locked; only
         * pressing L+R again unlocks. (L alone used to lock touch-only, but stray button presses
         * were just as much of a problem in a pocket/bag.) */
        wake_swallow(&kd, &kh);                 /* back from HOME: the returning press does nothing */
        if (!mirror_pad() && (kh & KEY_L) && (kh & KEY_R) && (kd & (KEY_L | KEY_R))) {   /* (PAD: L+R are the game's) */
            g_touch_locked = !g_touch_locked; g_lock_toast = 0; dirty = 1; kd = 0; kh = 0;
        }
        if (g_touch_locked) {
            if (kd) { if (g_lock_toast == 0) dirty = 1; g_lock_toast = 90; }   /* any attempt -> flash WHY nothing responds */
            kd = 0; kh = 0;                             /* fully inert (dark screen stays dark too) */
        }

        /* Dark bottom screen: ANY button wakes it; touching wakes it too. A touch on the dark
         * screen NEVER reaches the (invisible) controls. */
        if (g_screen_off) {
            /* L/R never wake it: they're the lock combo, and its first key would light the screen
             * before the second key completes the lock */
            if (kd & ~(KEY_TOUCH | KEY_L | KEY_R)) { g_screen_off = 0; dirty = 1; kd = 0; }   /* button woke it */
            else if (kd & KEY_TOUCH) { g_screen_off = 0; dirty = 1; }                          /* touch woke it */
            kd &= ~KEY_TOUCH; kh &= ~KEY_TOUCH;          /* touch on a dark screen drives no control */
        }

        if (g_lock_toast > 0 && --g_lock_toast == 0) dirty = 1;   /* repaint when it goes, not every frame */

        play_idle(playing, kd, kh, &dirty);   /* paused and left alone: both screens off */

        /* reconcile the physical backlight: on unless the user darkened it -- and even then, briefly on
         * to show the touch-locked toast so they can read why touch isn't waking it. */
        if (g_lcd_ok) {
            int on = (!g_screen_off) || (g_lock_toast > 0);
            if (on != g_backlight_on) { if (on) GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
                                        else GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM); g_backlight_on = on; }
        }

        if (g_submenu) {                       /* subtitle menu owns input while open; movie plays on */
            int sm_was = g_submenu;
            submenu_input(kd, kh, tp, is3d, path);
            /* repaint on input only (held arrows repeat, a finger may drag); the menu texture is
             * reused otherwise, and new film frames still present on their own */
            /* a resting stylus repainted the whole menu (~20 ms on an Old 3DS) every frame it stayed
             * down: only a touch that MOVES repaints (a drag still follows the finger) */
            static int sm_tx = -1, sm_ty = -1;
            int tmoved = 0;
            if (kh & KEY_TOUCH) {
                if (sm_tx < 0 || abs(tp.px - sm_tx) > 1 || abs(tp.py - sm_ty) > 1) tmoved = 1;
                sm_tx = tp.px; sm_ty = tp.py;
            } else sm_tx = sm_ty = -1;
            /* a held arrow repeats every 3rd frame (after a delay): repaint at that rhythm and once on
             * release, not every frame -- each repaint is ~20 ms of an Old 3DS's decode thread */
            static int arrow_n = 0; int arrow_due = 0;
            if (kh & (KEY_LEFT | KEY_RIGHT | KEY_UP | KEY_DOWN)) { if (++arrow_n % 3 == 0) arrow_due = 1; }
            else { if (arrow_n) arrow_due = 1; arrow_n = 0; }
            /* playing: the menu is re-rendered in a spare refresh and the next film frame shows it --
             * a forced pass here only re-showed the OLD menu texture, at the cost of synced frames
             * on the decode thread (two per press: quick moves through a list stuttered the film) */
            if (kd || arrow_due || tmoved || g_submenu != sm_was) {
                g_sub_redraw = 1;
                if (!playing || !g_submenu || g_submenu != sm_was) dirty = 1;   /* paused / opened / closed: now */
            }
            if (g_vid_req) {
                /* Version row in VIDEO: another demux window, possibly another stream layout --
                 * re-open in place, exactly like HQ (resume puts it back where it was) */
                g_vid_req = 0; g_vid_switched = 1; subcfg_save(path); resume_save_us(path, cur_us);
                result = MOFLEX_REPLAY; break;
            }
            if (g_hq_req) {
                /* HQ row in VIEW: the ring's texture format is fixed at init, so the film has to
                 * be re-opened for a colour-depth change to take -- resume puts it back in place. */
                g_hq_req = 0; g_hq = !g_hq; hq_save();
                result = MOFLEX_REPLAY; break;
            }
            if (g_kit_fmt_changed && g_live_fmt >= 0) {
                /* Format on a live stream: the server re-encodes in the new shape -- re-open in
                 * place (resume puts it back where it was) */
                g_kit_fmt_changed = 0; g_live_fmt = g_kit_fmt;
                result = MOFLEX_REPLAY; break;
            }
        } else {
        if (g_live_mode && mirror_active()) {
            int nm = 0, a = mirror_input(kd, kh, &tp, &nm);
            if (a == 1) { result = MOFLEX_QUIT_BACK; break; }
            if (a == 2) { g_live_fmt = nm; result = MOFLEX_REPLAY; break; }   /* reopened in the new mode */
            kd = 0; kh = 0;
        }
        if (kd & KEY_B) { result = MOFLEX_QUIT_BACK; break; }
#ifdef LAB_AUTOPLAY
        if (g_lab_deadline && osGetTime() > g_lab_deadline) { result = MOFLEX_QUIT_BACK; break; }
#endif
        if (kd & KEY_A) {
            if (s.done && (s.wr - rd) == 0 && g_yq_n == 0) { seek_to_us = 0; want_seek = 1; seek_user = 1; }   /* at the end: replay */
            else { playing = !playing; if (have_audio) ndspChnSetPaused(0, !playing);
                   if (!playing) pause_wall = osGetTime();
                   else { r3_last = 0; if (r3_wallset) r3_wall0 += osGetTime() - pause_wall; }
                   s.paused = !playing; if (playing) LightEvent_Signal(&s.wake);
                   save_pend = !playing; save_delay = 30;
                   if (g_party_local && !want_seek) g_party_local(playing, cur_us); }
        }
        {   /* volume: a press steps 25%, holding keeps stepping (d-pad repeat timing, a bit gentler) */
            static int vhold = 0;
            int vdir = (kh & KEY_UP) ? 1 : ((kh & KEY_DOWN) ? -1 : 0), vfire = 0;
            if (!vdir) vhold = 0;
            else if (kd & (KEY_UP | KEY_DOWN)) { vfire = 1; vhold = 0; }
            else if (++vhold > 12 && vhold % 4 == 0) vfire = 1;
            if (vfire && vdir > 0) { int s = (int)(g_vol / 0.25f + 0.0001f); g_vol = (s + 1) * 0.25f; if (g_vol > 4.0f) g_vol = 4.0f; vol_dirty = 1; }
            if (vfire && vdir < 0) { int s = (int)(g_vol / 0.25f + 0.9999f); g_vol = (s - 1) * 0.25f; if (g_vol < 0.25f) g_vol = 0.25f; vol_dirty = 1; }
        }
        if (kd & KEY_Y)      { g_sub_on = !g_sub_on; dirty = 1; }   /* Y: quick-toggle subtitles */
        if (kd & KEY_SELECT) { g_submenu = 1; g_sub_sel = 0; dirty = 1; }   /* SELECT: open subtitle options */
        if (kd & KEY_X && g_lcd_ok) { g_screen_off = !g_screen_off; dirty = 1; }   /* X: toggle dark screen */
        /* NOTE: sub_menu() renders via the app's SOFTWARE framebuffer UI (ui_begin/ui_present ->
         * gfxSwapBuffers), which deadlocks against citro2d owning the GPU here -> the app hangs.
         * Disabled in the ring path for now; subtitles still auto-load and draw (r3_draw_sub). A
         * citro2d subtitle menu (or teardown/re-init around sub_menu) is the proper follow-up. */
        /* if (kd & KEY_SELECT) sub_menu(...);  // <- hangs under citro2d; do not call here */
        if (kd & KEY_TOUCH) {
            int px = tp.px, py = tp.py;
            int thit = 1;   /* a touch that hits no control repaints nothing (see "if (kd ..." below) */
            if (py >= BAR_Y - 8 && py <= BAR_Y + BAR_H + 8 && px >= BAR_X && px <= BAR_X + BAR_W) {
                scrubbing = 1;   /* begin drag; the seek fires on release (tracked in the scrub block below) */
            } else if (px >= VOL_X - 14 && px <= VOL_X + 26 && py >= VOL_Y - 8 && py <= VOL_Y + VOL_H + 8) {
                vol_drag = 1;    /* begin volume drag; applies live (tracked in the vol block below) */
            } else if (py >= PLAY_CY - 20 && py <= PLAY_CY + 20 && px >= PLAY_CX - 20 && px <= PLAY_CX + 20) {
                playing = !playing; if (have_audio) ndspChnSetPaused(0, !playing);
                if (!playing) pause_wall = osGetTime();
                else { r3_last = 0; if (r3_wallset) r3_wall0 += osGetTime() - pause_wall; }
                s.paused = !playing; if (playing) LightEvent_Signal(&s.wake); save_pend = !playing; save_delay = 30;
                if (g_party_local && !want_seek) g_party_local(playing, cur_us);
            } else if (py >= PLAY_CY - 20 && py <= PLAY_CY + 20 && px >= RW_CX - 18 && px <= RW_CX + 18) {
                tseek = -1; tseek_hold = 1;   /* held: steps like the d-pad, seeks on release */
            } else if (py >= PLAY_CY - 20 && py <= PLAY_CY + 20 && px >= FF_CX - 18 && px <= FF_CX + 18) {
                tseek = 1; tseek_hold = 1;
            } else if (px >= AUD_X && px < AUD_X + AUD_W && py >= AUD_Y && py < AUD_Y + AUD_H) {
                g_submenu = 4; g_snd_sel = 0; dirty = 1;    /* SOUND: track + levelling */
            } else if (px >= CC_X && px < CC_X + CC_W && py >= CC_Y && py < CC_Y + CC_H) {
                g_submenu = 1; g_sub_sel = 0; dirty = 1;   /* CC: open the subtitle options menu */
            } else if (px >= ZM_X && px < ZM_X + ZM_W && py >= ZM_Y && py < ZM_Y + ZM_H) {
                g_submenu = 3; g_view_sel = 0; g_view_is3d = is3d; dirty = 1;   /* VIEW: film plays on */
            } else if (g_lcd_ok && px >= DIM_X && px < DIM_X + DIM_W && py >= DIM_Y && py < DIM_Y + DIM_H) {
                g_screen_off = 1; dirty = 1;   /* moon: darken (a button or touch wakes it; reconcile handles backlight) */
            } else if (BATT_HIT(px, py)) {
                g_submenu = 5; g_batt_sel = 0; dirty = 1;    /* the battery: level, time left, screens off */
            } else if (py >= BTN_Y && py < BTN_Y + BTN_H) {
                if      (px >= BKB_X && px < BKB_X + BKB_W) { result = MOFLEX_QUIT_OPEN; break; }   /* OPEN VIDEO */
                else if (px >= OPB_X && px < OPB_X + OPB_W) { result = MOFLEX_QUIT_MANAGE; break; }   /* MANAGE VIDEOS */
                else if (px >= EXB_X && px < EXB_X + EXB_W) { result = MOFLEX_QUIT_ADD; break; }   /* ADD VIDEO */
                else thit = 0;
            } else thit = 0;
            if (thit) dirty = 1;
        }

        if (tseek && !(kh & KEY_TOUCH)) tseek = 0;
        {   /* rewind / fast-forward, d-pad or the touch arrows (see seek_hold). ACCUMULATE the target
             * while held (relative to the pending seek, not the playing cur_us) -- the actual seek
             * fires on RELEASE below, so holding flies along and lands once instead of oscillating
             * (seek->play->seek). */
            static SeekRep sr;
            int was = g_seek_dir * 8 + g_seek_lvl;
            int sdir = (kh & KEY_RIGHT) ? 1 : (kh & KEY_LEFT) ? -1 : tseek;
            int64_t st = seek_hold(&sr, sdir, (kd & (KEY_RIGHT | KEY_LEFT)) || tseek_hold);
            tseek_hold = 0;
            if (st) {
                seek_to_us = (want_seek ? seek_to_us : cur_us) + st; want_seek = 1; seek_user = 1; dirty = 1;
                /* stop at the ends while held: past them the target ran on, and letting go (or turning
                 * back) had to unwind all of it */
                if (seek_to_us < 0) seek_to_us = 0;
                if (dur_us > 3000000 && seek_to_us > dur_us - 3000000)
                    seek_to_us = st > 0 && cur_us > dur_us - 3000000 ? cur_us : dur_us - 3000000;
            }
            if (g_seek_dir * 8 + g_seek_lvl != was) dirty = 1;   /* the arrows' colour changed */
        }
        /* ---- touch-drag the progress bar: while the finger is down, track its X into scrub_us and
         *      show it as a live preview (below); the actual seek fires once, on release. ---- */
        if (scrubbing) {
            if (kh & KEY_TOUCH) {
                int px = tp.px; if (px < BAR_X) px = BAR_X; if (px > BAR_X + BAR_W) px = BAR_X + BAR_W;
                scrub_us = (int64_t)((double)(px - BAR_X) / BAR_W * (dur_us > 0 ? dur_us : 0));
                dirty = 1;
            } else {   /* released -> seek to where they let go and resume playing there */
                seek_to_us = scrub_us; want_seek = 1; seek_user = 1; scrubbing = 0;
            }
        }

        /* ---- touch-drag the vertical volume slider: top = 400%, bottom = 25%, snapped to 25% steps,
         *      applied live (no release needed). ---- */
        if (vol_drag) {
            if (kh & KEY_TOUCH) {
                float f = 1.0f - (float)(tp.py - VOL_Y) / VOL_H; if (f < 0) f = 0; if (f > 1) f = 1;
                int st = (int)(f * 4.0f / 0.25f + 0.5f); float nv = st * 0.25f;
                if (nv < 0.25f) nv = 0.25f; if (nv > 4.0f) nv = 4.0f;
                /* playing: the spare-refresh panel update redraws just the volume strip -- marking
                 * dirty here forced a FULL panel repaint (~20 ms on an Old 3DS) every frame the finger
                 * stayed on the slider. Paused, nothing else repaints, so it still asks. */
                if (nv != g_vol) { g_vol = nv; vol_dirty = 1; if (!playing) dirty = 1; }
            } else vol_drag = 0;
        }
        }   /* end transport input (skipped while the subtitle menu is open) */

        /* ---- seek: pause the worker (own demux+decoder), reset ring/demux/audio, PRIME the landing
         *      frame into slot 0, then resume. Held D-pad only accumulates the target; fires on release. ---- */
        if (atrk_due()) {   /* Audio track switched in the menu (and left there a moment) */
            g_atrk_apply = 0;
            /* Swap the audio SOURCE in place -- including across the in-band/trailer boundary,
             * which used to re-open the whole movie and blank both screens. Nothing about the
             * video changes when the language does, so nothing about the video needs rebuilding:
             * only which packets feed the DSP. The seek-to-here below re-anchors s.tr_cur (the
             * trailer's cursor is pure arithmetic from the position) and re-locks A/V, exactly as
             * it already did for an in-band swap. */
            if (g_atrk_n > 1 && have_audio) {
                int newsi = g_atrk_streams[g_atrk_sel];
                int to_tr = (newsi < 0);              /* < 0 = the CSXTRA trailer's own track */
                int nrate = 0, nchn = 0, ok = 1;
                int tk = to_tr ? -1 - newsi : -1;     /* which trailer track */
                if (to_tr) {
                    if (g_tra.present && tk < g_tra.taud_n && g_tra.taud[tk].pkts > 0 && g_tra.taud[tk].rate)
                        { nrate = (int)g_tra.taud[tk].rate; nchn = (int)g_tra.taud[tk].chn; }
                    else ok = 0;
                    if (ok && !s.trf) {               /* first crossing needs its private handle */
                        s.trf = media_fopen(path);
                        if (!s.trf) ok = 0;
                    }
                } else if (newsi < m.nb_streams) {
                    nrate = m.streams[newsi].sample_rate; nchn = m.streams[newsi].channels;
                } else ok = 0;
                if (!ok) {   /* can't swap in place -> the old re-open, so the track still changes */
                    subcfg_save(path); result = MOFLEX_REPLAY; break;
                }
                WORKER_LOCK();
                if (to_tr) tra_aud_select(tk);        /* the reader reads aud_*: swap it under the lock */
                s.tr_active = to_tr;
                s.aidx = to_tr ? -2 : newsi;          /* -2 deliberately matches no in-band stream */
                s.audio_pre_full = 0;                 /* the old track's gate must not stick */
                if (nrate != r3_arate || nchn != r3_achn) {
                    r3_audio_close(); r3_audio_setup(nrate, nchn); r3_set_aspeed(vl_speed);
                } else r3_audio_flush();              /* same format: just drop the old track */
                WORKER_UNLOCK();
                if (!r3_aok) have_audio = 0;          /* re-alloc failed: fall back to the wall clock */
                seek_to_us = cur_us; want_seek = 1;
            }
        }
        /* watching together: what the party wants -- someone else played, paused or seeked, or this
         * 3DS fell behind (a stall): to where the party is. Loading (starting, landing a seek, the
         * buffer dry for a moment) makes the others wait. */
        if (g_party_tick && !g_live_mode && !scrubbing && !tseek && !(kh & (KEY_LEFT | KEY_RIGHT))) {
            long long ps = 0; int pp = 0;
            int starving = st_starve_t0 && svcGetSystemTick() - st_starve_t0 > (u64)SYSCLOCK_ARM11 * 7 / 10;
            int loading = (have_audio && playing && !gated) || landing || want_seek || starving;
            int pf = g_party_tick(want_seek ? seek_to_us : cur_us, playing, loading, &ps, &pp);
            if (pf & MOFLEX_PARTY_SEEK) {
                RING_SET_PLAY(pp);                 /* the seek below lands paused or playing to match */
                seek_to_us = ps; want_seek = 1; seek_user = 0; resume_exact = 1; dirty = 1;
            } else if (pf & MOFLEX_PARTY_PLAY) {
                if (!(pp && s.done && (s.wr - rd) == 0 && g_yq_n == 0)) { RING_SET_PLAY(pp); dirty = 1; }
            }
        }
        if (g_live_mode && want_seek) want_seek = 0;   /* a live picture has nowhere else to go */
        {   int seek_ui = scrubbing || tseek || (want_seek && (kh & (KEY_LEFT | KEY_RIGHT)));
            if (seek_ui) pv_wait = 0;
            if (seek_ui && !pv_hold) {          /* stop playing once: the worker switches to stills */
                WORKER_LOCK();
                for (int i = 0; i < NB; i++) ready[i] = 0;
                s.wr = 0; rd = 0; s.rd = 0; s.dpair = 0; s.has_pending = 0; r3_vorigin = -1;
                r3_vq_clear();
                if (have_audio) { r3_audio_flush(); ndspChnSetPaused(0, true); }
                gated = 0; s.paused = 1;
                s.pv_mark = -1; s.pv_mode = 1; pv_seen = s.pv_done_seq; s.lastop_ok = 0; s.vskip = 0;
                s.land_cancel = 1;   /* the previous landing is spent: stills may run again (it held
                                      * "landed" true forever after the first seek -> no stills) */
                WORKER_UNLOCK();                 /* the reader idles (paused); the worker serves stills */
                pv_hold = 1; pv_tgt = -1; pv_had_still = 0;
            }
            if (seek_ui && pv_hold && landing) { s.land_cancel = 1; landing = 0; pv_tgt = -1; }   /* moved again */
            if (seek_ui && pv_hold) {
                int64_t T = scrubbing ? scrub_us : seek_to_us;
                if (T < 0) T = 0;
                if (dur_us > 0 && T > dur_us - 1000000) T = dur_us - 1000000 > 0 ? dur_us - 1000000 : 0;
                pv_disp = T;
                if (T != pv_tgt) {               /* post the newest target; the worker skips stale ones */
                    pv_tgt = T; s.pv_req = T; __sync_synchronize(); s.pv_req_seq++;
                    LightEvent_Signal(&s.wake);
                }
            }
            if (pv_hold && s.pv_done_seq != pv_seen) {   /* a new still is ready: show it */
                pv_seen = s.pv_done_seq; __sync_synchronize();
                last_shown = s.pv_done_slot; last_bts = s.pv_done_T; dirty = 1; pv_had_still = 1;
            }
        }
        if (pv_hold && landing && s.land_done_seq == s.land_seq) {   /* the worker has landed */
            landing = 0;
#ifdef LAB_AUTOPLAY
            g_lab_landms = osGetTime() - g_lab_land0;
#endif
            WORKER_LOCK();                       /* the worker is idle: take the ring back */
            s.pv_mode = 0; pv_hold = 0;
            if (s.land_ok) {
                int sl = s.land_slot; int64_t lts = s.land_lts;
                for (int i = 0; i < NB; i++) ready[i] = 0;
                rd = sl; s.rd = sl; s.wr = sl + 1; ready[sl] = 1; rts[sl] = 0; bts[sl] = lts; s.dpair = 1; r3_vorigin = lts;
                s.skipping = 0; s.done = 0; s.has_pending = 0;
                if (!pv_had_still) last_shown = -1;   /* no still shown: the landing pair stands in until play;
                                                     * else the preview still stays up until sound+picture start */
                r3_vq_clear();
                if (have_audio) r3_audio_flush();
                s.lastop_ok = 0; s.a_blk = -1;
                r3_trim_from = s.tr_active ? -1 : lts;
                if (s.tr_active && g_tra.aud_pktsamp && g_tra.aud_rate)
                    s.tr_cur = (u32)(lts * (s64)g_tra.aud_rate / 1000000 / g_tra.aud_pktsamp);
                /* paused when the seek began (the << / >> buttons land here): stay paused -- the landing
                 * picture shows as a still, as the direct seek below does. This path used to start
                 * playing: a paused film fast-forwarded 10 s began to play. */
                int stay = !playing;
                gated = 0; s.audio_pre_full = 0; playing = 1; r3_wallset = 0;
                cur_us = lts; s.cur_us = lts; s.paused = 0;
                if (stay) {
                    playing = 0; pause_wall = osGetTime(); s.paused = 1;
                    if (have_audio) ndspChnSetPaused(0, true);
                }
                WORKER_UNLOCK();
                sd_lts = lts; sd_T = s.land_T; sd_at = 0; sd_pend = 1; sd_kind = 1;
                sd_land_t = osGetTime(); sd_shown0 = st_shown; sd_stuck_logged = 0;
            } else {                             /* couldn't prime there: the UI-thread seek takes over */
                WORKER_UNLOCK();
                seek_to_us = s.land_T; want_seek = 1;
            }
            pv_wait = 1;
            dirty = 1;
        }
        if (want_seek && !g_submenu && pv_hold && !landing && !scrubbing && !tseek && !(kh & (KEY_LEFT | KEY_RIGHT))) {
            /* released while previewing: the worker lands (keyframe, eye parity, prime) while the UI
             * keeps the still up and stays live -- a new touch cancels it */
            int64_t T = seek_to_us; if (T < 0) T = 0; if (dur_us > 0 && T > dur_us) T = dur_us;
            s.land_cancel = 0; s.land_T = T; s.land_floor = T > cur_us ? cur_us : -1;
#ifdef LAB_AUTOPLAY
            g_lab_land0 = osGetTime();
#endif
            s.land_exact = (T > cur_us ? T - cur_us : cur_us - T) <= SEEK_TAP_US + 100000;   /* one tap: exact */
            if (seek_user && g_party_local) g_party_local(playing, T);   /* the party goes there too */
            seek_user = 0;
            __sync_synchronize(); s.land_seq++;
            pv_disp = T; cur_us = T;             /* the knob stays where it was let go */
            LightEvent_Signal(&s.wake);
            landing = 1; want_seek = 0;
        }
        if (want_seek && !g_submenu && !pv_hold && !scrubbing && !tseek && !(kh & (KEY_LEFT | KEY_RIGHT))) {
            int stay_paused = !playing;      /* paused when the seek began: land, show it, stay paused */
            WORKER_LOCK();   /* blocks until the decode thread finishes its current pair (or still) and releases */
            s.pv_mode = 0; pv_hold = 0;    /* stills over: the seek below lands and playback resumes */
            g_seek_busy = 1; g_seek_cut = 0;     /* a slow source may drop this seek if the viewer moves on */
            if (dur_us > 0) { if (seek_to_us < 0) seek_to_us = 0; if (seek_to_us > dur_us) seek_to_us = dur_us; }
            if (seek_user && g_party_local) g_party_local(!stay_paused, seek_to_us);   /* the party goes there too */
            seek_user = 0;
            /* Land on the last KEYFRAME at/before the target. P-frames don't decode after a flush
             * (references freed), so the old forward hunt started 3-20s LATE on sparse-keyframe
             * encodes (reported: resume at 48:03 actually started ~48:20). Nintendo files land on
             * keyframes directly (checked first, no extra reads); otherwise a bounded 20s back-
             * window finds the last keyframe before the target -> resume starts slightly EARLY,
             * like every streaming app. Validated in pc_verify/test_resume2.c. */
            int64_t land_tgt = seek_to_us;
            do_seek(&m, &ctx, seek_to_us);
            {
                MfxPacket pk; int direct_kf = 0;
                for (int g = 0; g < 200; g++) {
                    if ((g & 31) == 31 && moflex_seek_wait_hook(1)) break;   /* a new press drops this seek */
                    if (mfx_next_packet(&m, &pk) != 1) break;
                    if (m.streams[pk.stream_index].media_type != MFX_TYPE_VIDEO) continue;
                    direct_kf = pk.keyframe; break;
                }
                if (!direct_kf && !g_seek_cut) {
                    int64_t back = seek_to_us - 20000000; if (back < 0) back = 0;
                    do_seek(&m, &ctx, back);
                    int64_t kf_marker = -1, cur_marker = m.ts;
                    for (long g = 0; g < 60000; g++) {
                        if ((g & 63) == 63 && moflex_seek_wait_hook(1)) break;   /* the 20 s keyframe hunt: cuttable */
                        if (mfx_next_packet(&m, &pk) != 1) break;
                        if (m.ts != cur_marker) { if (m.ts > seek_to_us) break; cur_marker = m.ts; }
                        if (m.streams[pk.stream_index].media_type != MFX_TYPE_VIDEO) continue;
                        if (pk.keyframe) kf_marker = cur_marker;
                    }
                    if (kf_marker >= 0) land_tgt = kf_marker;
                    /* forward skip, keyframe at/behind the start: the first keyframe after the target */
                    if (kf_marker >= 0 && seek_to_us > cur_us && kf_marker <= cur_us && !g_seek_cut) {
                        do_seek(&m, &ctx, seek_to_us);
                        int64_t cm = m.ts;
                        for (long g = 0; g < 60000; g++) {
                            if ((g & 63) == 63 && moflex_seek_wait_hook(1)) break;
                            if (mfx_next_packet(&m, &pk) != 1) break;
                            if (m.ts != cm) { if (m.ts > seek_to_us + 40000000) break; cm = m.ts; }
                            if (m.streams[pk.stream_index].media_type != MFX_TYPE_VIDEO) continue;
                            if (pk.keyframe) { land_tgt = cm; break; }
                        }
                    }
                }
            }
            do_seek(&m, &ctx, land_tgt);
            int64_t prime_from = land_tgt; s.vskip = 0;
            for (int i = rd; i < s.wr; i++) ready[i % NB] = 0;
            s.wr = 0; rd = 0; s.rd = 0; s.dpair = 0; s.skipping = 0; s.done = 0; s.has_pending = 0; last_shown = -1; r3_vorigin = -1;
            r3_vq_clear();
            if (have_audio) r3_audio_flush();
            if (s.tr_active && g_tra.aud_pktsamp)   /* trailer audio: cursor = pure arithmetic */
                s.tr_cur = (u32)(seek_to_us * (s64)g_tra.aud_rate / 1000000 / g_tra.aud_pktsamp);
            gated = 0; s.audio_pre_full = 0; playing = 1; r3_wallset = 0;
            cur_us = seek_to_us; s.cur_us = seek_to_us;
            /* 3D EYE PARITY: pairs can span block boundaries (Nintendo muxes), so a marker landing
             * starts on a RIGHT eye about half the time -- nothing in the packets says which. But
             * block arithmetic does: each block's packet count vs its ts span shifts the phase by
             * (count - span); since the phase is only ever 0 or 1, the first nonzero step resolves
             * the landing's eye exactly (validated 50/50 landings, 0 wrong, on movie.moflex).
             * Peek forward counting blocks, then re-seek to the landing for the real prime. */
            s.eye_swap = 0;
            if (is3d && !g_seek_cut) {
                /* A landing that starts on a RIGHT eye would pair R(t) with L(t+1) -- eyes from
                 * ADJACENT pairs, a visible 33ms offset between the eyes (reported: "left 34L with
                 * right 35R"). Instead: detect R-first and STEP THE SEEK BACK one block (~1s) to an
                 * L-first boundary -- intact pairs, clean keyframe, no swap. Validated: every
                 * R-first landing in movie.moflex resolves in ONE step (test_stereo13.c). The grid
                 * trust gate (eps 0.02, steps in -1..+1) keeps ms-rounded muxes untouched; swap
                 * routing remains only as a last resort. */
                int64_t tgt = land_tgt; int rfirst = 0;
                double eye = (double)pair_dur * 0.5;   /* uniform now that tb_is_eye fixes pacing */
                for (int attempt = 0; ; attempt++) {
                    int64_t land_ts = m.ts;
                    MfxPacket pk; int64_t bt = m.ts; long cnt = 0; int nb = 0;
                    int okc = 1, decided = 0;
                    rfirst = 0;
                    for (long g = 0; g < 1500 && nb < 4 && !decided && okc; g++) {
                        if ((g & 31) == 31 && moflex_seek_wait_hook(1)) break;   /* a new press drops this seek */
                        if (mfx_next_packet(&m, &pk) != 1) break;
                        if (m.streams[pk.stream_index].media_type != MFX_TYPE_VIDEO) continue;
                        if (m.ts != bt) {
                            double fx = (double)(m.ts - bt) / eye;
                            long F = (long)(fx + 0.5);
                            double d = fx - (double)F; if (d < 0) d = -d;
                            if (d > 0.02) okc = 0;                /* inexact grid -> never swap */
                            else {
                                int step = (int)(cnt - F);
                                if (step == 1 || step == -1) { if (step == -1) rfirst = 1; decided = 1; }
                                else if (step != 0) okc = 0;      /* wild step -> distrust */
                            }
                            nb++; bt = m.ts; cnt = 0;
                        }
                        cnt++;
                    }
                    if (!rfirst || attempt >= 3 || g_seek_cut) break;
                    tgt = land_ts - 1; if (tgt < 0) tgt = 0;      /* previous marker boundary */
                    do_seek(&m, &ctx, tgt);
                }
                s.eye_swap = rfirst;                              /* only if stepping found no L-first */
                do_seek(&m, &ctx, tgt);                           /* rewind to the (final) landing */
                prime_from = tgt;
            }
            /* FAST PRIME: decode the landing keyframe pair straight into slot 0 (bounded keyframe scan;
             * else take the next decodable frame) so the picture appears at once and audio resyncs.
             * Eye routing honors s.eye_swap (first frame -> R when the landing starts on a right eye). */
            /* where the reading stands inside its block: the block's timestamp and the video packets
             * read in it -- RESUME rewinds there afterwards (see below) so the block's audio isn't lost */
            int64_t rb_ts = m.ts; int rb_vin = 0; int primed = 0;
            #define RB_NOTE(isvid) do { if (m.ts != rb_ts) { rb_ts = m.ts; rb_vin = 0; } if (isvid) rb_vin++; } while (0)
            if (!g_seek_cut) {
                MfxPacket pk; int64_t lts = seek_to_us; int vseen = 0;
                for (int guard = 0; guard < 4000; guard++) {
                    if ((guard & 15) == 15 && moflex_seek_wait_hook(1)) break;   /* a new press drops this seek */
                    if (mfx_next_packet(&m, &pk) != 1) break;
                    RB_NOTE(m.streams[pk.stream_index].media_type == MFX_TYPE_VIDEO);
                    if (m.streams[pk.stream_index].media_type != MFX_TYPE_VIDEO) continue;
                    vseen++;
                    /* 3D: a pair may only START at an EVEN offset from the landing -- that keeps the
                     * stream's eye phase (which s.eye_swap already resolved). Files with keyframes on
                     * RIGHT eyes (community encodes keyframe both eyes) otherwise made the prime start
                     * a pair on an R: reversed depth + left eye one frame behind, randomly per seek. */
                    if (is3d && !(vseen & 1)) continue;
                    if (!pk.keyframe && vseen < 30) continue;
                    lts = m.ts;
                    AVPacket ap; ap.data = pk.data; ap.size = pk.size; int gL = 0;
                    if (!(mobi_decode(&ctx, fL, &gL, &ap) >= 0 && gL)) continue;
                    if (is3d) {
                        int haveR = 0; MfxPacket pr;
                        for (int g2 = 0; g2 < 8; g2++) { if (mfx_next_packet(&m, &pr) != 1) break;
                            RB_NOTE(m.streams[pr.stream_index].media_type == MFX_TYPE_VIDEO);
                            if (m.streams[pr.stream_index].media_type == MFX_TYPE_VIDEO) { haveR = 1; vseen++; break; } }
                        int gR = 0;
                        if (!haveR || !(mobi_decode(&ctx, fR, &gR, &(AVPacket){ .data = pr.data, .size = pr.size }) >= 0 && gR)) continue;
                        C3D_Tex *tA = s.eye_swap ? &r3_texR[0] : &r3_texL[0];
                        C3D_Tex *tB = s.eye_swap ? &r3_texL[0] : &r3_texR[0];
                        g_y2r_start(fL, tA, W, H); g_y2r_wait(tA);
                        g_y2r_start(fR, tB, W, H); g_y2r_wait(tB);
                    } else { g_y2r_start(fL, &r3_texL[0], W, H); g_y2r_wait(&r3_texL[0]); }
                    rts[0] = 0; bts[0] = lts; ready[0] = 1; s.wr = 1; s.dpair = 1; cur_us = lts; s.cur_us = lts; r3_vorigin = lts;
                    primed = 1;
                    if (!resume_exact) { mfx_seek_time(&m, prime_from); s.vskip = vseen;   /* keep the block's audio */
                                         s.a_blk = -1; r3_trim_from = s.tr_active ? -1 : lts; }
                    sd_lts = lts; sd_T = seek_to_us; sd_at = 0; sd_pend = 1; sd_kind = 0;
                    break;
                }
            }
            /* RESUME ONLY: the keyframe landing can be several seconds early on sparse-keyframe
             * encodes. Decode forward (references live, no display) to the EXACT saved second,
             * repainting the panel's bar as it advances. Capped at 30s of content. */
            if (resume_exact) {
                resume_exact = 0;
                int rb_ok = primed;
                if (s.wr == 1 && cur_us < seek_to_us && seek_to_us - cur_us <= 30000000) {
                    MfxPacket pk2; int64_t cts = cur_us, last_paint = cur_us; int aborted = 0;
                    u64 rf_start = osGetTime();   /* bound resume decode by REAL time: Old-3DS ~25ms/frame,
                                                   * so 30s of content = 30s+ of black-screen wait. Cap it. */
                    while (cts + pair_dur <= seek_to_us && !aborted) {
                        if (osGetTime() - rf_start > 3000) break;   /* ~3s cap: land close (exact on New-3DS),
                                                                     * a few seconds short on Old-3DS, never hang */
                        int need = is3d ? 2 : 1;
                        for (int e = 0; e < need && !aborted; e++) {
                            for (;;) {
                                if (mfx_next_packet(&m, &pk2) != 1) { aborted = 1; break; }
                                RB_NOTE(m.streams[pk2.stream_index].media_type == MFX_TYPE_VIDEO);
                                if (m.streams[pk2.stream_index].media_type != MFX_TYPE_VIDEO) continue;
                                AVPacket ap2; ap2.data = pk2.data; ap2.size = pk2.size;
                                int gotf = 0;
                                mobi_decode(&ctx, e == 0 ? fL : fR, &gotf, &ap2);
                                break;   /* exactly one video packet per eye, decoded or not */
                            }
                        }
                        if (aborted) break;
                        cts = m.ts > cts ? m.ts : cts + pair_dur;
                        if (cts - last_paint >= 1000000) {   /* live progress: the bar walks to the target */
                            last_paint = cts;
                            C3D_FrameBegin(0);
                            C2D_TargetClear(topL, black); C2D_SceneBegin(topL);
                            C2D_TargetClear(topR, black); C2D_SceneBegin(topR);
                            g_panel_sw(bot, title, cts, dur_us, 1);
                            C3D_FrameEnd(0);
                        }
                    }
                    if (!aborted) {   /* re-Y2R the frame we actually reached into slot 0 */
                        if (is3d) {
                            C3D_Tex *tA = s.eye_swap ? &r3_texR[0] : &r3_texL[0];
                            C3D_Tex *tB = s.eye_swap ? &r3_texL[0] : &r3_texR[0];
                            g_y2r_start(fL, tA, W, H); g_y2r_wait(tA);
                            g_y2r_start(fR, tB, W, H); g_y2r_wait(tB);
                        } else { g_y2r_start(fL, &r3_texL[0], W, H); g_y2r_wait(&r3_texL[0]); }
                        bts[0] = cts; cur_us = cts; s.cur_us = cts; r3_vorigin = cts;
                    } else rb_ok = 0;
                }
                /* RESUME AUDIO: the forward decode read straight on, dropping the audio stored earlier
                 * in the block it stopped in -- the sound then started with the NEXT block, up to a
                 * second ahead of the picture, and stayed ahead (reported: "audio a sec ahead after
                 * Resume, until you go back to the start"). Do what a seek does: back to that block's
                 * start, the worker skips the video packets already decoded, the block's audio plays,
                 * trimmed to the picture's time. */
                if (rb_ok && !g_seek_cut) {
                    int skip = rb_vin; int rr = rb_rewind(&m, rb_ts, rb_vin, &skip); s.vskip = skip;
                    s.a_blk = -1; r3_trim_from = s.tr_active ? -1 : cur_us;
                    if (dbg_on()) { FILE *df = fopen("sdmc:/moflex_player/seek_debug.txt", "a");
                        if (df) { fprintf(df, "%s RESUME target=%lld land=%lld cts=%lld rb_ts=%lld rb_vin=%d skip=%d rewind_ok=%d rb_ok=%d av_off=%lld drift=%.1fppm\n",
                                          BUILD_TAG, (long long)seek_to_us / 1000, (long long)sd_lts / 1000, (long long)cur_us / 1000, (long long)rb_ts / 1000,
                                          rb_vin, skip, rr, rb_ok, (long long)m.av_off / 1000, m.av_drift * 1e6); fclose(df); } }
                } else if (dbg_on()) { FILE *df = fopen("sdmc:/moflex_player/seek_debug.txt", "a");
                    if (df) { fprintf(df, "%s RESUME no-rewind rb_ok=%d cut=%d cts=%lld\n", BUILD_TAG, rb_ok, g_seek_cut, (long long)cur_us / 1000); fclose(df); } }
            }
            #undef RB_NOTE
            /* TRAILER AUDIO: re-anchor on the position we ACTUALLY landed on, not the one we asked
             * for. The keyframe landing runs seconds early on sparse-keyframe encodes, 3D parity
             * steps another block back, and resume-exact walks forward again -- in-band audio rides
             * the demuxer through all of that, but the trailer cursor is pure arithmetic, so the
             * earlier estimate from seek_to_us left the second language ahead of the picture until
             * something re-opened the file (switching tracks and back "fixed" it). */
            if (s.tr_active && g_tra.aud_pktsamp && g_tra.aud_rate)
                s.tr_cur = (u32)(cur_us * (s64)g_tra.aud_rate / 1000000 / g_tra.aud_pktsamp);
            g_seek_busy = 0;
            if (g_seek_cut) {
                /* dropped mid-way: nothing it read counts. Empty the ring, hold the decoder, and
                 * keep the seek pending at its target -- the press that dropped it is handled next
                 * frame: a touch on the bar starts a new scrub (the seek waits for the release), a
                 * step moves on from this target, B leaves; anything else just seeks here again. */
                g_seek_cut = 0; s.vskip = 0;
                clearerr(m.f); m.eof = 0;
                for (int i = 0; i < NB; i++) ready[i] = 0;
                s.wr = 0; rd = 0; s.rd = 0; s.dpair = 0; s.done = 0; s.has_pending = 0; last_shown = -1; r3_vorigin = -1;
                r3_vq_clear();
                if (have_audio) { r3_audio_flush(); ndspChnSetPaused(0, true); }
                gated = 0; s.paused = 1;
                WORKER_UNLOCK();
                cut_kd = g_seek_cut_kd; g_seek_cut_kd = 0;
                dirty = 1;
            } else if (stay_paused) {
                /* seeking while paused keeps it paused: the landing picture shows as a still, the
                 * sound and the decode thread wait for A like any pause */
                playing = 0; pause_wall = osGetTime(); s.paused = 1;
                if (have_audio) ndspChnSetPaused(0, true);
                WORKER_UNLOCK();
                want_seek = 0;
            } else {
                s.paused = 0;
                WORKER_UNLOCK();   /* resume the decode thread from the new position */
                LightEvent_Signal(&s.wake);   /* in case a dropped seek had left it parked */
                want_seek = 0;
            }
        }

        /* any button -> repaint the held frame / panel. A touch repaints only when it hit a control
         * (above): every tap anywhere used to force a full panel repaint (~20 ms on an Old 3DS) plus
         * two synced top-screen frames on the decode thread, so fast tapping starved playback. */
        {   u32 rk = kd & ~KEY_TOUCH;
            if (playing) rk &= ~(KEY_UP | KEY_DOWN);   /* volume: its strip updates on a spare refresh */
            if (playing && g_submenu) rk = 0;          /* a menu: shown by the next film frame (above) */
            if (rk) dirty = 1; }
        /* The 3D slider is NOT a key. Without this the strength blend only tracked it while
         * frames were arriving -- move it on a paused frame and nothing redrew. */
        if (is3d) { static float last_sl = -1.0f; float sl = osGet3DSliderState();
                    /* playing: every present reads the slider anyway -- a repaint per frame of slider
                     * travel forced full panel repaints on the decode thread for nothing */
                    if (sl - last_sl > 0.004f || last_sl - sl > 0.004f) { last_sl = sl; if (!playing) dirty = 1; } }

        if (have_audio && playing) r3_audio_poll();   /* clock FROZEN while paused -> pause is instant */
        if (g_vol != vol_applied) {   /* heard now: re-bake the queued audio; saved once it settles */
            vol_applied = g_vol; vol_changed_at = osGetTime();
        }
        if (have_audio) r3_rebake_step(3);   /* the queue catches up in ~0.2 s, ~1 ms a loop */

        /* Old-3DS (not threaded): decode a pair INLINE here, once per iteration, when there's ring room.
         * (New-3DS does this on the decode thread instead.) */
        int inline_produced = 0;
        if (!threaded && playing && !s.done && (s.wr - rd) < NB - 1) { r3_produce(&s); inline_produced = 1; }

        /* pre-roll: unpause audio once enough pairs are banked, or the worker's audio bank filled first */
        /* sound and picture start together: once PRIME pairs are banked. A full audio bank starts it
         * early only when video can't progress (the reader holds a packet for the full bank and the
         * video backlog is dry) -- starting on the full bank alone began the sound with 1-2 pairs ready,
         * the catch-up then dropped video to the next keyframe: stills, then a jump. */
        /* a Big Top file: also a few seconds of the compressed stream fetched ahead (~768 KB, ~3 s at
         * 1.5-2 Mbit/s), at most 6 s of waiting. The frame ring holds ~1 s; the Wi-Fi stalls up to
         * 1.2 s, and the read-ahead only grows as reading goes on -- so the start skipped. */
        int net_ok = 1;
        {   static u64 net_t0; long long ahead = httpfile_buffered_ahead();
            if (!gated && playing && ahead >= 0) {
                if (!net_t0) net_t0 = osGetTime();
                httpfile_full_ahead();
                /* the first start waits for ~3 s of stream; after a seek ~1 s, so seeking stays quick */
                int first = st_shown == 0;
                net_ok = ahead >= (first ? 768 : 256) * 1024 || osGetTime() - net_t0 > (first ? 6000u : 2500u);
            }
            if (gated) net_t0 = 0; }
        if (have_audio && !gated && playing && net_ok && ((s.wr - rd) >= PRIME || (s.audio_pre_full && r3_vqc < 2) || s.done)) {
            gated = 1; ndspChnSetPaused(0, false); r3_apos = 0; }

        if (sd_land_t && !sd_stuck_logged && osGetTime() - sd_land_t > 2000 && dbg_on()) {
            if (st_shown - sd_shown0 < 5) {      /* 2 s after a landing and the picture hasn't moved */
                int q = 0, pl = 0, dn = 0;
                for (int i = 0; i < r3_nawb; i++) { if (r3_wb[i].status == NDSP_WBUF_QUEUED) q++;
                    else if (r3_wb[i].status == NDSP_WBUF_PLAYING) pl++; else if (r3_wb[i].status == NDSP_WBUF_DONE) dn++; }
                FILE *df = fopen("sdmc:/moflex_player/seek_debug.txt", "a");
                if (df) {
                    fprintf(df, "%s STUCK land=%lld | wr=%d rd=%d ready=%d vqc=%d done=%d paused=%d pv=%d | gated=%d playing=%d apos=%lld aplayed=%lld pre_full=%d wbuf q=%d play=%d done=%d chn_playing=%d chn_paused=%d t0=%lld av_ready=%d vl_on=%d shown+%ld tr=%d\n",
                            BUILD_TAG, (long long)sd_lts / 1000, s.wr, rd, ready[rd % NB], r3_vqc, s.done, s.paused, s.pv_mode,
                            gated, playing, (long long)r3_apos / 1000, (long long)r3_aplayed, s.audio_pre_full, q, pl, dn,
                            ndspChnIsPlaying(0), ndspChnIsPaused(0), (long long)r3_audio_t0 / 1000, r3_av_ready, vl_on,
                            st_shown - sd_shown0, s.tr_active);
                    fclose(df);
                }
            }
            sd_stuck_logged = 1;
        }
        int wr = s.wr; __sync_synchronize();   /* snapshot the write index, then see the frame data behind it */
        {   int dry = playing && gated && !pv_hold && !s.done && (wr - rd) == 0;   /* the buffer ran out */
            u64 now_t = svcGetSystemTick();
            if (dry) { if (!st_starve_t0) st_starve_t0 = now_t; }
            else if (st_starve_t0) { st_starve_ticks += now_t - st_starve_t0; st_starve_t0 = 0; } }
        if (g_live_mode && have_audio && gated && playing) {
            /* live: how much sound is waiting on the DSP is how far behind the computer this is. It
             * creeps up (the sound runs at the display's 0.9971 lock, and every short wait for the
             * next sound adds to it): with the sound bank near full (~1.5 s) play 3% fast, back to normal
             * under ~0.8 s -- the delay stays put instead of growing ~10 s an hour. */
            long qs = 0;
            for (int i = 0; i < r3_nawb; i++)
                if (r3_wb[i].status == NDSP_WBUF_QUEUED || r3_wb[i].status == NDSP_WBUF_PLAYING) qs += r3_wb[i].nsamples;
            long qms = r3_arate > 0 ? qs * 1000 / r3_arate : 0;
            float k = g_live_k;
            if (qms > 1500 && k == 1.0f) k = 1.03f;        /* (the bank holds ~2.4 s: near full = behind) */
            else if (qms < 800 && k != 1.0f) k = 1.0f;
            if (k != g_live_k) { g_live_k = k; r3_set_aspeed(r3_aspeed); }
        } else if (g_live_k != 1.0f) { g_live_k = 1.0f; if (have_audio) r3_set_aspeed(r3_aspeed); }
        int64_t apos;
        if (have_audio) apos = r3_apos;
        else { if (!r3_wallset && wr >= PRIME) { r3_wall0 = osGetTime(); r3_wallset = 1; }
               apos = r3_wallset ? (int64_t)(osGetTime() - r3_wall0) * 1000 : -1; }
#ifdef LAB_AUTOPLAY
        {   /* lab: live sync -- where the sound is against the wall clock the picture follows, every 2 s */
            static u64 lab_av_t;
            static u64 lab_w0; if (!gated) lab_w0 = 0; else if (!lab_w0) lab_w0 = osGetTime();
            if (g_live_mode && have_audio && lab_w0 && g_lab_avn < 40 && osGetTime() - lab_av_t >= 2000) {
                lab_av_t = osGetTime();
                g_lab_av[g_lab_avn][0] = (long long)(osGetTime() - lab_w0);   /* wall clock since the start */ g_lab_av[g_lab_avn][1] = r3_apos / 1000;
                {   long qs = 0; for (int i = 0; i < r3_nawb; i++)
                        if (r3_wb[i].status == NDSP_WBUF_QUEUED || r3_wb[i].status == NDSP_WBUF_PLAYING) qs += r3_wb[i].nsamples;
                    g_lab_av[g_lab_avn][2] = r3_arate > 0 ? qs * 1000 / r3_arate : -1; }
                g_lab_avn++;
            } }
#endif

        /* ---- present (audio-master): drop stale banked pairs (content-time already passed), show the due
         *      pair. rts and apos share origin 0 (content-0 at start, seek-pos after a seek), so compare
         *      directly. Both eyes in ONE C3D frame -> atomic. ---- */
        /* Present each frame at the NEAREST refresh to its content time, not the first refresh after it:
         * bias the compare by half a refresh (~8.35ms) so a frame due mid-refresh rounds to the closer
         * VSync instead of always the next one -- removes the occasional over-hold blip. */
        const int64_t VS_HALF = 8356;
        int show = -1;
        if (playing && (wr - rd) > 0 && ready[rd % NB]) {
            /* Capture the A/V anchor ONCE, the first frame after audio re-locks: right now bts-rts equals
             * the true video origin (before any cadence drift). skew = audio_origin - video_origin, held
             * constant thereafter and ignored if implausibly large (bad/absent timestamps). */
            if (have_audio && !r3_av_ready && apos >= 0 && r3_audio_t0 >= 0) {
                int64_t vo = r3_vorigin >= 0 ? r3_vorigin : bts[rd % NB] - rts[rd % NB];
                int64_t sk = r3_audio_t0 - vo;
                r3_av_skew = (sk < -1000000 || sk > 1000000) ? 0 : sk;
                r3_av_ready = 1;
            }
            int64_t ae = (have_audio && apos >= 0) ? apos + r3_av_skew : apos;
            if (sd_pend && have_audio && r3_av_ready && apos >= 0 && dbg_on()) {
                if (!sd_at) sd_at = osGetTime();
                else if (osGetTime() - sd_at > 3000) {
                    sd_pend = 0;
                    FILE *df = fopen("sdmc:/moflex_player/seek_debug.txt", "a");
                    if (df) {
                        int64_t vpos = bts[rd % NB], arel = apos + r3_audio_t0;   /* content times */
                        fprintf(df, "%s %s target=%lld land=%lld audio_t0=%lld skew=%lld | 3s: video=%lld audio=%lld diff=%lldms vl_err=%.0fms lock=%d speed=%.4f tr=%d\n",
                                BUILD_TAG, sd_kind ? "worker" : "ui", (long long)sd_T / 1000, (long long)sd_lts / 1000,
                                (long long)r3_audio_t0 / 1000, (long long)r3_av_skew / 1000,
                                (long long)vpos / 1000, (long long)arel / 1000, (long long)(vpos - arel) / 1000,
                                vl_err / 1000.0, vl_on, (double)r3_aspeed, s.tr_active);
                        fclose(df);
                    }
                }
            }
            if (have_audio && apos >= 0 && r3_av_ready) {
                /* display lock: frame n shows on refresh base + round((n - n0) * vk) */
                u32 vb = C3D_FrameCounter(0);
                #define VL_N(i) ((rts[(i) % NB] + pair_dur / 2) / pair_dur)
                #define VL_DUE(n) (vl_base_vb + (u32)(int64_t)floor((double)((n) - vl_base_n) * vl_vk + 0.5))
                if (!vl_on) {
                    /* anchor to the AUDIO: this frame is due on the refresh when the audio reaches its
                     * time (earlier frames are then dropped, later ones wait). Anchoring on "now" froze
                     * whatever lag the first frame had -- after a seek the audio starts while the decoder
                     * is still catching up, and the picture stayed that far behind the sound. */
                    vl_on = 1; vl_base_n = VL_N(rd); vl_err = 0; vl_cnt = 0;
                    double dv = (double)(rts[rd % NB] - ae) * VL_HZ / 1e6;   /* refreshes until it is due */
                    vl_base_vb = vb + (u32)(s32)floor(dv + 0.5);
                    if (r3_aspeed != vl_speed) r3_set_aspeed(vl_speed);
                }
                while ((wr - rd) > 1 && ready[(rd + 1) % NB] && (s32)(vb - VL_DUE(VL_N(rd + 1))) >= 0) { ready[rd % NB] = 0; rd++; st_drop++; }
                if ((s32)(vb - VL_DUE(VL_N(rd))) >= 0) {
                    show = rd % NB;
                    /* sync: video content time vs the audio clock, smoothed; steer the audio speed */
                    double e = (double)(rts[show] - ae);
                    vl_err += (e - vl_err) / 32.0;
                    if (vl_err > 60000.0 || vl_err < -60000.0) {     /* off by > 60 ms: re-anchor on the audio */
                        vl_on = 0; r3_set_aspeed(vl_speed);
                    } else if (++vl_cnt >= 24) {
                        /* Rate changes are RARE: each one can tick in the audio (it was set every second
                         * and testers heard a 1 s hitch, louder with the volume up). The trim is set once
                         * at lock; only a drift past 30 ms engages a 0.2% catch-up, released at 5 ms. */
                        vl_cnt = 0;
                        float want = r3_aspeed;
                        if (vl_err > 30000.0)       want = vl_speed * 1.002f;
                        else if (vl_err < -30000.0) want = vl_speed * 0.998f;
                        else if ((r3_aspeed > vl_speed && vl_err < 5000.0) || (r3_aspeed < vl_speed && vl_err > -5000.0)) want = vl_speed;
                        if (want != r3_aspeed) r3_set_aspeed(want);
                    }
                }
                #undef VL_DUE
                #undef VL_N
            } else {
                if (vl_on) { vl_on = 0; if (have_audio && r3_aspeed != vl_speed) r3_set_aspeed(vl_speed); }
                while ((wr - rd) > 1 && ready[(rd + 1) % NB] && rts[(rd + 1) % NB] <= ae + VS_HALF) { ready[rd % NB] = 0; rd++; if (apos >= 0) st_drop++; }
                if (apos < 0) { if (last_shown < 0) show = rd % NB; }             /* pre-roll: show the landing pair */
                else if (ae + VS_HALF >= rts[rd % NB]) show = rd % NB;
            }
        } else if (!playing) {
            if (vl_on) vl_on = 0;                  /* paused: re-anchor on resume */
            if (last_shown < 0 && (wr - rd) > 0 && ready[rd % NB]) show = rd % NB;   /* a seek landed while paused */
        }

        /* ---- draw: video pair (or held frame) + subtitle overlay + bottom panel, one GPU frame ---- */
        if (pv_wait && show >= 0 && apos >= 0) pv_wait = 0;   /* playing: the real position takes over */
        int64_t disp_us = (show >= 0 && !pv_wait) ? bts[show] : (pv_hold || pv_wait) ? pv_disp : (last_shown >= 0 ? last_bts : cur_us);
        if (want_seek && ((kh & (KEY_LEFT | KEY_RIGHT)) || tseek)) { disp_us = seek_to_us < 0 ? 0 : seek_to_us; dirty = 1; }  /* preview the accumulating seek target */
        if (scrubbing) { disp_us = scrub_us; dirty = 1; }   /* preview the dragged position while the finger is down */
        (void)pf_str;

        /* Draw ONLY when a new pair is due (show>=0) or the UI changed (dirty). Between presents the
         * loop keeps decoding at full speed to BANK ahead -- drawing every iteration would peg the loop
         * to the ~60Hz GPU pace and kill the calm-scene surplus that lets busy scenes coast.
         * The subtitle/time-string PREP now lives inside this block too: it used to run every loop
         * iteration (wasted CPU while banking), so calm scenes now spend that time decoding ahead -> a
         * bigger cushion -> heavy scenes coast longer before they get choppy. */
        int drew = 0;
        if ((show >= 0 || dirty || dirty2) && (show >= 0 || last_shown >= 0)) {
            drew = 1;
            static SubBlock vb, vt; subs_view(disp_us, &vb, &vt);   /* empty when off / no cue now */
            char tc[16], td[16], ts[64];
            fmt_time(disp_us, tc, sizeof tc);
            fmt_time(dur_us, td, sizeof td);
            snprintf(ts, sizeof ts, "%s / %s", tc, td);   /* clean current / duration */
            if (strcmp(ts, last_ts)) { snprintf(last_ts, sizeof last_ts, "%s", ts);
                                       C2D_TextBufClear(tmbuf); C2D_TextParse(&ttime, tmbuf, ts); C2D_TextOptimize(&ttime); }
            {   /* the per-eye shift the draw below will apply (same formula), so the wrap leaves room
                 * for it: a full-width line otherwise loses that many px off an edge */
                float lz, lox, loy; r3_frame(&lz, &lox, &loy);
                int ldep = r3_stereo(is3d) ? (int)((float)g_sub_depth * lz + (g_sub_depth < 0 ? -0.5f : 0.5f)) : 0;
                if (ldep < 0) ldep = -ldep;
                ring_sub_prep(&rsb, &vb, ldep);         /* each (re)builds only when it changed */
                ring_sub_prep(&rst, &vt, ldep);
            }
            int b = (show >= 0) ? show : last_shown;
            /* Picture settings act during the YUV->RGB conversion, so a frame already sitting in
             * the ring keeps the old ones -- on a PAUSED frame nothing would change until
             * playback resumed, which is exactly where you want to judge them. Re-convert the
             * frame on screen. The worker is idle while paused, but take its lock anyway: Y2R has
             * one conversion in flight at a time and it is the worker that normally owns it. */
            /* GATE ON !playing, not on "no frame due": show < 0 is also true on a UI repaint
             * between presents, and firing there converted the worker's LATEST frame into an
             * already-queued ring slot -- wrong frame, wrong slot, visible as a glitch. */
            if (g_pq_redo && !playing && s.paused && show < 0 && b >= 0 && !g_yq_cap) {   /* queue mode: the
                * latest decode is ~2 s ahead of the screen; the change shows from the next converted frame */
                g_pq_redo = 0;
                WORKER_LOCK();
                if (g_pq_dirty) { g_pq_dirty = 0; pq_apply(); }
                if (s.fL) { g_y2r_start(s.fL, &r3_texL[b], W, H); g_y2r_wait(&r3_texL[b]); }
                if (is3d && s.fR) { g_y2r_start(s.fR, &r3_texR[b], W, H); g_y2r_wait(&r3_texR[b]); }
                WORKER_UNLOCK();
            }
            /* a zoom overflows the target, which scissors it -- no bars to draw */
            float zm, zox, zoy; r3_frame(&zm, &zox, &zoy);
            /* one decision for the whole frame: stereo, or the left image in both eyes */
            int stereo = r3_stereo(is3d);
            int cv = stereo ? g_conv : 0;
            /* the shift only bares an edge while the picture is NOT overflowing already */
            int cmask = (zm <= 1.001f) ? (cv < 0 ? -cv : cv) : 0;
            float mix = r3_mix(stereo);
            C2D_ImageTint mixt; C2D_AlphaImageTint(&mixt, mix);
            /* a magnified picture really does have magnified disparities, so captions track it */
            int sdep = (int)((float)g_sub_depth * zm + (g_sub_depth < 0 ? -0.5f : 0.5f));
            C2D_Image imR = stereo ? r3_imgR[b] : r3_imgL[b];
            C3D_FrameBegin(C3D_FRAME_SYNCDRAW);   /* draw on the refresh: no tearing; the producer runs meanwhile */
            C2D_TargetClear(topL, black); C2D_SceneBegin(topL);
            C2D_DrawImageAt(r3_imgL[b], zox - cv, zoy, 0, NULL, zm, zm);
            if (mix > 0.0f) C2D_DrawImageAt(imR, zox + cv, zoy, 0, &mixt, zm, zm);
            if (stereo && g_ghost) r3_ghost(r3_imgL[b], zox - cv, imR, zox + cv, zoy, zm);
            r3_mask_edges(cmask, black);
            ring_sub_draw(&rst, stereo ? -sdep : 0, subcol, subout);
            ring_sub_draw(&rsb, stereo ? -sdep : 0, subcol, subout);
            mirror_pointer(&r3_imgL[b], zox - cv, zoy, zm);
            C2D_TargetClear(topR, black); C2D_SceneBegin(topR);
            C2D_DrawImageAt(imR, zox + cv, zoy, 0, NULL, zm, zm);
            if (mix > 0.0f) C2D_DrawImageAt(r3_imgL[b], zox - cv, zoy, 0, &mixt, zm, zm);
            if (stereo && g_ghost) r3_ghost(imR, zox + cv, r3_imgL[b], zox - cv, zoy, zm);
            r3_mask_edges(cmask, black);
            ring_sub_draw(&rst, stereo ? sdep : 0, subcol, subout);
            mirror_pointer(&imR, zox + cv, zoy, zm);
            ring_sub_draw(&rsb, stereo ? sdep : 0, subcol, subout);
            if (g_screen_off) { g_dark_sw(bot); g_panel_force = 1; }      /* dark: panel stale -> force on wake */
            else if (g_submenu) {                                         /* submenu: panel stale on exit */
                /* playing: redraw the menu in a spare refresh (below), not inside this frame's draw --
                 * a menu redraw per arrow press here paused the film for a moment each time */
                static int sm_wait = 0;   /* busy Old-3DS 3D has few spare refreshes: after 4 frames, render here */
                if (playing && g_submenu_stale() && g_sub_last != -1 && ++sm_wait <= 4) ui_tex_blit(bot);
                else { g_submenu_sw(bot, is3d); sm_wait = 0; }
                g_panel_force = 1; }
            else { if (dirty && !pv_hold) g_panel_force = 1;              /* UI changed -> re-render the panel;
                                                                            * seeking: only the bar/time strips move */
                   /* a film frame: reuse the panel texture (kept current between frames, below) so
                    * the present is never late; refresh it here only on a UI change, or when no
                    * spare refresh has come for ~2 s (60 fps material has none) */
                   /* a volume change rides on this present as a strip update (unforced g_panel_prep
                    * takes the cheap path): the slider follows the finger without a full repaint */
                   static int vol_shown = -1; int vnow = (int)(g_vol * 100 + 0.5f);
                   if (show >= 0 && !dirty && !g_panel_force && vnow == vol_shown && ++g_panel_age < 48) ui_tex_blit(bot);
                   else { g_panel_sw(bot, title, disp_us, dur_us, playing); vol_shown = vnow; } }   /* panel (lock toast on top) */
            u64 _tg = svcGetSystemTick(); C3D_FrameEnd(0); pf_gpu += svcGetSystemTick() - _tg;
            dirty2 = dirty; dirty = 0;   /* second pass fills the other buffer (see above) */
            if (show >= 0) {
                if (g_live_mode) {
                    u64 tn = osGetTime(); mir_n++;
                    if (!mir_t) mir_t = tn;
                    if (tn - mir_t >= 1000) {
                        float f = mir_n * 1000.0f / (float)(tn - mir_t);
                        mirror_stats(f, f > 0 ? (float)(s.wr - rd) / f : 0);
                        mir_n = 0; mir_t = tn;
                    }
                }
                u64 nt = svcGetSystemTick();   /* cadence: refreshes this newly-shown frame replaced */
                if (cad_last) { int v = (int)((double)(nt - cad_last) * 1000.0 / SYSCLOCK_ARM11 / VS_MS + 0.5);
                                if (v == 2) cad_v2++; else if (v == 3) cad_v3++; else cad_vx++;
                                /* pattern breaks: a half-refresh rate should alternate (3,2,3,2), a whole one repeat */
                                if (playing && vl_prevhold) {
                                    int half = (vl_vk - floor(vl_vk)) > 0.25;
                                    if (half ? (v == vl_prevhold) : (v != (int)(vl_vk + 0.5))) st_slip++;
                                }
                                vl_prevhold = v;
                                u64 gap = (nt - cad_last) / (SYSCLOCK_ARM11 / 1000);
                                if (playing && gap > (u64)(2 * pair_dur / 1000)) { st_stut++;   /* held > 2 frames */
#ifdef LAB_AUTOPLAY
                                    if (g_lab_stn < 8) { g_lab_st[g_lab_stn][0] = st_shown; g_lab_st[g_lab_stn][1] = bts[show] / 1000;
                                                         g_lab_st[g_lab_stn][2] = gap; g_lab_stn++; }
#endif
                                }
                                if (playing && gap > st_maxgap && gap < 5000) st_maxgap = gap; }
                st_shown++;
                cad_last = nt;
                ready[show] = 0; last_shown = show; last_bts = bts[show]; cur_us = bts[show]; rd++;
                g_r3_last_present = (u32)osGetTime();
#ifdef LAB_AUTOPLAY
                if (g_lab_sync && have_audio && sp_nc > 0 && r3_arate > 0) {
                    int isf = 0; for (int k = 0; k < 16 && k < sp_nf; k++) if (sp_flash[k] == last_bts) isf = 1;
                    if (isf && last_bts != sp_last) {
                        sp_last = last_bts;
                        LightLock_Lock(&g_alk); long long tp = r3_aplayed;
                        for (int i = 0; i < r3_nawb; i++) if (r3_wb[i].status == NDSP_WBUF_DONE && !r3_acnt[i]) tp += r3_wb[i].nsamples;
                        LightLock_Unlock(&g_alk); tp += ndspChnGetSamplePos(0);
                        long long best = 0, bd = -1;
                        for (int k = 0; k < 16 && k < sp_nc; k++) { long long d = tp - sp_click[k]; long long ad = d < 0 ? -d : d; if (bd < 0 || ad < bd) { bd = ad; best = d; } }
                        FILE *sf = fopen("sdmc:/moflex_player/sync_probe.txt", "a");
                        if (sf) { fprintf(sf, "SYNC flash@%lldms offset=%+lldms (rts=%lld ae=%lld t0=%lld skew=%lld skips=%lu)\n",
                                          (long long)last_bts / 1000, best * 1000 / r3_arate, (long long)rts[show] / 1000,
                                          (long long)(r3_apos + r3_av_skew) / 1000, (long long)r3_audio_t0 / 1000, (long long)r3_av_skew / 1000,
                                          (unsigned long)g_st_skipped); fclose(sf); }
                    }
                }
#endif   /* elision starving-guard: the picture actually changed */
            }
        }
        if (s.rd != rd) { s.rd = rd; LightEvent_Signal(&s.wake); }   /* freed slot(s) -> wake the decode thread */

        /* ---- deferred resume/volume checkpoint (off the keypress; written while idle) ---- */
        if (save_pend && --save_delay <= 0) {
            if (cur_us != last_save) { resume_save_us(path, cur_us); last_save = cur_us; }
            if (vol_dirty) { vol_save(); vol_dirty = 0; }
            save_pend = 0;
        }
        if (vol_dirty && !save_pend && osGetTime() - vol_changed_at > 1000) { vol_save(); vol_dirty = 0; }   /* after it settles */

        /* movie finished: STOP in the player (last frame held, bar parked at the end) instead of
         * exiting as if B was pressed. A replays from the start; B leaves as usual. */
        if (s.done && (s.wr - rd) == 0 && g_yq_n == 0 && playing) {
            playing = 0; s.paused = 1;
            if (have_audio) ndspChnSetPaused(0, true);
            resume_clear(path); moflex_watched_set(path, 1);   /* finished -> watched */
            if (dur_us > 0) cur_us = dur_us;
            dirty = 1;
            if (!g_live_mode && autonext_wanted(path)) { result = MOFLEX_EOF; break; }   /* -> next episode */
        }
        /* No banking on this thread now: when no new frame is due (and no UI change), pace to VBlank so
         * the present-due check runs once per refresh -> steady cadence. Present iterations (show>=0)
         * skip this, so C3D_FrameEnd is never double-waited. */
        /* Sleep to the refresh on EVERY pass that drew nothing. (It used to also skip while `dirty`, but
         * before the first pair exists dirty can't be drawn or cleared -- and on Old-3DS the producer
         * runs BELOW this thread on the same core, so the spin starved it: blank screen on "restart".) */
        if (!drew && !inline_produced) { u64 _ti = svcGetSystemTick(); gspWaitForVBlank(); pf_idle += svcGetSystemTick() - _ti; pf_n++;
            /* a spare refresh, and the GPU is done with the last frame: update the panel texture now,
             * for the frame that shows next, so presents only blit it */
            if (playing && !g_screen_off && !g_submenu) {
                int64_t nx = (pv_hold || pv_wait) ? pv_disp : ((s.wr - rd) > 0 && ready[rd % NB]) ? bts[rd % NB] : cur_us;
                g_panel_prep(title, nx, dur_us, playing);
            } else if (playing && !g_screen_off && g_submenu && g_submenu_stale()) {
                g_submenu_prep(is3d);   /* shown by the next film frame (a forced pass only cost a synced frame) */
            } }

        /* Roll the HUD every ~24 presented frames. CADENCE is the judder meter: v2/v3 = frames held 2/3
         * refreshes (good), bad = held 1 or 4+ (judder). d/D = worker decode avg/max ms; i = main idle. */
        if (cad_v2 + cad_v3 + cad_vx >= 24) {
            int wn = s.wk_n > 0 ? s.wk_n : 1;
            st_v2 += cad_v2; st_v3 += cad_v3; st_vx += cad_vx;           /* session totals (ring_stats.txt) */
            st_dec += s.wk_dec; st_decn += s.wk_n; if (s.wk_dmax > st_dmax) st_dmax = s.wk_dmax;
            snprintf(pf_str, sizeof pf_str, " v2:%d v3:%d bad:%d d%.0f D%.0f i%.0f",
                     cad_v2, cad_v3, cad_vx, PF_MS(s.wk_dec) / wn, PF_MS(s.wk_dmax), PF_MS(pf_idle) / (pf_n > 0 ? pf_n : 1));
            cad_v2 = cad_v3 = cad_vx = 0; pf_idle = 0; pf_n = 0;
            s.wk_dec = 0; s.wk_n = 0; s.wk_dmax = 0;
            last_ts[0] = 0;   /* force the clock string to re-parse with the new numbers */
        }
    }
    if (!aptMainLoop() && result == MOFLEX_QUIT_BACK) result = MOFLEX_QUIT_EXIT;
    if (pv_hold) { s.land_cancel = 1; s.pv_mode = 0; pv_hold = 0; }   /* left while seeking: stop a landing, back to normal */
    aptUnhook(&g_ring_apt_cookie);
    /* Leaving: a network read the reader is blocked in must fail NOW (not after the 20 s stall limit,
     * which also reported a false "lost the connection"). The seek hook's cut makes every pending
     * httpfile read return at once without flagging a give-up; cleared again once the threads stop. */
    g_seek_busy = 1; g_seek_cut = 1;

    /* stop + join the decode thread (New-3DS) before freeing anything it uses (demux, decoder, ring) */
    if (threaded) {
        s.run = 0; s.paused = 0; g_ring_susp = 0; LightEvent_Signal(&s.wake);
        threadJoin(dthr, UINT64_MAX); threadFree(dthr);
    }
    if (rthr) { s.run = 0; threadJoin(rthr, UINT64_MAX); threadFree(rthr); rthr = 0; }
    g_reader_on = 0;
    g_seek_busy = 0; g_seek_cut = 0; g_seek_cut_kd = 0;
    r3_retire(&s);                            /* no conversion may outlive the ring textures */
    if (dbg_on()) {   /* one line per playback, appended: how the engine actually did on this console + file */
        {   /* keep it small: start over past 64 KB (a few hundred playbacks) */
            struct stat sst;
            if (stat("sdmc:/moflex_player/ring_stats.txt", &sst) == 0 && sst.st_size > 64 * 1024) remove("sdmc:/moflex_player/ring_stats.txt");
        }
        FILE *sf = fopen("sdmc:/moflex_player/ring_stats.txt", "a");
        if (sf) {
            st_v2 += cad_v2; st_v3 += cad_v3; st_vx += cad_vx; st_dec += s.wk_dec; st_decn += s.wk_n;
            struct mallinfo mi = mallinfo();
            fprintf(sf, "%s | %s %s | %.0fs (playing %.0fs, %.1f fps) shown=%ld stutters=%ld maxgap=%llums cadence v2=%ld v3=%ld bad=%ld slips=%ld lock=%.2f@%.4f panel=%.1fms upl=%.1fms | ui: full=%lu/%.0fms strip=%lu/%.0fms menu=%lu/%.0fms rebake=%.0fms vsave=%lu/%.0fms | drop=%ld starve=%.1fs rdmax=%lums rdslow=%lu src=%s | not-shown: elided=%lu stale=%lu skipped=%lu | busy=%.0f%% fps=%.2f | decode %.2f ms/pair max %.1f | NB=%d+q%d heap peak %lu KB, linear free %lu KB | %s\n",
                    BUILD_TAG, r3_isnew ? "new3ds" : "old3ds", is3d ? "3D" : "2D", (osGetTime() - st_t0) / 1000.0,
                    st_play_ms / 1000.0, st_play_ms ? st_shown * 1000.0 / st_play_ms : 0.0,
                    st_shown, st_stut, (unsigned long long)st_maxgap, st_v2, st_v3, st_vx, st_slip, vl_vk, (double)vl_speed, PF_MS(g_panel_max), PF_MS(g_upl_max),
                    (unsigned long)g_n_pfull, PF_MS(g_t_pfull), (unsigned long)g_n_pstrip, PF_MS(g_t_pstrip),
                    (unsigned long)g_n_menu, PF_MS(g_t_menu), PF_MS(g_t_rebake), (unsigned long)g_n_vsave, PF_MS(g_t_vsave),
                    st_drop, PF_MS(st_starve_ticks) / 1000.0, (unsigned long)g_st_rdmax, (unsigned long)g_st_rdslow,
                    strncmp(path, "bigtop:", 7) ? "sd" : "bigtop",
                    (unsigned long)g_st_elide, (unsigned long)g_st_yqstale, (unsigned long)g_st_skipped,
                    st_play_ms ? PF_MS(g_st_busy) * 100.0 / st_play_ms : 0.0, 1e6 / (double)pair_dur,
                    st_decn ? PF_MS(st_dec) / st_decn : 0.0, PF_MS(st_dmax), NB, g_yq_cap,
                    (unsigned long)(mi.arena / 1024), (unsigned long)(linearSpaceFree() / 1024), title);
#ifdef LAB_AUTOPLAY
            {   double tk = SYSCLOCK_ARM11 / 1000.0, pl = st_play_ms ? st_play_ms : 1;
                fprintf(sf, "LAB y2r: n=%llu start %.2f ms/s, wait %.2f ms/s, texflush %.2f ms/s (%.3f ms each) | queue convert %.1f ms/s | noq=%d noflush=%d\n",
                        (unsigned long long)g_lt_n, g_lt_ystart / tk * 1000 / pl, g_lt_ywait / tk * 1000 / pl,
                        g_lt_yflush / tk * 1000 / pl, g_lt_n ? g_lt_yflush / tk / g_lt_n : 0.0, g_lt_conv / tk * 1000 / pl,
                        g_lab_noq, g_lab_noflush);
                for (int i = 0; i < g_lab_stn; i++)
                    fprintf(sf, "LAB stutter %d: frame #%ld  video %lld ms  gap %lld ms\n", i, (long)g_lab_st[i][0],
                            (long long)g_lab_st[i][1], (long long)g_lab_st[i][2]); 
                for (int i = 0; i < g_lab_ffn; i++)
                    fprintf(sf, "LAB ff: at %lld ms (of %lld) tapped +5 s -> 12 s later at %lld ms (moved %+lld ms) %s, landing took %lld ms\n",
                            g_lab_ffl[i][0], g_lab_ffl[i][2], g_lab_ffl[i][1], g_lab_ffl[i][1] - g_lab_ffl[i][0],
                            g_lab_ffl[i][3] ? "playing" : "PAUSED", g_lab_ffl[i][4]);
                g_lab_ffn = 0;
                for (int i = 0; i < g_lab_avn; i++)
                    fprintf(sf, "LAB avsync: wall %lld ms  sound %lld ms  sound-wall %+lld ms  sound queued %lld ms  speed %.2f\n",
                            (long long)g_lab_av[i][0], (long long)g_lab_av[i][1], (long long)(g_lab_av[i][1] - g_lab_av[i][0]),
                            (long long)g_lab_av[i][2], (double)g_live_k);
                g_lab_avn = 0; }
#endif
            fclose(sf);
        }
    }
    g_ring_lock = NULL; g_ring_wake = NULL; g_ring_s = NULL;   /* s.lock/s.wake go out of scope after this */

    if (dur_us > 0 && cur_us >= dur_us - 10000000) { resume_clear(path); moflex_watched_set(path, 1); }
    else if (cur_us > 3000000) resume_save_us(path, cur_us);
    /* These paths have no "finished" branch -- they fall out of the loop at end of stream and
     * return QUIT_BACK, so end-of-file looks exactly like B. Position tells them apart: within
     * two seconds of the end, and with no button having set another result, this was the end of
     * the movie. Two seconds rather than ten so quitting near the end is still quitting. */
    if (result == MOFLEX_QUIT_BACK && dur_us > 0 && cur_us >= dur_us - 2000000 &&
        autonext_wanted(path)) result = MOFLEX_EOF;
    if (vol_dirty) vol_save();
    mb_drop();
    /* release panel services (restore backlight first so we never leave the screen dark) */
    if (g_screen_off) { GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH); g_screen_off = 0; g_idle_dark = 0; g_top_on = 1; }
    if (g_lcd_ok) { gspLcdExit(); g_lcd_ok = 0; }
    if (g_mcu_ok) { mcuHwcExit(); g_mcu_ok = 0; }
    ptmuExit();
    r3_audio_close();   /* unconditional: also frees a partial bank when setup failed */
    r3_vq_clear();
    C2D_TextBufDelete(sbuf); C2D_TextBufDelete(tmbuf); C2D_TextBufDelete(subbuf); C2D_TextBufDelete(subbufT);
    for (int i = 0; i < NB; i++) { C3D_TexDelete(&r3_texL[i]); if (is3d) C3D_TexDelete(&r3_texR[i]); }
    subtex_free();
    ui_tex_free();   /* release the software-UI panel texture before C3D shuts down */
    ui_capture(0);   /* the app draws to the real framebuffer again */
    gspWaitForVBlank(); gspWaitForVBlank();
    gpu_park_program(); C2D_Fini(); C3D_Fini(); g_y2r_exit();
    gfxSet3D(false);
    /* Hand a CLEAN gfx state back to the app ONLY when returning to it (BACK/OPEN). On EXIT the app is
     * closing -- doing gfxExit()+gfxInitDefault() during the applet close hangs on "closing software",
     * so skip it and let the process tear down. */
    if (result != MOFLEX_QUIT_EXIT) {
        gfxExit(); gfxInitDefault();
        /* hand the top screen back in the app UI's own format (16-bit, single-buffered, 2D) so nothing
         * flips format while it's on screen afterwards -- that flip was the glitch frame on exit */
        gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
        gfxSetDoubleBuffering(GFX_TOP, false);
        gfxSet3D(false);
        for (int fb = 0; fb < 2; fb++) {   /* fresh buffers hold garbage: black them before the app repaints */
            u16 fw = 0, fh = 0; u8 *p;
            p = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fw, &fh);  if (p) memset(p, 0, (size_t)fw * fh * 2);
            p = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &fw, &fh); if (p) memset(p, 0, (size_t)fw * fh * 3);
            gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();   /* paced: unpaced swaps here crashed gsp */
        }
    }
    if (s.trf) { fclose(s.trf); s.trf = NULL; }
    av_frame_free(&fL); av_frame_free(&fR);
    mobi_close(&ctx); free(ctx.priv_data); mfx_close(&m); fclose(f);
    return result;
}

/* ---- APT (HOME button / sleep) handling during playback ----
 * Pressing HOME hands the screens + GPU to the HOME-menu applet. Without a hook the player keeps
 * its custom GPU state (RGB565 + 3D + double-buffer) and active audio, which deadlocks the
 * transition -> the console hangs. The hook pauses audio + lights the bottom screen on the way
 * out, and re-applies our screen config + resumes audio on the way back. */
static aptHookCookie g_apt_cookie;
static volatile int  g_apt_is3d = 0, g_apt_have_audio = 0, g_apt_playing = 1, g_apt_redraw = 0;
static int g_apt_w = 0, g_apt_h = 0, g_apt_y2r = 0;

static void mp_apt_hook(APT_HookType hook, void *param) {
    (void)param;
    switch (hook) {
        case APTHOOK_ONSUSPEND:
        case APTHOOK_ONSLEEP:
            /* Hand back EVERY video-only hardware resource before the HOME/sleep applet takes the
             * GPU. Menus don't hold Y2R or gsp::Lcd; keeping them open across the transition
             * hard-locks the GSP (needs a power-off). Release them here, re-acquire on restore. */
            if (g_apt_have_audio) ndspChnSetPaused(0, true);                 /* silence while suspended */
            if (g_screen_off) { GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH); g_screen_off = 0; g_idle_dark = 0; g_top_on = 1; }
            if (g_lcd_ok) gspLcdExit();                                      /* release gsp::Lcd */
            if (g_apt_y2r) { y2r_video_drain(); y2r_video_exit(); }          /* release Y2R */
            gfxSet3D(false);                                                 /* the HOME menu is 2D */
            break;
        case APTHOOK_ONRESTORE:
        case APTHOOK_ONWAKEUP:
            if (g_apt_y2r) y2r_video_init(g_apt_w, g_apt_h);                 /* re-acquire Y2R */
            if (g_lcd_ok) gspLcdInit();                                      /* re-acquire gsp::Lcd */
            if (g_apt_have_audio && g_apt_playing) ndspChnSetPaused(0, false);   /* resume only if we were playing */
            g_apt_redraw = 1;   /* the loop re-applies our screen format AFTER libctru's gfx hook restores */
            break;
        default: break;
    }
}

/* Classic 2D pacing against the audio worker's clock. Waits until the audio reaches this frame's
 * time (minus a small lead for the screen) and returns how late the frame is (us, <=0 = on time).
 * The clock only steps once per audio packet (~43 ms), so it is interpolated from when it last
 * moved -- otherwise frames would be released in clumps. While the clock is offline (start, after
 * a seek) frames wait up to 2 s for it, then run free so a silent/odd file still plays. */
static int64_t classic_pace(int64_t vts, int64_t *off_since) {
    const int64_t lead = 20000;
    const double tpus = SYSCLOCK_ARM11 / 1000000.0;
    for (int spins = 0; spins < 400; spins++) {   /* <= ~0.8 s per frame */
        int64_t a = g_aud_play_us;
        if (a < 0) {
            int64_t now = (int64_t)osGetTime();
            if (*off_since < 0) *off_since = now;
            if (now - *off_since > 2000) return 0;   /* audio isn't coming: don't hold the picture */
            svcSleepThread(2000000); continue;
        }
        *off_since = -1;
        if (g_aw_paused) return 0;
        int64_t el = (int64_t)((svcGetSystemTick() - g_aud_upd_tick) / tpus);
        if (el > 100000) el = 100000;
        int64_t d = vts - (a + el) - lead;
        if (d <= 0) return -d;
        svcSleepThread(d > 4000 ? 4000000 : d * 1000);
    }
    return 0;
}

/* Classic audio-paced player: software framebuffer, no GPU ring. Handles 2D everywhere and is the
 * fallback for 3D when the ring engine can't run. Reached only via the thin moflex_play() dispatcher
 * below -- never called directly, so its big stack frame never stacks under moflex_play_ring's. */
static MoflexResult moflex_play_classic(const char *path) {
    init_luts();
    vol_load();
    g_hq_avail = 0;   /* the HQ (color-depth) toggle is a ring-only feature; classic is always 24-bit */

    FILE *f = media_fopen(path);
    if (!f) { printf("\x1b[2J\x1b[Hfopen failed\npress A\n"); mp_wait_key(); return MOFLEX_ERROR; }

    mobi_opt = 14;   /* prefetch + idct-skip + DC-only: bit-exact, ~6-8% faster decode (esp. Old 3DS) */

    /* SUPER MOFLEX: bound the demuxer to the block region so the classic engine (used as the
     * ring's fallback) never reads the appended trailer as video -- that showed as a black
     * screen / garbage. Trailer subtitles still load; the trailer audio track is ring-only. */
    trailer_probe(f);
    MfxDemux m;
    int cmo = g_tra.present ? mfx_open_window(&m, f, 0, g_tra.payload_off) : mfx_open_auto(&m, f, path);
    if (cmo != 0) { printf("\x1b[2J\x1b[Hmfx_open failed\npress A\n"); mp_wait_key(); fclose(f); return MOFLEX_ERROR; }

    int vi = -1, ai = -1;
    for (int i = 0; i < m.nb_streams; i++) {
        if (m.streams[i].media_type == MFX_TYPE_VIDEO && vi < 0) vi = i;
        if (m.streams[i].media_type == MFX_TYPE_AUDIO && ai < 0) ai = i;
    }
    if (vi < 0) { printf("\x1b[2J\x1b[Hno video\npress A\n"); mp_wait_key(); mfx_close(&m); fclose(f); return MOFLEX_ERROR; }
    int W = m.streams[vi].width, H = m.streams[vi].height;
    int arate = ai >= 0 ? m.streams[ai].sample_rate : 44100;
    int chn   = ai >= 0 ? m.streams[ai].channels    : 2;
    int is3d  = mfx_detect_stereo(&m);   /* frame-interleaved 3D vs flat 2D (auto from frame-rate ratio) */

    { bool isnew = false; APT_CheckNew3DS(&isnew);
      g_old3d_warn = (!isnew && is3d); }   /* Old 3DS can't decode the doubled 3D frames in real time */
    /* The video is shown as its frame is READ, while audio sits buffered ahead of what's heard -> the
     * picture leads the sound by ~the audio-queue depth. Shallower queue = tighter lip-sync. 2D races
     * ahead (light decode) so it needs the shallowest; 3D a bit deeper for slack against decode dips. */
    int nwb = is3d ? 8 : 4;   /* tuned for lip-sync (deeper queue = picture leads sound more) */

    AVCodecContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.width = W; ctx.height = H;
    ctx.priv_data = calloc(1, mobi_ctx_size());
    if (!ctx.priv_data || mobi_init(&ctx) != 0) { free(ctx.priv_data); mfx_close(&m); fclose(f); return MOFLEX_ERROR; }
    AVFrame *out = av_frame_alloc();
    /* two decoded-frame sets (L,R each): decode into one while the worker blits the other */
    AVFrame *setL[2] = { av_frame_alloc(), av_frame_alloc() };
    AVFrame *setR[2] = { av_frame_alloc(), av_frame_alloc() };
    int cur_set = 0, pair_in_flight = 0;

    status_off();
    gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);   /* 24-bit video (RGB565 banded the gradients) */
    gfxSetDoubleBuffering(GFX_TOP, true);   /* MUST be on: both eyes go to the back
        buffer and appear together only on gfxSwapBuffers. Single-buffered here would
        make the left eye update before the right (branding_show() turns this off). */
    gfxSet3D(is3d);                          /* 3D on for interleaved stereo; off = flat 2D */

    int use_y2r = y2r_video_init(W, H);   /* hardware YUV->RGB conversion */
    int y2r_started = 0;                   /* a Y2R(left-eye) conversion is in flight */
    (void)bw_init; (void)setL; (void)setR; (void)cur_set; (void)pair_in_flight;

    /* short movie title: the embedded movie's real name if playing inside a CIA, else the filename */
    const char *base = strrchr(path, '/'); base = base ? base + 1 : path;
    char title[200];
    const char *cia_title = cia_selection_title(path);
    if (cia_title) snprintf(title, sizeof(title), "%s", cia_title);
    else {
        snprintf(title, sizeof(title), "%s", base);
        size_t L = strlen(title);                      /* hide extension */
        if (L > 7 && !strcasecmp(title + L - 7, ".moflex")) title[L - 7] = 0;
        else if (L > 4 && !strcasecmp(title + L - 4, ".zip")) title[L - 4] = 0;
        else if (L > 4 && !strcasecmp(title + L - 4, ".cia")) title[L - 4] = 0;
    }

    subs_autoload(path);   /* load a matching .srt (sidecar or moviedata/) if one exists */
    if (g_nsubs == 0 && g_tra.present && g_tra.sub_n > 0) {   /* trailer subtitles (SUPER MOFLEX) */
        if (g_trsub_sel < 0 || g_trsub_sel >= g_tra.sub_n) g_trsub_sel = 0;
        if (trsub_stash_f(f, path, g_trsub_sel)) subs_load(EMB_SRT);
    }
    def_apply_subs(g_tra.lang_main);   /* single-audio path: the file's main language */

    /* audio */
    #undef NWB
    #define NWB 16
    #define ABUF_SAMPLES (16 * 1024)
    ndspWaveBuf wbuf[NWB];
    int16_t *abuf[NWB] = { 0 };
    int have_audio = (ai >= 0);
    memset(wbuf, 0, sizeof(wbuf));
    /* Audio on its own WORKER thread (core 1, own file handle) -- the same design that keeps the
     * 3D ring player's sound clean on the Old 3DS. Fed inline from this loop, 2D audio had only the
     * few buffers lip-sync allowed (~130 ms), so any slow frame decode emptied it: audible stutter
     * while the picture stayed smooth. Now audio is the clock and each frame waits for it. */
    Thread awt = NULL;
    if (have_audio) {
        g_aw_stop = 0; g_aw_paused = 0; g_aw_seek = 0;
        g_aud_play_us = -1; g_aud_start = -1;
        APT_SetAppCpuTimeLimit(30);
        s32 aprio = 0x30; svcGetThreadPriority(&aprio, CUR_THREAD_HANDLE);
        awt = threadCreate(audio_worker, (void *)path, 16 * 1024, aprio - 1, 1, false);
    }
    int64_t aw_off_since = -1;   /* ms when the audio clock went offline (start/seek) */
    /* moflex stamps a time per BLOCK (~1 s of frames), not per frame: pacing every frame to that
     * held the block's first frame, then let the rest go at once -- a few frames, then a pause.
     * Per-frame time = the block's time + frames since it began x the frame duration. */
    int64_t fdur = 40000, v_bts = -1; int v_k = 0;
    if (m.streams[vi].tb_den > 0) {
        int64_t pd = (int64_t)m.streams[vi].tb_num * 1000000 / m.streams[vi].tb_den;
        if (pd >= 8000 && pd <= 100000) fdur = pd;
    }
    if (is3d && !m.tb_is_eye) fdur /= 2;   /* 3D: frames are eyes; the timebase may be the pair rate */
    if (have_audio && !awt) {
        ndspChnReset(0);
        ndspChnSetInterp(0, NDSP_INTERP_POLYPHASE);
        ndspChnSetRate(0, (float)arate);
        ndspChnSetFormat(0, chn == 2 ? NDSP_FORMAT_STEREO_PCM16 : NDSP_FORMAT_MONO_PCM16);
        float mix[12]; memset(mix, 0, sizeof(mix)); mix[0] = mix[1] = 1.0f;
        ndspChnSetMix(0, mix);
        for (int i = 0; i < NWB; i++) {
            abuf[i] = (int16_t *)linearAlloc(ABUF_SAMPLES * chn * sizeof(int16_t));
            wbuf[i].data_vaddr = abuf[i]; wbuf[i].status = NDSP_WBUF_DONE;
        }
    }

    MoflexResult result = MOFLEX_QUIT_BACK;
    int wb_idx = 0;
    /* 3D pairing: frames alternate L(even),R(odd) by absolute video index.
       Present a stereo frame ONLY when a consecutive L+R both decode, so the
       two eyes are always the same moment (never a mismatched pair). */
    int vidx = 0, left_ok = 0, left_vidx = -2;
    int playing = 1, dirty = 1, since_panel = 999, vol_dirty = 0;
    /* Deferred checkpoint. An SD write goes through the FS service and takes hundreds of ms; doing it
     * straight from the pause handler blocked the loop inside fclose(), so the pause -- and the next
     * keypress, which hidScanInput() never got to sample -- appeared to hang. Arm it on pause instead
     * and let the idle branch write it once the paused frame is already on screen. */
    int save_pend = 0, save_delay = 0;
    #define SAVE_DELAY_FRAMES 30   /* ~0.5s: a quick pause/unpause never touches the card at all */
    int64_t cur_us = 0, dur_us = m.duration_us;
    int64_t seek_to_us = 0; int want_seek = 0, shold = 0;
    MfxPacket pkt;

    /* perf timing: accumulate decode/blit/audio ticks, report per second */
    u64 dbg_dec = 0, dbg_blit = 0, dbg_aud = 0; int dbg_vf = 0, dbg_pairs = 0, dbg_ap = 0; u64 dbg_win = osGetTime();

    /* auto-resume where we left off (unless within 10s of the end) */
    int64_t rpos = resume_load(path), last_save = 0;
    if (rpos > 3000000 && (dur_us <= 0 || rpos < dur_us - 10000000)) {
        seek_to_us = rpos; want_seek = 1; last_save = rpos;
    }

    g_lcd_ok = R_SUCCEEDED(gspLcdInit());   /* per-screen backlight control for the bottom-screen-off button */
    g_screen_off = 0;
    ptmuInit();                                          /* charging state + coarse level */
    g_mcu_ok = R_SUCCEEDED(mcuHwcInit());                /* exact 0-100% (needs mcu::HWC in the CIA RSF) */
    g_batt_pct = -1; g_batt_next = 0;

    /* handle HOME/sleep cleanly (release Y2R + gsp::Lcd, pause audio, restore GPU state) */
    g_apt_is3d = is3d; g_apt_have_audio = have_audio; g_apt_playing = playing; g_apt_redraw = 0;
    g_apt_w = W; g_apt_h = H; g_apt_y2r = use_y2r;
    aptHook(&g_apt_cookie, mp_apt_hook, NULL);

    while (aptMainLoop()) {
        g_apt_playing = playing;                       /* keep the hook's resume decision in sync */
        if (g_apt_redraw) {                            /* returned from HOME: re-apply our screen config + repaint */
            g_apt_redraw = 0; dirty = 1;
            gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);   /* keep 24-bit after returning from HOME */
            gfxSetDoubleBuffering(GFX_TOP, true);
            gfxSet3D(is3d);
        }
        hidScanInput();
        u32 kd = hidKeysDown(), kh = hidKeysHeld();
        touchPosition tp; hidTouchRead(&tp);

        if (g_screen_off) {   /* bottom screen is dark: the first input just wakes it (no action) */
            if (kd) { GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH); g_screen_off = 0; g_idle_dark = 0; g_top_on = 1; dirty = 1; }
            goto after_input;
        }

        /* ---- controls (direct, nothing to select): A play/pause,
               Left/Right (hold) rewind/FF, Up/Down volume, B back ---- */
        if (kd & KEY_B) { result = MOFLEX_QUIT_BACK; break; }
        if (kd & KEY_A) { playing = !playing; if (awt) g_aw_paused = !playing; else if (have_audio) ndspChnSetPaused(0, !playing); dirty = 1;
                          save_pend = !playing; save_delay = SAVE_DELAY_FRAMES; }   /* arm only; unpausing disarms it */
        if (kd & KEY_UP)   { int s = (int)(g_vol / 0.25f + 0.0001f); g_vol = (s + 1) * 0.25f; if (g_vol > 4.0f) g_vol = 4.0f; vol_dirty = 1; dirty = 1; }   /* snap up to the 25% grid, capped at 400% */
        if (kd & KEY_DOWN) { int s = (int)(g_vol / 0.25f + 0.9999f); g_vol = (s - 1) * 0.25f; if (g_vol < 0.25f) g_vol = 0.25f; vol_dirty = 1; dirty = 1; }
        {   /* Left/Right seek: ACCUMULATE the target while held (bar previews it) -- the seek
             * itself fires on RELEASE below, same feel as the ring player. Firing per repeat here
             * did seek->play->seek->play: visibly jumpy on sparse-keyframe files. */
            int sdir = (kh & KEY_RIGHT) ? 1 : ((kh & KEY_LEFT) ? -1 : 0);
            if (sdir == 0) shold = 0;
            else {
                int fire = (kd & (KEY_RIGHT | KEY_LEFT)) ? 1 : 0;   /* initial press */
                if (!fire) { shold++; if (shold > 8 && (shold % 3 == 0)) fire = 1; }  /* repeat while held */
                if (fire) { seek_to_us = (want_seek ? seek_to_us : cur_us) + (int64_t)sdir * SEEK_TAP_US;
                            if (seek_to_us < 0) seek_to_us = 0;
                            if (dur_us > 0 && seek_to_us > dur_us) seek_to_us = dur_us;
                            want_seek = 1; dirty = 1; }
            }
        }

        if (kd & KEY_SELECT) {   /* SELECT: subtitle options */
            if (have_audio) ndspChnSetPaused(0, true);
            sub_menu(path, is3d);
            if (have_audio) ndspChnSetPaused(0, !playing);
            dirty = 1;
            if (!playing) { want_seek = 1; seek_to_us = cur_us; }   /* re-render the frozen frame with the new subtitle */
        }

        /* ---- touch (always active) ---- */
        if ((kd | kh) & KEY_TOUCH) {
            int px = tp.px, py = tp.py;
            if (py >= BAR_Y - 8 && py <= BAR_Y + BAR_H + 8 && px >= BAR_X && px <= BAR_X + BAR_W) {
                if (kd & KEY_TOUCH) { seek_to_us = (int64_t)((double)(px - BAR_X) / BAR_W * dur_us); want_seek = 1; }
            } else if (px >= VOL_X - 6 && px <= VOL_X + 18 && py >= VOL_Y - 10 && py <= VOL_Y + VOL_H + 10) {
                float nv = (float)(VOL_Y + VOL_H - py) / VOL_H * 4.0f;   /* extends past the ends so 0% and 400% are reachable */
                if (nv < 0.25f) nv = 0.25f; if (nv > 4.0f) nv = 4.0f;
                g_vol = nv; vol_dirty = 1; dirty = 1;   /* save deferred; dragging the slider must not write to SD each tick */
            } else if (kd & KEY_TOUCH) {
                if (g_lcd_ok && px >= DIM_X && px < DIM_X + DIM_W && py >= DIM_Y && py < DIM_Y + DIM_H) {
                    GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM); g_screen_off = 1;   /* dark until any button press */
                } else if (px >= AL_X && px < AL_X + AL_W && py >= AL_Y && py < AL_Y + AL_H) {
                    g_autolvl = !g_autolvl; al_reset(); pq_save(); dirty = 1;   /* LVL */
                } else if (px >= ZM_X && px < ZM_X + ZM_W && py >= ZM_Y && py < ZM_Y + ZM_H) {
                    if (have_audio) ndspChnSetPaused(0, true);      /* VIEW: picture settings */
                    view_menu_sw();
                    if (have_audio) ndspChnSetPaused(0, !playing);
                    dirty = 1;
                    if (!playing) { want_seek = 1; seek_to_us = cur_us; }   /* re-convert the held frame */
                } else if (px >= CC_X && px < CC_X + CC_W && py >= CC_Y && py < CC_Y + CC_H) {   /* CC: subtitle options */
                    if (have_audio) ndspChnSetPaused(0, true);
                    sub_menu(path, is3d);
                    if (have_audio) ndspChnSetPaused(0, !playing);
                    dirty = 1;
                    if (!playing) { want_seek = 1; seek_to_us = cur_us; }   /* re-render the frozen frame with the new subtitle */
                } else if (py >= PLAY_CY - 20 && py <= PLAY_CY + 20) {
                    if (px >= PLAY_CX - 20 && px <= PLAY_CX + 20) { playing = !playing; if (awt) g_aw_paused = !playing; else if (have_audio) ndspChnSetPaused(0, !playing); dirty = 1;
                          save_pend = !playing; save_delay = SAVE_DELAY_FRAMES; }   /* arm only (same as KEY_A) */
                    else if (px >= RW_CX - 18 && px <= RW_CX + 18) { seek_to_us = cur_us - SEEK_TAP_US; want_seek = 1; }
                    else if (px >= FF_CX - 18 && px <= FF_CX + 18) { seek_to_us = cur_us + SEEK_TAP_US; want_seek = 1; }
                } else if (py >= BTN_Y && py < BTN_Y + BTN_H) {   /* BACK / OPEN / EXIT */
                    if      (px >= BKB_X && px < BKB_X + BKB_W) { result = MOFLEX_QUIT_OPEN; break; }   /* OPEN VIDEO */
                    else if (px >= OPB_X && px < OPB_X + OPB_W) { result = MOFLEX_QUIT_MANAGE; break; }   /* MANAGE VIDEOS */
                    else if (px >= EXB_X && px < EXB_X + EXB_W) { result = MOFLEX_QUIT_ADD; break; }   /* ADD VIDEO */
                }
            }
        }
    after_input: ;

        /* ---- apply a requested seek (on L/R release; taps execute immediately) ---- */
        if (want_seek && !(kh & (KEY_LEFT | KEY_RIGHT))) {
            if (y2r_started) { y2r_video_drain(); y2r_started = 0; }   /* drop any in-flight Y2R */
            do_seek(&m, &ctx, seek_to_us);
            vidx = 0; left_ok = 0;          /* re-establish L/R pairing after seek */
            if (awt) g_aw_paused = 1;      /* hush the old position while the video seeks */
            else if (have_audio) {
                ndspChnWaveBufClear(0);
                ndspChnSetPaused(0, !playing);   /* keep paused if we were paused (seek doesn't auto-play) */
                for (int i = 0; i < NWB; i++) wbuf[i].status = NDSP_WBUF_DONE;
                wb_idx = 0;
            }
            /* show the landing frame right away; audio then resumes synced to it */
            prime_after_seek(&m, &ctx, out, W, H, &cur_us, &vidx, &left_ok, &left_vidx, is3d);
            v_bts = -1;
            if (awt) {   /* audio restarts where the VIDEO landed (a keyframe), not the raw target */
                g_aud_play_us = -1; g_aw_seek_us = cur_us; g_aw_seek = 1; g_aw_paused = !playing;
                aw_off_since = -1;
            }
            want_seek = 0; dirty = 1;
        }

        /* ---- decode one packet (if playing) ---- */
        if (playing) {
            int rc = mfx_next_packet(&m, &pkt);
            if (rc != 1) { playing = 0; dirty = 1; if (awt) g_aw_paused = 1; else if (have_audio) ndspChnSetPaused(0, true); }
            else {
                cur_us = m.ts;
                if (cur_us < 0) cur_us = 0;
                if (dur_us > 0 && cur_us > dur_us) cur_us = dur_us;
                /* NOTE: no periodic resume write here -- an SD write mid-stream stalls the FS
                 * service and hitches the video (the shared SDMC path). We checkpoint only when
                 * stopped: on pause (above) and on exit (done:), when the read loop is idle. */
                int mt = m.streams[pkt.stream_index].media_type;
                if (mt == MFX_TYPE_AUDIO && awt) { /* the audio worker reads its own copy */ }
                else if (mt == MFX_TYPE_AUDIO && have_audio && pkt.stream_index != ai) { /* other track */ }
                else if (mt == MFX_TYPE_AUDIO && have_audio) {
                    u64 ta = svcGetSystemTick();
                    ndspWaveBuf *wb = &wbuf[wb_idx];
                    int spins = 0;
                    /* wait for a free audio buffer WITHOUT scanning input here --
                       scanning would eat the button-press edge the main loop needs. */
                    while (wb->status != NDSP_WBUF_FREE && wb->status != NDSP_WBUF_DONE) {
                        gspWaitForVBlank();
                        if (!aptMainLoop()) { result = MOFLEX_QUIT_EXIT; goto done; }
                        if (++spins > 150) break;
                    }
                    int fr = adpcm_moflex_decode(pkt.data, pkt.size, chn, abuf[wb_idx]);
                    if (fr > 0 && fr <= ABUF_SAMPLES) {
                        if (g_vol != 1.0f) {
                            int16_t *s = abuf[wb_idx]; int ns = fr * chn;
                            for (int i = 0; i < ns; i++) { int v = (int)(s[i] * g_vol);
                                s[i] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v)); }
                        }
                        DSP_FlushDataCache(abuf[wb_idx], fr * chn * sizeof(int16_t));
                        memset(wb, 0, sizeof(*wb));
                        wb->data_vaddr = abuf[wb_idx]; wb->nsamples = fr;
                        ndspChnWaveBufAdd(0, wb);
                        wb_idx = (wb_idx + 1) % nwb;   /* nwb = 16 (3D) or 4 (2D) -> tighter 2D A/V */
                    }
                    dbg_aud += svcGetSystemTick() - ta; dbg_ap++;
                } else if (mt == MFX_TYPE_VIDEO) {
                    AVPacket ap; ap.data = pkt.data; ap.size = pkt.size;
                    int got = 0, eye = vidx & 1;
                    u64 t0 = svcGetSystemTick();
                    int ok = (mobi_decode(&ctx, out, &got, &ap) >= 0 && got);  /* decode every frame (keeps ref chain) */
                    dbg_dec += svcGetSystemTick() - t0; dbg_vf++;
                    int64_t vts;
                    if (m.ts != v_bts) { v_bts = m.ts; v_k = 0; }
                    vts = v_bts + (int64_t)v_k++ * fdur;
                    if (awt && ok && (!is3d || eye == 1)) {   /* pace to the audio clock */
                        int64_t late = classic_pace(vts, &aw_off_since);
                        if (late > 2000000 && !g_aw_paused) {   /* fell far behind: bring the audio back to the picture */
                            g_aud_play_us = -1; g_aw_seek_us = vts; g_aw_seek = 1; aw_off_since = -1;
                        } else if (late > 150000) ok = 0;     /* behind: decode only, skip the blit to catch up */
                    }
                    (void)y2r_started; (void)use_y2r;
                    if (!is3d) {                           /* 2D: every frame is a full flat frame -> present it */
                        if (ok) { u64 tb = svcGetSystemTick(); blit_eye(out, GFX_LEFT, W, H); dbg_blit += svcGetSystemTick() - tb;
                                  sub_overlay(0, cur_us);
                                  gfxFlushBuffers(); gfxSwapBuffers(); dbg_pairs++; }
                    } else if (eye == 0) {                 /* left eye */
                        if (ok) { u64 tb = svcGetSystemTick(); blit_eye(out, GFX_LEFT, W, H); dbg_blit += svcGetSystemTick() - tb; left_ok = 1; left_vidx = vidx; }
                        else left_ok = 0;
                    } else {                              /* right eye: present only a matched pair */
                        if (ok && left_ok && vidx == left_vidx + 1) {
                            u64 tb = svcGetSystemTick(); blit_eye(out, GFX_RIGHT, W, H); dbg_blit += svcGetSystemTick() - tb;
                            sub_overlay(1, cur_us);        /* draw the cue on both eyes */
                            gfxFlushBuffers(); gfxSwapBuffers();
                            dbg_pairs++;
                        }
                        left_ok = 0;
                    }
                    vidx++;                               /* always advance -> parity tracks the stream */
                    /* report timing ~once per second */
                    u64 nowm = osGetTime();
                    if (nowm - dbg_win >= 1000) {
                        double tpms = SYSCLOCK_ARM11 / 1000.0;   /* ticks per ms (Old 3DS clock) */
                        g_dbg_fps = dbg_pairs;
                        g_dbg_dec10  = dbg_vf ? (int)(dbg_dec * 10.0 / tpms / dbg_vf) : 0;
                        g_dbg_blit10 = dbg_pairs ? (int)(dbg_blit * 10.0 / tpms / (dbg_pairs * 2)) : 0;
                        g_dbg_aud10  = dbg_pairs ? (int)(dbg_aud * 10.0 / tpms / dbg_pairs) : 0;
                        dbg_dec = dbg_blit = dbg_aud = 0; dbg_vf = dbg_pairs = dbg_ap = 0; dbg_win = nowm;
                    }
                }
            }
        } else {
            gspWaitForVBlank();
            /* paused + idle: the pause is on screen and the decoder is stopped, so the card can take
             * as long as it likes here without anyone noticing. */
            if (save_pend && --save_delay <= 0) {
                if (cur_us != last_save) { resume_save_us(path, cur_us); last_save = cur_us; }
                if (vol_dirty) { vol_save(); vol_dirty = 0; }
                save_pend = 0;
            }
        }

        /* ---- panel redraw (throttled; skipped while the bottom screen is dark) ---- */
        if (!g_screen_off && (dirty || ++since_panel > 20)) {
            panel_draw(title, (want_seek && (kh & (KEY_LEFT | KEY_RIGHT))) ? seek_to_us : cur_us,
                       dur_us, playing);
            since_panel = 0; dirty = 0;
        }
    }
    if (!aptMainLoop() && result == MOFLEX_QUIT_BACK) result = MOFLEX_QUIT_EXIT;

done:
    aptUnhook(&g_apt_cookie);
    if (g_screen_off) { GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH); g_screen_off = 0; g_idle_dark = 0; g_top_on = 1; }   /* never leave it dark */
    if (g_lcd_ok) { gspLcdExit(); g_lcd_ok = 0; }
    if (g_mcu_ok) { mcuHwcExit(); g_mcu_ok = 0; }
    ptmuExit();
    g_old3d_warn = 0;
    if (vol_dirty) { vol_save(); vol_dirty = 0; }   /* persist any volume change made during playback */
    /* remember where we stopped (clear it if we watched to the end) */
    if (dur_us > 0 && cur_us >= dur_us - 10000000) { resume_clear(path); moflex_watched_set(path, 1); }
    else if (cur_us > 3000000) resume_save_us(path, cur_us);
    /* These paths have no "finished" branch -- they fall out of the loop at end of stream and
     * return QUIT_BACK, so end-of-file looks exactly like B. Position tells them apart: within
     * two seconds of the end, and with no button having set another result, this was the end of
     * the movie. Two seconds rather than ten so quitting near the end is still quitting. */
    if (result == MOFLEX_QUIT_BACK && dur_us > 0 && cur_us >= dur_us - 2000000 &&
        autonext_wanted(path)) result = MOFLEX_EOF;
    if (awt) { g_aw_stop = 1; threadJoin(awt, 2000000000LL); threadFree(awt); ndspChnSetPaused(0, false); }
    else if (have_audio) { ndspChnWaveBufClear(0); ndspChnSetPaused(0, false);
        for (int i = 0; i < NWB; i++) if (abuf[i]) linearFree(abuf[i]); }
    if (y2r_started) y2r_video_drain();   /* let any in-flight Y2R finish before freeing frames */
    y2r_video_exit();
    av_frame_free(&out);
    av_frame_free(&setL[0]); av_frame_free(&setL[1]);
    av_frame_free(&setR[0]); av_frame_free(&setR[1]);
    mobi_close(&ctx);
    free(ctx.priv_data);
    mfx_close(&m);
    fclose(f);
    return result;
}

/* Public entry: a THIN dispatcher. It must keep a tiny stack frame -- whichever player it calls runs
 * with that frame still live underneath, and the decoder's VLC init (ff_vlc_init_from_lengths) is
 * stack-hungry; a big frame here stacked under moflex_play_ring's overflowed the main-thread stack
 * (data abort in VLC init). So: peek 3D-ness on a HEAP demux, then hand off. 3D tries the ring engine
 * (banking + audio-master); if it can't allocate on this console it returns MOFLEX_FALLBACK and we run
 * the classic path. 2D always uses classic. */
/* ===== SOFTWARE-RENDERED decode-ahead banking player (3D) ================================
 * Same engine as moflex_play_ring (two-phase audio via r3_*, decode-ahead bank, audio-master
 * present, atomic L/R pair) but rendered through the PROVEN software path -- blit_eye (hardware
 * Y2R -> 24-bit, no banding), gfxSwapBuffers (atomic pair), panel_draw / sub_overlay / sub_menu,
 * and the classic HOME hook. No citro2d -> none of the GPU/format/menu conflicts.
 *
 * mobi_decode returns a frame that ALIASES the decoder's 6-slot pic pool, which later decodes
 * overwrite -- so each decoded frame is COPIED OUT into an owned YUV420 ring buffer. blit_eye
 * gets a lightweight AVFrame view (sr_wrap) over the ring slot at present time. */
/* SR_NB defined near the top (panel_draw shows the bank depth). ~0.67s of pairs at 24fps. */
static uint8_t *sr_yL[SR_NB], *sr_yR[SR_NB];
static int64_t  sr_rts[SR_NB], sr_bts[SR_NB];
static int      sr_ready[SR_NB];
static void sr_copyout(AVFrame *s, uint8_t *d, int W, int H) {   /* pic-pool plane -> packed YUV420 */
    int cw = W / 2, ch = H / 2;
    for (int y = 0; y < H;  y++) memcpy(d + (size_t)y * W,  s->data[0] + (size_t)y * s->linesize[0], W);
    d += (size_t)W * H;
    for (int y = 0; y < ch; y++) memcpy(d + (size_t)y * cw, s->data[1] + (size_t)y * s->linesize[1], cw);
    d += (size_t)cw * ch;
    for (int y = 0; y < ch; y++) memcpy(d + (size_t)y * cw, s->data[2] + (size_t)y * s->linesize[2], cw);
}
static void sr_wrap(AVFrame *f, uint8_t *b, int W, int H) {      /* view over a ring slot for blit_eye */
    int cw = W / 2, ch = H / 2;
    f->data[0] = b;                               f->linesize[0] = W;
    f->data[1] = b + (size_t)W * H;               f->linesize[1] = cw;
    f->data[2] = b + (size_t)W * H + (size_t)cw * ch; f->linesize[2] = cw;
    f->width = W; f->height = H;
}

static MoflexResult moflex_play_soft(const char *path) {
    init_luts(); vol_load();
    FILE *f = media_fopen(path);
    if (!f) return MOFLEX_ERROR;
    MfxDemux m;
    if (mfx_open_auto(&m, f, path) != 0) { fclose(f); return MOFLEX_ERROR; }
    int vi = -1, ai = -1;
    memset(g_atrk_name, 0, sizeof g_atrk_name); g_kstrk_n = 0;
    g_atrk_n = 0; g_atrk_sel = 0;   /* re-filled per file; subcfg_load below restores a saved choice */
    for (int i = 0; i < m.nb_streams; i++) {
        if (m.streams[i].media_type == MFX_TYPE_VIDEO && vi < 0) vi = i;
        if (m.streams[i].media_type == MFX_TYPE_AUDIO) {
            if (ai < 0) ai = i;
            if (g_atrk_n < 4) g_atrk_streams[g_atrk_n++] = i;
        }
    }
    if (vi < 0) { mfx_close(&m); fclose(f); return MOFLEX_ERROR; }
    int W = m.streams[vi].width, H = m.streams[vi].height;
    int arate = ai >= 0 ? m.streams[ai].sample_rate : 44100, chn = ai >= 0 ? m.streams[ai].channels : 2;
    int have_audio = (ai >= 0);
    int is3d = mfx_detect_stereo(&m);
    int64_t pair_dur = 40000;
    if (m.streams[vi].tb_den > 0) { int64_t pd = (int64_t)m.streams[vi].tb_num * 1000000 / m.streams[vi].tb_den;
        if (pd >= 16000 && pd <= 100000) pair_dur = pd; }
    if (is3d && m.tb_is_eye) pair_dur *= 2;   /* Nintendo declares the EYE rate: a pair lasts 2x */

    AVCodecContext ctx; memset(&ctx, 0, sizeof ctx);
    ctx.width = W; ctx.height = H; ctx.priv_data = calloc(1, mobi_ctx_size());
    if (!ctx.priv_data || mobi_init(&ctx) != 0) { free(ctx.priv_data); mfx_close(&m); fclose(f); return MOFLEX_ERROR; }
    mobi_opt = 0x1BDA1E;
    AVFrame *fdec = av_frame_alloc();
    AVFrame vwrapL, vwrapR; memset(&vwrapL, 0, sizeof vwrapL); memset(&vwrapR, 0, sizeof vwrapR);

    /* owned YUV ring -> too big for this console? fall back to the classic path. */
    size_t fsz = (size_t)W * H * 3 / 2;
    int okalloc = 1;
    for (int i = 0; i < SR_NB; i++) { sr_yL[i] = malloc(fsz); sr_yR[i] = malloc(fsz); if (!sr_yL[i] || !sr_yR[i]) okalloc = 0; }
    if (!okalloc) {
        for (int i = 0; i < SR_NB; i++) { free(sr_yL[i]); free(sr_yR[i]); sr_yL[i] = sr_yR[i] = NULL; }
        av_frame_free(&fdec); mobi_close(&ctx); free(ctx.priv_data); mfx_close(&m); fclose(f);
        return MOFLEX_FALLBACK;
    }

    char title[200]; const char *bn = strrchr(path, '/'); bn = bn ? bn + 1 : path;
    const char *cia_title = cia_selection_title(path);
    if (cia_title) snprintf(title, sizeof title, "%s", cia_title);
    else { snprintf(title, sizeof title, "%s", bn); size_t L = strlen(title);
        if (L > 7 && !strcasecmp(title + L - 7, ".moflex")) title[L - 7] = 0;
        else if (L > 4 && !strcasecmp(title + L - 4, ".zip")) title[L - 4] = 0;
        else if (L > 4 && !strcasecmp(title + L - 4, ".cia")) title[L - 4] = 0; }
    subs_autoload(path);
    def_apply_subs(NULL);   /* no trailer probe on this path: ON/OFF apply, FOREIGN can't tell */

    gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);   /* 24-bit software blit (no banding) */
    gfxSetDoubleBuffering(GFX_TOP, true);        /* both eyes to the back buffer -> appear together on swap */
    gfxSet3D(is3d);
    int use_y2r = y2r_video_init(W, H);

    g_lcd_ok = R_SUCCEEDED(gspLcdInit()); g_screen_off = 0;
    pq_load();               /* picture settings are global, not per movie */
    ptmuInit(); g_mcu_ok = R_SUCCEEDED(mcuHwcInit()); g_batt_pct = -1; g_batt_next = 0;

    int playing = 1;
    g_apt_is3d = is3d; g_apt_have_audio = have_audio; g_apt_playing = playing; g_apt_redraw = 0;
    g_apt_w = W; g_apt_h = H; g_apt_y2r = use_y2r;
    aptHook(&g_apt_cookie, mp_apt_hook, NULL);

    if (have_audio) { r3_audio_setup(arate, chn); if (!r3_aok) have_audio = 0; }

    int wr = 0, rd = 0; int64_t dpair = 0, last_bts = 0;
    int left_ok = 0, svid = 0; int64_t l_ts = 0, l_rts = 0, v_anchor = 0; int have_anchor = 0;
    int gated = 0, has_pending = 0, done = 0, last_shown = -1, dirty = 1;
    const int PRIME = (SR_NB >= 16) ? 8 : (SR_NB > 2 ? SR_NB / 2 : 1);
    int64_t cur_us = 0, dur_us = m.duration_us, seek_to_us = 0; int want_seek = 0, shold = 0;
    int64_t rpos = resume_load(path), last_save = 0;
    if (rpos > 3000000 && (dur_us <= 0 || rpos < dur_us - 10000000)) { seek_to_us = rpos; want_seek = 1; last_save = rpos; }
    int vol_dirty = 0, save_pend = 0, save_delay = 0;
    MfxPacket pending;
    u64 r3_wall0 = 0; int r3_wallset = 0; u64 pause_wall = 0;
    memset(sr_ready, 0, sizeof sr_ready);
    MoflexResult result = MOFLEX_QUIT_BACK;

    while (aptMainLoop()) {
        g_apt_playing = playing;
        if (g_apt_redraw) { g_apt_redraw = 0; dirty = 1;
            gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES); gfxSetDoubleBuffering(GFX_TOP, true); gfxSet3D(is3d); }
        hidScanInput();
        u32 kd = hidKeysDown(), kh = hidKeysHeld();
        touchPosition tp; hidTouchRead(&tp);

        if (g_screen_off) { if (kd) { GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH); g_screen_off = 0; g_idle_dark = 0; g_top_on = 1; dirty = 1; } goto sr_after_input; }

        if (kd & KEY_B) { result = MOFLEX_QUIT_BACK; break; }
        if (kd & KEY_A) {
            if (done && r3_vqc == 0 && (wr - rd) == 0) { seek_to_us = 0; want_seek = 1; }   /* at the end: replay */
            else { playing = !playing; if (have_audio) ndspChnSetPaused(0, !playing); dirty = 1; save_pend = !playing; save_delay = 30;
                    if (!playing) pause_wall = osGetTime();
                    else { r3_last = 0; if (r3_wallset) r3_wall0 += osGetTime() - pause_wall; } }
        }
        if (kd & KEY_UP)   { int s = (int)(g_vol / 0.25f + 0.0001f); g_vol = (s + 1) * 0.25f; if (g_vol > 4.0f) g_vol = 4.0f; vol_dirty = 1; dirty = 1; }
        if (kd & KEY_DOWN) { int s = (int)(g_vol / 0.25f + 0.9999f); g_vol = (s - 1) * 0.25f; if (g_vol < 0.25f) g_vol = 0.25f; vol_dirty = 1; dirty = 1; }
        {   int sdir = (kh & KEY_RIGHT) ? 1 : ((kh & KEY_LEFT) ? -1 : 0);
            if (!sdir) shold = 0;
            else { int fire = (kd & (KEY_RIGHT | KEY_LEFT)) ? 1 : 0;
                   if (!fire) { shold++; if (shold > 14 && (shold % 6 == 0)) fire = 1; }
                   if (fire) { seek_to_us = cur_us + (int64_t)sdir * SEEK_TAP_US; want_seek = 1; } } }
        if (kd & KEY_SELECT) { if (have_audio) ndspChnSetPaused(0, true); sub_menu(path, is3d);
                               if (have_audio) ndspChnSetPaused(0, !playing); dirty = 1;
                               if (!playing) { want_seek = 1; seek_to_us = cur_us; } }
        if ((kd | kh) & KEY_TOUCH) {
            int px = tp.px, py = tp.py;
            if (py >= BAR_Y - 8 && py <= BAR_Y + BAR_H + 8 && px >= BAR_X && px <= BAR_X + BAR_W) {
                if (kd & KEY_TOUCH) { seek_to_us = (int64_t)((double)(px - BAR_X) / BAR_W * dur_us); want_seek = 1; }
            } else if (px >= VOL_X - 6 && px <= VOL_X + 18 && py >= VOL_Y - 10 && py <= VOL_Y + VOL_H + 10) {
                float nv = (float)(VOL_Y + VOL_H - py) / VOL_H * 4.0f; if (nv < 0.25f) nv = 0.25f; if (nv > 4.0f) nv = 4.0f;
                g_vol = nv; vol_dirty = 1; dirty = 1;
            } else if (kd & KEY_TOUCH) {
                if (g_lcd_ok && px >= DIM_X && px < DIM_X + DIM_W && py >= DIM_Y && py < DIM_Y + DIM_H) {
                    GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM); g_screen_off = 1;
                } else if (px >= AL_X && px < AL_X + AL_W && py >= AL_Y && py < AL_Y + AL_H) {
                    g_autolvl = !g_autolvl; al_reset(); pq_save(); dirty = 1;   /* LVL */
                } else if (px >= ZM_X && px < ZM_X + ZM_W && py >= ZM_Y && py < ZM_Y + ZM_H) {
                    if (have_audio) ndspChnSetPaused(0, true);      /* VIEW: picture settings */
                    view_menu_sw();
                    if (have_audio) ndspChnSetPaused(0, !playing); dirty = 1;
                    if (!playing) { want_seek = 1; seek_to_us = cur_us; }
                } else if (px >= CC_X && px < CC_X + CC_W && py >= CC_Y && py < CC_Y + CC_H) {
                    if (have_audio) ndspChnSetPaused(0, true); sub_menu(path, is3d);
                    if (have_audio) ndspChnSetPaused(0, !playing); dirty = 1;
                    if (!playing) { want_seek = 1; seek_to_us = cur_us; }
                } else if (py >= PLAY_CY - 20 && py <= PLAY_CY + 20) {
                    if (px >= PLAY_CX - 20 && px <= PLAY_CX + 20) { playing = !playing; if (have_audio) ndspChnSetPaused(0, !playing); dirty = 1; save_pend = !playing; save_delay = 30;
                    if (!playing) pause_wall = osGetTime();
                    else { r3_last = 0; if (r3_wallset) r3_wall0 += osGetTime() - pause_wall; } }
                    else if (px >= RW_CX - 18 && px <= RW_CX + 18) { seek_to_us = cur_us - SEEK_TAP_US; want_seek = 1; }
                    else if (px >= FF_CX - 18 && px <= FF_CX + 18) { seek_to_us = cur_us + SEEK_TAP_US; want_seek = 1; }
                } else if (py >= BTN_Y && py < BTN_Y + BTN_H) {
                    if      (px >= BKB_X && px < BKB_X + BKB_W) { result = MOFLEX_QUIT_OPEN; break; }   /* OPEN VIDEO */
                    else if (px >= OPB_X && px < OPB_X + OPB_W) { result = MOFLEX_QUIT_MANAGE; break; }   /* MANAGE VIDEOS */
                    else if (px >= EXB_X && px < EXB_X + EXB_W) { result = MOFLEX_QUIT_ADD; break; }   /* ADD VIDEO */
                }
            }
        }
    sr_after_input:
        if (kd) dirty = 1;

        if (want_seek) {
            if (dur_us > 0) { if (seek_to_us < 0) seek_to_us = 0; if (seek_to_us > dur_us) seek_to_us = dur_us; }
            do_seek(&m, &ctx, seek_to_us);
            for (int i = rd; i < wr; i++) sr_ready[i % SR_NB] = 0;
            wr = rd = 0; svid = 0; left_ok = 0; dpair = 0; last_shown = -1; have_anchor = 0;
            r3_vq_clear(); if (have_audio) r3_audio_flush();
            gated = 0; has_pending = 0; done = 0; playing = 1; r3_wallset = 0;
            cur_us = seek_to_us; want_seek = 0; dirty = 1;
        }

        int worked = 0;
        /* Phase 1: keep AUDIO flowing above all else. Audio is fed until its bank is full; video is
         * stashed in the backlog while there's room, and DROPPED once the backlog is full (that only
         * happens when decode has fallen behind real time, i.e. Old-3DS 3D -- dropping keeps audio
         * smooth + bounds A/V lag instead of freezing the read and starving the DSP). */
        if (playing) {
            int guard = 0;
            while (!done && guard++ < 128) {
                if (!has_pending) { if (mfx_next_packet(&m, &pending) != 1) { done = 1; break; } has_pending = 1; }
                int mt = m.streams[pending.stream_index].media_type;
                if (mt == MFX_TYPE_AUDIO && have_audio) {
                    if (r3_audio_feed(&pending)) { has_pending = 0; worked = 1; }
                    else if (!gated) { has_pending = 0; }   /* pre-roll: bank full -> drop, keep priming video */
                    else break;                             /* playing: bank full -> audio is ahead, pause reading */
                }
                else if (mt == MFX_TYPE_VIDEO) {
                    int64_t vts = m.ts; if (vts < 0) vts = 0; if (dur_us > 0 && vts > dur_us) vts = dur_us;
                    r3_vq_push(pending.data, pending.size, vts, svid);   /* silently drops if backlog full */
                    has_pending = 0; worked = 1; svid++;
                }
                else has_pending = 0;
            }
        }
        /* Phase 2: decode ONE frame from the backlog, copy it OUT of the pic pool into the ring */
        if (playing && r3_vqc > 0 && (wr - rd) < SR_NB - 1) {
            int n, sv; int64_t vts; uint8_t *p = r3_vq_pop(&n, &vts, &sv);
            int eye = sv & 1; int64_t prts = (int64_t)(sv >> 1) * pair_dur;
            cur_us = vts;
            int slot = wr % SR_NB, got = 0;
            AVPacket ap; ap.data = p; ap.size = n;
            int ok = (mobi_decode(&ctx, fdec, &got, &ap) >= 0 && got);
            free(p);
            if (!is3d) {
                if (ok) { sr_copyout(fdec, sr_yL[slot], W, H); sr_rts[slot] = prts; sr_bts[slot] = cur_us; sr_ready[slot] = 1; wr++; dpair++; }
            } else if (eye == 0) {
                left_ok = ok; l_ts = cur_us; l_rts = prts;
                if (ok) sr_copyout(fdec, sr_yL[slot], W, H);
            } else {
                if (ok && left_ok) {
                    sr_copyout(fdec, sr_yR[slot], W, H);
                    sr_rts[slot] = l_rts; sr_bts[slot] = l_ts; sr_ready[slot] = 1; wr++; dpair++;
                }
                left_ok = 0;
            }
            worked = 1;
        }

        if (have_audio && !gated && playing && wr >= PRIME) { gated = 1; ndspChnSetPaused(0, false); r3_apos = 0; }
        if (have_audio && playing) r3_audio_poll();   /* clock frozen while paused -> instant pause */

        int64_t apos;
        if (have_audio) apos = r3_apos;
        else { if (!r3_wallset && wr >= PRIME) { r3_wall0 = osGetTime(); r3_wallset = 1; }
               apos = r3_wallset ? (int64_t)(osGetTime() - r3_wall0) * 1000 : -1; }

        int show = -1;
        if (playing && (wr - rd) > 0 && sr_ready[rd % SR_NB]) {
            if (!have_anchor) { v_anchor = sr_rts[rd % SR_NB]; have_anchor = 1; }
            while ((wr - rd) > 1 && sr_ready[(rd + 1) % SR_NB] && (sr_rts[(rd + 1) % SR_NB] - v_anchor) <= apos) { sr_ready[rd % SR_NB] = 0; rd++; }
            if (apos < 0) { if (last_shown < 0) show = rd % SR_NB; }
            else if (apos >= (sr_rts[rd % SR_NB] - v_anchor)) show = rd % SR_NB;
        }

        /* present a due pair, or repaint the held frame on a UI change -- both eyes + panel then ONE swap */
        int draw = (show >= 0) ? show : ((dirty && last_shown >= 0) ? last_shown : -1);
        if (draw >= 0) {
            sr_wrap(&vwrapL, sr_yL[draw], W, H); blit_eye(&vwrapL, GFX_LEFT, W, H);
            if (is3d) { sr_wrap(&vwrapR, sr_yR[draw], W, H); blit_eye(&vwrapR, GFX_RIGHT, W, H); }
            sub_overlay(is3d, sr_bts[draw]);
            g_sw_bank = wr - rd;   /* live bank depth for the panel readout */
            if (!g_screen_off) panel_draw(title, sr_bts[draw], dur_us, playing);
            gfxFlushBuffers(); gfxSwapBuffers();
            if (show >= 0) { sr_ready[show] = 0; last_shown = show; last_bts = sr_bts[show]; rd++; }
            dirty = 0;
        }

        if (save_pend && --save_delay <= 0) {
            if (cur_us != last_save) { resume_save_us(path, cur_us); last_save = cur_us; }
            if (vol_dirty) { vol_save(); vol_dirty = 0; }
            save_pend = 0;
        }
        if (vol_dirty && !save_pend) { vol_save(); vol_dirty = 0; }

        /* movie finished: STOP in the player (A replays from the start, B leaves) */
        if (done && r3_vqc == 0 && (wr - rd) == 0 && playing) {
            playing = 0;
            if (have_audio) ndspChnSetPaused(0, true);
            resume_clear(path); moflex_watched_set(path, 1);
            if (dur_us > 0) cur_us = dur_us;
            dirty = 1;
            if (!g_live_mode && autonext_wanted(path)) { result = MOFLEX_EOF; break; }   /* -> next episode */
        }
        if (show < 0 && !worked && !dirty) gspWaitForVBlank();
    }
    if (!aptMainLoop() && result == MOFLEX_QUIT_BACK) result = MOFLEX_QUIT_EXIT;

    aptUnhook(&g_apt_cookie);
    if (g_screen_off) { GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH); g_screen_off = 0; g_idle_dark = 0; g_top_on = 1; }
    if (g_lcd_ok) { gspLcdExit(); g_lcd_ok = 0; }
    if (g_mcu_ok) { mcuHwcExit(); g_mcu_ok = 0; }
    ptmuExit(); g_old3d_warn = 0; g_sw_bank = -1;
    if (vol_dirty) vol_save();
    if (dur_us > 0 && cur_us >= dur_us - 10000000) { resume_clear(path); moflex_watched_set(path, 1); }
    else if (cur_us > 3000000) resume_save_us(path, cur_us);
    /* These paths have no "finished" branch -- they fall out of the loop at end of stream and
     * return QUIT_BACK, so end-of-file looks exactly like B. Position tells them apart: within
     * two seconds of the end, and with no button having set another result, this was the end of
     * the movie. Two seconds rather than ten so quitting near the end is still quitting. */
    if (result == MOFLEX_QUIT_BACK && dur_us > 0 && cur_us >= dur_us - 2000000 &&
        autonext_wanted(path)) result = MOFLEX_EOF;
    r3_audio_close();   /* unconditional: also frees a partial bank when setup failed */
    r3_vq_clear();
    y2r_video_exit();
    for (int i = 0; i < SR_NB; i++) { free(sr_yL[i]); free(sr_yR[i]); sr_yL[i] = sr_yR[i] = NULL; }
    av_frame_free(&fdec);
    gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES); gfxSetScreenFormat(GFX_BOTTOM, GSP_RGB565_OES); gfxSet3D(false);
    mobi_close(&ctx); free(ctx.priv_data); mfx_close(&m); fclose(f);
    return result;
}

/* 3D -> GPU engine (moflex_play_ring): the GPU rotates the screen for FREE, so decode has surplus to
 * bank (avtest proved this is smooth on Old 3DS). It now gfxExit/gfxInitDefault's to a clean state to
 * avoid the software-UI gfx conflict. USE_RING_3D=0 falls back to the software banking engine (which
 * is decode+transpose-bound on Old 3DS). Either way, if the engine can't allocate -> classic. */
#define USE_RING_3D 1
static MoflexResult moflex_play_(const char *path);
MoflexResult moflex_play(const char *path) {
    g_status_ok = !strncmp(path, "bigtop:", 7);    /* a server video: say what the open waits on */
    open_status("Opening the video...");
    MoflexResult r = moflex_play_(path);
    status_off();
    return r;
}
static MoflexResult moflex_play_(const char *path) {
    int is3d = 0;
    /* (the 3D probe below is unused by the ring; for Big Top mirroring it opened the live stream an
     * extra time -- an encoder restart and up to 2 s of reading -- so mirroring skips it) */
    FILE *f = g_live_mode ? NULL : media_fopen(path);
    if (f) {
        MfxDemux *m = (MfxDemux *)malloc(sizeof *m);
        if (m) {
            /* A SUPER MOFLEX: look at its blocks only. The whole-file open finds the length by
             * scanning back from the end for the last block -- through the trailer's extra audio
             * and subtitles, up to 64 MB of them: minutes from a Big Top on a network drive. */
            trailer_probe(f);
            int po = g_tra.present ? mfx_open_window(m, f, 0, g_tra.payload_off) : mfx_open_auto(m, f, path);
            if (po == 0) { is3d = mfx_detect_stereo(m); mfx_close(m); }
            free(m);
        }
        fclose(f);
    }
    /* RING_3D_ENABLE=0: 3D uses the CLASSIC path -- stable on ALL content (smooth audio, lower framerate
     * on heavy scenes, never freezes/skips). The GPU banking engine (moflex_play_ring) helps only when
     * decode OUTPACES real time (light content); on content that decodes below real time it needs
     * avtest's full keyframe catch-up (skip to a keyframe at/before the audio clock, advancing the
     * clock) -- my simplified drop overshoots audio and freezes. Flip to 1 to A/B the ring. */
    #define RING_3D_ENABLE 1
#if RING_3D_ENABLE
    /* 3D always takes the ring. 2D takes it on NEW-3DS ONLY, for the VIEW controls that live
     * there (zoom in particular -- the classic path has Y2R write the rotated frame straight to
     * the framebuffer with no stage to scale in).
     * Old-3DS 2D deliberately stays on classic: the ring's final step is the GPU drawing the
     * texture into the framebuffer, a whole extra read+write of every frame, and that console is
     * memory-bandwidth-bound -- the same reason threading its decode made things WORSE (d52->d91).
     * Nothing about 2D playback needs the ring, so Old-3DS keeps the path already proven on it. */
    /* Old-3DS 2D now takes the ring too. Classic decodes, converts and
     * shows each frame inline with nothing banked, and it could not hold real time on an Old 3DS --
     * it only looked smooth because the whole thing ran slow (the sound gaps were the symptom).
     * The ring's decode-ahead bank is what lets Old-3DS 3D (the same 24 frames/s) play. */
    int use_ring = 1;
    if (use_ring) {                                       /* New-3DS threaded, Old-3DS inline.
                                                           * Falls back to classic if the ring
                                                           * can't allocate its buffers. */
        for (;;) {
            MoflexResult r = moflex_play_ring(path);
            if (r == MOFLEX_REPLAY) { mirror_keyboard(); continue; }   /* HQ toggled -> re-open in the new color depth (resumes in place); mirroring: its keyboard first */
            if (r != MOFLEX_FALLBACK) return r;
            break;                              /* couldn't allocate -> fall through to the classic path */
        }
    }
#else
    (void)is3d;
#endif
    return moflex_play_classic(path);
}

/* ---- shared with the MP4 player (mp4_play.c): one resume store, one volume, one subtitle
 * system across both formats, so switching between .moflex and .mp4 feels identical. ---- */
void moflex_resume_save(const char *path, long long us) { resume_save_us(path, (int64_t)us); }
float moflex_vol_get(void) { vol_load(); return g_vol; }
void moflex_vol_set(float v) {
    if (v < 0.25f) v = 0.25f;
    if (v > 4.0f)  v = 4.0f;
    g_vol = v; vol_save();
}
void moflex_subs_autoload(const char *moviepath) { subs_autoload(moviepath); }
void moflex_sub_menu(const char *moviepath, int is3d) { sub_menu(moviepath, is3d); }
void moflex_sub_overlay(int is3d, long long us) { sub_overlay(is3d, (int64_t)us); }
int  moflex_subs_on(void) { return g_sub_on; }

/* ---- PLAYBACK DEFAULTS preview ----
 * Position, size and 3D depth are guesswork as numbers, so the defaults screen runs inside this
 * and the top screen shows a caption through the RING renderer itself: the same face choice,
 * scale ladder, wrap budget and per-eye shift a film gets. The app's bottom-screen UI is drawn
 * as usual and shown as a texture, exactly like the in-player menus. */
static void preview_scene(void) {
    /* a dusk street: bright enough near the caption line to judge the outline against */
    C2D_DrawRectangle(0, 0, 0, SCR_W, 150, C2D_Color32(18, 26, 64, 255), C2D_Color32(18, 26, 64, 255),
                      C2D_Color32(170, 90, 110, 255), C2D_Color32(170, 90, 110, 255));
    C2D_DrawCircleSolid(318, 52, 0, 20, C2D_Color32(250, 240, 200, 255));
    static const short B[][3] = { { 0, 70, 96 }, { 62, 56, 70 }, { 112, 80, 110 }, { 186, 60, 82 },
                                  { 240, 72, 124 }, { 306, 50, 64 }, { 350, 50, 104 } };
    for (size_t i = 0; i < sizeof B / sizeof B[0]; i++)
        C2D_DrawRectSolid(B[i][0], 150 - B[i][2], 0, B[i][1], B[i][2], C2D_Color32(28, 22, 40, 255));
    C2D_DrawRectangle(0, 150, 0, SCR_W, SCR_H - 150, C2D_Color32(120, 110, 120, 255), C2D_Color32(120, 110, 120, 255),
                      C2D_Color32(220, 210, 200, 255), C2D_Color32(220, 210, 200, 255));
}
static void preview_black(void) {   /* fresh framebuffers hold garbage */
    for (int fb = 0; fb < 2; fb++) {
        u16 fw = 0, fh = 0; u8 *p;
        p = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fw, &fh);  if (p) memset(p, 0, (size_t)fw * fh * 3);
        p = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &fw, &fh); if (p) memset(p, 0, (size_t)fw * fh * 3);
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
}
int moflex_defaults_preview(const MoflexDefaults *d,
                            int (*frame)(void *ctx, unsigned kd, unsigned kh, unsigned ku,
                                         int tx, int ty, int *drew), void *ctx) {
    int sv_size = g_sub_size, sv_pos = g_sub_pos, sv_font = g_sub_font, sv_depth = g_sub_depth;
    int sv_tpos = g_sub_tpos, sv_link = g_sub_link;
    gfxExit(); gfxInitDefault();          /* the same clean hand-over moflex_play_ring does */
    preview_black();
    gfxSet3D(true);
    int ok3d = C3D_Init(C3D_DEFAULT_CMDBUF_SIZE), ok2d = ok3d && C2D_Init(SUB_C2D_OBJECTS);
    C3D_RenderTarget *topL = NULL, *topR = NULL, *bot = NULL;
    if (ok2d) {
        C2D_Prepare();
        topL = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
        topR = C2D_CreateScreenTarget(GFX_TOP, GFX_RIGHT);
        bot  = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    }
    if (!ok2d || !topL || !topR || !bot || !ui_tex_init()) {
        if (ok2d) { gpu_park_program(); C2D_Fini(); }
        if (ok3d) { if (!ok2d) gpu_park_program(); C3D_Fini(); }
        gfxSet3D(false); gfxExit(); gfxInitDefault(); preview_black();
        return -2;
    }
    C2D_TextBuf sbuf = C2D_TextBufNew(512), lbuf = C2D_TextBufNew(96);
    RingSub rs; ring_sub_init(&rs, sbuf, &g_stx[0], 0);
    C2D_Text lbl, lbl3d;
    C2D_TextParse(&lbl, lbuf, "PREVIEW"); C2D_TextOptimize(&lbl);
    C2D_TextParse(&lbl3d, lbuf, "PREVIEW  -  raise the 3D slider to see depth"); C2D_TextOptimize(&lbl3d);
    SubBlock blk; memset(&blk, 0, sizeof blk);
    snprintf(blk.t, sizeof blk.t, "%s", "This is how your subtitles will look while a video plays.");
    u32 black = C2D_Color32(0, 0, 0, 255), white = C2D_Color32(255, 255, 255, 255);
    int code = 0, closing = 1, upload = 1;
    while (aptMainLoop()) {
        hidScanInput();
        u32 kd = hidKeysDown(), kh = hidKeysHeld(), ku = hidKeysUp();
        touchPosition tp; hidTouchRead(&tp);
        int drew = 0;
        ui_capture(1); g_panel_buf_ok = 0; /* the app's ui_present() becomes a no-op: we texture it */
        code = frame(ctx, kd, kh, ku, tp.px, tp.py, &drew);
        if (code) { closing = 0; ui_capture(0); break; }   /* ui_present() must draw again */
        g_sub_size = d->size; g_sub_pos = d->pos; g_sub_font = d->font; g_sub_depth = d->depth;
        g_sub_tpos = SUB_TPOS_DEF; g_sub_link = 1;
        int stereo = osGet3DSliderState() > R3_MONO_AT;
        int sdep = stereo ? g_sub_depth : 0;
        ring_sub_prep(&rs, &blk, sdep < 0 ? -sdep : sdep);
        if (drew || upload) { ui_tex_upload(); upload = 0; }
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        for (int eye = 0; eye < 2; eye++) {
            C3D_RenderTarget *t = eye ? topR : topL;
            C2D_TargetClear(t, black); C2D_SceneBegin(t);
            preview_scene();
            C2D_DrawText(!stereo && d->depth ? &lbl3d : &lbl, C2D_WithColor, 8, 6, 0, 0.5f, 0.5f,
                         C2D_Color32(255, 255, 255, 200));
            ring_sub_draw(&rs, eye ? sdep : -sdep, white, black);
        }
        ui_tex_blit(bot);
        C3D_FrameEnd(0);
    }
    ui_capture(0);                        /* whatever ended the loop, hand back a drawing UI */
    C2D_TextBufDelete(sbuf); C2D_TextBufDelete(lbuf);
    subtex_free(); ui_tex_free();
    gspWaitForVBlank(); gspWaitForVBlank();
    gpu_park_program(); C2D_Fini(); C3D_Fini();
    gfxSet3D(false);
    g_sub_size = sv_size; g_sub_pos = sv_pos; g_sub_font = sv_font; g_sub_depth = sv_depth;
    g_sub_tpos = sv_tpos; g_sub_link = sv_link;
    if (closing) return -1;               /* app closing: a gfx re-init now hangs the close */
    gfxExit(); gfxInitDefault(); preview_black();
    return code;
}

/* ==================== PLAYER KIT (see player_kit.h) ====================
 * The ring engine's controls and presentation as calls, for the MP4 player. Each function is the
 * ring loop's own code for that job (same rectangles, same rules, same draw sequence); the ring
 * loop itself is untouched and does not call any of this. */
#include "player_kit.h"
static C2D_TextBuf g_kit_sbuf = NULL, g_kit_sbufT = NULL;
static RingSub g_kit_rsb, g_kit_rst;
static int g_kit_redraw = 0;
/* An open menu is re-rendered + re-uploaded only when it may have changed (input, or it was just
 * opened); otherwise its last texture is blitted. The ring repaints it every frame, which is
 * affordable next to a 400x240 software decode but not next to a 720p MVD decode that has little
 * slack: the menu's per-frame upload alone was enough to push the picture out of sync. */
static int g_kit_menu_dirty = 1, g_kit_tex_menu = 0;

int kit_gpu_begin(KitGpu *g, int is3d) {
    memset(g, 0, sizeof *g);
    gfxExit(); gfxInitDefault();          /* clean state for citro2d, exactly as moflex_play_ring */
    preview_black();
    gfxSet3D(is3d);
    if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE)) { gfxSet3D(false); return 0; }
    if (!C2D_Init(SUB_C2D_OBJECTS)) { gpu_park_program(); C3D_Fini(); gfxSet3D(false); return 0; }
    C2D_Prepare();
    g->topL = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    g->topR = C2D_CreateScreenTarget(GFX_TOP, GFX_RIGHT);
    g->bot  = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    if (!g->topL || !g->topR || !g->bot || !ui_tex_init()) {
        gpu_park_program(); C2D_Fini(); C3D_Fini(); gfxSet3D(false);
        gfxExit(); gfxInitDefault(); preview_black();
        return 0;
    }
    g_kit_sbuf = C2D_TextBufNew(512); g_kit_sbufT = C2D_TextBufNew(512);
    ring_sub_init(&g_kit_rsb, g_kit_sbuf, &g_stx[0], 0);
    ring_sub_init(&g_kit_rst, g_kit_sbufT, &g_stx[1], 1);
    return 1;
}
void kit_gpu_end(KitGpu *g, int closing) {
    ui_capture(0);
    if (g_kit_sbuf) { C2D_TextBufDelete(g_kit_sbuf); g_kit_sbuf = NULL; }
    if (g_kit_sbufT) { C2D_TextBufDelete(g_kit_sbufT); g_kit_sbufT = NULL; }
    subtex_free(); ui_tex_free();
    gspWaitForVBlank(); gspWaitForVBlank();
    gpu_park_program(); C2D_Fini(); C3D_Fini();
    gfxSet3D(false);
    (void)g;
    if (closing) return;                  /* app closing: a gfx re-init now hangs the close */
    gfxExit(); gfxInitDefault(); preview_black();
}

void kit_film_begin(int is3d) {
    ptmuInit(); g_mcu_ok = R_SUCCEEDED(mcuHwcInit()); g_batt_pct = -1; g_batt_next = 0;
    g_lcd_ok = R_SUCCEEDED(gspLcdInit()); g_screen_off = 0;
    pq_load(); vol_load();
    g_submenu = 0; g_sub_sel = 0;
    g_touch_locked = 0; g_lock_toast = 0; g_backlight_on = 1;
    g_panel_cheap = 0; g_panel_force = 1;
    g_view_is3d = is3d;
    g_atrk_n = 1; g_atrk_sel = 0; g_atrk_apply = 0;   /* one track: SOUND shows auto level only */
    memset(g_atrk_name, 0, sizeof g_atrk_name);
    g_kstrk_n = 0; g_kstrk_sel = 0; g_kstrk_apply = 0;
    lb_reset(); al_reset();
    g_kit_redraw = 0;
    g_kit_fmt_row = 1; g_kit_fmt_changed = 0;
    g_kit_defer = 1; g_kit_pq_pending = 0; g_kit_sub_pending = 0;
}
/* What subcfg_save / pq_save would write, as one string: a menu opened and closed without a
 * change matches the last write and touches nothing. */
static char g_kit_sub_last[640], g_kit_pq_last[64];
static void kit_sub_state(char *o, size_t cap) {
    snprintf(o, cap, "%d %d %d %lld %d %d %d %d %d %d %d %d %d %s", g_sub_on, g_sub_size, g_sub_depth,
             (long long)g_sub_off, g_sub_enc, g_atrk_sel, g_sub_font, g_sub_pos, g_zoom, g_conv,
             g_ghost, g_sub_tpos, g_sub_link, g_sub_file);
}
static void kit_pq_state(char *o, size_t cap) {
    snprintf(o, cap, "%d %d %d %d", g_pq_bright, g_pq_con, g_pq_sat, g_autolvl);
}
/* Write what the menus CHANGED (per-video subtitle/view settings, picture/level settings). Called
 * when playback pauses or ends -- never while the film streams. */
void kit_flush_saves(const char *path) {
    int was = g_kit_defer;                /* restore, never force on: after kit_film_end it is off */
    g_kit_defer = 0;
    char cur[640];
    if (g_kit_sub_pending) {
        g_kit_sub_pending = 0; kit_sub_state(cur, sizeof cur);
        if (strcmp(cur, g_kit_sub_last)) { subcfg_save(path); snprintf(g_kit_sub_last, sizeof g_kit_sub_last, "%s", cur); }
    }
    if (g_kit_pq_pending) {
        g_kit_pq_pending = 0; kit_pq_state(cur, sizeof cur);
        if (strcmp(cur, g_kit_pq_last)) { pq_save(); snprintf(g_kit_pq_last, sizeof g_kit_pq_last, "%s", cur); }
    }
    g_kit_defer = was;
}
/* the baseline: what is on the card for this film right now (call after its settings load) */
void kit_saves_baseline(void) {
    kit_sub_state(g_kit_sub_last, sizeof g_kit_sub_last);
    kit_pq_state(g_kit_pq_last, sizeof g_kit_pq_last);
}
/* 3D format (MP4): the VIDEO menu's Format row */
void kit_fmt_set(int fmt) { g_kit_fmt = fmt; g_kit_fmt_changed = 0; }
int  kit_fmt_take_change(int *fmt) {
    if (!g_kit_fmt_changed) return 0;
    g_kit_fmt_changed = 0; *fmt = g_kit_fmt; return 1;
}
void kit_set_view3d(int is3d) { g_view_is3d = is3d; g_kit_menu_dirty = 1; }
static void kit_fmt_path(const char *movie, char *out, size_t cap) {
    resume_path(movie, out, cap);                                   /* .../<key>.pos */
    size_t L = strlen(out);
    if (L >= 4) snprintf(out + L - 4, cap - (L - 4), ".fmt");
}
int kit_fmt_load(const char *movie) {
    char p[256]; kit_fmt_path(movie, p, sizeof p);
    FILE *f = fopen(p, "rb"); if (!f) return -1;
    int v = -1; if (fscanf(f, "%d", &v) != 1 || v < 0 || v > 3) v = -1;   /* 3 = Big Top 2D -> 3D */
    fclose(f); return v;
}
void kit_fmt_save(const char *movie, int fmt) {
    mkdir("sdmc:/moflex_player", 0777); mkdir("sdmc:/moflex_player/resume", 0777);
    char p[256]; kit_fmt_path(movie, p, sizeof p);
    FILE *f = fopen(p, "wb"); if (!f) return;
    fprintf(f, "%d\n", fmt); fclose(f);
}
void kit_set_subs_any(int on) { g_kit_subs_any = on; }
void kit_set_sub_tracks(int n, const char name[][48], int sel) {
    if (n > KSTRK_MAX) n = KSTRK_MAX;
    if (n < 0) n = 0;
    for (int i = 0; i < n; i++) snprintf(g_kstrk_name[i], sizeof g_kstrk_name[i], "%s", name[i]);
    g_kstrk_n = n; g_kstrk_sel = sel >= 0 && sel < n ? sel : 0; g_kstrk_apply = 0;
    g_kit_menu_dirty = 1;
}
int kit_take_sub_change(int *sel) {
    if (!g_kstrk_apply) return 0;
    g_kstrk_apply = 0; *sel = g_kstrk_sel;
    return 1;
}
void kit_set_audio_tracks(int n, const char lang[][8], const char name[][48], int sel) {
    if (n > ATRK_MAX) n = ATRK_MAX;
    if (n < 1) { g_atrk_n = 1; g_atrk_sel = 0; return; }
    for (int i = 0; i < n; i++) {
        snprintf(g_atrk_lbl[i], sizeof g_atrk_lbl[i], "%.3s", lang[i][0] ? lang[i] : "A?");
        for (char *c = g_atrk_lbl[i]; *c; c++) if (*c >= 'a' && *c <= 'z') *c -= 32;
        snprintf(g_atrk_name[i], sizeof g_atrk_name[i], "%s", name[i]);
    }
    g_atrk_n = n; g_atrk_sel = sel >= 0 && sel < n ? sel : 0; g_atrk_apply = 0;
    g_kit_menu_dirty = 1;
}
int kit_take_audio_change(int *sel) {
    if (!atrk_due()) return 0;
    g_atrk_apply = 0; *sel = g_atrk_sel;
    return 1;
}
int moflex_lang_match(const char *tag, int li) { return lang_match(tag, li); }
void kit_film_end(void) {
    g_kit_subs_any = 0;
    g_kit_defer = 0;                      /* (the caller flushed before this) */
    g_kit_fmt_row = 0;                    /* the moflex VIDEO menu never shows the Format row */
    if (g_screen_off) { GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH); g_screen_off = 0; g_idle_dark = 0; g_top_on = 1; }
    if (g_lcd_ok) { gspLcdExit(); g_lcd_ok = 0; }
    if (g_mcu_ok) { mcuHwcExit(); g_mcu_ok = 0; }
    ptmuExit();
    g_backlight_on = 1;
}
void kit_suspend(void) {   /* the gsp::Lcd half of mp_ring_apt_hook */
    dark_on_suspend();
    if (g_screen_off) { GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH); g_screen_off = 0; g_idle_dark = 0; g_top_on = 1; } g_backlight_on = 1;
    if (g_lcd_ok) gspLcdExit();
    gfxSet3D(false);
}
void kit_restore(void) {
    if (g_lcd_ok) gspLcdInit();
    g_backlight_on = 1;
    dark_on_restore();                    /* kit_input's reconcile darkens it */
    g_kit_redraw = 1;
}
int kit_take_redraw(void) { int r = g_kit_redraw; g_kit_redraw = 0; return r; }

void kit_idle(int playing, u32 kd, u32 kh, int *dirty) { play_idle(playing, kd, kh, dirty); }
void kit_input(u32 *pkd, u32 *pkh, int *dirty) {
    u32 kd = *pkd, kh = *pkh;
    {   /* lid watchdog (ring): force the backlights on at closed->open */
        static u64 s_lid_t; static int s_lid_closed = -1;
        u64 lnow = osGetTime();
        if (lnow - s_lid_t >= 500) {
            s_lid_t = lnow;
            u8 shell = 1;
            if (R_SUCCEEDED(ptmuInit())) { PTMU_GetShellState(&shell); ptmuExit(); }
            if (s_lid_closed == 1 && shell != 0) {
                if (g_lcd_ok) GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH);
                else if (R_SUCCEEDED(gspLcdInit())) { GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH); gspLcdExit(); }
                g_screen_off = 0; g_backlight_on = 1; g_idle_dark = 0; g_top_on = 1; *dirty = 1;
            }
            s_lid_closed = (shell == 0) ? 1 : 0;
        }
    }
    wake_swallow(&kd, &kh);               /* back from HOME: the returning press does nothing */
    if (!mirror_pad() && (kh & KEY_L) && (kh & KEY_R) && (kd & (KEY_L | KEY_R))) {   /* L+R: full lock (PAD: the game's) */
        g_touch_locked = !g_touch_locked; g_lock_toast = 0; *dirty = 1; kd = 0; kh = 0;
    }
    if (g_touch_locked) {
        if (kd) { g_lock_toast = 90; *dirty = 1; }
        kd = 0; kh = 0;
    }
    if (g_screen_off) {   /* any button wakes it (not L/R: the lock combo); a touch wakes it too */
        if (kd & ~(KEY_TOUCH | KEY_L | KEY_R)) { g_screen_off = 0; *dirty = 1; kd = 0; }
        else if (kd & KEY_TOUCH) { g_screen_off = 0; *dirty = 1; }
        kd &= ~KEY_TOUCH; kh &= ~KEY_TOUCH;
    }
    if (g_lock_toast > 0) { g_lock_toast--; *dirty = 1; }
    if (g_lcd_ok) {
        int on = (!g_screen_off) || (g_lock_toast > 0);
        if (on != g_backlight_on) { if (on) GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
                                    else GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM); g_backlight_on = on; }
    }
    *pkd = kd; *pkh = kh;
}

int  kit_menu_open(void) { return g_submenu != 0; }
void kit_menu_input(u32 kd, u32 kh, touchPosition tp, int is3d, const char *path) {
    if (kd || (kh & (KEY_TOUCH | KEY_LEFT | KEY_RIGHT | KEY_UP | KEY_DOWN))) g_kit_menu_dirty = 1;
    submenu_input(kd, kh, tp, is3d, path);
    g_hq_req = 0;                         /* HQ is an Old-3DS ring row; never shown here */
}
void kit_open_subs_menu(void) { g_submenu = 1; g_sub_sel = 0; g_kit_menu_dirty = 1; }
void kit_toggle_subs(void) { g_sub_on = !g_sub_on; }
void kit_toggle_dark(void) { if (g_lcd_ok) g_screen_off = !g_screen_off; }

KitTouch kit_touch(int px, int py, int is3d) {
    if (py >= BAR_Y - 8 && py <= BAR_Y + BAR_H + 8 && px >= BAR_X && px <= BAR_X + BAR_W) return KIT_T_SCRUB;
    if (px >= VOL_X - 14 && px <= VOL_X + 26 && py >= VOL_Y - 8 && py <= VOL_Y + VOL_H + 8) return KIT_T_VOL;
    if (py >= PLAY_CY - 20 && py <= PLAY_CY + 20 && px >= PLAY_CX - 20 && px <= PLAY_CX + 20) return KIT_T_PLAY;
    if (py >= PLAY_CY - 20 && py <= PLAY_CY + 20 && px >= RW_CX - 18 && px <= RW_CX + 18) return KIT_T_RW;
    if (py >= PLAY_CY - 20 && py <= PLAY_CY + 20 && px >= FF_CX - 18 && px <= FF_CX + 18) return KIT_T_FF;
    if (px >= AUD_X && px < AUD_X + AUD_W && py >= AUD_Y && py < AUD_Y + AUD_H) {
        g_submenu = 4; g_snd_sel = 0; g_kit_menu_dirty = 1; return KIT_T_HANDLED; }
    if (px >= CC_X && px < CC_X + CC_W && py >= CC_Y && py < CC_Y + CC_H) {
        g_submenu = 1; g_sub_sel = 0; g_kit_menu_dirty = 1; return KIT_T_HANDLED; }
    if (px >= ZM_X && px < ZM_X + ZM_W && py >= ZM_Y && py < ZM_Y + ZM_H) {
        g_submenu = 3; g_view_sel = 0; g_view_is3d = is3d; g_kit_menu_dirty = 1; return KIT_T_HANDLED; }
    if (g_lcd_ok && px >= DIM_X && px < DIM_X + DIM_W && py >= DIM_Y && py < DIM_Y + DIM_H) {
        g_screen_off = 1; return KIT_T_HANDLED; }
    if (BATT_HIT(px, py)) { g_submenu = 5; g_batt_sel = 0; g_kit_menu_dirty = 1; return KIT_T_HANDLED; }
    if (py >= BTN_Y && py < BTN_Y + BTN_H) {
        if (px >= BKB_X && px < BKB_X + BKB_W) return KIT_T_OPEN;
        if (px >= OPB_X && px < OPB_X + OPB_W) return KIT_T_MANAGE;
        if (px >= EXB_X && px < EXB_X + EXB_W) return KIT_T_ADD;
    }
    return KIT_T_NONE;
}
int64_t kit_seek_hold(int dir, int pressed, int *dirty) {
    static SeekRep sr;
    int was = g_seek_dir * 8 + g_seek_lvl;
    int64_t st = seek_hold(&sr, dir, pressed);
    if (g_seek_dir * 8 + g_seek_lvl != was) *dirty = 1;
    return st;
}
int64_t kit_scrub_us(int px, int64_t dur_us) {
    if (px < BAR_X) px = BAR_X; if (px > BAR_X + BAR_W) px = BAR_X + BAR_W;
    return (int64_t)((double)(px - BAR_X) / BAR_W * (dur_us > 0 ? dur_us : 0));
}
int kit_vol_drag(int py) {
    float f = 1.0f - (float)(py - VOL_Y) / VOL_H; if (f < 0) f = 0; if (f > 1) f = 1;
    int st = (int)(f * 4.0f / 0.25f + 0.5f); float nv = st * 0.25f;
    if (nv < 0.25f) nv = 0.25f; if (nv > 4.0f) nv = 4.0f;
    if (nv == g_vol) return 0;
    g_vol = nv; return 1;
}
void kit_vol_step(int dir) {
    if (dir > 0) { int s = (int)(g_vol / 0.25f + 0.0001f); g_vol = (s + 1) * 0.25f; if (g_vol > 4.0f) g_vol = 4.0f; }
    else         { int s = (int)(g_vol / 0.25f + 0.9999f); g_vol = (s - 1) * 0.25f; if (g_vol < 0.25f) g_vol = 0.25f; }
}
void kit_vol_save(void) { vol_save(); }

void kit_audio_gain(int16_t *s, int ns) {   /* r3_audio_feed_raw's gain stage */
    float g = g_vol;
    if (g_autolvl > 0 && g_autolvl <= 2) g *= al_update(s, ns);
    if (g == 1.0f) return;
    for (int i = 0; i < ns; i++) {
        int t = (int)(s[i] * g);
        t = al_soft(t);
        s[i] = (int16_t)(t > 32767 ? 32767 : (t < -32768 ? -32768 : t));
    }
}
void kit_pq(int *bright, int *con, int *sat) { *bright = g_pq_bright; *con = g_pq_con; *sat = g_pq_sat; }
void kit_lb_merge(int t, int b, int l, int r) {   /* lb_sample's merge, measured by the caller */
    if (t < g_lb_top)   g_lb_top = t;
    if (b < g_lb_bot)   g_lb_bot = b;
    if (l < g_lb_left)  g_lb_left = l;
    if (r < g_lb_right) g_lb_right = r;
    g_lb_w = SCR_W; g_lb_h = SCR_H; g_lb_have = 1;
}

void kit_draw(KitGpu *g, C2D_Image L, C2D_Image R, int is3d, const char *title,
              int64_t disp_us, int64_t dur_us, int playing) {
    u32 black = C2D_Color32(0, 0, 0, 255), subcol = C2D_Color32(255, 255, 255, 255), subout = black;
    static SubBlock vb, vt; subs_view(disp_us, &vb, &vt);   /* empty when off / no cue now */
    {   /* the ring's subtitle prep: wrap leaves room for the per-eye shift */
        float lz, lox, loy; r3_frame(&lz, &lox, &loy);
        int ldep = r3_stereo(is3d) ? (int)((float)g_sub_depth * lz + (g_sub_depth < 0 ? -0.5f : 0.5f)) : 0;
        if (ldep < 0) ldep = -ldep;
        ring_sub_prep(&g_kit_rsb, &vb, ldep);
        ring_sub_prep(&g_kit_rst, &vt, ldep);
    }
    float zm, zox, zoy; r3_frame(&zm, &zox, &zoy);
    int stereo = r3_stereo(is3d);
    int cv = stereo ? g_conv : 0;
    int cmask = (zm <= 1.001f) ? (cv < 0 ? -cv : cv) : 0;
    float mix = r3_mix(stereo);
    C2D_ImageTint mixt; C2D_AlphaImageTint(&mixt, mix);
    int sdep = (int)((float)g_sub_depth * zm + (g_sub_depth < 0 ? -0.5f : 0.5f));
    C2D_Image imR = stereo ? R : L;
    C3D_FrameBegin(0);
    C2D_TargetClear(g->topL, black); C2D_SceneBegin(g->topL);
    C2D_DrawImageAt(L, zox - cv, zoy, 0, NULL, zm, zm);
    if (mix > 0.0f) C2D_DrawImageAt(imR, zox + cv, zoy, 0, &mixt, zm, zm);
    if (stereo && g_ghost) r3_ghost(L, zox - cv, imR, zox + cv, zoy, zm);
    r3_mask_edges(cmask, black);
    ring_sub_draw(&g_kit_rst, stereo ? -sdep : 0, subcol, subout);
    ring_sub_draw(&g_kit_rsb, stereo ? -sdep : 0, subcol, subout);
    mirror_pointer(&L, zox - cv, zoy, zm);
    C2D_TargetClear(g->topR, black); C2D_SceneBegin(g->topR);
    C2D_DrawImageAt(imR, zox + cv, zoy, 0, NULL, zm, zm);
    if (mix > 0.0f) C2D_DrawImageAt(L, zox - cv, zoy, 0, &mixt, zm, zm);
    if (stereo && g_ghost) r3_ghost(imR, zox + cv, L, zox - cv, zoy, zm);
    r3_mask_edges(cmask, black);
    ring_sub_draw(&g_kit_rst, stereo ? sdep : 0, subcol, subout);
    ring_sub_draw(&g_kit_rsb, stereo ? sdep : 0, subcol, subout);
    mirror_pointer(&imR, zox + cv, zoy, zm);
    if (g_screen_off) { g_dark_sw(g->bot); g_panel_force = 1; g_kit_tex_menu = 0; }
    else if (g_submenu) {
        if (g_kit_menu_dirty || !g_kit_tex_menu || g_lock_toast > 0 || (g_submenu == 5 && batt_sig() != g_batt_sig_drawn)) {
            g_sub_redraw = 1; g_submenu_sw(g->bot, is3d); g_kit_menu_dirty = 0; g_kit_tex_menu = 1;
        } else ui_tex_blit(g->bot);       /* unchanged menu: reuse its texture */
        g_panel_force = 1;
    }
    else { g_panel_sw(g->bot, title, disp_us, dur_us, playing); g_kit_tex_menu = 0; }
    C3D_FrameEnd(0);
}

/* A stream's subtitles arrive as a file the source fetched (Plex: an external .srt/.ass). */
int moflex_subs_load_file(const char *path) {
    int n = subs_load(path);
    if (n > 0) g_sub_on = 1;
    return n;
}
/* ...or as SRT text in pieces while the video plays (Plex: an embedded track it copies out) */
int moflex_subs_stream_begin(void) {
    if (!g_subs) g_subs = (SubCue *)malloc(sizeof(SubCue) * SUB_MAX);
    if (!g_subs) return 0;
    g_nsubs = 0; g_sub_mode = -1;                             /* Plex sends UTF-8 */
    g_sub_file[0] = 0;
    return 1;
}
int moflex_subs_append_srt(const char *text) {
    if (!g_subs || !text || !*text) return 0;
    int before = g_nsubs;
    int64_t last = g_nsubs ? g_subs[g_nsubs - 1].s : 0;
    SubSrc src = { NULL, text };
    subs_parse_srt(&src);
    if (g_nsubs == before) return 0;
    if (g_subs[before].s < last) subs_finish();               /* the part before the resume point */
    return g_nsubs - before;
}
int moflex_fmt_load_key(const char *key) { return kit_fmt_load(key); }
void moflex_fmt_save_key(const char *key, int fmt) { kit_fmt_save(key, fmt); }
int moflex_subs_wanted(const char *key, const char *audio_lang) {
    subcfg_load(key);                     /* before playback: the globals are reloaded at open anyway */
    if (!g_cfg_fresh) return g_sub_on;
    def_load();
    switch (g_def.subs) {
        case MOFLEX_DEF_SUBS_ON: return 1;
        case MOFLEX_DEF_SUBS_FOREIGN:
            return (audio_lang && audio_lang[0]) ? !lang_match(audio_lang, g_def.slang > 0 ? g_def.slang : 1) : 0;
        default: return 0;
    }
}
void moflex_subs_set(int on) { g_sub_on = !!on; }

/* ==================== Big Top mirroring: its own bottom screen and controls ====================
 * A live screen from Big Top has nothing to seek, pause or pick: the bottom screen shows what it is
 * doing and three ways to show it (2D, 2D->3D, side-by-side 3D), X stops, and the circle pad / A /
 * B / D-pad steer the computer's mouse (UDP to Big Top's discovery port, with the session token). */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>

static struct {
    int on, mouse, can_conv, mode;          /* mode: the fmt shown -- 0 2D, 3 2D->3D, 2 side by side */
    int sock; struct sockaddr_in to; char token[40];
    float ax, ay;                           /* sub-pixel movement carried to the next packet */
    int btn_sent; u64 wheel_at, sent_at;
    char title[64]; float fps, buf_s; int drawn_sig; int dirty;
    int row, col;                           /* the D-pad's button: row 0 the modes, 1 the keys, 2 Stop (A presses it) */
    int kbd_req;                            /* the keyboard was asked for: opened between stream runs */
    unsigned seq;                           /* keyboard packets sent (Big Top types each once) */
    char note[48]; u64 note_at;             /* "Typed." and the like, shown a few seconds */
    char why[48];                           /* the mouse is off: why (shown) */
    int px, py, sw, sh; u64 pos_at;         /* the computer's pointer (1/10000ths of its screen) */
    unsigned sent;                          /* packets sent (shown, so a dead link is visible) */
    int show;                               /* MOUSE button: off (the default) = no pointer on the
                                             * picture and the circle pad / Y / X / L / R do nothing */
    /* the mouse's network traffic runs on its own thread: a socket call from the playback loop can
     * wait behind the video download (the 3DS's sockets are one service), and doing it every pass
     * held mirroring to ~13 pictures a second. The loop only adds to these; the thread sends them. */
    LightLock lk;                           /* acc_* / btn_now */
    LightLock sk;                           /* the socket: the thread, or a keyboard packet */
    int acc_dx, acc_dy, acc_wheel, btn_now;
    Thread th; volatile int th_quit;
    u64 in_at, hold_at;                     /* the last pass, and since when the stick is held out */
    int game;                               /* GAME button: least delay (New 3DS) */
    /* PAD: the 3DS as an Xbox 360 controller (Big Top's virtual pad); the loop fills these (lk),
     * the mouse thread sends them 60 times a second */
    int pad, pad_sent;                      /* on; the thread has told Big Top it's on */
    u16 pbtn; u8 plt, prt; s16 plx, ply, prx, pry;
    u64 pad_err_at;
    /* clock sync with Big Top (Game mode measures each picture's age): BTTIME every 2 s, the
     * answer with the shortest round trip kept */
    u64 sync_at; int clk_ok; long long clk_off; int clk_rtt;
} g_mir = { .sock = -1 };

static int mir_modes_(int i) { static const int m[3] = { 0, 3, 2 }; return m[i]; }
static void mir_pos(const char *rb, u64 now) {
    int x, y, w = 0, h = 0;
    if (sscanf(rb, "BTPOS %d %d %d %d", &x, &y, &w, &h) >= 2) { g_mir.px = x; g_mir.py = y; if (w > 0) { g_mir.sw = w; g_mir.sh = h; } g_mir.pos_at = now; }
}
/* the mouse thread: about 60 times a second, what the loop gathered goes to Big Top (at least every
 * tenth of a second while the mouse is on, so the pointer's place stays current), and Big Top's
 * answers -- where the pointer is -- are read */
static void mir_note(const char *t);
#define UNIX_FROM_3DS 2208988800000LL       /* osGetTime counts from 1900 */
static void mir_thread(void *arg) {
    (void)arg;
    while (!g_mir.th_quit) {
        svcSleepThread(16 * 1000000LL);
        if (osGetTime() - g_mir.sync_at >= 2000) {
            u64 now = osGetTime(); g_mir.sync_at = now;
            char p[64]; int n = snprintf(p, sizeof p, "BTTIME %llu", (unsigned long long)now);
            LightLock_Lock(&g_mir.sk);
            sendto(g_mir.sock, p, n, 0, (struct sockaddr *)&g_mir.to, sizeof g_mir.to);
            for (int tries = 0; tries < 40; tries++) {   /* its answer comes in a few ms */
                char rb[96]; int r = recvfrom(g_mir.sock, rb, sizeof rb - 1, 0, NULL, NULL);
                if (r <= 0) { svcSleepThread(2 * 1000000LL); continue; }
                rb[r] = 0;
                unsigned long long sent; long long srv;
                if (sscanf(rb, "BTTIME %llu %lld", &sent, &srv) == 2 && sent == now) {
                    u64 back = osGetTime(); int rtt = (int)(back - sent);
                    if (!g_mir.clk_ok || rtt <= g_mir.clk_rtt + 2) {
                        g_mir.clk_off = srv - ((long long)(sent + back) / 2 - UNIX_FROM_3DS);
                        g_mir.clk_rtt = rtt; g_mir.clk_ok = 1;
                    }
                    break;
                }
                mir_pos(rb, osGetTime());
            }
            LightLock_Unlock(&g_mir.sk);
        }
        if (g_mir.pad || g_mir.pad_sent) {   /* the controller: its whole state, every pass */
            LightLock_Lock(&g_mir.lk);
            int on = g_mir.pad; u16 b = g_mir.pbtn; int lt = g_mir.plt, rt = g_mir.prt;
            int lx = g_mir.plx, ly = g_mir.ply, rx = g_mir.prx, ry = g_mir.pry;
            LightLock_Unlock(&g_mir.lk);
            char p[128], rb[128];
            int n = on ? snprintf(p, sizeof p, "BTPAD %s %u %d %d %d %d %d %d", g_mir.token, b, lt, rt, lx, ly, rx, ry)
                       : snprintf(p, sizeof p, "BTPAD %s off", g_mir.token);
            LightLock_Lock(&g_mir.sk);
            sendto(g_mir.sock, p, n, 0, (struct sockaddr *)&g_mir.to, sizeof g_mir.to);
            for (int k = 0; k < 8; k++) {
                int r = recvfrom(g_mir.sock, rb, sizeof rb - 1, 0, NULL, NULL);
                if (r <= 0) break;
                rb[r] = 0;
                if (!strncmp(rb, "BTPADERR ", 9) && osGetTime() - g_mir.pad_err_at > 4000) {
                    g_mir.pad_err_at = osGetTime(); mir_note(rb + 9);
                }
            }
            LightLock_Unlock(&g_mir.sk);
            g_mir.pad_sent = on;
            if (on) continue;
        }
        LightLock_Lock(&g_mir.lk);
        int dx = g_mir.acc_dx, dy = g_mir.acc_dy, wheel = g_mir.acc_wheel, btn = g_mir.btn_now;
        g_mir.acc_dx = g_mir.acc_dy = g_mir.acc_wheel = 0;
        LightLock_Unlock(&g_mir.lk);
        if (!g_mir.show) { btn = 0; dx = dy = wheel = 0; }
        u64 now = osGetTime();
        if (!g_mir.show && !g_mir.btn_sent) continue;      /* off: quiet (after letting go of any button) */
        LightLock_Lock(&g_mir.sk);
        char rb[96];
        for (int k = 0; k < 8; k++) {
            int n = recvfrom(g_mir.sock, rb, sizeof rb - 1, 0, NULL, NULL);
            if (n <= 0) break;
            rb[n] = 0; mir_pos(rb, now);
        }
        if (dx || dy || btn != g_mir.btn_sent || wheel || now - g_mir.sent_at >= 100) {
            char p[96];
            int n = snprintf(p, sizeof p, "BTIN %s %d %d %d %d", g_mir.token, dx, dy, btn, wheel);
            if (sendto(g_mir.sock, p, n, 0, (struct sockaddr *)&g_mir.to, sizeof g_mir.to) == n) g_mir.sent++;
            else snprintf(g_mir.why, sizeof g_mir.why, "sending failed");
            g_mir.btn_sent = btn; g_mir.sent_at = now;
        }
        LightLock_Unlock(&g_mir.sk);
    }
}
void mirror_setup(const char *host, const char *token, int mouse, int can_conv, const char *title) {
    mirror_off();
    g_mir.on = 1; g_mir.can_conv = can_conv; g_mir.mouse = 0; g_mir.dirty = 1; g_mir.drawn_sig = -1;
    snprintf(g_mir.title, sizeof g_mir.title, "%s", title ? title : "");
    if (!mouse) { snprintf(g_mir.why, sizeof g_mir.why, "Big Top on Windows only"); return; }
    if (!token || !token[0]) { snprintf(g_mir.why, sizeof g_mir.why, "no input code from Big Top"); return; }
    if (!host || !host[0]) { snprintf(g_mir.why, sizeof g_mir.why, "no server address"); return; }
    memset(&g_mir.to, 0, sizeof g_mir.to);
    g_mir.to.sin_family = AF_INET; g_mir.to.sin_port = htons(32501);
    /* a numbered address as it is (the 3DS's name lookup doesn't take "10.0.0.78"), else a name */
    if (!inet_aton(host, &g_mir.to.sin_addr)) {
        struct hostent *he = gethostbyname(host);
        if (!he || !he->h_addr_list[0]) { snprintf(g_mir.why, sizeof g_mir.why, "can't find %.30s", host); return; }
        memcpy(&g_mir.to.sin_addr, he->h_addr_list[0], 4);
    }
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) { snprintf(g_mir.why, sizeof g_mir.why, "no network socket"); return; }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);   /* the pointer's place: read when it's there */
    g_mir.px = g_mir.py = -1;
    g_mir.sock = s; g_mir.mouse = 1;
    snprintf(g_mir.token, sizeof g_mir.token, "%s", token);
    LightLock_Init(&g_mir.lk); LightLock_Init(&g_mir.sk);
    g_mir.th_quit = 0;
    s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    g_mir.th = threadCreate(mir_thread, NULL, 16 * 1024, prio + 1, -1, false);   /* just below playback */
}
void mirror_off(void) {
    if (g_mir.th) { g_mir.th_quit = 1; threadJoin(g_mir.th, 2000000000ULL); threadFree(g_mir.th); g_mir.th = NULL; }
    if (g_mir.sock >= 0 && (g_mir.pad || g_mir.pad_sent)) {   /* unplug the virtual controller */
        char p[96]; int n = snprintf(p, sizeof p, "BTPAD %s off", g_mir.token);
        sendto(g_mir.sock, p, n, 0, (struct sockaddr *)&g_mir.to, sizeof g_mir.to);
    }
    if (g_mir.sock >= 0) {
        if (g_mir.btn_sent) {                 /* never leave a button held down on the computer */
            char p[96]; int n = snprintf(p, sizeof p, "BTIN %s 0 0 0 0", g_mir.token);
            sendto(g_mir.sock, p, n, 0, (struct sockaddr *)&g_mir.to, sizeof g_mir.to);
        }
        close(g_mir.sock);
    }
    memset(&g_mir, 0, sizeof g_mir); g_mir.sock = -1;
}
int  mirror_active(void) { return g_mir.on; }
int  mirror_cursor(void) { return g_mir.on && g_mir.show; }
int  mirror_game(void) { return g_mir.on && g_mir.game; }
int  mirror_pad(void) { return g_mir.on && g_mir.pad; }
/* Big Top's clock now, as a Unix time in ms (0 = not synced yet); *rtt the sync's round trip */
long long mirror_server_now(int *rtt) {
    if (!g_mir.on || !g_mir.clk_ok) return 0;
    if (rtt) *rtt = g_mir.clk_rtt;
    return (long long)osGetTime() - UNIX_FROM_3DS + g_mir.clk_off;
}
void mirror_set_mode(int fmt) {
    if (g_mir.mode != fmt) g_mir.dirty = 1;
    g_mir.mode = fmt;
    if (g_mir.row == 0) for (int i = 0; i < 3; i++) if (mir_modes_(i) == fmt) g_mir.col = i;   /* the D-pad starts on what's shown */
}
void mirror_stats(float fps, float buffered_s) { g_mir.fps = fps; g_mir.buf_s = buffered_s; }

#define MIR_BY 52           /* the modes */
#define MIR_BH 44
#define MIR_KY 104          /* the keys: the keyboard, then one-tap keys */
#define MIR_KH 34
#define MIR_SY 192          /* the Stop button */
#define MIR_SH 40
#define MIR_NKEYS 5
static const int mir_modes[3] = { 0, 3, 2 };
static int mir_btn_x(int i) { return 8 + i * 104; }
static int mir_key_x(int i) { return 8 + i * 61; }
static const char *const mir_key_lab[MIR_NKEYS] = { "TYPE", "ENTER", "BKSP", "TAB", "ESC" };
static const char *const mir_key_name[MIR_NKEYS] = { NULL, "enter", "backspace", "tab", "esc" };
#define MIR_B2W 71          /* the bottom row: MOUSE, GAME, PAD (each on/off), then STOP */
static int mir_b2_x(int i) { return 8 + i * 77; }
#define MIR_PY 150          /* the controller screen: L3 / R3 / GUIDE (held while touched) */
#define MIR_PH 34

static void mir_note(const char *t) { snprintf(g_mir.note, sizeof g_mir.note, "%s", t); g_mir.note_at = osGetTime(); g_mir.dirty = 1; }

/* one keyboard packet, sent until Big Top says it typed it (UDP: a lost one is sent again, and
 * Big Top types a repeat only once). kind 'T' text, 'K' a key name. 1 when typed. */
static int mir_key_send_(char kind, const char *arg);
static int mir_key_send(char kind, const char *arg) {
    if (g_mir.sock < 0) return 0;
    LightLock_Lock(&g_mir.sk);
    int r = mir_key_send_(kind, arg);
    LightLock_Unlock(&g_mir.sk);
    return r;
}
static int mir_key_send_(char kind, const char *arg) {
    char p[640];
    unsigned seq = ++g_mir.seq;
    int n = snprintf(p, sizeof p, "BTKEY %s %u %c %s", g_mir.token, seq, kind, arg);
    if (n <= 0 || n >= (int)sizeof p) return 0;
    for (int tries = 0; tries < 6; tries++) {
        sendto(g_mir.sock, p, n, 0, (struct sockaddr *)&g_mir.to, sizeof g_mir.to);
        u64 t0 = osGetTime();
        while (osGetTime() - t0 < 250) {
            char rb[96];
            int r = recvfrom(g_mir.sock, rb, sizeof rb - 1, 0, NULL, NULL);
            if (r <= 0) { svcSleepThread(5 * 1000000LL); continue; }
            rb[r] = 0; unsigned got; int x, y, w = 0, h = 0;
            if (sscanf(rb, "BTKEYOK %u", &got) == 1 && got == seq) return 1;
            if (sscanf(rb, "BTPOS %d %d %d %d", &x, &y, &w, &h) >= 2) { g_mir.px = x; g_mir.py = y; if (w > 0) { g_mir.sw = w; g_mir.sh = h; } g_mir.pos_at = osGetTime(); }
        }
    }
    return 0;
}

/* Between stream runs (the picture is closed: the system keyboard takes both screens and the
 * graphics): the keyboard, if it was asked for, and what it typed sent to the computer. */
void mirror_keyboard(void) {
    if (!g_mir.on || !g_mir.kbd_req) return;
    g_mir.kbd_req = 0;
    static char text[256];
    text[0] = 0;
    SwkbdState kb;
    swkbdInit(&kb, SWKBD_TYPE_NORMAL, 3, sizeof text - 1);
    swkbdSetHintText(&kb, "Type into the computer");
    swkbdSetButton(&kb, SWKBD_BUTTON_LEFT, "Cancel", false);
    swkbdSetButton(&kb, SWKBD_BUTTON_MIDDLE, "Type", true);
    swkbdSetButton(&kb, SWKBD_BUTTON_RIGHT, "Type+Enter", true);
    swkbdSetValidation(&kb, SWKBD_ANYTHING, 0, 0);
    SwkbdButton b = swkbdInputText(&kb, text, sizeof text);
    if (b != SWKBD_BUTTON_MIDDLE && b != SWKBD_BUTTON_RIGHT) return;
    int ok = 1;
    if (text[0]) ok = mir_key_send('T', text);
    if (ok && b == SWKBD_BUTTON_RIGHT) ok = mir_key_send('K', "enter");
    mir_note(ok ? (text[0] ? "Typed." : "Enter pressed.") : "Big Top didn't answer (update it?)");
}

/* 0 nothing, 1 stop mirroring, 2 another mode (*mode_out: its fmt). Sends the mouse packet.
 * Like every other screen: B goes back (stops), the D-pad picks a button, A presses it. The mouse
 * is the circle pad, Y the left button (on the left), X the right; L / R scroll. */
static int mir_press(int row, int i, int *mode_out) {
    if (row == 2 && i == 3) return 1;
    if (row == 2 && i == 2) {   /* PAD: every button to the computer's virtual Xbox controller */
        if (!g_mir.mouse) { mir_note("The controller needs Big Top on Windows"); return 0; }
        g_mir.pad = 1; g_mir.dirty = 1;
        return 0;
    }
    if (row == 2 && i == 1) {   /* GAME: the picture re-opened with the least delay, or as before */
        bool isn = false; APT_CheckNew3DS(&isn);
        if (!isn) { mir_note("Game mode needs a New 3DS"); return 0; }
        g_mir.game = !g_mir.game; g_mir.dirty = 1;
        *mode_out = g_mir.mode; return 2;
    }
    if (row == 2) {         /* MOUSE: the picture is re-opened with the pointer captured, or without */
        g_mir.show = !g_mir.show;          /* off: the mouse thread lets go of any held button */
        g_mir.ax = g_mir.ay = 0;
        g_mir.dirty = 1;
        *mode_out = g_mir.mode; return 2;
    }
    if (row == 1) {
        if (!g_mir.mouse) { mir_note("Typing needs Big Top on Windows"); return 0; }
        if (i == 0) { g_mir.kbd_req = 1; *mode_out = g_mir.mode; return 2; }   /* reopened after the keyboard */
        if (!mir_key_send('K', mir_key_name[i])) mir_note("Big Top didn't answer (update it?)");
        return 0;
    }
    int m = mir_modes[i];
    if ((m == 3 && !g_mir.can_conv) || m == g_mir.mode) return 0;
    *mode_out = m; return 2;
}
static int mir_in(const touchPosition *tp, int x, int y, int w, int h) {
    return tp && tp->px >= x && tp->px < x + w && tp->py >= y && tp->py < y + h;
}
static s16 mir_axis(int v, int full) {   /* a stick reading -> -32767..32767, a small dead zone */
    if (v > -10 && v < 10) return 0;
    int r = v * 32767 / full;
    return (s16)(r > 32767 ? 32767 : r < -32767 ? -32767 : r);
}
int mirror_input(u32 kd, u32 kh, const touchPosition *tp, int *mode_out) {
    if (!g_mir.on) return 0;
    if (g_mir.pad) {
        /* the controller: every button is the pad's (B too -- the touch screen is the way out).
         * Placed as on an Xbox pad: 3DS B/A/Y/X = Xbox A/B/X/Y. */
        if ((kd & KEY_TOUCH) && mir_in(tp, 8, MIR_SY, 304, MIR_SH)) {
            g_mir.pad = 0; g_mir.dirty = 1;
            LightLock_Lock(&g_mir.lk);
            g_mir.pbtn = 0; g_mir.plt = g_mir.prt = 0; g_mir.plx = g_mir.ply = g_mir.prx = g_mir.pry = 0;
            LightLock_Unlock(&g_mir.lk);
            return 0;
        }
        u16 b = 0;
        if (kh & KEY_DUP) b |= 0x0001;
        if (kh & KEY_DDOWN) b |= 0x0002;
        if (kh & KEY_DLEFT) b |= 0x0004;
        if (kh & KEY_DRIGHT) b |= 0x0008;
        if (kh & KEY_START) b |= 0x0010;
        if (kh & KEY_SELECT) b |= 0x0020;
        if (kh & KEY_L) b |= 0x0100;
        if (kh & KEY_R) b |= 0x0200;
        if (kh & KEY_B) b |= 0x1000;
        if (kh & KEY_A) b |= 0x2000;
        if (kh & KEY_Y) b |= 0x4000;
        if (kh & KEY_X) b |= 0x8000;
        if (kh & KEY_TOUCH) {
            if (mir_in(tp, 8, MIR_PY, 96, MIR_PH)) b |= 0x0040;     /* L3 */
            if (mir_in(tp, 112, MIR_PY, 96, MIR_PH)) b |= 0x0080;   /* R3 */
            if (mir_in(tp, 216, MIR_PY, 96, MIR_PH)) b |= 0x0400;   /* GUIDE */
        }
        circlePosition cp, cs; hidCircleRead(&cp); hidCstickRead(&cs);   /* (no C-stick: zero) */
        LightLock_Lock(&g_mir.lk);
        g_mir.pbtn = b; g_mir.plt = (kh & KEY_ZL) ? 255 : 0; g_mir.prt = (kh & KEY_ZR) ? 255 : 0;
        g_mir.plx = mir_axis(cp.dx, 150); g_mir.ply = mir_axis(cp.dy, 150);
        g_mir.prx = mir_axis(cs.dx, 146); g_mir.pry = mir_axis(cs.dy, 146);
        LightLock_Unlock(&g_mir.lk);
        return 0;
    }
    if (kd & KEY_B) return 1;
    if (kd & KEY_START) { int r = mir_press(1, 0, mode_out); if (r) return r; }   /* the keyboard */
    if (kd & (KEY_DLEFT | KEY_DRIGHT)) {
        int d = (kd & KEY_DRIGHT) ? 1 : -1;
        if (g_mir.row == 0)
            for (int k = 0; k < 3; k++) {           /* skip a mode that isn't offered */
                g_mir.col = (g_mir.col + d + 3) % 3;
                if (mir_modes[g_mir.col] != 3 || g_mir.can_conv) break;
            }
        else if (g_mir.row == 1) g_mir.col = (g_mir.col + d + MIR_NKEYS) % MIR_NKEYS;
        else g_mir.col = (g_mir.col + d + 4) % 4;
        g_mir.dirty = 1;
    }
    if (kd & (KEY_DUP | KEY_DDOWN)) {               /* modes, keys, Stop: top to bottom */
        int r = g_mir.row + ((kd & KEY_DDOWN) ? 1 : -1);
        if (r >= 0 && r <= 2 && r != g_mir.row) {
            g_mir.row = r; g_mir.col = r == 2 ? 3 : 0;   /* the bottom row starts on Stop, as before */
            if (r == 0) for (int i = 0; i < 3; i++) if (mir_modes[i] == g_mir.mode) g_mir.col = i;
        }
        g_mir.dirty = 1;
    }
    if (kd & KEY_A) { int r = mir_press(g_mir.row, g_mir.col, mode_out); if (r) return r; }
    if ((kd & KEY_TOUCH) && tp) {
        if (tp->py >= MIR_BY && tp->py < MIR_BY + MIR_BH)
            for (int i = 0; i < 3; i++)
                if (tp->px >= mir_btn_x(i) && tp->px < mir_btn_x(i) + 96) { g_mir.row = 0; g_mir.col = i; g_mir.dirty = 1; int r = mir_press(0, i, mode_out); if (r) return r; }
        if (tp->py >= MIR_KY && tp->py < MIR_KY + MIR_KH)
            for (int i = 0; i < MIR_NKEYS; i++)
                if (tp->px >= mir_key_x(i) && tp->px < mir_key_x(i) + 57) { g_mir.row = 1; g_mir.col = i; g_mir.dirty = 1; int r = mir_press(1, i, mode_out); if (r) return r; }
        if (tp->py >= MIR_SY && tp->py < MIR_SY + MIR_SH)
            for (int i = 0; i < 4; i++)
                if (tp->px >= mir_b2_x(i) && tp->px < mir_b2_x(i) + MIR_B2W) {
                    g_mir.row = 2; g_mir.col = i; g_mir.dirty = 1;
                    int r = mir_press(2, i, mode_out); if (r) return r;
                }
    }
    if (g_mir.sock < 0 || !g_mir.show) return 0;
    /* circle pad: per second, not per pass of the loop (the loop's rate varies -- that made it fly
     * once mirroring ran at full speed). Starts slow for aiming and speeds up the longer the stick
     * is held out: x1 at first, x6 after two seconds; letting go starts slow again. How far it is
     * pushed still counts (a light push is finer). */
    circlePosition cp; hidCircleRead(&cp);
    float fx = 0, fy = 0;
    u64 tnow = osGetTime();
    float dt = g_mir.in_at ? (tnow - g_mir.in_at) / 1000.0f : 0; if (dt > 0.05f) dt = 0.05f;
    g_mir.in_at = tnow;
    int mag = (int)sqrtf((float)(cp.dx * cp.dx + cp.dy * cp.dy));
    if (mag > 14) {
        if (!g_mir.hold_at) g_mir.hold_at = tnow;
        float v = (mag - 14) / 142.0f; if (v > 1) v = 1;
        float held = (tnow - g_mir.hold_at) / 1000.0f; if (held > 2.0f) held = 2.0f;
        float sp = (40.0f + v * v * 260.0f) * (1.0f + held * 2.5f) * dt;   /* pixels this pass */
        fx = cp.dx / (float)mag * sp; fy = -cp.dy / (float)mag * sp;
    } else g_mir.hold_at = 0;
    g_mir.ax += fx; g_mir.ay += fy;
    int dx = (int)g_mir.ax, dy = (int)g_mir.ay;
    g_mir.ax -= dx; g_mir.ay -= dy;
    int btn = ((kh & KEY_Y) ? 1 : 0) | ((kh & KEY_X) ? 2 : 0);
    int wheel = 0; u64 now = osGetTime();
    if ((kh & (KEY_L | KEY_R)) && (kh & (KEY_L | KEY_R)) != (KEY_L | KEY_R)) {   /* L+R is the lock */
        if ((kd & (KEY_L | KEY_R)) || now - g_mir.wheel_at > 90) {
            wheel = (kh & KEY_L) ? 1 : -1; g_mir.wheel_at = now;
        }
    }
    /* no socket calls here: the mouse thread sends it (see mir_thread) */
    LightLock_Lock(&g_mir.lk);
    g_mir.acc_dx += dx; g_mir.acc_dy += dy; g_mir.acc_wheel += wheel; g_mir.btn_now = btn;
    LightLock_Unlock(&g_mir.lk);
    return 0;
}

/* the bottom screen, drawn into the panel texture when something on it changed */
static void mirror_prep(void) {
    if (!ui_tex_init()) return;
    int note = g_mir.note[0] && osGetTime() - g_mir.note_at < 3000;
    int sig = (int)(g_mir.sent / 30) * 7919 + (g_mir.why[0] ? 3331 : 0) + g_mir.mode * 7 + (g_mir.row * 8 + g_mir.col) * 1000003 + note * 77 + (int)(g_mir.fps + 0.5f) * 101 + (int)(g_mir.buf_s * 10 + 0.5f) * 10007 + g_lock_toast * 3 + g_mir.show * 13 + g_mir.game * 29 + g_mir.pad * 31;
    if (!g_mir.dirty && sig == g_mir.drawn_sig) return;
    g_mir.dirty = 0; g_mir.drawn_sig = sig;
    ui_capture(1); g_panel_buf_ok = 0;
    ui_begin(GFX_BOTTOM);
    ui_clear(UI_BG);
    if (g_mir.pad) {   /* the controller screen */
        ui_text(10, 8, 2, UI_INK, "CONTROLLER");
        ui_text(10, 34, 1, UI_DIM, "Your 3DS is the PC's Xbox controller");
        ui_text(10, 54, 1, UI_INK, "B A Y X  =  Xbox A B X Y");
        ui_text(10, 70, 1, UI_INK, "L R = bumpers   ZL ZR = triggers");
        ui_text(10, 86, 1, UI_INK, "Circle Pad = left stick");
        ui_text(10, 102, 1, UI_INK, "C-stick = right stick");
        ui_text(10, 118, 1, UI_INK, "START SELECT = Start Back");
        if (note) ui_text(10, 134, 1, UI_NEON, g_mir.note);
        else ui_text(10, 134, 1, UI_DIM, "Hold on the screen:");
        ui_button(8, MIR_PY, 96, MIR_PH, "L3", 0, UI_NEON);
        ui_button(112, MIR_PY, 96, MIR_PH, "R3", 0, UI_NEON);
        ui_button(216, MIR_PY, 96, MIR_PH, "GUIDE", 0, UI_NEON);
        ui_button(8, MIR_SY, 304, MIR_SH, "TAP HERE TO LEAVE THE CONTROLLER", 0, UI_RED);
        panel_lock_toast();
        ui_tex_upload();
        return;
    }
    ui_text(10, 8, 2, UI_INK, "MIRRORING");
    {   char t[48]; snprintf(t, sizeof t, "%.38s", g_mir.title); ui_text(10, 34, 1, UI_DIM, t); }
    static const char *lab[3] = { "2D", "2D -> 3D", "SBS 3D" };
    for (int i = 0; i < 3; i++) {
        int m = mir_modes[i], ok = m != 3 || g_mir.can_conv;
        ui_button(mir_btn_x(i), MIR_BY, 96, MIR_BH, ok ? lab[i] : "(no 2D->3D)", m == g_mir.mode, ok ? UI_NEON : UI_DIM);
        if (g_mir.row == 0 && g_mir.col == i) ui_frame_round(mir_btn_x(i) - 3, MIR_BY - 3, 102, MIR_BH + 6, 8, UI_WHITE, 2);
    }
    for (int i = 0; i < MIR_NKEYS; i++) {
        ui_button(mir_key_x(i), MIR_KY, 57, MIR_KH, mir_key_lab[i], 0, g_mir.mouse ? UI_NEON : UI_DIM);
        if (g_mir.row == 1 && g_mir.col == i) ui_frame_round(mir_key_x(i) - 3, MIR_KY - 3, 63, MIR_KH + 6, 8, UI_WHITE, 2);
    }
    char ln[80];
    if (note) snprintf(ln, sizeof ln, "%s", g_mir.note);
    else if (g_mir.fps > 0) snprintf(ln, sizeof ln, "%.0f pictures a second   %.1f s held", g_mir.fps, g_mir.buf_s);
    else snprintf(ln, sizeof ln, "Waiting for the picture...");
    ui_text(10, 146, 1, note ? UI_NEON : UI_INK, ln);
    if (!g_mir.show) {
        ui_text(10, 162, 1, UI_DIM, "Mouse hidden: MOUSE turns it on");
        ui_text(10, 175, 1, UI_DIM, "START: keyboard");
    } else if (g_mir.mouse && !g_mir.why[0]) {
        ui_text(10, 162, 1, UI_DIM, "Circle pad: mouse  Y: click  X: right");
        ui_text(10, 175, 1, UI_DIM, "L / R: scroll  START: keyboard");
    } else { char m[80]; snprintf(m, sizeof m, "Pointer shown; no control: %s", g_mir.why[0] ? g_mir.why : "Big Top on Windows only"); ui_text(10, 166, 1, UI_DIM, m); }
    {   static const char *const lab2[4] = { "MOUSE", "GAME", "PAD", "STOP (B)" };
        int on2[4] = { g_mir.show, g_mir.game, g_mir.pad, 0 };
        for (int i = 0; i < 4; i++) {
            ui_button(mir_b2_x(i), MIR_SY, MIR_B2W, MIR_SH, lab2[i], on2[i], i == 3 ? UI_RED : UI_NEON);
            if (g_mir.row == 2 && g_mir.col == i) ui_frame_round(mir_b2_x(i) - 3, MIR_SY - 3, MIR_B2W + 6, MIR_SH + 6, 8, UI_WHITE, 2);
        }
    }
    panel_lock_toast();
    ui_tex_upload();
}

/* The computer's pointer, drawn by the 3DS over the picture (x0, y0: where the picture image is
 * drawn, zm its scale): Windows hides its own when no mouse is plugged in, and a 4K pointer is
 * three pixels on a 3DS. Not in side-by-side mode (each eye is half the screen). */
static void mirror_pointer(const C2D_Image *im, float x0, float y0, float zm) {
    if (!g_mir.on || !g_mir.show || g_mir.sock < 0 || g_mir.mode == 1 || g_mir.mode == 2 || g_mir.px < 0 || g_mir.py < 0 || !im || !im->subtex) return;
    if (osGetTime() - g_mir.pos_at > 3000) return;
    float iw = im->subtex->width * zm, ih = im->subtex->height * zm, cw = iw, ch = ih;
    if (g_mir.sw > 0 && g_mir.sh > 0) {         /* the screen's picture inside the image (black bars around) */
        float a = (float)g_mir.sw / g_mir.sh;
        if (iw / ih > a) cw = ih * a; else ch = iw / a;
    }
    float x = x0 + (iw - cw) / 2 + g_mir.px / 10000.0f * cw, y = y0 + (ih - ch) / 2 + g_mir.py / 10000.0f * ch;
    u32 k = C2D_Color32(0, 0, 0, 255), w = C2D_Color32(255, 255, 255, 255);
    C2D_DrawTriangle(x - 1, y - 2, k, x - 1, y + 16, k, x + 12, y + 12, k, 0);   /* outline */
    C2D_DrawTriangle(x, y, w, x, y + 13, w, x + 9, y + 10, w, 0);
}
