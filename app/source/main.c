/* MoFlex 3D Player — standalone app.
 * MAIN: browse SD + play movies.  Y: ADD MOVIES (download/upload).  X: MANAGE (move/delete).
 * Top screen shows 3D video during playback; bottom is the UI console. */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <malloc.h>
#include <ctype.h>
#include <time.h>
#include <locale.h>
#include <unistd.h>
#include <math.h>
#include <mbedtls/md5.h>

#include "moflex_playback.h"
#include "mp4_play.h"
#include "httpd.h"
#include "downloader.h"
#include "catalog.h"
#include "poster.h"
#include "movieinfo.h"
#include "trailer.h"
#include "epmeta.h"
#include "unzip.h"
#include "cia_moflex.h"
#include "ui_gfx.h"
#include "branding.h"
#include "store.h"
#include "plex.h"
#include "btparty.h"
#include "bigtop.h"
#include "httpfile.h"
#include "livemoflex.h"   /* live_set_wait_hook */

#define APP_VERSION "v1.0"
#ifndef BUILD_TAG
#define BUILD_TAG "dev"      /* set by the Makefile: date +%y%m%d.%H%M of the build */
#endif

static int sd_space_mb(u32 *free_mb, u32 *total_mb);   /* the SD card's room (SYSTEM INFO, below) */
/* ---- MENU IDLE SCREEN-OFF: 5 minutes with no input on any menu screen turns both backlights
 * off (the console keeps running -- e.g. the download queue); any button/touch wakes them, and
 * the waking press is swallowed until released so it can't invisibly activate something.
 * Playback never runs these loops (it manages its own screens in moflex_playback.c). gsp::Lcd
 * is held only for the instant of the toggle -- holding it across a HOME suspend locks the GSP.
 * Cost: one osGetTime + a few compares per frame; nothing on the hot paths. */
/* Settings > SCREENS OFF AFTER: the time, one of these (0 = never). Paused playback uses it too. */
static const unsigned k_idle_secs[] = { 5, 15, 30, 60, 120, 300, 600, 0 };
#define IDLE_N   ((int)(sizeof k_idle_secs / sizeof k_idle_secs[0]))
#define IDLE_DEF 5                                   /* 5 minutes */
/* the file holds SECONDS (0 = never); the older one held a place in the list before 5 SEC */
#define IDLE_CFG "sdmc:/moflex_player/screens_off_s.txt"
#define IDLE_CFG_V1 "sdmc:/moflex_player/screens_off.txt"
static int s_idle_sel = -1;
static unsigned idle_off_ms(void) { return k_idle_secs[s_idle_sel < 0 ? IDLE_DEF : s_idle_sel] * 1000u; }
static const char *idle_name(int i) {
    static const char *const n[] = { "5 SEC", "15 SEC", "30 SEC", "1 MIN", "2 MIN", "5 MIN", "10 MIN", "NEVER" };
    return n[i < 0 ? IDLE_DEF : i];
}
static void idle_cfg_load(void) {
    s_idle_sel = IDLE_DEF;
    int v = -1;
    FILE *f = fopen(IDLE_CFG, "r");
    if (f) {
        if (fscanf(f, "%d", &v) == 1) for (int i = 0; i < IDLE_N; i++) if ((int)k_idle_secs[i] == v) s_idle_sel = i;
        fclose(f);
    } else if ((f = fopen(IDLE_CFG_V1, "r"))) {
        if (fscanf(f, "%d", &v) == 1 && v >= 0 && v < IDLE_N - 1) s_idle_sel = v + 1;
        fclose(f);
    }
    moflex_set_idle_off_ms(idle_off_ms());
}
static void idle_cfg_set(int i) {
    s_idle_sel = i;
    mkdir("sdmc:/moflex_player", 0777);
    FILE *f = fopen(IDLE_CFG, "w");
    if (f) { fprintf(f, "%u\n", k_idle_secs[i]); fclose(f); }
    moflex_set_idle_off_ms(idle_off_ms());
}
/* the player's battery menu changes the same setting: step it, and name it */
static const char *idle_step_cb(int dir) {
    if (s_idle_sel < 0) idle_cfg_load();
    if (dir) idle_cfg_set((s_idle_sel + IDLE_N + (dir > 0 ? 1 : -1)) % IDLE_N);
    return idle_name(s_idle_sel);
}
#define IDLE_OFF_MS idle_off_ms()
static u64 s_idle_last, s_idle_prevscan;
static int s_idle_off, s_idle_swallow, s_idle_hooked;
static int s_idle_hold;   /* an update is running: the screens stay on (the timer never runs out) */
static aptHookCookie s_idle_cookie;
static int dl_lid_closed(void);                      /* defined with the download helpers below */
static void idle_backlight(int on) {
    if (R_FAILED(gspLcdInit())) return;              /* transient hold -> HOME/suspend safe */
    if (on) GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH);
    else    GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTH);
    gspLcdExit();
    s_idle_off = !on;
}
static void dl_wifi_hold(int on);   /* defined with the download helpers below */
static int s_dlw_ndm;               /* (tentative decl of the flag defined below) */
static volatile int s_dlw_active;
static int s_ndm_resume;            /* wifi hold dropped for a suspend: take it back on return */
static void idle_apt_hook(APT_HookType t, void *u) {
    (void)u;
    if (t == APTHOOK_ONSUSPEND || t == APTHOOK_ONSLEEP) {
        /* The exclusive NDM wireless hold (lid-closed downloads) blocks the system's wireless
         * handoff -- HOME hangs the whole console until it's released. Drop it for the suspend;
         * the transfer is frozen while we're suspended anyway. */
        if (s_dlw_ndm) { dl_wifi_hold(0); s_ndm_resume = 1; }
        /* HOME and the power button never reach idle_scan (APT takes them directly), so a press
         * while the screens are dark would leave the HOME Menu / power menu dark too -- only a
         * lid cycle relit them. Relight on the way out. */
        if (s_idle_off) idle_backlight(1);
    }
    if (t == APTHOOK_ONRESTORE || t == APTHOOK_ONWAKEUP) {
        s_idle_last = osGetTime();   /* the idle_scan relight invariant handles the screens */
        if (s_ndm_resume) { s_ndm_resume = 0; if (s_dlw_active) dl_wifi_hold(1); }
    }
}
/* Pending "re-allow sleep": aptSetSleepAllowed(true) runs APT_SleepIfShellClosed against APT's
 * OWN latched shell view -- calling it the instant the queue drains can sleep the console with
 * a just-reopened lid (only a lid cycle wakes it). When the lid reads open we DEFER the
 * re-allow to the idle watchdog, which grants it once the shell has read open twice in a row
 * (or immediately when it closes -- sleeping then is exactly what the user asked for). */
static int s_sleep_pending;
static void sleep_reallow(void) {
    if (dl_lid_closed()) aptSetSleepAllowed(true);   /* lid closed: sleeping now is correct */
    else s_sleep_pending = 1;
}
/* Analog direction KEY bits (circle pad / C-stick) are EXCLUDED from the presence test: a
 * slightly drifting stick sits past the threshold and reports "held" (or flickers edges)
 * every frame -- the timer would reset forever and the screen would never go dark. Stick
 * presence is instead detected as a large PER-FRAME position delta inside idle_scan: drift
 * crawls, a deliberate flick jumps, so only major movements count. */
#define IDLE_ANALOG (KEY_CPAD_UP | KEY_CPAD_DOWN | KEY_CPAD_LEFT | KEY_CPAD_RIGHT | \
                     KEY_CSTICK_UP | KEY_CSTICK_DOWN | KEY_CSTICK_LEFT | KEY_CSTICK_RIGHT)
static void idle_scan(void) {
    if (!s_idle_hooked) { aptHook(&s_idle_cookie, idle_apt_hook, NULL); s_idle_hooked = 1; idle_cfg_load(); }
    hidScanInput();
    branding_tick();                                 /* the 3D logo's depth follows the slider */
    u64 now = osGetTime();
    if (now - s_idle_prevscan > 2000) s_idle_last = now;   /* back from playback/extract/applet */
    s_idle_prevscan = now;
    if (s_idle_hold) s_idle_last = now;
    {   /* the 3D slider counts as being here: a real move restarts the timer. It never wakes dark
         * screens (only buttons and touch do), and a tiny wobble doesn't count. */
        static float s_sl = -1.0f;
        float sl = osGet3DSliderState();
        if (s_sl < 0.0f || fabsf(sl - s_sl) >= 0.04f) { if (s_sl >= 0.0f && !s_idle_off) s_idle_last = now; s_sl = sl; }
    }
    /* Lid watchdog: with sleep denied (background downloads) a lid close/reopen fires NO wake
     * event -- if anything left the LCDs dark, nothing would ever relight them. A closed->open
     * transition always forces the backlights on. A ptmu failure counts as "no reading", never
     * as a transition. Also grants a deferred sleep re-allow (see sleep_reallow above). */
    static u64 s_shell_t; static int s_shell_closed = -1, s_shell_prev = -1;
    if (now - s_shell_t >= 500) {
        s_shell_t = now;
        u8 sh = 1; int closed = -1;
        if (R_SUCCEEDED(ptmuInit())) { PTMU_GetShellState(&sh); ptmuExit(); closed = (sh == 0); }
        if (closed >= 0) {
            if (s_shell_closed == 1 && closed == 0) { idle_backlight(1); s_idle_last = now; }
            if (s_sleep_pending && (closed == 1 || (closed == 0 && s_shell_prev == 0))) {
                aptSetSleepAllowed(true);   /* lid closed, or stably open (APT's view agrees by now) */
                s_sleep_pending = 0;
            }
            s_shell_prev = s_shell_closed; s_shell_closed = closed;
        }
    }
    /* Circle pad / C-stick: only a MAJOR movement counts as presence. Micro drift must not hold
     * the system awake (why the KEY bits are masked out), but drift is a slow crawl -- a
     * deliberate flick moves far in ONE frame, so a big per-frame delta is a clean "user is
     * here" signal (and relights dark screens via the relight invariant below). */
    {
        static int s_cpx, s_cpy, s_csx, s_csy;
        circlePosition cp, cs; hidCircleRead(&cp); hidCstickRead(&cs);
        int dx = cp.dx - s_cpx, dy = cp.dy - s_cpy, ex = cs.dx - s_csx, ey = cs.dy - s_csy;
        if (dx * dx + dy * dy >= 48 * 48 || ex * ex + ey * ey >= 48 * 48) s_idle_last = now;
        s_cpx = cp.dx; s_cpy = cp.dy; s_csx = cs.dx; s_csy = cs.dy;
    }
    u32 edge = (hidKeysDown() | hidKeysUp()) & ~IDLE_ANALOG;
    if (edge) {
        s_idle_last = now;
        if (s_idle_off) s_idle_swallow = 1;   /* wake press must not act -- set even when the
                                               * relight itself is briefly gated on the lid */
    }
    /* THE relight (single site, with the watchdog transition above): dark screens are only
     * legitimate while the timer is expired and the lid isn't closed. Any timer reset (edge,
     * major stick move, watchdog, APT hook, queue event) relights here, and a failed attempt
     * (transient gsp::Lcd refusal) retries every frame until it lands. */
    if (s_idle_off && s_shell_closed != 1 && (!IDLE_OFF_MS || now - s_idle_last < IDLE_OFF_MS)) idle_backlight(1);
    if (s_idle_swallow && !((hidKeysHeld() | hidKeysDown()) & ~IDLE_ANALOG))
        s_idle_swallow = 0;                                         /* real keys released -> live */
    if (!s_idle_off && IDLE_OFF_MS && now - s_idle_last >= IDLE_OFF_MS) idle_backlight(0);
}
static u32 idle_kdown(void) { return s_idle_swallow ? 0 : hidKeysDown(); }
static u32 idle_kheld(void) { return s_idle_swallow ? 0 : hidKeysHeld(); }
static u32 idle_kup(void)   { return s_idle_swallow ? 0 : hidKeysUp(); }
static void idle_tread(touchPosition *t) { if (s_idle_swallow) memset(t, 0, sizeof *t); else hidTouchRead(t); }
/* every menu loop below scans/reads through these (moflex_playback.c is unaffected) */
#define hidScanInput idle_scan
#define hidKeysDown  idle_kdown
#define hidKeysHeld  idle_kheld
#define hidKeysUp    idle_kup
#define hidTouchRead idle_tread
#define MAXE     1024
#define NAMELEN  256
#define PATHLEN  1024
#define ROWS     23
#define NAV_UP   (KEY_UP | KEY_CPAD_UP)
#define NAV_DOWN (KEY_DOWN | KEY_CPAD_DOWN)

/* held-key auto-repeat with acceleration. *hf = held-frame counter.
   Returns steps to move this frame (0/1) for the given held direction. */
static int nav_repeat(u32 kdown, u32 kheld, u32 mask, int *hf) {
    if (!(kheld & mask)) { *hf = 0; return 0; }
    if (kdown & mask) { *hf = 0; return 1; }        /* initial press */
    (*hf)++;
    if (*hf <= 16) return 0;                          /* ~0.27s delay before repeat */
    int s = *hf - 16;
    int interval = s > 75 ? 1 : (s > 30 ? 2 : 5);     /* accelerate the longer it's held */
    return (s % interval == 0) ? 1 : 0;
}

/* Touch fling: a list flicked with the stylus keeps gliding after it lets go, slowing to a stop.
 * The list code still does its own drag (whole rows); these add the momentum:
 *   fling_down() on the first touch (returns 1 when it caught a moving list: then that touch is
 *   not a tap), fling_drag() every held frame, fling_up(moved) on release, and fling_step() once
 *   a frame, which moves *scroll by whole rows of rowh px and returns 1 when it moved.
 * Any button stops it. */
typedef struct { int on, lasty; float v, acc; } Fling;
static int fling_down(Fling *f, int py) { int was = f->on; f->on = 0; f->v = 0; f->acc = 0; f->lasty = py; return was; }
static void fling_drag(Fling *f, int py) {
    float d = (float)(py - f->lasty);
    f->v = f->v * 0.35f + d * 0.65f;                 /* smoothed px per frame */
    f->lasty = py;
}
static void fling_up(Fling *f, int moved) {
    f->acc = 0;
    f->on = moved && (f->v > 2.0f || f->v < -2.0f);
    f->v *= 1.6f;                                     /* a flick should carry */
    if (f->v > 90) f->v = 90; if (f->v < -90) f->v = -90;
}
static int fling_step(Fling *f, u32 kdown, u32 kheld, int *scroll, int maxs, int rowh) {
    if (!f->on) return 0;
    if (kheld & KEY_TOUCH) return 0;
    if (kdown & ~KEY_TOUCH) { f->on = 0; return 0; }
    f->acc += f->v;
    f->v *= 0.95f;
    int rows = (int)(f->acc / rowh);                  /* finger down = list down = scroll up */
    f->acc -= rows * rowh;
    int ns = *scroll - rows;
    if (ns < 0) { ns = 0; f->on = 0; }
    if (ns > maxs) { ns = maxs; f->on = 0; }
    if (f->v < 0.6f && f->v > -0.6f) f->on = 0;
    if (ns == *scroll) return 0;
    *scroll = ns; return 1;
}
/* after the list was scrolled by touch, bring the selection into view (instead of the view
 * snapping back to the selection) */
#define KEEP_IN_VIEW(sel, top, vis, n) do { if ((sel) < (top)) (sel) = (top); \
    if ((sel) > (top) + (vis) - 1) (sel) = (top) + (vis) - 1; if ((sel) > (n) - 1) (sel) = (n) - 1; } while (0)
#define CATURL_PATH "sdmc:/moflex_player/catalog.txt"

typedef struct { char name[NAMELEN]; int is_dir; } Entry;

static Entry entries[MAXE];
static int   nentries;
/* The libctru default main stack is 32KB -- too tight for our UI call chains (home -> library ->
 * list -> episode picker, each with path buffers). Crashes showed up as random faults in
 * whichever screen happened to be deepest. 128KB gives ample headroom. */
unsigned int __stacksize__ = 128 * 1024;

static char  cwd[PATHLEN] = "sdmc:/";
static char  g_now_playing[NAMELEN] = "";   /* last-played movie name (ext hidden, for GUI title) */
static int   g_home_marq_dirty = 0;         /* home title marquee wants another frame */
static char  g_now_playing_path[PATHLEN + NAMELEN] = "";   /* full path, for resume from home */
#define LASTPLAY_FILE "sdmc:/moflex_player/lastplay.txt"
#define RECENT_FILE   "sdmc:/moflex_player/recent.txt"
#define RECENT_MAX    20
static void recent_add(const char *path) {   /* most-recent-first, deduped, capped */
    static char list[RECENT_MAX][PATHLEN + NAMELEN];   /* static: 15KB would overflow the 3DS stack */
    int n = 0;
    FILE *f = fopen(RECENT_FILE, "rb");
    if (f) {
        char ln[PATHLEN + NAMELEN];
        while (n < RECENT_MAX && fgets(ln, sizeof ln, f)) {
            char *nl = strchr(ln, '\n'); if (nl) *nl = 0;
            if (!ln[0] || !strcmp(ln, path)) continue;
            snprintf(list[n++], sizeof list[0], "%s", ln);
        }
        fclose(f);
    }
    mkdir("sdmc:/moflex_player", 0777);
    f = fopen(RECENT_FILE, "wb");
    if (!f) return;
    fprintf(f, "%s\n", path);
    for (int i = 0; i < n && i < RECENT_MAX - 1; i++) fprintf(f, "%s\n", list[i]);
    fclose(f);
}
static void lastplay_save(const char *path) {   /* remember across app restarts */
    mkdir("sdmc:/moflex_player", 0777);
    FILE *f = fopen(LASTPLAY_FILE, "wb");
    if (f) { fprintf(f, "%s\n", path); fclose(f); }
}
#define PLEXLAST_FILE "sdmc:/moflex_player/plex_last.txt"   /* "plex:<key>" in lastplay -> its title, 3D */
static void lastplay_restore(void) {   /* home screen boots with the last movie loaded on PLAY */
    FILE *f = fopen(LASTPLAY_FILE, "rb");
    if (!f) return;
    char pth[PATHLEN + NAMELEN] = "";
    if (fgets(pth, sizeof pth, f)) { char *nl = strchr(pth, '\n'); if (nl) *nl = 0; }
    fclose(f);
    if (!strncmp(pth, "plex:", 5)) {               /* the last thing played was a Plex stream */
        FILE *g = fopen(PLEXLAST_FILE, "rb");
        char ln[2][160] = { "", "" };
        if (g) { for (int i = 0; i < 2 && fgets(ln[i], sizeof ln[i], g); i++) { char *nl = strpbrk(ln[i], "\r\n"); if (nl) *nl = 0; } fclose(g); }
        if (!ln[1][0]) return;
        snprintf(g_now_playing_path, sizeof g_now_playing_path, "%s", pth);
        snprintf(g_now_playing, sizeof g_now_playing, "%s", ln[1]);
        return;
    }
    struct stat st;
    if (!pth[0] || stat(pth, &st)) return;         /* file gone -> nothing to restore */
    snprintf(g_now_playing_path, sizeof g_now_playing_path, "%s", pth);
    const char *base = strrchr(pth, '/'); base = base ? base + 1 : pth;
    snprintf(g_now_playing, sizeof g_now_playing, "%s", base);
    size_t L = strlen(g_now_playing);
    if (L > 7 && !strcasecmp(g_now_playing + L - 7, ".moflex")) g_now_playing[L - 7] = 0;
    else if (L > 4 && !strcasecmp(g_now_playing + L - 4, ".zip")) g_now_playing[L - 4] = 0;
    else if (L > 4 && !strcasecmp(g_now_playing + L - 4, ".cia")) g_now_playing[L - 4] = 0;
}
static int   sel = 0, scroll = 0;
static char  s_presel[NAMELEN] = "";   /* entry to highlight on the next browser() entry (BACK from player) */

/* Point the browser at a file: cwd = its folder, and highlight+scroll to it on entry. */
static void browser_preselect_path(const char *path) {
    const char *b = strrchr(path, '/');
    if (!b) return;
    snprintf(cwd, sizeof cwd, "%.*s", (int)(b - path + 1), path);   /* folder, incl. trailing '/' */
    snprintf(s_presel, sizeof s_presel, "%s", b + 1);
}

/* move (cut/paste) clipboard */
static int  move_pending = 0;
static char move_src[PATHLEN];
static char move_name[NAMELEN];

/* ---------- filesystem browser ---------- */

static int is_moflex(const char *n) {
    size_t L = strlen(n);
    /* playable = a plain .moflex, an .mp4 (New-3DS hardware H.264), OR a .cia with an
     * embedded moflex (played in place) */
    return (L > 7 && strcasecmp(n + L - 7, ".moflex") == 0)
        || (L > 4 && strcasecmp(n + L - 4, ".mp4") == 0)
        || (L > 4 && strcasecmp(n + L - 4, ".cia") == 0);
}
static int cmp_entry(const void *a, const void *b) {
    const Entry *x = a, *y = b;
    if (x->is_dir != y->is_dir) return y->is_dir - x->is_dir;
    return strcasecmp(x->name, y->name);
}
static int s_filter_movies = 1;        /* when set, only show playable movies (moflex + movie CIAs) */
static int s_manage_movies_only = 0;   /* manage-mode toggle (Y): all files vs movies only */
static int s_show_ext = -1;            /* filesystem: show file extensions (L toggles; saved) */
#define SHOWEXT_FILE "sdmc:/moflex_player/show_ext.txt"
static int show_ext(void) {
    if (s_show_ext < 0) { FILE *f = fopen(SHOWEXT_FILE, "r"); s_show_ext = 0;
        if (f) { s_show_ext = fgetc(f) == '1'; fclose(f); } }
    return s_show_ext;
}
static void show_ext_toggle(void) {
    s_show_ext = !show_ext();
    FILE *f = fopen(SHOWEXT_FILE, "w"); if (f) { fputc(s_show_ext ? '1' : '0', f); fclose(f); }
}
static int s_show_hidden = 0;          /* play-mode toggle (Y): reveal system/hidden folders + dotfiles */

/* System / app folders hidden by default so the browser isn't cluttered with things that are
 * never movies. The Y toggle reveals them (along with dotfiles). */
static int is_hidden_dir(const char *n) {
    static const char *sys[] = {
        "3ds", "dcim", "fbi", "gm9", "cheats", "cias", "luma", "nintendo 3ds",
        "roms", "system volume information", "themes", "moviedata", "moflex_player",
        "_nds", "config", "splashes", "nimbus", "retroarch", NULL
    };
    for (int i = 0; sys[i]; i++) if (!strcasecmp(n, sys[i])) return 1;
    return 0;
}

/* Folders the library scans (full rescan, startup new-movie walk) never enter: the system ones,
 * plus the player's own data folder. moflex_player holds caches -- catalogue posters, the store's
 * covers (three files a title), movie info -- thousands of small files and never a movie (a
 * download only lives there as an unfinished partial). Walking it was most of a scan's time on
 * a card with a handful of films. It is hidden like the system folders (Y reveals it), so a
 * folder the Library will never scan is never offered as a place to put a movie. */
static int scan_skip_dir(const char *n) {
    return is_hidden_dir(n);
}

/* "Does this CIA hold a movie?" answers, kept across launches (sdmc:/moflex_player/cia_movies.cache).
 * Finding out means opening the CIA and reading into it; a folder of games paid that for every file
 * on every visit. Keyed by path + size, so a replaced file is looked at again. */
#define CIAC_MAX  256
#define CIAC_PLEN 240
#define CIAC_FILE "sdmc:/moflex_player/cia_movies.cache"
typedef struct { char path[CIAC_PLEN]; long long size; int has; } CiaCacheEnt;
static CiaCacheEnt *g_ciac = NULL;
static int g_ciac_n = -1, g_ciac_next = 0, g_ciac_dirty = 0;
static void ciac_load(void) {
    g_ciac_n = 0;
    if (!g_ciac) g_ciac = (CiaCacheEnt *)calloc(CIAC_MAX, sizeof *g_ciac);
    if (!g_ciac) return;
    FILE *f = fopen(CIAC_FILE, "r");
    if (!f) return;
    char line[CIAC_PLEN + 48];
    while (g_ciac_n < CIAC_MAX && fgets(line, sizeof line, f)) {
        long long sz; int has, pos = 0;
        if (sscanf(line, "%lld %d %n", &sz, &has, &pos) < 2 || !pos) continue;
        char *pth = line + pos; size_t L = strlen(pth);
        while (L && (pth[L - 1] == '\n' || pth[L - 1] == '\r')) pth[--L] = 0;
        if (!L || L >= CIAC_PLEN) continue;
        CiaCacheEnt *c = &g_ciac[g_ciac_n++];
        snprintf(c->path, sizeof c->path, "%s", pth); c->size = sz; c->has = !!has;
    }
    fclose(f);
    g_ciac_next = g_ciac_n % CIAC_MAX;
}
static void ciac_save(void) {
    if (!g_ciac_dirty || !g_ciac) return;
    g_ciac_dirty = 0;
    mkdir("sdmc:/moflex_player", 0777);
    FILE *f = fopen(CIAC_FILE, "w");
    if (!f) return;
    for (int i = 0; i < g_ciac_n; i++) fprintf(f, "%lld %d %s\n", g_ciac[i].size, g_ciac[i].has, g_ciac[i].path);
    fclose(f);
}
static int cia_movie_cached(const char *full) {
    struct stat st;
    if (stat(full, &st)) return 0;                                  /* one stat, for CIAs only */
    if (g_ciac_n < 0) ciac_load();
    if (!g_ciac || strlen(full) >= CIAC_PLEN) return cia_has_moflex(full);   /* no room to remember it */
    for (int i = 0; i < g_ciac_n; i++)
        if (g_ciac[i].size == (long long)st.st_size && !strcmp(g_ciac[i].path, full)) return g_ciac[i].has;
    int has = cia_has_moflex(full);
    int slot = g_ciac_n < CIAC_MAX ? g_ciac_n++ : g_ciac_next;      /* full: overwrite the oldest */
    g_ciac_next = (slot + 1) % CIAC_MAX;
    snprintf(g_ciac[slot].path, CIAC_PLEN, "%s", full); g_ciac[slot].size = st.st_size; g_ciac[slot].has = has;
    g_ciac_dirty = 1;
    return has;
}

static void scan(void) {
    nentries = 0;
    DIR *d = opendir(cwd);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && nentries < MAXE) {
            if (e->d_name[0] == '.' && !s_show_hidden) continue;   /* dotfiles hidden unless revealed */
            char full[PATHLEN + NAMELEN];
            snprintf(full, sizeof(full), "%s%s", cwd, e->d_name);
            /* The listing already says file or folder (d_type), as in the library scan. A stat() per
             * entry -- each one several SD requests -- was most of the time to open a big folder. */
            int isdir;
            if (e->d_type != DT_UNKNOWN) isdir = (e->d_type == DT_DIR);
            else { struct stat st; isdir = (stat(full, &st) == 0) && S_ISDIR(st.st_mode); }
            if (isdir && !s_show_hidden && is_hidden_dir(e->d_name)) continue;   /* system folders */
            if (!isdir && s_filter_movies) {                 /* movies-only view (play, or manage toggle) */
                if (!is_moflex(e->d_name)) continue;          /* only .moflex / .cia */
                if (cia_is_cia(e->d_name) && !cia_movie_cached(full)) continue;   /* only movie CIAs (remembered) */
            }
            /* else (manage + show-all): list every file so it works as a general download/file tool */
            snprintf(entries[nentries].name, NAMELEN, "%s", e->d_name);
            entries[nentries].is_dir = isdir;
            nentries++;
        }
        closedir(d);
    }
    ciac_save();                                              /* new CIA answers: one small write */
    qsort(entries, nentries, sizeof(Entry), cmp_entry);
    if (sel >= nentries) sel = nentries ? nentries - 1 : 0;
    scroll = 0;
}
static int at_root(void) { return strcmp(cwd, "sdmc:/") == 0; }
static void go_up(void) {
    if (at_root()) return;
    size_t L = strlen(cwd);
    if (L && cwd[L-1] == '/') cwd[--L] = 0;
    char leaving[NAMELEN];   /* remember the folder we're exiting so B lands back ON it */
    { char *b = strrchr(cwd, '/'); snprintf(leaving, sizeof leaving, "%s", b ? b + 1 : cwd); }
    char *s = strrchr(cwd, '/');
    if (s) s[1] = 0;
    scan();
    for (int i = 0; i < nentries; i++)
        if (entries[i].is_dir && !strcmp(entries[i].name, leaving)) { sel = i; break; }
    if (sel < scroll) scroll = sel;
    else if (sel >= scroll + 6) scroll = sel - 6 + 1;   /* 6 = BR_ROWS (defined below) */
}
static void enter_dir(const char *name) {
    size_t L = strlen(cwd);
    snprintf(cwd + L, PATHLEN - L, "%s/", name);
    sel = 0;   /* a fresh folder starts at its top (scan only clamps) */
    scan();
}

enum { MODE_PLAY = 0, MODE_MANAGE = 1 };

/* graphical-list layout + shared row helpers (defined further down with the browser) */
#define BR_ROWS   6
#define BR_ROWH   27
#define BR_LIST_Y 46
/* one-shot marquee: pause at the start, scroll to reveal the end, pause, snap back, repeat --
 * far easier to read than an endless crawl. `key` = unique id of the selected row (per list). */
static int g_mq_key = -1, g_mq_off = 0, g_mq_hold = 0, g_mq_tick = 0;
static int marquee_off(int key, int textw, int avail, int *nr) {
    if (key != g_mq_key) { g_mq_key = key; g_mq_off = 0; g_mq_hold = 110; g_mq_tick = 0; *nr = 1; }
    int maxoff = textw - avail;
    if (maxoff <= 0) { if (g_mq_off) { g_mq_off = 0; *nr = 1; } return 0; }
    int before = g_mq_off;
    if (g_mq_hold > 0) g_mq_hold--;                                  /* holding (at the start, or the end) */
    else if (g_mq_off < maxoff) { if (++g_mq_tick >= 2) { g_mq_tick = 0; if (++g_mq_off >= maxoff) g_mq_hold = 70; } }
    else { g_mq_off = 0; g_mq_hold = 110; }                          /* end revealed -> snap back + pause */
    if (g_mq_off != before) *nr = 1;
    return g_mq_off;
}
static void icon_folder(int x, int y, u16 c);
static void icon_movie(int x, int y, u16 c);
static void icon_file(int x, int y, u16 c);
static void strip_ext(char *d);
static int  ui_menu(const char *title, const char *subtitle, const char *const *items, int n);
/* START in a list or menu goes straight to the home screen: it sets g_go_home, and every list and
 * menu (catalog_pick, ui_menu, the library and catalog lists, OPEN VIDEO, DOWNLOAD) then backs out
 * at once, as if B were pressed, until the home screen clears it. (Not in the single-film app.) */
static int g_go_home;
static int go_home(u32 kdown) {
#ifndef SOLO_PLAYER
    if (kdown & KEY_START) g_go_home = 1;
#else
    (void)kdown;
#endif
    return g_go_home;
}
static int  scrape_one(const char *moviepath);           /* Get Info for one movie (defined later) */
static int  lib_add_local(const char *path);             /* a file that just appeared on the card */
static void lib_getinfo_menu(int *idx, int ni, int csel); /* library Get Info: this / all-missing (defined later) */


/* ---------- small modal helpers ---------- */

/* center a string, truncating with ".." if it would exceed maxw pixels (never overflows) */
static void ui_text_fit(int cx, int y, int scale, u16 c, const char *s, int maxw) {
    if (ui_text_w(scale, s) <= maxw) { ui_text_center(cx, y, scale, c, s); return; }
    int maxch = maxw / (8 * scale) - 2; if (maxch < 1) maxch = 1;
    char buf[160]; snprintf(buf, sizeof buf, "%.*s..", ui_u8_bytes(s, maxch), s);   /* cut on a codepoint */
    ui_text_center(cx, y, scale, c, buf);
}
/* left-aligned truncate-to-fit (x is the LEFT edge, unlike ui_text_fit which centers on cx) */
static void ui_text_left_fit(int x, int y, int scale, u16 c, const char *s, int maxw) {
    if (ui_text_w(scale, s) <= maxw) { ui_text(x, y, scale, c, s); return; }
    int maxch = maxw / (8 * scale) - 2; if (maxch < 1) maxch = 1;
    char buf[160]; snprintf(buf, sizeof buf, "%.*s..", ui_u8_bytes(s, maxch), s);   /* cut on a codepoint */
    ui_text(x, y, scale, c, buf);
}
/* center a string, shrinking the scale (maxscale..1) until it fits -- keeps the whole thing readable */
static void ui_text_center_fit(int cx, int y, int maxscale, u16 c, const char *s, int maxw) {
    int sc = maxscale;
    while (sc > 1 && ui_text_w(sc, s) > maxw) sc--;
    y += (maxscale - sc) * 4;                 /* a smaller line stays centred on the same row */
    if (sc == 1 && ui_text_w(1, s) > maxw) { ui_text_fit(cx, y, 1, c, s, maxw); return; }   /* still too long: ".." */
    ui_text_center(cx, y, sc, c, s);
}
/* neon message popup with a Back button (replaces the old console result screens) */
static void msg_screen_btn(const char *title, const char *body, const char *btn) {
    int redraw = 1, tdown = 0, tx0 = 0, ty0 = 0;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), ku = hidKeysUp();
        if (k & (KEY_B | KEY_A)) break;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { tdown = 1; tx0 = tp.px; ty0 = tp.py; }
        else if ((ku & KEY_TOUCH) && tdown) { tdown = 0; if (ty0 >= 206 && ty0 < 234 && tx0 >= 110 && tx0 < 210) break; }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_center_fit(UI_W / 2, 14, 2, UI_NEON, title, UI_W - 16);   /* long names (Plex libraries) shrink to fit */
            ui_glow_round(28, 42, UI_W - 56, 2, 1, UI_NEON, 3, 30);
            ui_fill_round(28, 42, UI_W - 56, 2, 1, UI_NEON);
            int ly = 74; const char *p = body; char line[80];
            while (*p) { int j = 0; while (*p && *p != '\n' && j < 79) line[j++] = *p++;
                line[j] = 0; if (*p == '\n') p++;
                ui_text_fit(UI_W / 2, ly, 1, UI_INK, line, UI_W - 16); ly += 16; }
            ui_button(110, 206, 100, 28, btn, 0, UI_NEONP);
            ui_present(); redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
}
static void msg_screen(const char *title, const char *body) { msg_screen_btn(title, body, "Back"); }
/* the same screen with no button and no wait: "working on it" while a request runs */
static void msg_screen_nowait(const char *title, const char *body) {
    ui_begin(GFX_BOTTOM);
    ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
    ui_text_center_fit(UI_W / 2, 14, 2, UI_NEON, title, UI_W - 16);   /* long names (Plex libraries) shrink to fit */
    ui_fill_round(28, 42, UI_W - 56, 2, 1, UI_NEON);
    /* one line per '\n' (a blank line is a half-height gap), the block centred on the screen */
    char ln[12][96]; int n = 0;
    for (const char *p = body; n < 12; n++) {
        const char *e = strchr(p, '\n'); size_t L = e ? (size_t)(e - p) : strlen(p);
        if (L >= sizeof ln[0]) L = sizeof ln[0] - 1;
        memcpy(ln[n], p, L); ln[n][L] = 0;
        if (!e) { n++; break; }
        p = e + 1;
    }
    int h = 0;
    for (int i = 0; i < n; i++) h += ln[i][0] ? 14 : 7;
    int y = 118 - h / 2;
    for (int i = 0; i < n; i++) {
        if (ln[i][0]) { ui_text_fit(UI_W / 2, y, 1, UI_INK, ln[i], UI_W - 16); y += 14; }
        else y += 7;
    }
    ui_present();
    gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
}

static int confirm(const char *prompt) {
    int redraw = 1, tdown = 0, tx0 = 0, ty0 = 0;
    int bw = 116, bh = 36, by = 158, yesx = 30, nox = UI_W - 30 - bw;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), ku = hidKeysUp();
        if (k & KEY_A) return 1;
        if (k & KEY_B) return 0;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { tdown = 1; tx0 = tp.px; ty0 = tp.py; }
        else if ((ku & KEY_TOUCH) && tdown) { tdown = 0;
            if (ty0 >= by && ty0 < by + bh) {
                if (tx0 >= yesx && tx0 < yesx + bw) return 1;
                if (tx0 >= nox  && tx0 < nox + bw)  return 0;
            }
        }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            int ly = 66; const char *p = prompt; char line[64];   /* draw prompt lines (split on '\n') */
            while (*p) {
                int j = 0; while (*p && *p != '\n' && j < 63) line[j++] = *p++;
                line[j] = 0; if (*p == '\n') p++;
                ui_text_fit(UI_W / 2, ly, 1, UI_INK, line, UI_W - 16); ly += 16;
            }
            ui_button(yesx, by, bw, bh, "YES", 1, UI_NEON);
            ui_button(nox,  by, bw, bh, "NO",  0, UI_RED);
            ui_present(); redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    return 0;
}

/* Generic two-button modal: d-pad moves the highlight, A activates it, B backs out.
 * body may contain '\n' line breaks. Returns 0 (left button), 1 (right), or -1 on B. */
/* prompt2d: prompt2 with button def (0 / 1) highlighted to start */
static int prompt2d(const char *title, const char *body, const char *lbl0, const char *lbl1, int def) {
    int redraw = 1, tdown = 0, tx0 = 0, ty0 = 0, psel = def ? 1 : 0;
    int bw = 116, bh = 36, by = 158, x0 = 30, x1 = UI_W - 30 - bw;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), ku = hidKeysUp();
        if (k & (KEY_LEFT | KEY_RIGHT)) { psel = !psel; redraw = 1; }
        if (k & KEY_A) return psel;
        if (k & KEY_B) return -1;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { tdown = 1; tx0 = tp.px; ty0 = tp.py; }
        else if ((ku & KEY_TOUCH) && tdown) { tdown = 0;
            if (ty0 >= by && ty0 < by + bh) {
                if (tx0 >= x0 && tx0 < x0 + bw) return 0;
                if (tx0 >= x1 && tx0 < x1 + bw) return 1;
            }
        }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_center_fit(UI_W / 2, 48, 2, UI_NEON, title, UI_W - 16);   /* long names (Plex libraries) shrink to fit */
            int ly = 88; const char *p = body; char line[64];
            while (*p) {
                int j = 0; while (*p && *p != '\n' && j < 63) line[j++] = *p++;
                line[j] = 0; if (*p == '\n') p++;
                ui_text_fit(UI_W / 2, ly, 1, UI_INK, line, UI_W - 16); ly += 16;
            }
            ui_button(x0, by, bw, bh, lbl0, psel == 0, UI_NEON);
            ui_button(x1, by, bw, bh, lbl1, psel == 1, UI_NEONP);
            ui_present(); redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    return -1;
}
static int prompt2(const char *title, const char *body, const char *lbl0, const char *lbl1) {
    return prompt2d(title, body, lbl0, lbl1, 0);
}

/* Pre-played movie: ask whether to resume at the saved time or start fresh.
 * D-pad moves between the buttons, A activates the highlighted one, B backs out.
 * Returns 1 = resume, 0 = start over, -1 = back to the previous screen. */
static int resume_prompt(const char *name, long long rp_us) {
    int redraw = 1, tdown = 0, tx0 = 0, ty0 = 0, sel = 0;   /* 0 = RESUME, 1 = START OVER */
    branding_show();   /* the browser's top info panel is 2D: put the 3D logo up, the name is on this screen */
    int bw = 116, bh = 36, by = 158, resx = 30, begx = UI_W - 30 - bw;
    int s = (int)(rp_us / 1000000);
    char tbuf[16];
    if (s >= 3600) snprintf(tbuf, sizeof tbuf, "%d:%02d:%02d", s / 3600, (s / 60) % 60, s % 60);
    else           snprintf(tbuf, sizeof tbuf, "%d:%02d", s / 60, s % 60);
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), ku = hidKeysUp();
        if (k & (KEY_LEFT | KEY_RIGHT)) { sel = !sel; redraw = 1; }   /* two buttons: either key flips */
        if (k & KEY_A) return sel == 0 ? 1 : 0;
        if (k & KEY_B) return -1;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { tdown = 1; tx0 = tp.px; ty0 = tp.py; }
        else if ((ku & KEY_TOUCH) && tdown) { tdown = 0;
            if (ty0 >= by && ty0 < by + bh) {
                if (tx0 >= resx && tx0 < resx + bw) return 1;
                if (tx0 >= begx && tx0 < begx + bw) return 0;
            }
        }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_fit(UI_W / 2, 52, 1, UI_DIM, name, UI_W - 16);
            char q[48]; snprintf(q, sizeof q, "Resume at %s?", tbuf);
            ui_text_center(UI_W / 2, 84, 2, UI_NEON, q);
            ui_button(resx, by, bw, bh, "RESUME",     sel == 0, UI_NEON);
            ui_button(begx, by, bw, bh, "RESTART", sel == 1, UI_NEONP);
            ui_present(); redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    return -1;
}

/* ---------- UPLOAD (web server, on-demand only) ---------- */

static void upload_screen(void) {
    int ok = httpd_start();
    int redraw = 1, tdown = 0, tx0 = 0, ty0 = 0, wasactive = 0;
    long lastdone = -1;
    u64 up_t = 0; long up_b = 0; int up_x100 = 0;   /* live receive speed (EMA), like the queue view */
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), ku = hidKeysUp();
        if (k & KEY_B) break;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { tdown = 1; tx0 = tp.px; ty0 = tp.py; }
        else if ((ku & KEY_TOUCH) && tdown) tdown = 0;
        /* poll the server thread for live upload progress */
        long done = 0, total = 0; char nm[128] = "";
        int active = ok ? httpd_upload_progress(&done, &total, nm, sizeof nm) : 0;
        if (active) { if (done != lastdone) { lastdone = done; redraw = 1; } wasactive = 1; }
        else if (wasactive) { wasactive = 0; lastdone = -1; redraw = 1; up_t = 0; up_x100 = 0; }   /* just finished */
        /* A file that arrived over Wi-Fi is on the card but not in the library, and nothing told
         * the library about it. Add it and fetch its info here -- for a SUPER MOFLEX that is a
         * local trailer read, otherwise a catalog lookup -- so an upload behaves like a file that
         * was present at the last scan instead of waiting to be noticed. */
        {
            char up[PATHLEN + NAMELEN];
            while (ok && httpd_take_upload(up, sizeof up)) {
                if (!is_moflex(up)) continue;              /* companions ride along, silently */
                lib_add_local(up);
                redraw = 1;
            }
        }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_center(UI_W / 2, 12, 2, UI_NEON, "UPLOAD");
            ui_glow_round(28, 40, UI_W - 56, 2, 1, UI_NEON, 3, 30);
            ui_fill_round(28, 40, UI_W - 56, 2, 1, UI_NEON);
            if (!ok) {
                ui_text_center(UI_W / 2, 92, 1, UI_RED, "Could not start server.");
                ui_text_center(UI_W / 2, 110, 1, UI_DIM, "Is Wi-Fi connected?");
            } else if (active) {
                char sub[160]; snprintf(sub, sizeof sub, "Receiving: %s", nm);
                ui_text_fit(UI_W / 2, 74, 1, UI_NEONC, sub, UI_W - 16);
                int bx = 20, bw = UI_W - 40, by = 104, bh = 16;
                ui_fill_round(bx, by, bw, bh, bh / 2, TH_TRACK);
                int fw = total > 0 ? (int)((long long)bw * done / total) : 0;
                if (fw > 0) ui_fill_round(bx, by, fw, bh, bh / 2, UI_NEON);
                int pct = total > 0 ? (int)((long long)done * 100 / total) : 0;
                char pl[48];
                if (total >= 1048576) snprintf(pl, sizeof pl, "%ld / %ld MB   %d%%", done / 1048576, total / 1048576, pct);
                else                  snprintf(pl, sizeof pl, "%ld / %ld KB   %d%%", done / 1024, total / 1024, pct);
                ui_text_center(UI_W / 2, by + bh + 8, 1, UI_INK, pl);
                u64 now2 = osGetTime();
                if (up_t == 0) { up_t = now2; up_b = done; }
                else if (now2 - up_t >= 250) {   /* smoothed live speed, same style as downloads */
                    double inst = (double)(done - up_b) * 8.0 / 1000.0 / (double)(now2 - up_t);
                    up_x100 = up_x100 ? (int)(up_x100 * 0.5 + inst * 100.0 * 0.5) : (int)(inst * 100.0);
                    up_t = now2; up_b = done;
                }
                if (up_x100 > 0) {
                    char spd[48]; snprintf(spd, sizeof spd, "%d.%02d Mbps  (%d KB/s)", up_x100 / 100, up_x100 % 100, up_x100 * 10 / 8);
                    ui_text_center(UI_W / 2, by + bh + 28, 1, UI_NEON, spd);
                    if (total > done) {
                        u32 bps = (u32)up_x100 * 1250u;
                        u32 es = (u32)((u64)(total - done) / (bps ? bps : 1));
                        char eta[32];
                        if (es >= 3600) snprintf(eta, sizeof eta, "ETA %luh %02lum", (unsigned long)(es / 3600), (unsigned long)(es % 3600 / 60));
                        else            snprintf(eta, sizeof eta, "ETA %lu:%02lu", (unsigned long)(es / 60), (unsigned long)(es % 60));
                        ui_text_center(UI_W / 2, by + bh + 46, 1, UI_NEONC, eta);
                    }
                }
            } else {
                ui_text_center(UI_W / 2, 62, 1, UI_INK, "Server ON. On the same Wi-Fi, open:");
                if (httpd_url_name()[0]) {   /* the short name, with the address as a fallback */
                    ui_text_center_fit(UI_W / 2, 80, 2, UI_NEONC, httpd_url_name(), UI_W - 16);
                    ui_text_center(UI_W / 2, 100, 1, UI_DIM, "or");
                    ui_text_center_fit(UI_W / 2, 112, 1, UI_NEONC, httpd_url(), UI_W - 16);
                    ui_text_center(UI_W / 2, 136, 1, UI_DIM, "Upload any files from the page.");
                    ui_text_center(UI_W / 2, 152, 1, UI_DIM, "Browse folders + delete there too.");
                } else {
                    ui_text_center_fit(UI_W / 2, 84, 2, UI_NEONC, httpd_url(), UI_W - 16);
                    ui_text_center(UI_W / 2, 118, 1, UI_DIM, "Upload any files from the page.");
                    ui_text_center(UI_W / 2, 134, 1, UI_DIM, "Browse folders + delete there too.");
                }
            }
            ui_present();
            redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    if (ok) httpd_stop();
}

/* ---------- DOWNLOAD (unistore catalog) ---------- */

static char g_dl_name[NAMELEN];
static u64  g_last_prog;
/* why dl_progress stopped a transfer: the user (B / CANCEL), or -- when s_dl_slow_kbs is set --
 * because it ran slower than that for 20 s (the updater then tries its other source) */
static int s_dl_cancelled, s_dl_too_slow, s_dl_slow_kbs;
static u64 s_dl_win_t; static u32 s_dl_win_d;

static bool dl_progress(void *u, u32 d, u32 t) {
    (void)u;
    /* main thread only (the background downloader has dlw_progress): keep HOME / sleep / power
     * working while a download runs or waits -- the downloader now calls back during stalls too */
    if (!aptMainLoop()) { s_dl_cancelled = 1; return false; }
    hidScanInput();
    if (hidKeysDown() & KEY_B) { s_dl_cancelled = 1; return false; }   /* cancel */
    if (hidKeysHeld() & KEY_TOUCH) { touchPosition tp; hidTouchRead(&tp);   /* tap CANCEL */
        if (tp.py >= 206 && tp.py < 234 && tp.px >= 110 && tp.px < 210) { s_dl_cancelled = 1; return false; } }
    u64 now = osGetTime();
    if (s_dl_slow_kbs) {                                 /* too slow to be worth waiting on? */
        if (!s_dl_win_t || d < s_dl_win_d) { s_dl_win_t = now; s_dl_win_d = d; }
        else if (now - s_dl_win_t >= 20000) {
            if ((d - s_dl_win_d) / 20 < (u32)s_dl_slow_kbs * 1024) { s_dl_too_slow = 1; return false; }
            s_dl_win_t = now; s_dl_win_d = d;
        }
    }
    /* live speed: bytes since the last redraw over the elapsed ms (smoothed a little) */
    static u64 sp_t = 0; static u32 sp_b = 0; static double sp_mbps = 0;
    if (sp_t == 0) { sp_t = now; sp_b = d; }
    else if (now - sp_t >= 250) {
        double inst = (double)(d - sp_b) * 8.0 / 1000.0 / (double)(now - sp_t);   /* bits/ms = Mbps */
        sp_mbps = sp_mbps > 0 ? sp_mbps * 0.5 + inst * 0.5 : inst;                /* EMA smoothing */
        sp_t = now; sp_b = d;
    }
    if (now - g_last_prog >= 100) {
        g_last_prog = now;
        ui_begin(GFX_BOTTOM);
        ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
        ui_text_center(UI_W / 2, 12, 2, UI_NEON, "DOWNLOADING");
        ui_glow_round(28, 40, UI_W - 56, 2, 1, UI_NEON, 3, 30);
        ui_fill_round(28, 40, UI_W - 56, 2, 1, UI_NEON);
        { int tw = ui_text_w(1, g_dl_name), avail = UI_W - 16, nr = 0;
          if (tw <= avail) ui_text_center(UI_W / 2, 68, 1, UI_NEONC, g_dl_name);
          else { int mq = marquee_off(4300000, tw, avail, &nr);
                 ui_text_clipped(8 - mq, 68, 1, UI_NEONC, g_dl_name, 8, UI_W - 8); } }
        int bx = 20, bw = UI_W - 40, by = 104, bh = 16;
        ui_fill_round(bx, by, bw, bh, bh / 2, TH_TRACK);
        char pl[48];
        if (t) {
            int fw = (int)((long long)bw * d / t); if (fw > 0) ui_fill_round(bx, by, fw, bh, bh / 2, UI_NEON);
            int pct = (int)((u64)d * 100 / t);
            if (t >= 1048576) snprintf(pl, sizeof pl, "%lu / %lu MB   %d%%", (unsigned long)(d / 1048576), (unsigned long)(t / 1048576), pct);
            else              snprintf(pl, sizeof pl, "%lu / %lu KB   %d%%", (unsigned long)(d / 1024), (unsigned long)(t / 1024), pct);
        } else snprintf(pl, sizeof pl, "%lu KB", (unsigned long)(d / 1024));
        ui_text_center(UI_W / 2, by + bh + 8, 1, UI_INK, pl);
        char sp[40];
        snprintf(sp, sizeof sp, "%.2f Mbps   (%.0f KB/s)", sp_mbps, sp_mbps * 1000.0 / 8.0);
        ui_text_center(UI_W / 2, by + bh + 26, 1, UI_NEON, sp);
        ui_button(110, 206, 100, 28, "CANCEL", 0, UI_RED);
        ui_present();
        gfxFlushBuffers(); gfxSwapBuffers();
    }
    return true;
}

/* ---- unistore sources: 2 preloaded + user-added (sdmc:/moflex_player/sources.txt) ---- */
#define SRC_MAX 64
#define SOURCES_FILE "sdmc:/moflex_player/sources.txt"
typedef struct {
    char name[64];
    char url[CAT_URLLEN];      /* catalog.json URL */
    char dl_base[128];         /* download base ("" => entry carries its own URL) */
    char art_base[128];        /* artwork base */
    int  kind;                 /* 0 = clownsec shape, 1 = zackk shape */
} Source;
static Source sources[SRC_MAX];
static int    nsources;

static void ensure_cfg_dir(void) { mkdir("sdmc:/moflex_player", 0777); }

static void load_sources(void) {
    memset(sources, 0, sizeof(sources));
    nsources = 0;
    snprintf(sources[0].name, 64, "Clownsec 3D Archive");
    snprintf(sources[0].url, CAT_URLLEN, "https://clownsec.com/3ds/data/catalog.json");
    snprintf(sources[0].dl_base, 128, "https://www.clownsec.com/3ds/");
    snprintf(sources[0].art_base, 128, "https://clownsec.com/3ds/");
    sources[0].kind = 0;
    snprintf(sources[1].name, 64, "Zackks 3DS Archive");
    snprintf(sources[1].url, CAT_URLLEN, "https://www.clownsec.com/3ds/zackks/data/catalog.json");
    sources[1].dl_base[0] = 0;   /* zackk entries carry their own archiveUrl */
    snprintf(sources[1].art_base, 128, "https://clownsec.com/3ds/zackks/artwork/");
    sources[1].kind = 1;
    snprintf(sources[2].name, 64, "3DSmovies Archive");
    snprintf(sources[2].url, CAT_URLLEN,
             "https://drive.google.com/uc?export=download&id=1I0OO_f_7pZxBbG249ivEufUV6vJ2oXC-");
    sources[2].dl_base[0] = 0;   /* items carry their own (archive.org / Drive) URL */
    sources[2].art_base[0] = 0;  /* items carry full artwork URLs */
    sources[2].kind = 1;         /* items[] shape (auto-detected anyway) */
    nsources = 3;
    FILE *f = fopen(SOURCES_FILE, "rb");
    if (f) {
        char line[CAT_URLLEN + 80];
        while (fgets(line, sizeof(line), f) && nsources < SRC_MAX) {
            line[strcspn(line, "\r\n")] = 0;
            if (!line[0]) continue;
            Source *s = &sources[nsources];
            /* user format: name|catalog_url[|dl_base[|art_base[|kind]]] */
            char *cur = line, *p = strchr(cur, '|');
            if (p) { *p = 0; snprintf(s->name, 64, "%s", cur); cur = p + 1;
                     char *p2 = strchr(cur, '|'); if (p2) *p2 = 0;
                     snprintf(s->url, CAT_URLLEN, "%s", cur);
                     if (p2) { cur = p2 + 1; char *p3 = strchr(cur, '|'); if (p3) *p3 = 0;
                               snprintf(s->dl_base, 128, "%s", cur);
                               if (p3) { cur = p3 + 1; char *p4 = strchr(cur, '|'); if (p4) *p4 = 0;
                                         snprintf(s->art_base, 128, "%s", cur);
                                         if (p4) s->kind = atoi(p4 + 1); } } }
            else   { snprintf(s->name, 64, "%.60s", cur);
                     snprintf(s->url, CAT_URLLEN, "%s", cur); }
            nsources++;
        }
        fclose(f);
    }
}

static void add_source_swkbd(void) {
    char name[64] = "", url[CAT_URLLEN] = "";
    SwkbdState s;
    swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, -1);
    swkbdSetHintText(&s, "Source name");
    if (swkbdInputText(&s, name, sizeof(name)) != SWKBD_BUTTON_RIGHT || !name[0]) return;
    swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, -1);
    swkbdSetHintText(&s, "catalog.json URL (https://...)");
    if (swkbdInputText(&s, url, sizeof(url)) != SWKBD_BUTTON_RIGHT || !url[0]) return;
    ensure_cfg_dir();
    FILE *f = fopen(SOURCES_FILE, "ab");
    if (f) { fprintf(f, "%s|%s\n", name, url); fclose(f); }
    load_sources();
}

/* System keyboard: 1 on OK with non-empty text, 0 on cancel/empty. */
static int kbd_text(const char *hint, char *out, size_t cap) {
    SwkbdState s;
    swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, -1);
    swkbdSetHintText(&s, hint);
    out[0] = 0;
    if (swkbdInputText(&s, out, cap) != SWKBD_BUTTON_RIGHT) return 0;
    return out[0] != 0;
}

/* case-insensitive substring (for search) */
static int ci_contains(const char *hay, const char *needle) {
    if (!needle[0]) return 1;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nl) return 1;
    }
    return 0;
}

/* Remove a user-added source (index >= 3; the built-in Clownsec/Zackk/3DSmovies stay). */
#define BUILTIN_SOURCES 3
static void remove_source(int idx) {
    if (idx < BUILTIN_SOURCES || idx >= nsources) return;
    FILE *f = fopen(SOURCES_FILE, "wb");
    if (f) {
        for (int i = BUILTIN_SOURCES; i < nsources; i++) {
            if (i == idx) continue;
            Source *s = &sources[i];
            fprintf(f, "%s|%s|%s|%s|%d\n", s->name, s->url, s->dl_base, s->art_base, s->kind);
        }
        fclose(f);
    }
    load_sources();
}

static void wait_back(void) {
    while (aptMainLoop()) { hidScanInput(); if (hidKeysDown() & KEY_B) break;
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank(); }
}

/* fetch a source's unistore, list its moflex/zip, download (+extract zips) to cwd */
static int cat_cmp(const void *a, const void *b) {
    return strcasecmp(((const CatEntry *)a)->name, ((const CatEntry *)b)->name);
}
static char firstc(const char *s) { return (char)toupper((unsigned char)s[0]); }

/* a real zip starts with "PK\x03\x04" (or \x05\x06 empty / \x07\x08 spanned).
   Guards against a 404/HTML page being mistaken for a zip. */
static bool file_is_zip(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    unsigned char h[4] = {0};
    size_t n = fread(h, 1, 4, f);
    fclose(f);
    return n == 4 && h[0] == 'P' && h[1] == 'K' && (h[2] == 3 || h[2] == 5 || h[2] == 7);
}

/* Would Filesystem hide this folder (or anything inside it) until Y is pressed? Any part of the
 * path being a system folder or a dot-folder hides it. SAVE TO marks these, so a download isn't
 * put somewhere it then seems to have vanished from. */
static int path_hidden(const char *dir) {
    const char *p = strncmp(dir, "sdmc:/", 6) ? dir : dir + 6;
    while (*p) {
        const char *e = strchr(p, '/'); size_t n = e ? (size_t)(e - p) : strlen(p);
        char part[NAMELEN]; snprintf(part, sizeof part, "%.*s", (int)(n < NAMELEN ? n : NAMELEN - 1), p);
        if (part[0] == '.' || (n && is_hidden_dir(part))) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

/* Pick (and optionally create) a destination folder under sdmc:/, starting at cwd.
 * Returns 1 with `out` = chosen dir (trailing '/'), or 0 if cancelled. */
static int pick_folder(char *out, size_t cap) {
    static char dir[PATHLEN];
    static char list[256][NAMELEN];
    snprintf(dir, sizeof(dir), "%s", cwd);
    if (path_hidden(dir)) s_show_hidden = 1;   /* starting inside one: don't hide where we are */
    int nd = 0, psel = 0, pscroll = 0, redraw = 1, rescan = 1, hu = 0, hd = 0;
    char backto[NAMELEN] = "";   /* after [..], land on the folder we just left */
    while (aptMainLoop()) {
        if (rescan) {
            nd = 0;
            DIR *d = opendir(dir);
            if (d) {
                struct dirent *de;
                while ((de = readdir(d)) && nd < 256)
                    if (de->d_type == DT_DIR && strcmp(de->d_name, ".") && strcmp(de->d_name, "..")
                        && (s_show_hidden || (de->d_name[0] != '.' && !is_hidden_dir(de->d_name))))
                        snprintf(list[nd++], NAMELEN, "%s", de->d_name);   /* same Y toggle as Filesystem */
                closedir(d);
            }
            if (backto[0]) {   /* just went up: highlight the folder we exited */
                int b2 = 1 + (strcmp(dir, "sdmc:/") == 0 ? 0 : 1);
                for (int i = 0; i < nd; i++)
                    if (!strcmp(list[i], backto)) { psel = b2 + i; break; }
                backto[0] = 0;
            }
            rescan = 0; redraw = 1;
        }
        int is_root = (strcmp(dir, "sdmc:/") == 0);
        int base = 1 + (is_root ? 0 : 1);        /* [save here] (+ [..]) before folders */
        int total = base + nd;
        if (psel >= total) psel = total - 1;
        if (psel < 0) psel = 0;

        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld(), ku = hidKeysUp();
        static int td = 0, tx0 = 0, ty0 = 0, tsc0 = 0, tmv = 0;
        static Fling fl;
        const int VIS = 5, ry0 = 54, rh = 28, gap = 4;
        if (nav_repeat(k, kh, NAV_DOWN, &hd)) { if (psel < total - 1) psel++; redraw = 1; }
        if (nav_repeat(k, kh, NAV_UP,   &hu)) { if (psel > 0) psel--;         redraw = 1; }
        if (k & KEY_B) return 0;
        if (k & KEY_Y) { s_show_hidden = !s_show_hidden; psel = 0; pscroll = 0; rescan = 1; continue; }
        int newf = (k & KEY_X) ? 1 : 0, act = (k & KEY_A) ? psel : -1;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { td = 1; tx0 = tp.px; ty0 = tp.py; tsc0 = pscroll; tmv = fling_down(&fl, tp.py); }
        else if ((kh & KEY_TOUCH) && td) { int dy = tp.py - ty0; if (dy > 6 || dy < -6) tmv = 1; fling_drag(&fl, tp.py);
            if (tmv && total > VIS) { int maxs = total - VIS, ns = tsc0 - dy / (rh + gap);
                if (ns < 0) ns = 0; if (ns > maxs) ns = maxs; if (ns != pscroll) { pscroll = ns; KEEP_IN_VIEW(psel, pscroll, VIS, total); redraw = 1; } } }
        else if ((ku & KEY_TOUCH) && td) { td = 0; fling_up(&fl, tmv);
            if (!tmv) {
                if (ty0 >= 210 && ty0 < 236) { if (tx0 < 100) act = 0; else if (tx0 < 206) newf = 1; else return 0; }
                else if (ty0 >= ry0) { int i = pscroll + (ty0 - ry0) / (rh + gap);
                    if (i >= 0 && i < total && i < pscroll + VIS) { psel = i; act = i; } }
            }
        }
        if (total > VIS && fling_step(&fl, k, kh, &pscroll, total - VIS, rh + gap)) { KEEP_IN_VIEW(psel, pscroll, VIS, total); redraw = 1; }
        if (newf) {                                /* create a new folder here */
            char nm[NAMELEN] = "";
            SwkbdState s; swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, -1);
            swkbdSetHintText(&s, "New folder name");
            if (swkbdInputText(&s, nm, sizeof(nm)) == SWKBD_BUTTON_RIGHT && nm[0]) {
                char np[PATHLEN]; snprintf(np, sizeof(np), "%s%s", dir, nm);
                mkdir(np, 0777); rescan = 1;
            }
        }
        if (act >= 0) {
            if (act == 0) { snprintf(out, cap, "%s", dir); return 1; }    /* save here */
            else if (!is_root && act == 1) {                             /* go up */
                size_t L = strlen(dir); if (L && dir[L - 1] == '/') dir[L - 1] = 0;
                { char *b = strrchr(dir, '/'); snprintf(backto, sizeof backto, "%s", b ? b + 1 : dir); }
                char *sl = strrchr(dir, '/'); if (sl) sl[1] = 0;
                psel = 0; rescan = 1;
            } else {                                                     /* enter folder */
                int fi = act - base;
                if (fi >= 0 && fi < nd) {
                    char nx[PATHLEN]; snprintf(nx, sizeof(nx), "%s%s/", dir, list[fi]);
                    snprintf(dir, sizeof(dir), "%s", nx); psel = 0; rescan = 1;
                }
            }
        }
        if (psel < pscroll) pscroll = psel; if (psel >= pscroll + VIS) pscroll = psel - VIS + 1;
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text(10, 8, 2, UI_NEON, "SAVE TO");
            char pth[64]; int mc = (UI_W - 20) / 8;
            if ((int)strlen(dir) > mc) snprintf(pth, sizeof pth, "...%s", dir + strlen(dir) - (mc - 3));
            else snprintf(pth, sizeof pth, "%s", dir);
            ui_text(10, 34, 1, UI_DIM, pth);
            ui_fill_round(8, 46, UI_W - 16, 1, 0, TH_LINE);
            ui_text(UI_W - 98, 9, 1, s_show_hidden ? UI_NEONP : UI_DIM, s_show_hidden ? "Y: hide sys" : "Y: show all");
            /* "hidden" = Filesystem only shows it after Y; the Library never scans it */
            int hid_here = path_hidden(dir);
            for (int r = 0; r < VIS; r++) { int i = pscroll + r; if (i >= total) break;
                int by = ry0 + r * (rh + gap), selrow = (i == psel), rw = UI_W - 16;
                if (selrow) { ui_glow_round(8, by, rw, rh, 7, UI_NEON, 3, 16);
                    ui_vgrad_round(8, by, rw, rh, 7, TH_SEL, TH_SELLO);
                    ui_frame_round(8, by, rw, rh, 7, UI_NEON, 1); }
                char lb[NAMELEN]; int textx = 18; u16 tc = selrow ? UI_WHITE : UI_INK;
                int hid = 0;
                if (i == 0) { hid = path_hidden(dir);
                              snprintf(lb, sizeof lb, "%s", hid ? "Save here (hidden)" : "Save in this folder"); tc = UI_NEON; }
                else if (!is_root && i == 1) snprintf(lb, sizeof lb, ".. (up a folder)");
                else { const char *fn = list[i - base];
                       hid = !hid_here && (fn[0] == '.' || is_hidden_dir(fn));
                       snprintf(lb, sizeof lb, "%.*s", hid ? 24 : NAMELEN - 1, fn);
                       icon_folder(18, by + (rh - 16) / 2, UI_RGB(240, 205, 110)); textx = 46;
                       if (hid && !selrow) tc = UI_DIM; }
                ui_text(textx, by + (rh - 8) / 2, 1, tc, lb);
                if (hid && i != 0) ui_text(UI_W - 16 - 8 - 48, by + (rh - 8) / 2, 1, UI_NEONP, "hidden");
            }
            if (total > VIS) { int th = VIS * (rh + gap) - gap, ty = ry0, maxs = total - VIS;
                int hh = th * VIS / total; if (hh < 12) hh = 12; int hy = ty + (th - hh) * pscroll / maxs;
                ui_fill_round(UI_W - 6, ty, 3, th, 1, TH_TRACK);
                ui_fill_round(UI_W - 6, hy, 3, hh, 1, UI_NEON); }
            ui_button(8, 210, 90, 26, "SAVE", 0, UI_NEON);
            ui_button(102, 210, 100, 26, "NEW +", 0, UI_NEONC);
            ui_button(206, 210, 106, 26, "Back", 0, UI_NEONP);
            ui_present();
            redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    return 0;
}

/* greedy word-wrap helper for the top-screen info panel */
/* Wrap `s`, draw at most `maxlines` lines starting from line `skip`, and return how many lines
 * the whole string wraps to. The return value is what tells a caller there is more text below
 * than it has room for -- without it, a long description was simply cut off at the twelfth
 * line with nothing on screen to say so. */
static int ui_text_wrap_from(int x, int *y, int scale, u16 col, const char *s,
                             int maxcw, int maxlines, int skip) {
    char buf[160];   /* holds up to maxcw codepoints (UTF-8: several bytes each) */
    int lines = 0, drawn = 0;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s) break;
        const char *p = s; int cp = 0, lastsp = -1;
        while (*p && cp < maxcw) {
            if (*p == ' ') lastsp = (int)(p - s);
            p += ui_u8_bytes(p, 1);
            cp++;
        }
        int cut = (*p && lastsp > 0) ? lastsp : (int)(p - s);
        if (lines >= skip && drawn < maxlines) {
            int n = cut < (int)sizeof(buf) - 1 ? cut : (int)sizeof(buf) - 1;
            memcpy(buf, s, n); buf[n] = 0;
            ui_text(x, *y, scale, col, buf);
            *y += 8 * scale + 2;
            drawn++;
        }
        s += cut;
        lines++;
    }
    return lines;
}
static void ui_text_wrap(int x, int *y, int scale, u16 col, const char *s, int maxcw, int maxlines) {
    char buf[160];   /* holds up to maxcw codepoints (UTF-8: several bytes each) */
    int lines = 0;
    while (*s && lines < maxlines) {
        while (*s == ' ') s++;
        if (!*s) break;
        const char *p = s; int cp = 0, lastsp = -1;      /* lastsp = byte offset of the last space */
        while (*p && cp < maxcw) {
            if (*p == ' ') lastsp = (int)(p - s);
            p += ui_u8_bytes(p, 1);                       /* advance one whole codepoint */
            cp++;
        }
        int cut = (*p && lastsp > 0) ? lastsp : (int)(p - s);   /* break at the last space if the line is full */
        int n = cut < (int)sizeof(buf) - 1 ? cut : (int)sizeof(buf) - 1;
        memcpy(buf, s, n); buf[n] = 0;
        ui_text(x, *y, scale, col, buf);
        *y += 8 * scale + 2;
        s += cut;
        lines++;
    }
}

/* human-readable byte size, e.g. "1.05 GB" / "980 MB" */
static void fmt_size(long long b, char *o, int cap) {
    if (b <= 0) { o[0] = 0; return; }
    double gb = b / 1073741824.0, mb = b / 1048576.0;
    if (gb >= 1.0)      snprintf(o, cap, "%.2f GB", gb);
    else if (mb >= 1.0) snprintf(o, cap, "%.0f MB", mb);
    else                snprintf(o, cap, "%lld KB", b / 1024);
}

/* FAT-illegal filename characters. The FS module's RENAME command writes them happily (so a
 * download can CREATE such a file) but its OPEN path parser rejects them -- the file lists in
 * the browser and can never be played ("Thunderbolts*" taught us this). Strip on download,
 * offer an in-place rename when an existing file has them. */
static int fat_has_illegal(const char *name) {
    for (const char *p = name; *p; p++)
        if (*p == '*' || *p == '?' || *p == '"' || *p == '<' || *p == '>' || *p == '|' || *p == ':') return 1;
    return 0;
}
static void fat_sanitize(char *name) {
    char *w = name;
    for (const char *p = name; *p; p++)
        if (!(*p == '*' || *p == '?' || *p == '"' || *p == '<' || *p == '>' || *p == '|' || *p == ':')) *w++ = *p;
    *w = 0;
}
/* Rename a file whose name contains FAT-illegal characters to its sanitized form.
 * Renames the matching .srt sidecar too. Returns 1 + writes the new path on success. */
static int fat_rescue(const char *path, char *out, size_t cap) {
    const char *sl = strrchr(path, '/');
    if (!sl) return 0;
    char base[NAMELEN]; snprintf(base, sizeof base, "%s", sl + 1);
    fat_sanitize(base);
    if (!base[0]) return 0;
    snprintf(out, cap, "%.*s%s", (int)(sl - path + 1), path, base);
    if (rename(path, out) != 0) return 0;   /* rename FROM the odd name (same lenient command) */
    char oldsub[PATHLEN + NAMELEN], newsub[PATHLEN + NAMELEN];
    snprintf(oldsub, sizeof oldsub, "%s", path);
    snprintf(newsub, sizeof newsub, "%s", out);
    char *d1 = strrchr(oldsub, '.'), *d2 = strrchr(newsub, '.');
    if (d1 && d2 && (size_t)(d1 - oldsub) + 5 < sizeof oldsub && (size_t)(d2 - newsub) + 5 < sizeof newsub) {
        memcpy(d1, ".srt", 5); memcpy(d2, ".srt", 5);
        rename(oldsub, newsub);   /* best-effort sidecar */
    }
    return 1;
}

static void lib_note_renamed(const char *oldpath, const char *newpath);   /* defined with the library */

/* If an earlier download of `url` was interrupted, a central partial remains (keyed by URL, so
 * it's found even if you now pick a different folder). Ask whether to resume it or start over.
 * Returns 1 to proceed (download_to_file resumes any kept partial). */
static int download_resume_check(const char *url) {
    long long have = download_partial_bytes(url);
    if (have <= 0) return 1;                       /* nothing partial -> fresh download */
    char sz[24]; fmt_size(have, sz, sizeof sz);
    char msg[96];
    snprintf(msg, sizeof msg, "Unfinished download found\n(%s already saved).", sz);
    int c = prompt2("DOWNLOAD", msg, "RESUME", "RESTART");   /* d-pad + A; B backs out */
    if (c < 0) return 0;                                     /* B -> don't download at all */
    if (c == 1) download_discard_partial(url);               /* RESTART: drop the partial */
    return 1;
}

/* download failed/cancelled: partial kept for resume; offer deleting it instead (B = keep + back) */
static void download_cancel_msg(const char *url) {
    if (prompt2("DOWNLOAD", "Cancelled -- progress saved.\nStart it again to resume.", "OK", "DELETE FILE") == 1)
        download_discard_partial(url);
}

#define POSTER_W 132
#define POSTER_H 188

/* rich movie info on the TOP screen (2D) while scrolling the catalog.
 * poster (row-major RGB565, POSTER_W x POSTER_H) may be NULL. */
/* 3D moflex are distributed with "3D" in the filename (e.g. "Title (2025) (3D).moflex");
 * 2D ones don't. Used to flag stereoscopic movies in the catalog info panel. */
static int cat_is_3d(const CatEntry *e) {
    const char *hay = e->fname[0] ? e->fname : e->name;
    for (const char *p = hay; p[0] && p[1]; p++)
        if (p[0] == '3' && (p[1] == 'D' || p[1] == 'd')) return 1;
    return 0;
}

/* first playable episode path of a show folder into out (defined with the show helpers). */
static int show_first_episode(const CatEntry *e, char *out, int cap);
/* Resolve a library entry to a file that may carry a SUPER MOFLEX trailer (a show folder ->
 * its first episode), then probe the trailer. Fills audio/subs display strings + a sub count.
 * Returns 1 if a trailer was found. */
static int entry_super(const CatEntry *e, char *audio, int acap, char *subs, int scap, int *nsub) {
    if (audio && acap) audio[0] = 0;
    if (subs && scap) subs[0] = 0;
    if (nsub) *nsub = 0;
    char probe[PATHLEN + NAMELEN];
    if (e->is_zip == 2) {                       /* show folder: use the first episode */
        if (!show_first_episode(e, probe, sizeof probe)) return 0;
    } else if (e->is_zip == 0) {
        snprintf(probe, sizeof probe, "%s", e->url);
    } else return 0;                            /* a .zip season: no trailer */
    int got = trailer_langs(probe, audio, acap, subs, scap);
    if (got && subs && nsub) {                  /* count space-separated language codes */
        int n = subs[0] ? 1 : 0;
        for (const char *q = subs; *q; q++) if (*q == ' ') n++;
        *nsub = n;
    }
    return got;
}

/* How far the highlighted entry's description is scrolled, and whether it overflows at all.
 * Reset whenever the highlight moves -- scrolling belongs to the thing you are looking at. */
static int g_desc_scroll = 0, g_desc_over = 0, g_desc_total = 0;
#define DESC_LINES 12
/* How many description lines the panel shows. It is NOT a constant: the description starts lower
 * when there are Audio/Subs/genre lines above it (a SUPER MOFLEX has all three), and a fixed 12
 * then ran over the "more..." hint and off the bottom of the screen. Set by draw_info_top() from
 * where the text actually starts; the scroll handlers use it for the last scroll position. */
static int g_desc_lines = DESC_LINES;
/* Library / catalog lists: scroll the top screen's description. The CIRCLE PAD does it (every 3DS
 * has one; an Old 3DS has no ZL/ZR), in whole-line steps, faster the further it's pushed: from
 * ~4 lines/s just past the dead zone to ~30 at the rim. ZL/ZR still page it (4 lines) where they
 * exist. The d-pad stays on the list, and L/R only jump letter groups -- L+up/down used to scroll
 * here, but pressing L to start that always jumped to another title first.
 * Returns 1 when the scroll moved (redraw). */
static int desc_scroll_input(u32 kdown) {
    static int acc = 0;                       /* 1/1000 lines, carried between frames */
    if (!g_desc_over) { acc = 0; return 0; }
    int before = g_desc_scroll;
    if (kdown & KEY_ZR) g_desc_scroll += 4;
    if (kdown & KEY_ZL) g_desc_scroll -= 4;
    circlePosition cp; hidCircleRead(&cp);
    int dy = -cp.dy, mag = dy < 0 ? -dy : dy;     /* (pad up = +dy; up scrolls back) */
    const int DEAD = 24, FULL = 150;
    if (mag <= DEAD) acc = 0;
    else {
        if (mag > FULL) mag = FULL;
        int t = (mag - DEAD) * 1000 / (FULL - DEAD);        /* 0..1000 */
        int rate = 70 + t * t / 2000;                       /* ~0.07..0.57 lines/frame at 60 fps */
        if ((dy > 0) != (acc > 0) && acc) acc = 0;           /* direction flipped */
        acc += dy > 0 ? rate : -rate;
        while (acc >= 1000)  { g_desc_scroll++; acc -= 1000; }
        while (acc <= -1000) { g_desc_scroll--; acc += 1000; }
    }
    int last = g_desc_total - g_desc_lines;          /* never past the final line */
    if (g_desc_scroll > last) g_desc_scroll = last;
    if (g_desc_scroll < 0)    g_desc_scroll = 0;
    if (g_desc_scroll == last || g_desc_scroll == 0) { if ((acc > 0 && g_desc_scroll == last) || (acc < 0 && g_desc_scroll == 0)) acc = 0; }
    return g_desc_scroll != before;
}
#define DESC_HINT_Y 228                 /* the "more... circle pad" hint row */
/* a highlighted line under the details for the NEXT draw_info_top (one-shot): Big Top's
 * "Y: watch together" on a film or episode */
static const char *g_info_tip = NULL;
static void draw_info_top(const CatEntry *e, const u16 *poster) {
    ui_begin(GFX_TOP);
    ui_clear(UI_BG);
    int y = 8;
    ui_text_wrap(10, &y, 2, UI_WHITE, e->name, 24, 2);       /* title (16px, ~24/line) */
    if (e->super) ui_text(400 - 8 - ui_text_w(1, "SUPER"), 8, 1, UI_NEON, "SUPER");

    /* poster box on the left */
    int px0 = 10, py0 = 48;
    if (poster) {
        for (int j = 0; j < POSTER_H; j++)
            for (int i = 0; i < POSTER_W; i++)
                ui_px(px0 + i, py0 + j, poster[j * POSTER_W + i]);
    } else {
        ui_fill(px0, py0, POSTER_W, POSTER_H, UI_BG2);
        ui_text_center(px0 + POSTER_W / 2, py0 + POSTER_H / 2 - 4, 1, UI_GRAY,
                       e->art[0] ? "loading..." : "no art");
    }

    /* details column to the right of the poster */
    int tx = px0 + POSTER_W + 12, ty = 50;
    char meta[96], sz[24];
    fmt_size(e->size, sz, sizeof(sz));
    if (e->runtime && e->year) snprintf(meta, sizeof(meta), "%d   %d min", e->year, e->runtime);
    else if (e->year)          snprintf(meta, sizeof(meta), "%d", e->year);
    else                       meta[0] = 0;
    if (meta[0]) { ui_text(tx, ty, 1, UI_NEONC, meta); ty += 14; }
    if (sz[0])   { ui_text(tx, ty, 1, UI_NEON, sz);   ty += 14; }
    {   /* stereoscopic flag (also shown for TV/zip entries) */
        int is3d = (e->is3d >= 0) ? e->is3d : cat_is_3d(e);   /* catalog/.nfo flag, else the filename */
        ui_text(tx, ty, 1, is3d ? UI_NEONP : UI_DIM,
                is3d ? "3D  (stereoscopic)" : "2D"); ty += 14;
    }
    if (e->fmt[0]) { ui_text(tx, ty, 1, UI_DIM, e->fmt); ty += 14; }   /* Big Top: MOFLEX / MP4 - encoded live */
    if (g_info_tip) { ui_text(tx, ty, 1, UI_NEONP, g_info_tip); ty += 14; }   /* one-shot, set by the caller */
    g_info_tip = NULL;
    {   /* embedded tracks: cached at scan (local) or from the catalog fields */
        char line[96];
        if (e->audio_langs[0]) { snprintf(line, sizeof line, "Audio: %s", e->audio_langs); ui_text_wrap(tx, &ty, 1, UI_NEONC, line, 30, 2); }
        if (e->sub_langs[0])   { snprintf(line, sizeof line, "Subs: %s", e->sub_langs);     ui_text_wrap(tx, &ty, 1, UI_NEONC, line, 30, 2); }
    }
    if (e->genres[0]) { ui_text_wrap(tx, &ty, 1, UI_GRAY, e->genres, 30, 3); ty += 4; }
    if (e->desc[0]) {
        /* lines are 10 px (8 px glyphs + 2): fit to the screen edge when it all fits, otherwise
         * stop above the hint row so the two never overlap */
        int dummy = ty;
        int total = ui_text_wrap_from(tx, &dummy, 1, UI_INK, e->desc, 30, 0, 0);   /* count only */
        int fit_all  = (240 - 2 - 8 - ty) / 10 + 1;
        int fit_hint = (DESC_HINT_Y - 2 - 8 - ty) / 10 + 1;
        g_desc_lines = (total <= fit_all) ? fit_all : fit_hint;
        if (g_desc_lines < 1) g_desc_lines = 1;
        if (g_desc_scroll > total - g_desc_lines) g_desc_scroll = total - g_desc_lines > 0 ? total - g_desc_lines : 0;
        ui_text_wrap_from(tx, &ty, 1, UI_INK, e->desc, 30, g_desc_lines, g_desc_scroll);
        g_desc_over = (total > g_desc_lines); g_desc_total = total;
        if (g_desc_over) {
            /* Say that there is more, and how to reach it: the circle pad (every 3DS has one) */
            char hint[40];
            int shown = total - g_desc_scroll; if (shown > g_desc_lines) shown = g_desc_lines;
            snprintf(hint, sizeof hint, "%s circle pad %s",
                     g_desc_scroll + shown < total ? "more..." : "end.",
                     g_desc_scroll > 0 ? "up/down" : "down");
            ui_text(tx, DESC_HINT_Y, 1, UI_DIM, hint);
        }
    } else { g_desc_over = 0; g_desc_total = 0; }
    ui_present();
}

/* Top-screen panel for a highlighted folder: a simple drawn folder icon + its name. */
static void draw_folder_top(const char *name) {
    ui_begin(GFX_TOP);
    ui_clear(UI_BG);
    int cx = UI_TW / 2, iy = 70, w = 108, h = 78, x = cx - w / 2;
    u16 tab = UI_RGB(210, 180, 90), body = UI_RGB(240, 205, 110);
    ui_fill(x, iy - 14, 46, 16, tab);                 /* folder tab */
    ui_fill(x, iy, w, h, body);                       /* folder body */
    ui_fill(x + 4, iy + 4, w - 8, h - 8, UI_RGB(250, 224, 150));   /* inner highlight */
    ui_text_center(cx, iy + h + 16, 1, UI_GRAY, "folder");
    char nm[48]; snprintf(nm, sizeof nm, "%.46s", name);
    ui_text_center(cx, iy + h + 32, 1, UI_WHITE, nm);
    ui_present();
}

/* The browser's top screen for the highlighted entry: folder icon, movie info panel (poster +
 * metadata from moviedata/), or the flat CLOWNSEC logo when a movie has no metadata. All 2D. */
static u16 g_top_poster[POSTER_W * POSTER_H];
static void browser_show_top(int is_dir, const char *name, const char *fullpath) {
    gfxSet3D(false);
    if (is_dir) { draw_folder_top(name); return; }
    CatEntry meta;
    int haveinfo   = movieinfo_load(fullpath, &meta);
    int haveposter = movieinfo_poster(fullpath, g_top_poster, POSTER_W, POSTER_H);
    if (!haveinfo && !haveposter) { branding_show_2d(); return; }   /* no metadata -> logo */
    if (!haveinfo) {   /* poster only: build a minimal entry from the filename */
        memset(&meta, 0, sizeof meta);
        meta.is3d = -1;                                           /* -> fall back to the filename */
        snprintf(meta.name,  sizeof meta.name,  "%s", name);
        char *dot = strrchr(meta.name, '.'); if (dot) *dot = 0;   /* drop extension for the title */
        snprintf(meta.fname, sizeof meta.fname, "%s", name);      /* keeps the 2D/3D badge */
    }
    draw_info_top(&meta, haveposter ? g_top_poster : NULL);
}

/* ---- background poster loader: keeps scrolling perfectly fluid (the main loop never blocks on a
 * poster download/decode; a worker thread does it and the UI just polls for the result). ---- */
static volatile int pw_run = 0, pw_req = -1, pw_done = -2, pw_ok = 0;
static char      pw_url[256], pw_key[NAMELEN];
static char      pw_nfo[1024];   /* the entry's metadata, written beside the poster it caches */
static u16      *pw_buf = NULL;
static LightLock pw_lock;
static Thread    pw_thread = NULL;

static void pw_fn(void *arg) {
    (void)arg;
    while (pw_run) {
        int id; char url[256], key[NAMELEN], nfo[1024];
        LightLock_Lock(&pw_lock);
        id = pw_req; snprintf(url, sizeof url, "%s", pw_url); snprintf(key, sizeof key, "%s", pw_key);
        snprintf(nfo, sizeof nfo, "%s", pw_nfo);
        LightLock_Unlock(&pw_lock);
        if (id < 0 || id == pw_done) { svcSleepThread(12000000); continue; }   /* nothing new -> idle */
        int ok = url[0] && pw_buf && poster_get(url, key, pw_buf, POSTER_W, POSTER_H);
        /* the sidecar goes down here, on this thread, so browsing never waits on a card write */
        if (ok) poster_save_meta(key, nfo);
        LightLock_Lock(&pw_lock);
        if (pw_req == id) { pw_ok = ok; pw_done = id; }   /* publish only if still the wanted selection */
        LightLock_Unlock(&pw_lock);
    }
}
static void pw_start(u16 *buf) {
    pw_buf = buf; pw_run = 1; pw_req = -1; pw_done = -2; pw_ok = 0;
    LightLock_Init(&pw_lock);
    s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    pw_thread = threadCreate(pw_fn, NULL, 32 * 1024, prio, -1, false);   /* -1 = default app core (preemptive) */
}
static void pw_stop(void) {
    if (!pw_thread) return;
    pw_run = 0; threadJoin(pw_thread, 2000000000LL); threadFree(pw_thread); pw_thread = NULL;
}
static void pw_request(int id, const char *url, const char *key, const CatEntry *e) {
    LightLock_Lock(&pw_lock);
    pw_req = id;
    snprintf(pw_url, sizeof pw_url, "%s", url ? url : "");
    snprintf(pw_key, sizeof pw_key, "%s", key ? key : "");
    pw_nfo[0] = 0;
    if (e) {                                  /* same "key: value" shape movieinfo writes */
        const char *title = e->title[0] ? e->title : e->name;
        int n = 0;
        n += snprintf(pw_nfo + n, sizeof pw_nfo - n, "title: %s\n", title);
        if (e->year)        n += snprintf(pw_nfo + n, sizeof pw_nfo - n, "year: %d\n", e->year);
        if (e->runtime)     n += snprintf(pw_nfo + n, sizeof pw_nfo - n, "runtime: %d\n", e->runtime);
        if (e->category[0]) n += snprintf(pw_nfo + n, sizeof pw_nfo - n, "category: %s\n", e->category);
        if (e->genres[0])   n += snprintf(pw_nfo + n, sizeof pw_nfo - n, "genres: %s\n", e->genres);
        if (e->is3d >= 0)   n += snprintf(pw_nfo + n, sizeof pw_nfo - n, "3d: %s\n", e->is3d ? "yes" : "no");
        if (e->desc[0])     n += snprintf(pw_nfo + n, sizeof pw_nfo - n, "desc: %s\n", e->desc);
        if (n >= (int)sizeof pw_nfo) pw_nfo[sizeof pw_nfo - 1] = 0;
    }
    LightLock_Unlock(&pw_lock);
}

/* Google Drive (and similar) serve files with no extension in the name; give the saved file the
 * right extension by sniffing its magic bytes so the browser recognizes and plays it. */
/* ---------- DOWNLOAD QUEUE: queue several catalog downloads, run back to back ---------- */
#define QUEUE_FILE "sdmc:/moflex_player/queue.txt"
#define QUEUE_MAX  24
typedef struct { char name[64]; char fname[160]; char url[512]; char art[512]; char category[32]; char dest[512]; int is_zip; char sub[512]; long long size; } QItem;

static long long sd_free_bytes(void) {
    FS_ArchiveResource r;
    if (R_FAILED(FSUSER_GetArchiveResource(&r, SYSTEM_MEDIATYPE_SD))) return -1;
    return (long long)r.clusterSize * r.freeClusters;
}
static QItem s_q[QUEUE_MAX]; static int s_qn = -1;      /* -1 = not loaded */
static char s_q_dest[512] = "";                         /* remembered destination folder */
static char s_qtoast[40] = ""; static int s_qtoast_t = 0;   /* "Queued (n)" overlay in the list */
static int lib_has_file(const char *fname);   /* "is this already downloaded?" (defined with the library) */

static void queue_save(void) {
    mkdir("sdmc:/moflex_player", 0777);
    FILE *f = fopen(QUEUE_FILE, "wb");
    if (!f) return;
    for (int i = 0; i < s_qn; i++)
        fprintf(f, "%s\t%s\t%s\t%s\t%s\t%s\t%d\t%s\t%lld\n",
                s_q[i].name, s_q[i].fname, s_q[i].url, s_q[i].art, s_q[i].category, s_q[i].dest, s_q[i].is_zip, s_q[i].sub, s_q[i].size);
    fclose(f);
}
static void queue_load(void) {
    if (s_qn >= 0) return;
    s_qn = 0;
    FILE *f = fopen(QUEUE_FILE, "rb");
    if (!f) return;
    static char ln[2048];
    while (s_qn < QUEUE_MAX && fgets(ln, sizeof ln, f)) {
        char *nl = strchr(ln, '\n'); if (nl) *nl = 0;
        QItem *q = &s_q[s_qn]; memset(q, 0, sizeof *q);
        char *pp = ln; int fi = 0;
        while (fi < 9 && pp) {
            char *t = strchr(pp, '\t'); if (t) *t = 0;
            switch (fi) {
                case 0: snprintf(q->name, sizeof q->name, "%s", pp); break;
                case 1: snprintf(q->fname, sizeof q->fname, "%s", pp); break;
                case 2: snprintf(q->url, sizeof q->url, "%s", pp); break;
                case 3: snprintf(q->art, sizeof q->art, "%s", pp); break;
                case 4: snprintf(q->category, sizeof q->category, "%s", pp); break;
                case 5: snprintf(q->dest, sizeof q->dest, "%s", pp); break;
                case 6: q->is_zip = atoi(pp); break;
                case 7: snprintf(q->sub, sizeof q->sub, "%s", pp); break;   /* absent in old queues */
                case 8: q->size = atoll(pp); break;                         /* absent in old queues */
            }
            pp = t ? t + 1 : NULL; fi++;
        }
        /* A queue written before the name was sanitized still holds the character FAT cannot
         * store, and would go on failing to save every time it was retried. Clean it on the
         * way in so an existing queue heals itself rather than needing to be rebuilt. */
        fat_sanitize(q->fname);
        if (q->url[0] && q->fname[0]) s_qn++;
    }
    fclose(f);
}
static int queue_count(void) { queue_load(); return s_qn; }
static void queue_remove(int i) {
    queue_load();
    if (i < 0 || i >= s_qn) return;
    memmove(&s_q[i], &s_q[i + 1], (size_t)(s_qn - i - 1) * sizeof(QItem));
    s_qn--; queue_save();
}
static void queue_move_top(int i) {
    queue_load();
    if (i <= 0 || i >= s_qn) return;
    QItem t = s_q[i];
    memmove(&s_q[1], &s_q[0], (size_t)i * sizeof(QItem));
    s_q[0] = t; queue_save();
}
static void queue_screen(void);   /* the DOWNLOAD QUEUE screen (defined later) */
static void queue_add_ui(const CatEntry *e) {
    queue_load();
    if (s_qn >= QUEUE_MAX) { snprintf(s_qtoast, sizeof s_qtoast, "Queue full (%d)", QUEUE_MAX); s_qtoast_t = 75; return; }
    for (int i = 0; i < s_qn; i++)
        if (!strcmp(s_q[i].url, e->url)) { snprintf(s_qtoast, sizeof s_qtoast, "Already queued"); s_qtoast_t = 75; return; }
    if (lib_has_file(e->fname)) { snprintf(s_qtoast, sizeof s_qtoast, "Already in library"); s_qtoast_t = 75; return; }
    if (e->size > 4294901760LL) {   /* FAT32 (the only FS the 3DS reads) caps files at 4GiB --
                                     * a bigger download is doomed to die at the 4GB mark, and
                                     * 32-bit progress made it show nonsense like "122%" */
        char m2[96];
        snprintf(m2, sizeof m2, "File is %.1fGB -- over the SD card's\n4GB (FAT32) limit. It must be split\ninto smaller parts on the server.", e->size / 1073741824.0);
        msg_screen("TOO LARGE", m2);
        return ;
    }

    if (!pick_folder(s_q_dest, sizeof s_q_dest)) return;   /* every file picks its own folder */
    QItem *q = &s_q[s_qn]; memset(q, 0, sizeof *q);
    snprintf(q->name, sizeof q->name, "%s", e->name);
    snprintf(q->fname, sizeof q->fname, "%s", e->fname);
    fat_sanitize(q->fname);   /* "* ? < >"-type names save but can never be OPENED again */
    snprintf(q->url, sizeof q->url, "%s", e->url);
    snprintf(q->art, sizeof q->art, "%s", e->art);
    snprintf(q->category, sizeof q->category, "%s", e->category);
    snprintf(q->dest, sizeof q->dest, "%s", s_q_dest);
    snprintf(q->sub, sizeof q->sub, "%s", e->sub);
    q->size = e->size;
    q->is_zip = e->is_zip;
    s_qn++; queue_save();
    snprintf(s_qtoast, sizeof s_qtoast, "Queued (%d)", s_qn); s_qtoast_t = 75;
}

static void qtoast(const char *m) { snprintf(s_qtoast, sizeof s_qtoast, "%s", m); s_qtoast_t = 75; }

/* ---- background download worker ----
 * One detached thread downloads the front queue item into its own private copy;
 * it touches ONLY these volatiles. All queue mutation and post-processing stays
 * on the main thread via dlw_poll(), so no locking is needed anywhere. */
static QItem s_dlw_item;                             /* private copy the worker downloads */
static volatile int s_dlw_active = 0;                /* worker thread running */
static volatile int s_dlw_finished = 0;              /* worker done, waiting for dlw_poll() */
static volatile int s_dlw_ok = 0;                    /* download result */
static volatile int s_dlw_stop = 0;                  /* main thread asks the worker to abort */
static volatile int s_dlw_zombie = 0;                /* worker abandoned after a bounded wait; reaped in dlw_start */
static volatile u32 s_dlw_done = 0, s_dlw_total = 0; /* live progress for the UI strip */
static int s_dlw_resume_ask = 0;                     /* paused for playback -> offer to resume */
static int dlw_poll(void);                           /* defined after the post-processing helpers */

/* ---- lid-close-proof downloads: while the queue runs we DENY sleep, so closing the lid only
 * switches the LCDs off (hardware does that) and WiFi + the transfer keep going. When the queue
 * empties we re-allow sleep -- with the lid closed the console then falls asleep on its own --
 * and light the notification LED (green = done, red = failed; it keeps blinking through sleep,
 * StreetPass-style). Optional: power the console off instead when the user asked for it. */
static int s_dlw_after = 0;             /* queue done with the LID CLOSED: 0 = sleep, 1 = power off
                                         * (lid open = user is present -> neither; just toast + LED) */
static void dl_led(int r, int g) {      /* breathing notification LED; (0,0) = off */
    if (R_FAILED(mcuHwcInit())) return;
    InfoLedPattern p; memset(&p, 0, sizeof p);
    if (r || g) {
        p.delay = 2; p.smoothing = 0x40; p.loopDelay = 0x08;   /* ~4s breath, loops until cleared */
        for (int i = 0; i < 32; i++) {
            u8 v = (u8)((i < 16 ? i : 31 - i) * 11);
            if (r) p.redPattern[i] = v;
            if (g) p.greenPattern[i] = v;
        }
    }
    MCUHWC_SetInfoLedPattern(&p);
    mcuHwcExit();
}
static void dl_power_off(void) {
    if (R_SUCCEEDED(ptmSysmInit())) { PTMSYSM_ShutdownAsync(0); ptmSysmExit(); }
}
static int dl_lid_closed(void) {
    u8 shell = 1;   /* 1 = open */
    if (R_SUCCEEDED(ptmuInit())) { PTMU_GetShellState(&shell); ptmuExit(); }
    return shell == 0;
}
/* Denying sleep keeps the CPU alive with the lid shut, but the NDM daemon still powers the
 * wireless down -- the transfer stalls out anyway. An exclusive-state lock keeps the
 * infrastructure WiFi up until we release it. */
static int s_dlw_ndm = 0;
static void dl_wifi_hold(int on) {
    if (on == s_dlw_ndm) return;
    if (on) {
        if (R_FAILED(ndmuInit())) return;
        NDMU_EnterExclusiveState(NDM_EXCLUSIVE_STATE_INFRASTRUCTURE);
        NDMU_LockState();
        s_dlw_ndm = 1;
    } else {
        NDMU_UnlockState();
        NDMU_LeaveExclusiveState();
        ndmuExit();
        s_dlw_ndm = 0;
    }
}

static volatile int s_dlw_mbps_x100 = 0;             /* live download speed *100 (Mbps), for the UI */
static bool dlw_progress(void *u, u32 d, u32 t) {    /* worker thread: no UI, no hid */
    (void)u; s_dlw_done = d; s_dlw_total = t;
    static u64 spt = 0; static u32 spb = 0; static double ema = 0;
    u64 now = osGetTime();
    if (spt == 0 || d < spb) { spt = now; spb = d; ema = 0; }
    else if (now - spt >= 300) {
        double inst = (double)(d - spb) * 8.0 / 1000.0 / (double)(now - spt);   /* bits/ms = Mbps */
        ema = ema > 0 ? ema * 0.5 + inst * 0.5 : inst;
        s_dlw_mbps_x100 = (int)(ema * 100 + 0.5); spt = now; spb = d;
    }
    return !s_dlw_stop;
}
static void dlw_thread(void *arg) {
    (void)arg;
    char dest[PATHLEN + NAMELEN];
    size_t dl = strlen(s_dlw_item.dest);
    snprintf(dest, sizeof dest, "%s%s%s", s_dlw_item.dest,
             (dl && s_dlw_item.dest[dl - 1] == '/') ? "" : "/", s_dlw_item.fname);
    s_dlw_ok = download_to_file(s_dlw_item.url, dest, dlw_progress, NULL);
    s_dlw_finished = 1;
}
static int dlw_start(void) {   /* main thread: launch the front queue item */
    if (s_dlw_active) return 1;
    if (s_dlw_zombie) {          /* an abandoned worker still owns the download state */
        if (!s_dlw_finished) { qtoast("Old download still stopping..."); return 0; }
        s_dlw_zombie = 0; s_dlw_finished = 0;   /* it finally exited -> safe to reuse */
    }
    queue_load();
    if (s_qn <= 0) return 0;
    s_dlw_item = s_q[0];
    s_dlw_stop = 0; s_dlw_finished = 0; s_dlw_ok = 0; s_dlw_done = s_dlw_total = 0;
    /* Worker core is per-model. New-3DS: the extra core (core 2, same as the ring's blit worker) --
     * a dedicated full-speed core with no syscore time-slicing (the 30% core-1 slice stalled socket
     * reads mid-transfer on some consoles: fast on one New-3DS, a crawl on another). Old-3DS/2DS has
     * no core 2 and 30% of its 268MHz syscore starves curl+TLS, so it stays on the app core; that
     * fallback runs ABOVE the UI priority -- curl blocks on the socket most of the time, and a
     * below-UI worker starves whenever a screen redraws every frame. */
    bool dlw_isnew = false; APT_CheckNew3DS(&dlw_isnew);
    s32 prio = 0; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    Thread th = NULL;
    if (dlw_isnew) {
        th = threadCreate(dlw_thread, NULL, 32 * 1024, 0x3F, 2, true);           /* core 2 (N3DS extra) */
        if (!th) {
            APT_SetAppCpuTimeLimit(30);
            th = threadCreate(dlw_thread, NULL, 32 * 1024, 0x3F, 1, true);       /* core 1 (syscore) */
        }
    }
    if (!th) th = threadCreate(dlw_thread, NULL, 32 * 1024, prio - 1, -2, true); /* app core, above UI */
    if (!th) { sleep_reallow(); dl_wifi_hold(0); return 0; }   /* chain-start failed -> normal lid */
    s_dlw_active = 1;
    s_sleep_pending = 0;         /* a stale deferred re-allow must not fire mid-download */
    aptSetSleepAllowed(false);   /* lid close now only darkens the LCDs; the transfer keeps going */
    dl_wifi_hold(1);             /* ...and NDM must not power the wireless down meanwhile */
    dl_led(0, 0);                /* a fresh queue clears any leftover done/failed light */
    return 1;
}
static void dlw_stop_wait(void) {   /* abort the in-flight download; partial + queue item kept.
                                     * BOUNDED: a wedged worker must never hold the UI hostage --
                                     * after 15s we walk away and let it die on its own. */
    if (!s_dlw_active) return;
    s_dlw_stop = 1;
    for (int i = 0; i < 300 && !s_dlw_finished; i++) svcSleepThread(50 * 1000 * 1000LL);
    if (!s_dlw_finished) s_dlw_zombie = 1;   /* it still owns s_dlw_item until it exits */
    else s_dlw_finished = 0;
    s_dlw_active = 0;
    sleep_reallow();
    dl_wifi_hold(0);
}
static void queue_remove_url(const char *url) {   /* the active item may have been reordered */
    queue_load();
    for (int i = 0; i < s_qn; i++) if (!strcmp(s_q[i].url, url)) { queue_remove(i); return; }
}
/* A on a catalog entry: put it NEXT in line (right after the active download, if any). */
static int queue_add_front(const CatEntry *e) {   /* 1 = queued, 2 = was already queued, 0 = backed out */
    queue_load();
    int pos = s_dlw_active ? 1 : 0;
    if (pos > s_qn) pos = s_qn;
    for (int i = 0; i < s_qn; i++)
        if (!strcmp(s_q[i].url, e->url)) {   /* already queued (e.g. a kept failed/paused item) ->
                                              * bump it up; it KEEPS its originally chosen folder */
            if (i > pos) { QItem t = s_q[i]; memmove(&s_q[pos + 1], &s_q[pos], (size_t)(i - pos) * sizeof(QItem)); s_q[pos] = t; queue_save(); }
            return 2;
        }
    if (s_qn >= QUEUE_MAX) { qtoast("Queue full"); return 0; }
    if (e->size > 4294901760LL) {   /* FAT32 (the only FS the 3DS reads) caps files at 4GiB --
                                     * a bigger download is doomed to die at the 4GB mark, and
                                     * 32-bit progress made it show nonsense like "122%" */
        char m2[96];
        snprintf(m2, sizeof m2, "File is %.1fGB -- over the SD card's\n4GB (FAT32) limit. It must be split\ninto smaller parts on the server.", e->size / 1073741824.0);
        msg_screen("TOO LARGE", m2);
        return 0;
    }
    if (!pick_folder(s_q_dest, sizeof s_q_dest)) return 0;   /* every file picks its own folder */
    memmove(&s_q[pos + 1], &s_q[pos], (size_t)(s_qn - pos) * sizeof(QItem));
    QItem *q = &s_q[pos]; memset(q, 0, sizeof *q);
    snprintf(q->name, sizeof q->name, "%s", e->name);
    snprintf(q->fname, sizeof q->fname, "%s", e->fname);
    /* The SAME sanitize the other queue path does. Without it a catalogue title containing a
     * character FAT cannot store -- "Thunderbolts*" -- is asked for under that name, the SD
     * card refuses to create the file, and nothing lands: no file to see in the browser, none
     * to play, and nothing for fat_rescue to rename either, because rescue can only fix a file
     * that exists. This is the path A takes from the catalogue, so it is the common one. */
    fat_sanitize(q->fname);
    snprintf(q->url, sizeof q->url, "%s", e->url);
    snprintf(q->art, sizeof q->art, "%s", e->art);
    snprintf(q->category, sizeof q->category, "%s", e->category);
    snprintf(q->dest, sizeof q->dest, "%s", s_q_dest);
    snprintf(q->sub, sizeof q->sub, "%s", e->sub);
    q->size = e->size;
    q->is_zip = e->is_zip;
    s_qn++; queue_save();
    return 1;
}

static void fix_download_ext(char *dest, size_t cap) {
    size_t L = strlen(dest);
    if ((L > 7 && !strcasecmp(dest + L - 7, ".moflex")) ||
        (L > 4 && !strcasecmp(dest + L - 4, ".mp4"))    ||
        (L > 4 && !strcasecmp(dest + L - 4, ".cia"))    ||
        (L > 4 && !strcasecmp(dest + L - 4, ".zip"))) return;   /* already typed */
    FILE *f = fopen(dest, "rb"); if (!f) return;
    unsigned char b[8] = {0}; size_t r = fread(b, 1, 8, f); fclose(f);
    if (r < 4) return;
    const char *ext = NULL;   /* rename only on a POSITIVE match -- an .srt must stay an .srt */
    if (b[0] == 0x4C && b[1] == 0x32) ext = ".moflex";                            /* moflex sync */
    else if (b[0] == 0x20 && b[1] == 0x20 && b[2] == 0 && b[3] == 0) ext = ".cia";
    else if (b[0] == 'P' && b[1] == 'K' && b[2] == 3 && b[3] == 4) ext = ".zip";
    else if (r >= 8 && b[4] == 'f' && b[5] == 't' && b[6] == 'y' && b[7] == 'p') ext = ".mp4";  /* ISO-BMFF */
    if (!ext) return;
    char nd[PATHLEN + NAMELEN]; snprintf(nd, sizeof nd, "%s%s", dest, ext);
    if (rename(dest, nd) == 0) snprintf(dest, cap, "%s", nd);
}

/* ---- catalog category / genre / sort helpers ---- */
static const CatEntry *g_scat; static int g_smode;   /* 0 = title, 1 = year, 2 = date added, 3 = watched */
static int vid_status(int li);   /* watched sort (library list only -- indexes into g_lib) */
static int idx_cmp(const void *a, const void *b) {
    const CatEntry *x = &g_scat[*(const int *)a], *y = &g_scat[*(const int *)b];
    if (g_smode == 1) { if (x->year != y->year) return y->year - x->year; }       /* newest year first */
    else if (g_smode == 2) { int c = strcmp(y->date, x->date); if (c) return c; }  /* newest date first */
    else if (g_smode == 3) {   /* watched first, then in progress, then new -> easy bulk delete */
        int c = vid_status(*(const int *)b) - vid_status(*(const int *)a);
        if (c) return c;
    }
    return strcasecmp(x->name, y->name);                                           /* title A-Z (+ tiebreak) */
}
static int strrow_cmp(const void *a, const void *b) { return strcasecmp((const char *)a, (const char *)b); }
static int distinct_categories(const CatEntry *cat, int nc, char out[][32], int max) {
    int n = 0;
    for (int i = 0; i < nc; i++) {
        if (!cat[i].category[0]) continue;
        int f = 0; for (int j = 0; j < n; j++) if (!strcasecmp(out[j], cat[i].category)) { f = 1; break; }
        if (!f && n < max) snprintf(out[n++], 32, "%s", cat[i].category);
    }
    return n;
}
static int genre_match(const char *genres, const char *want) {
    if (!want || !want[0]) return 1;
    for (const char *g = genres; *g; ) {
        while (*g == ' ' || *g == ',') g++;
        char tok[32]; int t = 0; while (*g && *g != ',' && t < 31) tok[t++] = *g++;
        while (t > 0 && tok[t - 1] == ' ') t--; tok[t] = 0;
        if (t && !strcasecmp(tok, want)) return 1;
    }
    return 0;
}
static int distinct_genres(const CatEntry *cat, int nc, const char *category, char out[][32], int max) {
    int n = 0;
    for (int i = 0; i < nc && n < max; i++) {
        if (category[0] && strcasecmp(cat[i].category, category)) continue;
        for (const char *g = cat[i].genres; *g && n < max; ) {
            while (*g == ' ' || *g == ',') g++;
            if (!*g) break;
            char tok[32]; int t = 0; while (*g && *g != ',' && t < 31) tok[t++] = *g++;
            while (t > 0 && tok[t - 1] == ' ') t--; tok[t] = 0;
            if (t) { int f = 0; for (int j = 0; j < n; j++) if (!strcasecmp(out[j], tok)) { f = 1; break; }
                if (!f && n < max) snprintf(out[n++], 32, "%s", tok); }
        }
    }
    return n;
}
/* neon scrolling picker for a list of short strings. Returns index, -2 (Show All), or -1 (back). */
static void draw_status(int x, int y, int st);          /* watched badges (defined with the library code) */
static const signed char *s_pick_status = NULL;         /* optional per-item badge for the NEXT catalog_pick */
/* Optional per-ROW top screen for the NEXT catalog_pick: the picker itself only owns the bottom
 * screen, so a list used to leave whatever was already up there -- which is why every episode of
 * a show showed the SHOW's info. Set this to draw the highlighted item instead. */
static void (*s_pick_top)(int item) = NULL;
static int s_pick_yok = 0;   /* the NEXT catalog_pick answers Y on an item with -1000 - index (one-shot):
                              * Big Top's "watch together" */
/* set (from any thread) when the top screen's art just arrived: the picker repaints its row */
static volatile int s_pick_top_refresh = 0;
static int s_pick_init = 0;   /* initial highlight ROW for the NEXT catalog_pick (one-shot):
                               * callers set it when re-showing a list so B-back lands where you were */
static int catalog_pick(const char *title, const char *subtitle, char items[][64], int n, int show_all, const char *extra) {
    const signed char *pst = s_pick_status; s_pick_status = NULL;   /* consumed by this call only */
    void (*ptop)(int) = s_pick_top; s_pick_top = NULL;              /* ditto */
    int yok = s_pick_yok; s_pick_yok = 0;                           /* ditto */
    int ptop_drawn = -1, ptop_settle = 0, ptop_first = 1;
    int has_extra = (extra && extra[0]) ? 1 : 0;
    int total = n + (show_all ? 1 : 0) + has_extra;
    int sel = 0, top = 0, redraw = 1, td = 0, tx0 = 0, ty0 = 0, tsc0 = 0, tmv = 0;
    Fling fl = {0};
    if (s_pick_init > 0) sel = s_pick_init < total ? s_pick_init : (total ? total - 1 : 0);
    s_pick_init = 0;   /* one-shot (the follow logic below scrolls it into view) */
    int hfu = 0, hfd = 0, hfl = 0, hfr = 0;
    const int VIS = 5, ry0 = 54, rh = 30, gap = 4;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld(), ku = hidKeysUp();
        if ((k & KEY_B) || go_home(k)) return -1;
        if (k & KEY_X) return -4;   /* search (callers that don't search treat it as back) */
        if ((k & KEY_Y) && yok && !has_extra && !(show_all && sel == 0)) return -1000 - (sel - (show_all ? 1 : 0));
        /* same fast navigation as the movie lists: hold to repeat, left/right = page jump */
        if (nav_repeat(k, kh, NAV_DOWN, &hfd)) { if (sel < total - 1) sel++; redraw = 1; }
        if (nav_repeat(k, kh, NAV_UP, &hfu))   { if (sel > 0) sel--; redraw = 1; }
        /* page jumps repeat while held, speeding up -- a 5000-movie library is 1000 pages */
        if (nav_repeat(k, kh, KEY_RIGHT, &hfr)) { sel += VIS; if (sel > total - 1) sel = total - 1; redraw = 1; }
        if (nav_repeat(k, kh, KEY_LEFT, &hfl))  { sel -= VIS; if (sel < 0) sel = 0; redraw = 1; }
        int act = (k & KEY_A) ? sel : -1;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { td = 1; tx0 = tp.px; ty0 = tp.py; tsc0 = top; tmv = fling_down(&fl, tp.py); }
        else if ((kh & KEY_TOUCH) && td) { int dy = tp.py - ty0; if (dy > 6 || dy < -6) tmv = 1; fling_drag(&fl, tp.py);
            if (tmv && total > VIS) { int maxs = total - VIS, ns = tsc0 - dy / (rh + gap);
                if (ns < 0) ns = 0; if (ns > maxs) ns = maxs; if (ns != top) { top = ns; KEEP_IN_VIEW(sel, top, VIS, total); redraw = 1; } } }
        else if ((ku & KEY_TOUCH) && td) { td = 0; fling_up(&fl, tmv); if (!tmv) for (int r = 0; r < VIS; r++) { int i = top + r; if (i >= total) break;
            int by = ry0 + r * (rh + gap); if (ty0 >= by && ty0 < by + rh) { sel = i; act = i; break; } } }
        (void)tx0;
        if (total > VIS && fling_step(&fl, k, kh, &top, total - VIS, rh + gap)) { KEEP_IN_VIEW(sel, top, VIS, total); redraw = 1; }
        if (act >= 0) {
            if (has_extra && act == total - 1) return -3;        /* the extra (e.g. Rescan) item */
            if (show_all && act == 0) return -2;
            return act - (show_all ? 1 : 0);
        }
        if (sel < top) top = sel; if (sel >= top + VIS) top = sel - VIS + 1;
        int mq = 0;   /* reveal-then-reset marquee of the selected row's full label */
        { int nr = 0, isitem = !(show_all && sel == 0) && !(has_extra && sel == total - 1);
          if (isitem && sel >= top && sel < top + VIS)
              mq = marquee_off(3000000 + sel, ui_text_w(1, items[sel - (show_all ? 1 : 0)]), UI_W - 52, &nr);
          else marquee_off(-4, 0, 0, &nr);
          if (nr) redraw = 1; }
        if (dlw_poll()) redraw = 1;   /* a background download finished while we were here */
        { static int qt; if (s_dlw_active && ++qt >= 20) { qt = 0; redraw = 1; } }   /* keep the strip live */
        if (ptop) {                           /* highlighted row changed -> repaint the top screen */
            int item = sel - has_extra;                 /* the extra row sits above the items */
            if (item != ptop_drawn) {
                /* ep_draw_top() READS THE SD CARD (trailer import, poster decode). Painting it on
                 * every step of a held scroll stalls the list on each episode -- the repeat is
                 * firing, the I/O is what blocks. Let the highlight settle first, so holding down
                 * costs one read when you stop rather than one per episode passed. */
                if (kh & (NAV_UP | NAV_DOWN | KEY_LEFT | KEY_RIGHT)) ptop_settle = 0;
                else if (ptop_first || ++ptop_settle >= 5) {
                    ptop(item); ptop_drawn = item; ptop_settle = 0; ptop_first = 0;
                }
            } else if (s_pick_top_refresh && !(kh & (NAV_UP | NAV_DOWN | KEY_LEFT | KEY_RIGHT))) {
                s_pick_top_refresh = 0; ptop(item);     /* its poster came in the background */
            }
        }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            if (s_dlw_active && s_dlw_total)   /* thin download-progress strip along the top edge */
                ui_fill_round(0, 0, (int)((u64)UI_W * s_dlw_done / s_dlw_total), 3, 0, UI_NEONP);
            ui_text_center_fit(UI_W / 2, 12, 2, UI_NEON, title, UI_W - 16);   /* long names (Plex libraries) shrink to fit */
            if (subtitle && subtitle[0]) ui_text_fit(UI_W / 2, 34, 1, UI_NEONP, subtitle, UI_W - 16);
            ui_glow_round(28, 48, UI_W - 56, 2, 1, UI_NEON, 3, 30); ui_fill_round(28, 48, UI_W - 56, 2, 1, UI_NEON);
            for (int r = 0; r < VIS; r++) { int i = top + r; if (i >= total) break;
                int by = ry0 + r * (rh + gap), selrow = (i == sel), rw = UI_W - 16;
                if (selrow) { ui_glow_round(8, by, rw, rh, 7, UI_NEON, 3, 16);
                    ui_vgrad_round(8, by, rw, rh, 7, TH_SEL, TH_SELLO);
                    ui_frame_round(8, by, rw, rh, 7, UI_NEON, 1); }
                int all = (show_all && i == 0), ex = (has_extra && i == total - 1);
                const char *lbl = all ? "* Show All" : ex ? extra : items[i - (show_all ? 1 : 0)];
                u16 lc = selrow ? UI_WHITE : (all || ex ? UI_NEON : UI_INK);
                int ty2 = by + (rh - 8) / 2;
                if (pst && !all && !ex) { int st = pst[i - (show_all ? 1 : 0)];
                    if (st >= 0) draw_status(14, by + (rh - 9) / 2, st); }
                int tx0 = 8 + 24, txr2 = 8 + rw - 12, tw2 = ui_text_w(1, lbl);
                if (tw2 <= txr2 - tx0) ui_text_fit(UI_W / 2, ty2, 1, lc, lbl, rw - (pst ? 60 : 16));
                else if (selrow) ui_text_clipped(tx0 - mq, ty2, 1, lc, lbl, tx0, txr2);
                else ui_text_fit(UI_W / 2, ty2, 1, lc, lbl, rw - (pst ? 60 : 16));
            }
            if (total > VIS) { int th = VIS * (rh + gap) - gap, ty = ry0, maxs = total - VIS;
                int hh = th * VIS / total; if (hh < 12) hh = 12; int hy = ty + (th - hh) * top / maxs;
                ui_fill_round(UI_W - 6, ty, 3, th, 1, TH_TRACK);
                ui_fill_round(UI_W - 6, hy, 3, hh, 1, UI_NEON); }
            ui_text(8, 226, 1, UI_DIM, yok ? "X - search   Y - watch together" : "X - search");   /* left-aligned so it can't read as a row */
            if (s_dlw_active) {   /* live size + percent of the background download */
                char st[48]; u32 dd = s_dlw_done, tt = s_dlw_total;
                if (tt) snprintf(st, sizeof st, "DL %lu/%lu MB  %d%%", (unsigned long)(dd >> 20), (unsigned long)(tt >> 20), (int)((u64)dd * 100 / tt));
                else    snprintf(st, sizeof st, "DL %lu KB", (unsigned long)(dd >> 10));
                ui_text(UI_W - (int)strlen(st) * 8 - 8, 226, 1, UI_NEONP, st);
            }
            ui_present(); redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    return -1;
}

static void lib_add_downloaded(const char *path, const CatEntry *src);   /* defined with the library code */
static void lib_add_extracted(const char *folder, const CatEntry *src);  /* zip contents -> library (shows too) */

/* live progress while a zip extracts: bar + n/total + current filename.
 * Fires between every write chunk, so it also keeps the app ALIVE during extraction:
 * pumps APT (HOME suspends properly), scans input (idle/backlight/lid logic runs),
 * and B offers to cancel. Returns 0 to cancel the extraction. */
static int unzip_prog(int done, int total, const char *name) {
    if (!aptMainLoop()) return 0;                     /* HOME "close software" -> stop cleanly */
    hidScanInput();                                   /* = idle_scan: wake/idle/lid watchdog live */
    if (hidKeysDown() & KEY_B) {
        if (confirm("Cancel the extraction?\n(The zip file is kept)")) return 0;
    }
    static u64 s_uz_draw;                             /* redraw ~7x/s, not every 512KB chunk */
    u64 now = osGetTime();
    if (name && now - s_uz_draw < 150) return 1;
    s_uz_draw = now;
    ui_begin(GFX_BOTTOM); ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
    ui_text_center(UI_W / 2, 84, 2, UI_NEON, "Extracting...");
    if (name) { const char *b = strrchr(name, '/'); ui_text_fit(UI_W / 2, 112, 1, UI_DIM, b ? b + 1 : name, UI_W - 16); }
    int bx = 20, bw = UI_W - 40, by = 138, bh = 16;
    ui_fill_round(bx, by, bw, bh, bh / 2, TH_TRACK);
    if (total > 0) { int fw = (int)((long long)bw * done / total); if (fw > 0) ui_fill_round(bx, by, fw, bh, bh / 2, UI_NEON); }
    char pl[32]; snprintf(pl, sizeof pl, "%d / %d files", done, total);
    ui_text_center(UI_W / 2, by + bh + 10, 1, UI_INK, pl);
    ui_text_center(UI_W / 2, by + bh + 32, 1, UI_DIM, "B = cancel");
    ui_present(); gfxFlushBuffers(); gfxSwapBuffers();
    return 1;
}

/* ---- hierarchical catalog groups: TV shows have seasons, music videos have artists ----
 * TV season entries keep the SHOW title in e->title (their display name is "... Season N");
 * music-video titles follow "Artist - Song", so the artist is the prefix. */
static void cat_group_key(const CatEntry *e, char *out, size_t cap) {
    if (!strcasecmp(e->category, "TV Shows")) { snprintf(out, cap, "%s", e->title); return; }
    const char *d = strstr(e->title, " - ");
    if (d && d != e->title) snprintf(out, cap, "%.*s", (int)(d - e->title), e->title);
    else snprintf(out, cap, "%s", e->title);
}
static int cat_grouped(const char *category) {
    return !strcasecmp(category, "TV Shows") || !strcasecmp(category, "Music Videos");
}
/* season number parsed from a TV entry's display name ("... Season 12 ..."), 0 if none */
static int tv_season_of(const CatEntry *e) {
    for (const char *p = e->name; *p; p++)
        if (!strncasecmp(p, "Season", 6) && (p[6] == ' ' || p[6] == '.')) {
            int n = atoi(p + 7);
            if (n > 0) return n;
        }
    return 0;
}
/* Pick a season within a show (split zips make several parts per season). Returns 1 with
 * *season set (0 = Show All / only one season), 0 = user backed out to the show picker. */
static int catalog_pick_season(const CatEntry *cat, int nc, const char *show, int *season) {
    int seas[32], parts[32], ns = 0;
    for (int i = 0; i < nc; i++) {
        if (strcasecmp(cat[i].category, "TV Shows") || strcasecmp(cat[i].title, show)) continue;
        int sn = tv_season_of(&cat[i]);
        if (sn <= 0) continue;
        int f = -1;
        for (int j = 0; j < ns; j++) if (seas[j] == sn) { f = j; break; }
        if (f < 0 && ns < 32) { seas[ns] = sn; parts[ns] = 1; ns++; }
        else if (f >= 0) parts[f]++;
    }
    if (ns <= 1) { *season = 0; return 1; }   /* one season (or unparseable) -> straight to files */
    for (int a = 0; a < ns; a++)              /* ascending season order */
        for (int b = a + 1; b < ns; b++)
            if (seas[b] < seas[a]) { int t = seas[a]; seas[a] = seas[b]; seas[b] = t;
                                     t = parts[a]; parts[a] = parts[b]; parts[b] = t; }
    static char sd[32][64];
    for (int k = 0; k < ns; k++)
        snprintf(sd[k], 64, "Season %d  (%d file%s)", seas[k], parts[k], parts[k] == 1 ? "" : "s");
    static char last_show[64] = ""; static int last_i = -1;
    if (!strcasecmp(last_show, show) && last_i >= 0 && last_i < ns)
        s_pick_init = last_i + 1;   /* B-back from the parts list lands on the same season */
    int g = catalog_pick("SEASONS", show, sd, ns, 1, NULL);
    snprintf(last_show, sizeof last_show, "%s", show);
    if (g == -2) { *season = 0; last_i = -1; return 1; }   /* Show All */
    if (g < 0) return 0;
    *season = seas[g]; last_i = g;
    return 1;
}
/* Pick a show/artist within `filt_cat`. Returns 1 with filt_group set ("" = Show All),
 * 0 = user backed out. Remembers the highlight per category for B-back navigation. */
static int catalog_pick_group(const CatEntry *cat, int nc, const char *filt_cat,
                              char *filt_group, size_t cap) {
    static char groups[160][64], gdisp[160][64];
    static char last_cat[32] = ""; static int last_g = -1;
    int ngr = 0;
    for (int i = 0; i < nc; i++) {
        if (strcasecmp(cat[i].category, filt_cat)) continue;
        char key[64]; cat_group_key(&cat[i], key, sizeof key);
        int f = 0;
        for (int j = 0; j < ngr; j++) if (!strcasecmp(groups[j], key)) { f = 1; break; }
        if (!f && ngr < 160) snprintf(groups[ngr++], 64, "%s", key);
    }
    if (ngr <= 1) { filt_group[0] = 0; return 1; }   /* nothing to group -> straight to the list */
    qsort(groups, ngr, 64, strrow_cmp);
    int nsc = 0;   /* SUPER MOFLEX entries in this category -> a filter row at the top */
    for (int i = 0; i < nc; i++) if (cat[i].super && !strcasecmp(cat[i].category, filt_cat)) nsc++;
    int gb = 0;
    if (nsc) { snprintf(gdisp[0], 64, "* SUPER MOFLEX (%d)", nsc); gb = 1; }
    for (int k = 0; k < ngr; k++) {
        int n = 0, sup = 0;
        for (int i = 0; i < nc; i++) {
            if (strcasecmp(cat[i].category, filt_cat)) continue;
            char key[64]; cat_group_key(&cat[i], key, sizeof key);
            if (!strcasecmp(key, groups[k])) { n++; if (cat[i].super) sup = 1; }
        }
        if (sup) snprintf(gdisp[gb + k], 64, "%.46s [S] (%d)", groups[k], n);   /* SUPER MOFLEX show */
        else     snprintf(gdisp[gb + k], 64, "%.52s (%d)", groups[k], n);
    }
    int is_tv = !strcasecmp(filt_cat, "TV Shows");
    if (!strcasecmp(last_cat, filt_cat) && last_g >= 0 && last_g < ngr)
        s_pick_init = last_g + 1 + gb;   /* B-back from the list lands on the same show/artist */
    int g = catalog_pick(is_tv ? "SHOWS" : "ARTISTS", filt_cat, gdisp, ngr + gb, 1, NULL);
    snprintf(last_cat, sizeof last_cat, "%s", filt_cat);
    if (g == -2) { filt_group[0] = 0; last_g = -1; return 1; }   /* Show All */
    if (g < 0) return 0;
    if (gb && g == 0) { snprintf(filt_group, cap, "\x01SUPER"); last_g = -1; return 1; }   /* super filter */
    snprintf(filt_group, cap, "%s", groups[g - gb]);
    last_g = g - gb;
    return 1;
}

/* B while a catalog is fetched: a slow or silent server used to leave "Fetching..." up with no
 * way out (the transfer only gives up after its 20 s connect / 10 s stall timeouts, and retries) */
static int s_fetch_cancelled;
static int fetch_abort_b(void) {
    if (!aptMainLoop()) { s_fetch_cancelled = 1; return 1; }   /* HOME works while fetching */
    hidScanInput();
    if (hidKeysDown() & KEY_B) s_fetch_cancelled = 1;
    return s_fetch_cancelled;
}
static void catalog_browse(const Source *src) {
    ui_begin(GFX_BOTTOM); ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
    ui_text_center(UI_W / 2, 100, 2, UI_NEON, "Fetching...");
    ui_text_fit(UI_W / 2, 130, 1, UI_DIM, src->name, UI_W - 16);
    ui_text(8, 226, 1, UI_DIM, "B - cancel"); ui_present();
    gfxFlushBuffers(); gfxSwapBuffers();

    char *json = NULL; size_t len = 0;
    s_fetch_cancelled = 0;
    download_set_abort(fetch_abort_b);
    int got = download_to_mem(src->url, &json, &len, 32 * 1024 * 1024);
    download_set_abort(NULL);
    if (s_fetch_cancelled) { free(json); return; }       /* back to the list, no message */
    if (!got) {
        msg_screen("DOWNLOAD", "Fetch failed.\nIs Wi-Fi on? Is the URL right?"); return;
    }
    /* a table sized to this catalog: a fixed 4096 entries was ~10 MB in one piece, which a heap
     * broken up by streaming often can't give -- and that failure said "No movies found" */
    CatEntry *cat = NULL;
    int nc = catalog_parse_alloc(json, src->kind, src->dl_base, src->art_base, &cat);
    free(json);
    if (nc <= 0) {
        msg_screen("DOWNLOAD", nc == CAT_ERR_MEMORY ? "Not enough memory for this catalog.\nRestart the app and try again."
                             : nc == CAT_ERR_FORMAT ? "Could not read this catalog.\nIt must be a catalog.json file\n(Clownsec/Zackk format), not a web page.\nIf it is, restart the app and try again."
                             : "No movies found in this catalog.");
        free(cat); return;
    }
    gfxSet3D(false);   /* top screen becomes a 2D info panel while browsing */
    u16 *poster  = (u16 *)malloc((size_t)POSTER_W * POSTER_H * sizeof(u16));
    u16 *pworker = (u16 *)malloc((size_t)POSTER_W * POSTER_H * sizeof(u16));
    if (pworker) pw_start(pworker);   /* background loader -> scrolling never blocks on a poster */
    static char cats[24][32]; int ncat = distinct_categories(cat, nc, cats, 24);
    qsort(cats, ncat, 32, strrow_cmp);   /* categories alphabetical */
    int *idx = (int *)malloc(sizeof(int) * nc);
    int sortmode = 0;

    while (idx && aptMainLoop()) {
        /* ---- navigation: pick a category (+ optional genre), Show All, or X = search ---- */
        char filt_cat[32] = "", filt_genre[32] = "", filt_search[64] = "", filt_group[64] = "";
        int filt_season = 0;
        if (ncat > 1) {
            static char cdisp[24][64];   /* category rows with counts (selection uses cats[]) */
            for (int k = 0; k < ncat; k++) {
                int n = 0;
                for (int i = 0; i < nc; i++) if (!strcasecmp(cat[i].category, cats[k])) n++;
                snprintf(cdisp[k], 64, "%.48s (%d)", cats[k], n);
            }
            int c = catalog_pick("CATEGORY", src->name, cdisp, ncat, 1, NULL);
            if (c == -1) break;
            if (c == -4) { if (!kbd_text("Search this catalog", filt_search, sizeof filt_search)) continue; }
            else if (c >= 0) {
                snprintf(filt_cat, sizeof filt_cat, "%s", cats[c]);
                if (cat_grouped(filt_cat)) {   /* TV: show -> season -> parts; MV: artist -> videos */
                    s_pick_init = c + 1;
                    int backout = 0;
                    for (;;) {
                        if (!catalog_pick_group(cat, nc, filt_cat, filt_group, sizeof filt_group)) { backout = 1; break; }
                        if (!strcasecmp(filt_cat, "TV Shows") && filt_group[0] && strcmp(filt_group, "\x01SUPER")) {
                            if (!catalog_pick_season(cat, nc, filt_group, &filt_season)) continue;   /* back to shows */
                        } else filt_season = 0;
                        break;
                    }
                    if (backout) continue;
                    goto cb_have_filter;
                }
                static char gens[64][32]; int ng = distinct_genres(cat, nc, filt_cat, gens, 64);
                qsort(gens, ng, 32, strrow_cmp);   /* genres alphabetical */
                int nsc = 0; for (int i = 0; i < nc; i++) if (cat[i].super && !strcasecmp(cat[i].category, filt_cat)) nsc++;
                if (ng > 0 || nsc) {
                    static char gdisp[66][64]; int gb = 0;
                    if (nsc) { snprintf(gdisp[0], 64, "SUPER MOFLEX (%d)", nsc); gb = 1; }
                    for (int k = 0; k < ng; k++) {
                        int n = 0;
                        for (int i = 0; i < nc; i++)
                            if (!strcasecmp(cat[i].category, filt_cat) && genre_match(cat[i].genres, gens[k])) n++;
                        snprintf(gdisp[gb + k], 64, "%.48s (%d)", gens[k], n);
                    }
                    const char *mi[2] = { "View All", "Pick a Genre" };
                    int mm = ui_menu(filt_cat, NULL, mi, 2);
                    if (mm < 0) continue;
                    if (mm == 1) { int g = catalog_pick("GENRE", filt_cat, gdisp, ng + gb, 0, NULL);
                                   if (g < 0) continue;
                                   if (gb && g == 0) snprintf(filt_genre, sizeof filt_genre, "\x01SUPER");
                                   else snprintf(filt_genre, sizeof filt_genre, "%s", gens[g - gb]); }
                }
                s_pick_init = c + 1;   /* B-back re-highlights this category (+1: Show All row) */
            }
        }
cb_have_filter:;
        /* ---- build the filtered + sorted index over cat[] ---- */
cb_rebuild:;   /* X-search inside the list jumps back here with filt_search set */
        int ni = 0;
        int super_only = !strcmp(filt_genre, "\x01SUPER");
        for (int i = 0; i < nc; i++) {
            if (filt_cat[0] && strcasecmp(cat[i].category, filt_cat)) continue;
            if (super_only && !cat[i].super) continue;
            if (!super_only && filt_genre[0] && !genre_match(cat[i].genres, filt_genre)) continue;
            if (!strcmp(filt_group, "\x01SUPER")) { if (!cat[i].super) continue; }
            else if (filt_group[0]) { char key[64]; cat_group_key(&cat[i], key, sizeof key);
                                      if (strcasecmp(key, filt_group)) continue; }
            if (filt_season > 0 && tv_season_of(&cat[i]) != filt_season) continue;
            if (filt_search[0] && !ci_contains(cat[i].name, filt_search)) continue;   /* search box */
            idx[ni++] = i;
        }
        if (ni == 0) { msg_screen("CATALOG", filt_search[0] ? "No videos match that search." : "Nothing here.");
                       if (filt_search[0]) { filt_search[0] = 0; goto cb_rebuild; }   /* back to unfiltered */
                       if (ncat > 1) continue; else break; }
        g_scat = cat; g_smode = sortmode; qsort(idx, ni, sizeof(int), idx_cmp);

        int csel = 0, cscroll = 0, redraw = 1, hfu = 0, hfd = 0, requested = 0;
        int shown = -1, phave = 0, settle = 0;
        int td = 0, tx0 = 0, ty0 = 0, tsc0 = 0, tmv = 0, tbar = 0, leave = 0;
        Fling fl = {0};
    while (aptMainLoop() && !leave) {
        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld(), ku = hidKeysUp();
        if (k & KEY_B) { leave = (ncat > 1) ? 1 : 2; break; }
        if (go_home(k)) { leave = 2; break; }   /* START: out of the catalog, to the home screen */
        int want_dl = 0;
        /* the d-pad moves through the list; the circle pad scrolls the description (desc_scroll_input) */
        if (nav_repeat(k, kh, KEY_DDOWN, &hfd)) { if (csel < ni - 1) csel++; redraw = 1; }   /* (KEY_DOWN/UP include the circle pad) */
        if (nav_repeat(k, kh, KEY_DUP, &hfu))   { if (csel > 0) csel--; redraw = 1; }
        if (desc_scroll_input(k)) redraw = 1;
        if (k & KEY_RIGHT) { csel += BR_ROWS; if (csel > ni - 1) csel = ni - 1; redraw = 1; }
        if (k & KEY_LEFT)  { csel -= BR_ROWS; if (csel < 0) csel = 0; redraw = 1; }
        if (k & KEY_X) {   /* search WITHIN this view (whatever category/genre is filtered) */
            char q[64];
            if (kbd_text("Search", q, sizeof q)) { snprintf(filt_search, sizeof filt_search, "%s", q); goto cb_rebuild; }
            redraw = 1;
        }
        if (k & KEY_R) {   /* jump to next first-letter group */
            char c = firstc(cat[idx[csel]].name); int i = csel;
            while (i < ni && firstc(cat[idx[i]].name) == c) i++;
            if (i < ni) csel = i; redraw = 1;
        }
        if (k & KEY_L) {   /* jump to start of this letter group, or previous */
            int i = csel; char c = firstc(cat[idx[i]].name);
            while (i > 0 && firstc(cat[idx[i - 1]].name) == c) i--;
            if (i == csel && i > 0) { i--; char p = firstc(cat[idx[i]].name);
                while (i > 0 && firstc(cat[idx[i - 1]].name) == p) i--; }
            csel = i; redraw = 1;
        }
        if (k & KEY_A) want_dl = 1;
        if (k & KEY_SELECT) { queue_add_ui(&cat[idx[csel]]); redraw = 1; }   /* add to download queue */
        if (k & KEY_Y) { sortmode = (sortmode + 1) % 3; g_smode = sortmode;   /* cycle sort */
            qsort(idx, ni, sizeof(int), idx_cmp); csel = 0; cscroll = 0; shown = -1; redraw = 1; }
        if (csel < cscroll) cscroll = csel;
        if (csel >= cscroll + BR_ROWS) cscroll = csel - BR_ROWS + 1;
        /* touch: list drag, scrollbar drag, tap a row, DOWNLOAD / Back buttons */
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { td = 1; tx0 = tp.px; ty0 = tp.py; tsc0 = cscroll; tmv = fling_down(&fl, tp.py); tbar = (tp.px >= UI_W - 14 && tp.py >= BR_LIST_Y && tp.py < 206); }
        else if ((kh & KEY_TOUCH) && td) {
            int maxs = ni > BR_ROWS ? ni - BR_ROWS : 0;
            if (tbar) {   /* scrollbar: proportional jump through the whole list */
                int th = BR_ROWS * BR_ROWH - 6, rel = tp.py - BR_LIST_Y; if (rel < 0) rel = 0; if (rel > th) rel = th;
                int ns = th ? maxs * rel / th : 0; if (ns != cscroll) { cscroll = ns; csel = cscroll; redraw = 1; } tmv = 1;
            } else { int dy = tp.py - ty0; if (dy > 6 || dy < -6) tmv = 1; fling_drag(&fl, tp.py);
                if (tmv && maxs) { int ns = tsc0 - dy / BR_ROWH; if (ns < 0) ns = 0; if (ns > maxs) ns = maxs;
                    if (ns != cscroll) { cscroll = ns; KEEP_IN_VIEW(csel, cscroll, BR_ROWS, ni); redraw = 1; } } }
        } else if ((ku & KEY_TOUCH) && td) { td = 0; fling_up(&fl, tmv && !tbar);
            if (!tmv) {
                if (ty0 >= 210 && ty0 < 236) {           /* DOWNLOAD / SORT / QUEUE */
                    if (tx0 < 104) want_dl = 1;
                    else if (tx0 < 208) { sortmode = (sortmode + 1) % 3; g_smode = sortmode;
                        qsort(idx, ni, sizeof(int), idx_cmp); csel = 0; cscroll = 0; shown = -1; redraw = 1; }
                    else { queue_screen(); redraw = 1; }   /* QUEUE button -> the queue (A adds/downloads) */
                } else if (ty0 >= BR_LIST_Y) { int i = cscroll + (ty0 - BR_LIST_Y) / BR_ROWH;
                    if (i >= 0 && i < ni && i < cscroll + BR_ROWS) { csel = i; redraw = 1; } }
            }
        }
        if (ni > BR_ROWS && fling_step(&fl, k, kh, &cscroll, ni - BR_ROWS, BR_ROWH)) { KEEP_IN_VIEW(csel, cscroll, BR_ROWS, ni); redraw = 1; }
        if (leave) break;
        if (want_dl) {   /* background download: becomes next in line, list stays usable */
            CatEntry *e = &cat[idx[csel]];
            if (lib_has_file(e->fname)) { qtoast("Already in library"); redraw = 1; goto cont; }
            int qa = queue_add_front(e);                          /* asks for this file's folder */
            if (!qa) { redraw = 1; goto cont; }
            dlw_start();
            qtoast(qa == 2 ? "Already queued - resuming" :
                   (s_dlw_active && !strcmp((const char *)s_dlw_item.url, e->url)) ? "Downloading..." : "Queued next");
            redraw = 1;
        }
    cont:
        if (dlw_poll()) redraw = 1;   /* finalize finished background downloads */
        { static int qt2; if (s_dlw_active && ++qt2 >= 20) { qt2 = 0; redraw = 1; } }
        if (s_qtoast_t > 0 && --s_qtoast_t == 0) redraw = 1;   /* toast expired -> repaint without it */
        if (csel != shown) { redraw = 1; phave = 0; settle = 0; requested = 0;
                             g_desc_scroll = 0; }   /* moved -> drop poster, rewind the blurb */
        /* debounced request to the background loader, then poll -- scrolling never blocks on a poster */
        if (!phave && !requested && cat[idx[csel]].art[0] && ++settle >= 6) { pw_request(idx[csel], cat[idx[csel]].art, cat[idx[csel]].fname, &cat[idx[csel]]); requested = 1; }
        if (!phave && requested && pw_done == idx[csel]) {
            if (pw_ok && poster && pworker) { memcpy(poster, pworker, (size_t)POSTER_W * POSTER_H * 2); phave = 1; }
            requested = 0; redraw = 1;
        }
        /* marquee the selected long title (reveal, then reset) */
        { int nr = 0;
          if (ni && csel >= cscroll && csel < cscroll + BR_ROWS)
              marquee_off(2000000 + csel, ui_text_w(1, cat[idx[csel]].name), (UI_W - 16) - 46 - (cat[idx[csel]].super ? 14 : 0), &nr);
          else marquee_off(-3, 0, 0, &nr);
          if (nr) redraw = 1; }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            if (s_dlw_active && s_dlw_total)   /* thin download-progress strip along the top edge */
                ui_fill_round(0, 0, (int)((u64)UI_W * s_dlw_done / s_dlw_total), 3, 0, UI_NEONP);
            ui_text(10, 8, 2, UI_NEON, "CATALOG");
            char hdr[24]; snprintf(hdr, sizeof hdr, "%d / %d", csel + 1, ni);
            ui_text(UI_W - (int)strlen(hdr) * 8 - 10, 12, 1, UI_NEONP, hdr);
            char sub[80]; snprintf(sub, sizeof sub, "%s%s%s", filt_cat[0] ? filt_cat : "All", filt_genre[0] ? " / " : "", filt_genre);
            ui_text_left_fit(10, 30, 1, UI_NEONC, sub, UI_W - 20);
            ui_fill_round(8, 42, UI_W - 16, 1, 0, TH_LINE);
            for (int r = 0; r < BR_ROWS; r++) { int i = cscroll + r; if (i >= ni) break;
                const CatEntry *ce = &cat[idx[i]];
                int ry = BR_LIST_Y + r * BR_ROWH, rw = UI_W - 16, rh = BR_ROWH - 4, selrow = (i == csel);
                if (selrow) { ui_glow_round(8, ry, rw, rh, 7, UI_NEON, 3, 16);
                    ui_vgrad_round(8, ry, rw, rh, 7, TH_SEL, TH_SELLO);
                    ui_frame_round(8, ry, rw, rh, 7, UI_NEON, 1); }
                if (ce->is_zip) icon_folder(18, ry + 3, UI_NEONP); else icon_movie(18, ry + 3, UI_NEONC);
                int tx = 46, txr = UI_W - 16 - (ce->super ? 14 : 0), ty = ry + (rh - 8) / 2, tw = ui_text_w(1, ce->name);   /* (room for the S: the title stops before it) */
                u16 tc = selrow ? UI_WHITE : UI_INK;
                if (tw <= txr - tx) ui_text(tx, ty, 1, tc, ce->name);
                else if (selrow) ui_text_clipped(tx - g_mq_off, ty, 1, tc, ce->name, tx, txr);
                else ui_text_left_fit(tx, ty, 1, tc, ce->name, txr - tx);   /* cut with ".." (on a whole character) */
                if (ce->super) ui_text(UI_W - 18 - ui_text_w(1, "S"), ty, 1, UI_NEON, "S");
            }
            if (ni > BR_ROWS) { int th = BR_ROWS * BR_ROWH - 6, ty = BR_LIST_Y, maxs = ni - BR_ROWS;
                int hh = th * BR_ROWS / ni; if (hh < 12) hh = 12; int hy = ty + (th - hh) * cscroll / maxs;
                ui_fill_round(UI_W - 6, ty, 3, th, 1, TH_TRACK);
                ui_fill_round(UI_W - 6, hy, 3, hh, 1, UI_NEON); }
            const char *sm = sortmode == 0 ? "Sort: Title" : sortmode == 1 ? "Sort: Year" : "Sort: Date";
            ui_button(8, 210, 96, 26, "DOWNLOAD", 0, UI_NEON);
            ui_button(108, 210, 100, 26, sm, 0, UI_NEONC);
            ui_button(212, 210, 100, 26, "QUEUE", 0, UI_NEONP);
            if (s_qtoast_t > 0) {   /* "Queued (n)" toast on top of the list */
                ui_fill_round(70, 96, 180, 26, 8, UI_BG2);
                ui_frame_round(70, 96, 180, 26, 8, UI_NEON, 1);
                ui_text_center(UI_W / 2, 105, 1, UI_NEON, s_qtoast);
            }
            ui_present();
            draw_info_top(&cat[idx[csel]], phave ? poster : NULL);
            shown = csel; redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
        if (leave == 1 && cat_grouped(filt_cat)) {   /* B: parts -> seasons -> shows -> categories */
            for (;;) {
                if (!strcasecmp(filt_cat, "TV Shows") && filt_season > 0) {
                    if (catalog_pick_season(cat, nc, filt_group, &filt_season)) goto cb_rebuild;
                    filt_season = 0;   /* backed out of seasons -> the show picker */
                }
                if (!catalog_pick_group(cat, nc, filt_cat, filt_group, sizeof filt_group)) { s_pick_init = 0; break; }
                if (!strcasecmp(filt_cat, "TV Shows") && filt_group[0]) {
                    if (!catalog_pick_season(cat, nc, filt_group, &filt_season)) continue;   /* back to shows */
                } else filt_season = 0;
                goto cb_rebuild;
            }
        }
        if (leave == 2) break;   /* B in the list with no category level -> exit the catalog */
    }
    pw_stop();
    branding_show();   /* restore the 3D logo on the top screen */
    free(poster);
    free(pworker);
    free(idx);
    free(cat);
}

/* ================= Library: one flat, categorized view of every local movie ================= */
#define LIB_MAX   3000
#define LIB_CACHE "sdmc:/moflex_player/library.cache"
#define LIB_MAGIC 0x4C494242   /* 'LIB9' -- bump to invalidate old caches when CatEntry changes */
static CatEntry *g_lib = NULL;   /* every playable movie on the SD, with its .nfo metadata */
static int       g_lib_n = 0;

/* recurse the SD (skipping the hidden system folders), collecting .moflex / movie-.cia files */
/* TV episodes: a catalog match gives every episode of a show the SAME title, so the library showed
 * one name 10x with no way to tell episodes apart. If the filename carries an SxxEyy tag, display
 * the filename instead (it already reads "Show - S01e01 - Episode Title"); the show's poster,
 * category, and genres still come from the info. "(3D)" tags and the extension are stripped. */
static int has_episode_tag(const char *s) {
    for (const char *p = s; *p; p++)
        if ((*p == 's' || *p == 'S') && isdigit((unsigned char)p[1])) {
            const char *q = p + 1; while (isdigit((unsigned char)*q)) q++;
            if ((*q == 'e' || *q == 'E') && isdigit((unsigned char)q[1])) return 1;
        }
    return 0;
}
static void strip_3d_tags(char *s) {       /* drop every "(3D)" / "(S)" + collapse the gap */
    char *d = s;
    for (char *p = s; *p; ) {
        int skip = 0;
        if (p[0] == '(' && p[1] == '3' && (p[2] == 'D' || p[2] == 'd') && p[3] == ')') skip = 4;
        else if (p[0] == '(' && (p[1] == 'S' || p[1] == 's') && p[2] == ')') skip = 3;   /* SUPER marker */
        if (skip) {
            p += skip;
            if (d > s && d[-1] == ' ' && (*p == ' ' || *p == 0)) d--;
            continue;
        }
        *d++ = *p++;
    }
    *d = 0;
    while (d > s && d[-1] == ' ') *--d = 0;
}
static void lib_episode_name(CatEntry *c) {
    if (!has_episode_tag(c->fname)) return;
    snprintf(c->name, sizeof c->name, "%s", c->fname);
    strip_ext(c->name);
    strip_3d_tags(c->name);
}

/* ---- TV SHOW folders: a directory holding SxxEyy-tagged episodes is ONE library entry
 * (is_zip == 2, url = the folder). Picking it opens an episode list. ---- */
static const char *ep_tag_at(const char *s) {   /* pointer to the SxxEyy tag, or NULL */
    for (const char *p = s; *p; p++)
        if ((*p == 's' || *p == 'S') && isdigit((unsigned char)p[1])) {
            const char *q = p + 1; while (isdigit((unsigned char)*q)) q++;
            if ((*q == 'e' || *q == 'E') && isdigit((unsigned char)q[1])) return p;
        }
    return NULL;
}
static void show_name_from_dir(const char *dirpath, char *out, size_t cap) {
    size_t L = strlen(dirpath);
    while (L > 1 && dirpath[L - 1] == '/') L--;
    const char *b = dirpath;
    for (size_t i = 0; i < L; i++) if (dirpath[i] == '/') b = dirpath + i + 1;
    snprintf(out, cap, "%.*s", (int)(L - (size_t)(b - dirpath)), b);
    for (char *p = out; *p; p++)   /* cut a trailing " - Season ..." qualifier */
        if (p[0] == ' ' && p[1] == '-' && p[2] == ' ' && !strncasecmp(p + 3, "Season", 6)) { *p = 0; break; }
}
/* show name from an EPISODE FILENAME: everything before the SxxEyy tag, trimmed */
static void ep_show_prefix(const char *fname, char *out, size_t cap) {
    const char *tag = ep_tag_at(fname);
    if (!tag) { out[0] = 0; return; }
    size_t L = (size_t)(tag - fname);
    while (L > 0 && (fname[L - 1] == ' ' || fname[L - 1] == '-')) L--;
    if (L >= cap) L = cap - 1;
    memcpy(out, fname, L); out[L] = 0;
}
/* What an episode file is -- show, season, episode, title: the file's own info first (Studio 1.7+
 * stores it), the file name for whatever it leaves out. A file that once crashed a scan is never
 * opened: its name has to do. */
static int scan_skipped(const char *path);
static int ep_meta(const char *full, EpMeta *m) {
    if (scan_skipped(full)) return epmeta_from_name(full, m);
    return epmeta_get(full, m);
}
static int ep_meta_in(const char *dir, const char *fname, EpMeta *m) {
    char full[PATHLEN + NAMELEN];
    size_t L = strlen(dir);
    snprintf(full, sizeof full, "%s%s%s", dir, (L && dir[L - 1] == '/') ? "" : "/", fname);
    return ep_meta(full, m);
}

/* Add ONE show entry. name may be NULL (derive from the folder). url may be a real folder OR a
 * virtual "<folder>/<Show Name>" key when several shows share one folder. */
static void lib_add_show_named(const char *urlpath, const char *name, const CatEntry *src) {
    if (!g_lib || g_lib_n >= LIB_MAX) return;
    char url[PATHLEN + NAMELEN];
    snprintf(url, sizeof url, "%s", urlpath);
    size_t L = strlen(url);
    while (L > 1 && url[L - 1] == '/') url[--L] = 0;       /* stored WITHOUT trailing slash */
    for (int i = 0; i < g_lib_n; i++) if (!strcmp(g_lib[i].url, url)) return;   /* already listed */
    /* multiple season folders share one show name -> ONE entry (the episode picker combines them) */
    char newname[CAT_NAMELEN];
    if (name && name[0]) snprintf(newname, sizeof newname, "%s", name);
    else show_name_from_dir(url, newname, sizeof newname);
    for (int i = 0; i < g_lib_n; i++)
        if (g_lib[i].is_zip == 2 && (!strcasecmp(g_lib[i].name, newname) || epmeta_same_show(g_lib[i].name, newname))) return;
    CatEntry *c = &g_lib[g_lib_n];
    if (src) *c = *src;
    else { memset(c, 0, sizeof *c); movieinfo_load(url, c); }
    snprintf(c->url, sizeof c->url, "%s", url);
    const char *b = strrchr(url, '/'); b = b ? b + 1 : url;
    snprintf(c->fname, sizeof c->fname, "%s", b);
    snprintf(c->name, sizeof c->name, "%s", newname);
    if (!c->category[0] || !strcasecmp(c->category, "Uncategorized"))
        snprintf(c->category, sizeof c->category, "TV Shows");
    c->is_zip = 2;
    time_t now = time(NULL); struct tm *tmv = localtime(&now);
    if (tmv) strftime(c->date, sizeof c->date, "%Y-%m-%d", tmv);
    g_lib_n++;
}
static void lib_add_show(const char *dirpath, const CatEntry *src) { lib_add_show_named(dirpath, NULL, src); }
/* Group a folder's episodes by show-name prefix: ONE entry per SHOW, not per folder. A flat folder
 * holding many shows (e.g. "SHOWS/") gets one entry per show via a virtual "<dir>/<Show>" key; a
 * single-show folder keeps the REAL folder as its url so existing artwork/info keys stay valid. */
static void lib_add_shows_in_dir(const char *dir, const CatEntry *src) {
    static char pref[24][96]; int np = 0;   /* static: called from deep scan recursion */
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || !is_moflex(e->d_name)) continue;
        EpMeta em; if (!ep_meta_in(dir, e->d_name, &em)) continue;
        const char *pfx = em.show;
        if (!pfx[0]) continue;
        int found = 0;
        for (int i = 0; i < np && !found; i++) if (epmeta_same_show(pref[i], pfx)) found = 1;
        if (!found && np < 24) snprintf(pref[np++], sizeof pref[0], "%s", pfx);
    }
    closedir(d);
    if (np == 0) return;
    if (np == 1) { lib_add_show_named(dir, pref[0], src); return; }   /* real folder url, show-named */
    for (int i = 0; i < np; i++) {                                    /* several shows share this folder */
        char vurl[PATHLEN + NAMELEN];
        size_t L = strlen(dir);
        snprintf(vurl, sizeof vurl, "%s%s%s", dir, (L && dir[L - 1] == '/') ? "" : "/", pref[i]);
        lib_add_show_named(vurl, pref[i], src);
    }
}
static int epname_cmp(const void *a, const void *b) { return strcasecmp((const char *)a, (const char *)b); }
#define EP_MAX 100
static char s_epfile[EP_MAX][PATHLEN + NAMELEN];   /* full episode paths (may span season folders) */
static EpMeta s_epm[EP_MAX];                       /* what each one is (for order + labels) */
/* Tolerant collector: EVERY .moflex in the folder, no SxxEyy requirement. Last-resort fallback so
 * a show whose files are named "Show - 01.moflex" (miniseries without tags) still lists episodes
 * (name order; the picker labels fall back to the filename when there is no tag). */
static void ep_collect_dir_any(const char *dirpath, int *n) {
    DIR *d = opendir(dirpath);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && *n < EP_MAX) {
        if (e->d_name[0] == '.' || !is_moflex(e->d_name)) continue;
        snprintf(s_epfile[*n], sizeof s_epfile[0], "%s/%s", dirpath, e->d_name);
        ep_meta(s_epfile[*n], &s_epm[*n]); (*n)++;
    }
    closedir(d);
}
static void ep_collect_dir_named(const char *dirpath, const char *showname, int *n) {
    DIR *d = opendir(dirpath);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && *n < EP_MAX) {
        if (e->d_name[0] == '.' || !is_moflex(e->d_name)) continue;
        EpMeta em; if (!ep_meta_in(dirpath, e->d_name, &em)) continue;
        if (showname && showname[0] && !epmeta_same_show(em.show, showname)) continue;   /* only this show's (flat multi-show folders) */
        snprintf(s_epfile[*n], sizeof s_epfile[0], "%s/%s", dirpath, e->d_name);
        s_epm[*n] = em; (*n)++;
    }
    closedir(d);
}
/* Episode picker for a show: lists episodes from EVERY sibling season folder whose derived show
 * name matches (so "…Season 1…" and "…Season 2…" combine into one show).
 * 1 = picked (out set), 0 = backed out, -1 = no episodes found. */
/* Collect + sort all episode paths of a show into s_epfile. Returns the count. */
static int show_collect_eps(const char *showname, const char *url) {
    int n = 0;
    struct stat st;
    int real = (stat(url, &st) == 0 && S_ISDIR(st.st_mode));
    const char *sl = strrchr(url, '/');
    char parent[PATHLEN + NAMELEN];
    snprintf(parent, sizeof parent, "%.*s", sl ? (int)(sl - url + 1) : 0, url);   /* incl. '/' */
    if (real) {
        ep_collect_dir_named(url, showname, &n);
        if (n == 0) ep_collect_dir_named(url, NULL, &n);   /* folder-named show: take everything */
        DIR *pd = parent[0] ? opendir(parent) : NULL;      /* sibling season folders, same show */
        if (pd) {
            struct dirent *pe;
            while ((pe = readdir(pd)) && n < EP_MAX) {
                if (pe->d_name[0] == '.' || is_hidden_dir(pe->d_name)) continue;
                char cand[PATHLEN + NAMELEN];
                snprintf(cand, sizeof cand, "%s%s", parent, pe->d_name);
                if (!strcmp(cand, url)) continue;
                struct stat s2;
                if (stat(cand, &s2) || !S_ISDIR(s2.st_mode)) continue;
                /* the same show test the library uses to fold these folders into one entry: years,
                 * (3D)/(S) tags and punctuation don't count. A bare strcasecmp kept only the first
                 * of a season split over several zips ("... (3D) (S) - Season 1 - All Episodes -
                 * Part 2 of 4" vs the files' show name "... (1990)"): the library hid the other
                 * folders as the same show, then the episode list never took them back in. */
                char nm[NAMELEN]; show_name_from_dir(cand, nm, sizeof nm);
                if (strcasecmp(nm, showname) && !epmeta_same_show(nm, showname)) continue;
                ep_collect_dir_named(cand, NULL, &n);
            }
            closedir(pd);
        }
        if (n == 0) ep_collect_dir_any(url, &n);   /* no SxxEyy tags anywhere -> take every moflex */
    } else {
        /* virtual "<dir>/<Show>" key: the episodes sit flat in the parent, filtered by prefix */
        char pdir[PATHLEN + NAMELEN];
        snprintf(pdir, sizeof pdir, "%s", parent);
        size_t L = strlen(pdir); while (L > 1 && pdir[L - 1] == '/') pdir[--L] = 0;
        ep_collect_dir_named(pdir, showname, &n);
    }
    /* watch order: season, then episode (episode 0 before 1; season 0, the specials, last); the
     * file name breaks ties and orders files that carry no numbers at all */
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0; j--) {
            int c = (s_epm[j - 1].is_ep && s_epm[j].is_ep) ? epmeta_order(&s_epm[j - 1], &s_epm[j]) : 0;
            if (c == 0) c = epname_cmp(s_epfile[j - 1], s_epfile[j]);
            if (c <= 0) break;
            static char tp[PATHLEN + NAMELEN]; EpMeta tm;
            memcpy(tp, s_epfile[j], sizeof tp); memcpy(s_epfile[j], s_epfile[j - 1], sizeof tp); memcpy(s_epfile[j - 1], tp, sizeof tp);
            tm = s_epm[j]; s_epm[j] = s_epm[j - 1]; s_epm[j - 1] = tm;
        }
    return n;
}
static int show_first_episode(const CatEntry *e, char *out, int cap) {
    if (show_collect_eps(e->name, e->url) <= 0) return 0;
    snprintf(out, cap, "%s", s_epfile[0]);
    return 1;
}

/* The episode AFTER `path` in its own show, for playing a series straight through.
 * 1 = out holds the next episode's path, 0 = not an episode, or it was the last one.
 *
 * Deliberately built on the same collector the episode picker uses, so "next" means exactly
 * what the picker shows as next -- including episodes that live in a SIBLING season folder,
 * which is how S01e13 rolls into S02e01. */
static int next_episode_path(const char *path, char *out, int cap) {
    const char *sl = strrchr(path, '/');
    EpMeta em;
    if (!sl || !ep_meta(path, &em)) return 0;               /* a film has no "next" */
    char dir[PATHLEN + NAMELEN];
    snprintf(dir, sizeof dir, "%.*s", (int)(sl - path), path);
    char show[96];
    snprintf(show, sizeof show, "%s", em.show);
    /* Always a real string: show_collect_eps dereferences showname when it compares sibling
     * season folders, so NULL there is a crash. Empty is fine -- it just means "no prefix
     * filter", which is the right behaviour for a file named plainly "S01e01 - Title". */
    int n = show_collect_eps(show, dir);
    if (n <= 1) return 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(s_epfile[i], path)) continue;
        if (i + 1 >= n) return 0;                            /* that was the finale */
        snprintf(out, cap, "%s", s_epfile[i + 1]);
        return 1;
    }
    return 0;
}

/* Label for the up-next panel: the episode's own filename, minus the show prefix and the
 * extension, so it reads "S02e07 - Pride" rather than repeating the show name every time. */
static void next_episode_label(const char *path, char *out, size_t cap) {
    EpMeta em;
    if (ep_meta(path, &em)) { epmeta_label(&em, out, cap); return; }   /* "S02e07 - Pride" */
    const char *sl = strrchr(path, '/');
    const char *fn = sl ? sl + 1 : path;
    char show[96];
    ep_show_prefix(fn, show, sizeof show);
    size_t skip = strlen(show);
    if (skip && !strncasecmp(fn, show, skip)) {
        fn += skip;
        while (*fn == ' ' || *fn == '-') fn++;
    }
    snprintf(out, cap, "%s", fn);
    char *dot = strrchr(out, '.');
    if (dot && !strcasecmp(dot, ".moflex")) *dot = 0;
}

/* "UP NEXT" with a countdown: plays the next episode on its own after AUTONEXT_SECS, or
 * immediately on A. B stops, because B is always back. Returns 1 = play it, 0 = stop.
 *
 * A silent auto-advance is the wrong default on a handheld -- it keeps playing at 2am when
 * nobody is watching. A visible countdown you can stop costs one screen and no guessing. */
/* Season/episode numbers out of a SxxEyy tag. 1 = parsed. */
static int ep_numbers(const char *path, int *season, int *ep) {
    EpMeta em;
    if (!ep_meta(path, &em)) return 0;
    *season = em.season; *ep = em.episode;
    return 1;
}

/* Asked by the playback engines when a movie reaches its end: is this an episode with another
 * to follow? Only then do they hand control back (MOFLEX_EOF) instead of parking on the last
 * frame -- so films keep the stop-in-place behaviour exactly as before. */
static int autonext_has_next(const char *path) {
    char nxt[PATHLEN + NAMELEN];
    return next_episode_path(path, nxt, sizeof nxt);
}

#define AUTONEXT_SECS 5
static int next_episode_prompt(const char *curpath, const char *nextpath) {
    char label[NAMELEN];
    next_episode_label(nextpath, label, sizeof label);
    /* "Next" is the next episode PRESENT on the card, so a missing file is stepped over --
     * you cannot play what is not there. Stepping over it silently is what would confuse, so
     * name the gap and let the countdown be stopped. */
    char gap[64]; gap[0] = 0;
    { int cs, ce, ns, ne;
      if (ep_numbers(curpath, &cs, &ce) && ep_numbers(nextpath, &ns, &ne) &&
          ns == cs && ne > ce + 1) {
          if (ne == ce + 2) snprintf(gap, sizeof gap, "S%02de%02d is not on the card", cs, ce + 1);
          else              snprintf(gap, sizeof gap, "S%02de%02d-e%02d are not on the card",
                                     cs, ce + 1, ne - 1);
      } }
    int bw = 116, bh = 36, by = 158, x0 = 30, x1 = UI_W - 30 - bw;
    int sel = 0, tdown = 0, tx0 = 0, ty0 = 0;
    u64 t0 = osGetTime();
    int lastsec = -1;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), ku = hidKeysUp();
        if (k & KEY_LEFT || k & KEY_RIGHT) sel = !sel;
        if (k & KEY_A) return sel == 0;
        if (k & KEY_B) return 0;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { tdown = 1; tx0 = tp.px; ty0 = tp.py; }
        else if ((ku & KEY_TOUCH) && tdown) { tdown = 0;
            if (ty0 >= by && ty0 < by + bh) {
                if (tx0 >= x0 && tx0 < x0 + bw) return 1;
                if (tx0 >= x1 && tx0 < x1 + bw) return 0;
            }
        }
        int left = AUTONEXT_SECS - (int)((osGetTime() - t0) / 1000);
        if (left <= 0) return 1;
        if (left != lastsec) {                       /* redraw once a second, not every frame */
            lastsec = left;
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_center(UI_W / 2, 48, 2, UI_NEON, "UP NEXT");
            ui_text_fit(UI_W / 2, 88, 1, UI_INK, label, UI_W - 16);
            if (gap[0]) ui_text_fit(UI_W / 2, 104, 1, UI_RED, gap, UI_W - 16);
            char cd[48];
            snprintf(cd, sizeof cd, "Playing in %d...", left);
            ui_text_center(UI_W / 2, gap[0] ? 120 : 112, 1, UI_DIM, cd);
            int tw = (UI_W - 60) * left / AUTONEXT_SECS;      /* draining countdown bar */
            ui_fill_round(30, 130, UI_W - 60, 6, 3, UI_BG2);
            if (tw > 0) ui_fill_round(30, 130, tw, 6, 3, UI_NEON);
            ui_button(x0, by, bw, bh, "PLAY", sel == 0, UI_NEON);
            ui_button(x1, by, bw, bh, "STOP", sel == 1, UI_RED);
            ui_present();
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    return 0;
}

/* One episode's watch status: 2 watched, 1 in progress, 0 new. */
static int ep_status(const char *path) {
    if (moflex_watched(path)) return 2;
    return moflex_resume_get(path) > 0 ? 1 : 0;
}

/* Aggregate status for a whole show: all watched -> watched; anything touched -> in
 * progress; untouched -> new. -1 when the folder has no episodes. */
static int show_status(const char *showname, const char *url) {
    int n = show_collect_eps(showname, url);
    if (n <= 0) return -1;
    int w = 0, touched = 0;
    for (int i = 0; i < n; i++) { int st = ep_status(s_epfile[i]); if (st == 2) w++; if (st) touched = 1; }
    return (w == n) ? 2 : touched ? 1 : 0;
}

/* Top screen for the highlighted EPISODE. A SUPER MOFLEX episode carries its own title, synopsis
 * and air date in its trailer, so show those rather than repeating the series blurb for all
 * thirteen episodes -- importing on first sight, which is a local read of the file we are already
 * pointing at. Falls back to the show's own info when an episode has nothing of its own. */
static CatEntry s_ep_show;          /* the series entry, for the fallback */
static int s_ep_have_show;
static void ep_draw_top(int i) {
    if (i < 0 || i >= EP_MAX || !s_epfile[i][0]) {
        if (s_ep_have_show) draw_info_top(&s_ep_show, NULL);
        return;
    }
    const char *path = s_epfile[i];
    if (!movieinfo_have(path)) trailer_import_movieinfo(path);   /* silent, local, once */
    CatEntry meta;
    if (movieinfo_load(path, &meta)) {
        static u16 art[POSTER_W * POSTER_H];
        int have = movieinfo_poster(path, art, POSTER_W, POSTER_H);
        if (!have && s_ep_have_show) have = movieinfo_poster(s_ep_show.url, art, POSTER_W, POSTER_H);
        draw_info_top(&meta, have ? art : NULL);
    } else if (s_ep_have_show) {
        draw_info_top(&s_ep_show, NULL);                          /* nothing of its own: the series */
    }
}

static char s_ep_presel[PATHLEN + NAMELEN];   /* the episode show_pick_episode opens on (one call) */
static int show_pick_episode(const char *showname, const char *url, char *out, size_t cap) {
    static char eps[EP_MAX][64];
    static signed char epst[EP_MAX];
    int n = show_collect_eps(showname, url);
    if (n == 0) return -1;
    for (int i = 0; i < n; i++) {
        char nm[160];
        if (s_epm[i].is_ep) epmeta_label(&s_epm[i], nm, sizeof nm);   /* "S04e00 - Title" */
        else {
            const char *b = strrchr(s_epfile[i], '/'); b = b ? b + 1 : s_epfile[i];
            snprintf(nm, sizeof nm, "%s", b); strip_ext(nm); strip_3d_tags(nm);
        }
        snprintf(eps[i], 64, "%.63s", nm);
        epst[i] = (signed char)ep_status(s_epfile[i]);
    }
    s_pick_status = epst;   /* same watched badges as the library list */
    s_ep_have_show = 0;
    for (int i = 0; i < g_lib_n; i++)                             /* the series entry, for fallback */
        if (!strcmp(g_lib[i].url, url)) { s_ep_show = g_lib[i]; s_ep_have_show = 1; break; }
    s_pick_top = ep_draw_top;
    if (s_ep_presel[0]) {   /* back from an episode: open on it */
        for (int i = 0; i < n; i++) if (!strcmp(s_epfile[i], s_ep_presel)) { s_pick_init = i; break; }
        s_ep_presel[0] = 0;
    }
    int c = catalog_pick("EPISODES", showname, eps, n, 0, NULL);
    if (c < 0) return 0;
    snprintf(out, cap, "%s", s_epfile[c]);
    return 1;
}

static int s_scan_stop;   /* lid closed mid-scan -> abort cleanly (checked ~2x/s) */
static int s_scan_btn = 0;   /* set while the library scan's own screen is up (B may stop it) */
static int scan_should_stop(void) {
    static u64 last;
    u64 now = osGetTime();
    if (now - last >= 500) { last = now; if (dl_lid_closed()) s_scan_stop = 1; }
    if (s_scan_btn) { hidScanInput(); if (hidKeysDown() & KEY_B) s_scan_stop = 1; }   /* B = stop, cleanly */
    return s_scan_stop;
}
/* ---- scan crash recovery ------------------------------------------------------------------
 * A file the scan cannot survive (a corrupt CIA or trailer that crashes a parser) used to take
 * the app down on EVERY launch, and the only way out was skipping the scan and hunting for the
 * file by hand. This catches it with two SD operations per scan rather than one per file: a
 * marker written when a scan starts and removed when it ends. A marker still there at the next
 * scan means that scan died -- so the next one runs in RECOVERY, naming each file in the marker
 * just before opening it. Recovery dies on the same file (the walk order is stable), and the scan
 * after that reads the name, adds the file to the skip list and says so. A skipped file stays in
 * the library under its filename, so it can be deleted from the file manager, but no scan opens
 * it again -- unless it is REPLACED: entries carry the file's size, so a re-download of the same
 * name is a different file and gets opened normally. The per-file writes only ever happen in
 * that one recovery pass. */
#define SCAN_MARK "sdmc:/moflex_player/.scan_running"
#define SCAN_SKIP "sdmc:/moflex_player/scan_skip.txt"
#define SKIP_MAX  32
static char s_skip[SKIP_MAX][PATHLEN + NAMELEN];
static long long s_skip_sz[SKIP_MAX];                  /* the size it had when it crashed */
static int  s_skip_n = 0, s_skip_loaded = 0, s_scan_recovery = 0;
static long long file_size(const char *path) { struct stat st; return stat(path, &st) ? -1 : (long long)st.st_size; }
#define SKIP_VER "sdmc:/moflex_player/scan_skip.v2"
static void skip_load(void) {
    s_skip_n = 0; s_skip_loaded = 1;
    /* Before v2 the marker kept naming a file after it had been read safely, so whatever stopped a
     * recovery scan later (closing the app, a slow folder) was pinned on the last file opened --
     * usually an innocent CIA. Those entries can't be trusted: drop them once. */
    FILE *v = fopen(SKIP_VER, "rb");
    if (v) fclose(v);
    else { remove(SCAN_SKIP); v = fopen(SKIP_VER, "wb"); if (v) fclose(v); }
    FILE *f = fopen(SCAN_SKIP, "rb");
    if (!f) return;
    char line[PATHLEN + NAMELEN + 24];
    while (s_skip_n < SKIP_MAX && fgets(line, sizeof line, f)) {      /* "<size> <path>" */
        char *nl = strpbrk(line, "\r\n"); if (nl) *nl = 0;
        char *sp = strchr(line, ' ');
        if (!sp || !sp[1]) continue;
        s_skip_sz[s_skip_n] = atoll(line);
        snprintf(s_skip[s_skip_n], sizeof s_skip[0], "%s", sp + 1);
        s_skip_n++;
    }
    fclose(f);
}
static int scan_skipped(const char *path) {
    if (!s_skip_loaded) skip_load();
    for (int i = 0; i < s_skip_n; i++)
        if (!strcmp(s_skip[i], path)) return file_size(path) == s_skip_sz[i];   /* replaced -> try it */
    return 0;
}
/* recovery only: name the file about to be opened, so a crash inside it can be pinned on it */
static void scan_guard(const char *path) {
    if (!s_scan_recovery) return;
    FILE *f = fopen(SCAN_MARK, "wb");
    if (f) { fprintf(f, "R\n%s\n", path); fclose(f); }
}
/* ...and clear it again once the file has been read: a scan that dies AFTER this (closed from
 * HOME, powered off in a slow folder) is no file's fault, and must not blame the last one opened */
static void scan_guard_done(void) {
    if (!s_scan_recovery) return;
    FILE *f = fopen(SCAN_MARK, "wb");
    if (f) { fputs("R\n", f); fclose(f); }
}
static void scan_begin(void) {
    mkdir("sdmc:/moflex_player", 0777);
    s_scan_recovery = 0;
    FILE *f = fopen(SCAN_MARK, "rb");
    if (f) {                                             /* the last scan never finished */
        char kind[8] = "", path[PATHLEN + NAMELEN] = "";
        if (fgets(kind, sizeof kind, f) && fgets(path, sizeof path, f)) {
            char *nl = strpbrk(path, "\r\n"); if (nl) *nl = 0;
        }
        fclose(f);
        if (kind[0] == 'R' && path[0] && !scan_skipped(path)) {   /* recovery died IN this file */
            long long sz = file_size(path);
            FILE *s = fopen(SCAN_SKIP, "ab");
            if (s) { fprintf(s, "%lld %s\n", sz, path); fclose(s); }
            if (s_skip_n < SKIP_MAX) { s_skip_sz[s_skip_n] = sz; snprintf(s_skip[s_skip_n++], sizeof s_skip[0], "%s", path); }
            if (!cia_is_cia(path)) {   /* a CIA is skipped silently: most are games, never listed */
                const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
                char body[400];
                snprintf(body, sizeof body, "This file crashed the library scan,\nso it will be skipped from now on:\n\n%.120s\n\n"
                         "It may be corrupt. Delete it or\ndownload it again.", b);
                msg_screen("FILE SKIPPED", body);
            }
        } else s_scan_recovery = 1;                      /* died somewhere unknown: find where */
    }
    f = fopen(SCAN_MARK, "wb");
    if (f) { fputs(s_scan_recovery ? "R\n" : "N\n", f); fclose(f); }
}
static void scan_end(void) { remove(SCAN_MARK); s_scan_recovery = 0; }

static void lib_scan_dir(const char *dir, int depth) {
    if (g_lib_n >= LIB_MAX || depth > 8) return;
    DIR *d = opendir(dir);
    if (!d) return;
    int shows_done = 0;   /* episode grouping runs once per directory */
    struct dirent *e;
    while ((e = readdir(d)) && g_lib_n < LIB_MAX && !scan_should_stop()) {
        static u64 last_draw;   /* live progress on a clock, not per movie found: a big folder with
                                 * no movies in it used to leave the screen still, and looked frozen */
        u64 now = osGetTime();
        if (now - last_draw >= 250) {
            last_draw = now;
            ui_begin(GFX_BOTTOM); ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_center(UI_W / 2, 96, 2, UI_NEON, "Scanning...");
            char m[32]; snprintf(m, sizeof m, "%d found", g_lib_n);
            ui_text_center(UI_W / 2, 128, 1, UI_DIM, m);
            char pth[64]; int mc = (UI_W - 20) / 8;
            if ((int)strlen(dir) > mc) snprintf(pth, sizeof pth, "...%s", dir + strlen(dir) - (mc - 3));
            else snprintf(pth, sizeof pth, "%s", dir);
            ui_text_center(UI_W / 2, 148, 1, UI_DIM, pth);
            ui_text_center(UI_W / 2, 200, 1, UI_DIM, "B: stop (keeps your old library)"); ui_present();
            gfxFlushBuffers(); gfxSwapBuffers();
        }
        if (e->d_name[0] == '.') continue;
        char full[PATHLEN + NAMELEN];
        snprintf(full, sizeof full, "%s%s", dir, e->d_name);
        /* The listing already says file or folder (d_type). A stat() per entry -- each one a
         * search of its folder on FAT -- was the slow part, and only a movie needs one (its date). */
        int isdir;
        if (e->d_type != DT_UNKNOWN) isdir = (e->d_type == DT_DIR);
        else { struct stat sd; if (stat(full, &sd)) continue; isdir = S_ISDIR(sd.st_mode); }
        if (!isdir && !is_moflex(e->d_name)) continue;       /* not a video: nothing to look up */
        struct stat st;
        memset(&st, 0, sizeof st);
        if (!isdir && stat(full, &st)) continue;
        if (isdir) {
            if (scan_skip_dir(e->d_name)) continue;          /* 3DS / Nintendo / luma / our caches */
            char sub[PATHLEN];
            snprintf(sub, sizeof sub, "%s/", full);
            lib_scan_dir(sub, depth + 1);
        } else if (is_moflex(e->d_name)) {
            EpMeta em;
            if (ep_meta(full, &em)) {           /* TV episode -> grouped into a SHOW entry (even a
                                                * single loose episode at SD root gets its own show) */
                if (!shows_done) { lib_add_shows_in_dir(dir, NULL); shows_done = 1; }
                continue;
            }
            CatEntry *c = &g_lib[g_lib_n];
            if (scan_skipped(full)) {                        /* crashed a scan before: list it by
                                                               * name only, never open it */
                if (cia_is_cia(e->d_name)) continue;          /* ...unless a CIA: can't tell a game from a movie */
                memset(c, 0, sizeof *c); c->is3d = -1;
            } else {
                scan_guard(full);
                int game = cia_is_cia(e->d_name) && !cia_has_moflex(full);
                if (!game) movieinfo_load(full, c);           /* name/genres/category/year/is3d from .nfo, if any */
                scan_guard_done();
                if (game) continue;                           /* skip non-movie CIAs */
            }
            snprintf(c->url, sizeof c->url, "%s", full);      /* the path we play + the poster key */
            snprintf(c->fname, sizeof c->fname, "%s", e->d_name);
            if (!c->name[0]) { snprintf(c->name, sizeof c->name, "%s", e->d_name); strip_ext(c->name); }
            if (!c->category[0]) snprintf(c->category, sizeof c->category, "Uncategorized");   /* Get Info fills the real one */
            lib_episode_name(c);   /* loose episodes (SD root) display their filename */
            c->is_zip = 0;
            time_t mt = st.st_mtime; struct tm *tmv = localtime(&mt);
            if (tmv) strftime(c->date, sizeof c->date, "%Y-%m-%d", tmv);   /* file date -> "sort by date added" */
            g_lib_n++;
        }
    }
    closedir(d);
}

static int lib_normalize_shows(void) {   /* returns nonzero when it healed something (cheap, in-RAM) */
    int chg = 0;
    /* canonicalize urls (collapse '//') so the same file can't hide behind two spellings */
    for (int i = 0; i < g_lib_n; i++) {
        char *u = g_lib[i].url, *w = u; int prev = 0;
        for (char *r = u; *r; r++) {
            if (*r == '/' && prev) { chg = 1; continue; }
            prev = (*r == '/');
            *w++ = *r;
        }
        *w = 0;
    }
    /* (the ".srt.moflex" migration heal was removed -- the download sniffer no longer creates those
     * names, so there's nothing left to fix and no reason to walk the list for it.) */
    /* belt-and-braces: whatever code path touched the entries, a FOLDER url must always be a show
     * (is_zip 2, folder-derived name). Cheap: only non-media-named entries get the stat. */
    for (int i = 0; i < g_lib_n; i++) {
        if (g_lib[i].is_zip == 2 || is_moflex(g_lib[i].fname)) continue;
        struct stat st;
        if (stat(g_lib[i].url, &st)) continue;
        if (S_ISDIR(st.st_mode)) {
            g_lib[i].is_zip = 2; chg = 1;
            show_name_from_dir(g_lib[i].url, g_lib[i].name, sizeof g_lib[i].name);
            if (!strcasecmp(g_lib[i].category, "Uncategorized"))
                snprintf(g_lib[i].category, sizeof g_lib[i].category, "TV Shows");
        } else {
            /* a plain file that is not a playable video (e.g. a subtitle) -> not an entry */
            memmove(&g_lib[i], &g_lib[i + 1], (size_t)(g_lib_n - i - 1) * sizeof(CatEntry));
            g_lib_n--; i--; chg = 1;
        }
    }
    /* collapse duplicate show entries (one per show name; season folders combine in the picker) */
    for (int i = 0; i < g_lib_n; i++) {
        if (g_lib[i].is_zip != 2) continue;
        for (int j = g_lib_n - 1; j > i; j--) {
            if (g_lib[j].is_zip != 2 || strcasecmp(g_lib[j].name, g_lib[i].name)) continue;
            memmove(&g_lib[j], &g_lib[j + 1], (size_t)(g_lib_n - j - 1) * sizeof(CatEntry));
            g_lib_n--; chg = 1;
        }
    }
    /* drop duplicate file entries that point at the same path */
    for (int i = 0; i < g_lib_n; i++) {
        if (g_lib[i].is_zip == 2) continue;
        for (int j = g_lib_n - 1; j > i; j--) {
            if (g_lib[j].is_zip == 2 || strcasecmp(g_lib[j].url, g_lib[i].url)) continue;
            memmove(&g_lib[j], &g_lib[j + 1], (size_t)(g_lib_n - j - 1) * sizeof(CatEntry));
            g_lib_n--; chg = 1;
        }
    }
    return chg;
}
static void lib_save_cache(void) {
    lib_normalize_shows();                                   /* never persist a demoted show entry */
    mkdir("sdmc:/moflex_player", 0777);                       /* cache so later opens are instant */
    FILE *f = fopen(LIB_CACHE, "wb");
    if (f) { int magic = LIB_MAGIC; fwrite(&magic, sizeof magic, 1, f);
        fwrite(&g_lib_n, sizeof g_lib_n, 1, f); fwrite(g_lib, sizeof(CatEntry), g_lib_n, f); fclose(f); }
}

static int lib_load_cache_only(void);   /* defined with the library code below */
/* a file was renamed in place (FAT-illegal characters): keep its library entry attached */
static void lib_note_renamed(const char *oldpath, const char *newpath) {
    if (!g_lib) return;
    for (int i = 0; i < g_lib_n; i++)
        if (!strcmp(g_lib[i].url, oldpath)) {
            snprintf(g_lib[i].url, sizeof g_lib[i].url, "%s", newpath);
            const char *b = strrchr(newpath, '/'); b = b ? b + 1 : newpath;
            snprintf(g_lib[i].fname, sizeof g_lib[i].fname, "%s", b);
            lib_save_cache();
            return;
        }
}
static void lib_refresh_entry(int i);   /* defined below */
static void lib_rescan(void) {
    if (!g_lib) g_lib = (CatEntry *)malloc(sizeof(CatEntry) * LIB_MAX);
    if (!g_lib) return;
    int dl_was = s_dlw_active;   /* the scan and a download fight over the SD card: pause first
                                  * (same rule as playback), resume automatically after */
    if (dl_was) dlw_stop_wait();
    s_scan_stop = 0;
    g_lib_n = 0;
    ui_begin(GFX_BOTTOM); ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
    ui_text_center(UI_W / 2, 96, 2, UI_NEON, "Scanning...");
    ui_text_center(UI_W / 2, 128, 1, UI_DIM, "searching the SD card for movies"); ui_present();
    gfxFlushBuffers(); gfxSwapBuffers();
    scan_begin();                                 /* crash recovery: see scan_guard() */
    epmeta_cache_clear();                         /* files may have been re-saved since */
    s_scan_btn = 1;
    lib_scan_dir("sdmc:/", 0);
    s_scan_btn = 0;
    if (s_scan_stop) { g_lib_n = 0; lib_load_cache_only(); }   /* aborted -> keep the OLD library,
                                                                * never save a truncated cache */
    else {
        for (int i = 0; i < g_lib_n; i++) {
            if (scan_skipped(g_lib[i].url)) continue;   /* crashed a scan before: never open it */
            scan_guard(g_lib[i].url);                   /* (a show: the folder stands for its episode) */
            /* SUPER MOFLEX: import EVERYTHING from the file ONCE at scan (info, poster, tracks),
             * exactly like a website scrape -- afterward the library is self-sufficient and
             * nothing ever opens the moflex again for metadata. */
            g_lib[i].super = entry_super(&g_lib[i], g_lib[i].audio_langs, sizeof g_lib[i].audio_langs,
                                         g_lib[i].sub_langs, sizeof g_lib[i].sub_langs, NULL) ? 1 : 0;
            if (g_lib[i].super && !movieinfo_have(g_lib[i].url)) {
                char rep[PATHLEN + NAMELEN];
                if (g_lib[i].is_zip == 2) {
                    if (show_first_episode(&g_lib[i], rep, sizeof rep))
                        trailer_import_movieinfo_key(rep, g_lib[i].url, 1);   /* series info + poster */
                } else trailer_import_movieinfo(g_lib[i].url);
                /* pull the freshly-saved info into the entry, but keep super + langs (import cleared them) */
                int sup = g_lib[i].super;
                char au[48], sb[64];
                snprintf(au, sizeof au, "%s", g_lib[i].audio_langs);
                snprintf(sb, sizeof sb, "%s", g_lib[i].sub_langs);
                lib_refresh_entry(i);
                g_lib[i].super = sup;
                snprintf(g_lib[i].audio_langs, sizeof g_lib[i].audio_langs, "%s", au);
                snprintf(g_lib[i].sub_langs, sizeof g_lib[i].sub_langs, "%s", sb);
            }
            scan_guard_done();   /* done with this file */
        }
        lib_save_cache();
    }
    scan_end();                  /* finished or aborted on purpose: either way it did not crash */
    if (dl_was) dlw_start();     /* resume the queue (progress was kept) */
}

/* reload a library entry's metadata from its .nfo, preserving the path + file date */
static void lib_refresh_entry(int i) {
    if (i < 0 || i >= g_lib_n) return;
    CatEntry *ce = &g_lib[i];
    int was_show = (ce->is_zip == 2);   /* NEVER demote a show folder (this bug made shows unplayable) */
    char oldname[CAT_NAMELEN]; snprintf(oldname, sizeof oldname, "%s", ce->name);
    char path[CAT_URLLEN]; snprintf(path, sizeof path, "%s", ce->url);
    char date[12];         snprintf(date, sizeof date, "%s", ce->date);
    /* movieinfo_load overwrites the WHOLE entry, which drops the SUPER flag and the embedded
     * track languages -- they come from the file's trailer, not from any .nfo. The scan used to
     * save and restore them around this call and Get Info did not, so scraping a SUPER MOFLEX
     * silently lost its (S) until the next full rescan. Preserve them here so every caller is
     * covered, and re-probe when the entry has not been checked yet. */
    int  sup = ce->super;
    char au[sizeof ce->audio_langs], sb[sizeof ce->sub_langs];
    snprintf(au, sizeof au, "%s", ce->audio_langs);
    snprintf(sb, sizeof sb, "%s", ce->sub_langs);
    movieinfo_load(path, ce);
    snprintf(ce->url, sizeof ce->url, "%s", path);
    snprintf(ce->date, sizeof ce->date, "%s", date);
    ce->super = sup;
    snprintf(ce->audio_langs, sizeof ce->audio_langs, "%s", au);
    snprintf(ce->sub_langs, sizeof ce->sub_langs, "%s", sb);
    if (!ce->super)                                  /* never probed (or a brand-new entry) */
        ce->super = entry_super(ce, ce->audio_langs, sizeof ce->audio_langs,
                                ce->sub_langs, sizeof ce->sub_langs, NULL) ? 1 : 0;
    if (!ce->category[0]) snprintf(ce->category, sizeof ce->category, "Uncategorized");
    lib_episode_name(ce);
    if (was_show) {
        ce->is_zip = 2;
        snprintf(ce->name, sizeof ce->name, "%s", oldname);   /* show names come from episode prefixes */
        const char *b = strrchr(ce->url, '/'); b = b ? b + 1 : ce->url;
        snprintf(ce->fname, sizeof ce->fname, "%s", b);
        if (!strcasecmp(ce->category, "Uncategorized")) snprintf(ce->category, sizeof ce->category, "TV Shows");
    } else ce->is_zip = 0;
}

/* the category a library entry is shown under: "Moflex" (a format) folds into Uncategorized */
static const char *lib_disp_cat(const CatEntry *e) {
    return (e->category[0] && strcasecmp(e->category, "Moflex")) ? e->category : "Uncategorized";
}
/* distinct display-categories across the library (folding Moflex/empty into Uncategorized) */
static int lib_distinct_categories(char out[][32], int max) {
    int n = 0;
    for (int i = 0; i < g_lib_n && n < max; i++) {
        const char *cc = lib_disp_cat(&g_lib[i]);
        int dup = 0; for (int j = 0; j < n; j++) if (!strcasecmp(out[j], cc)) { dup = 1; break; }
        if (!dup) snprintf(out[n++], 32, "%s", cc);
    }
    return n;
}

static int lib_load_cache(void) {   /* cache-only: movie count, 0 if no valid cache (never scans) */
    if (g_lib_n > 0) return g_lib_n;                          /* already in RAM this session */
    if (!g_lib) g_lib = (CatEntry *)malloc(sizeof(CatEntry) * LIB_MAX);
    if (!g_lib) return 0;
    FILE *f = fopen(LIB_CACHE, "rb");
    if (f) { int magic = 0, n = 0;
        if (fread(&magic, sizeof magic, 1, f) == 1 && magic == LIB_MAGIC &&   /* stale/old cache -> rescan */
            fread(&n, sizeof n, 1, f) == 1 && n > 0 && n <= LIB_MAX &&
            (int)fread(g_lib, sizeof(CatEntry), n, f) == n) g_lib_n = n;
        fclose(f); }
    if (lib_normalize_shows()) lib_save_cache();   /* cheap in-RAM heal (dups/canonicalize) + persist */
    return g_lib_n;
}
static int lib_load(void) {   /* returns the movie count; loads the cache, else scans once */
    if (lib_load_cache() == 0) lib_rescan();
    return g_lib_n;
}

/* ---- startup new-movie detection: walk the SD with the same filters as the library scan and
 * collect movie files that aren't in the cached library (added via browser/PC/upload). ---- */
#define NEWLIST_MAX 64
static char (*s_newlist)[PATHLEN + NAMELEN];   /* first NEWLIST_MAX new paths (malloc'd for the check) */
static int  s_new_n;                           /* TOTAL new movies found (may exceed NEWLIST_MAX) */

static int lib_has_path(const char *full) {
    for (int i = 0; i < g_lib_n; i++) if (!strcmp(g_lib[i].url, full)) return 1;
    return 0;
}
/* Background detection runs on a worker thread while the UI may rescan the library, so it checks
 * coverage against a hash SNAPSHOT of the urls taken before the thread starts (never touches
 * g_lib concurrently). */
static u64 *s_dt_hash; static int s_dt_nh;
static volatile int s_dt_done = 0, s_dt_abort = 0, s_dt_consumed = 1;
static volatile int s_dt_pause = 0, s_dt_paused = 0;   /* suspend the SD walk during playback */
static u64 dt_fnv(const char *str) {
    u64 h = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *)str; *p; p++) { h ^= *p; h *= 1099511628211ull; }
    return h;
}
static int dt_covered(const char *full) {
    u64 h = dt_fnv(full);
    for (int i = 0; i < s_dt_nh; i++) if (s_dt_hash[i] == h) return 1;
    return 0;
}
__attribute__((unused)) static void lib_detect_dir(const char *dir, int depth) {
    if (depth > 8 || s_dt_abort) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        while (s_dt_pause && !s_dt_abort) { s_dt_paused = 1; svcSleepThread(50 * 1000 * 1000LL); }  /* park while a movie plays */
        s_dt_paused = 0;
        if (s_dt_abort) break;
        if (e->d_name[0] == '.') continue;
        char full[PATHLEN + NAMELEN];
        snprintf(full, sizeof full, "%s%s", dir, e->d_name);
        /* d_type avoids a stat() per entry (the slow part of the walk on FAT) */
        int isdir;
        if (e->d_type != DT_UNKNOWN) isdir = (e->d_type == DT_DIR);
        else { struct stat st; if (stat(full, &st)) continue; isdir = S_ISDIR(st.st_mode); }
        if (isdir) {
            if (scan_skip_dir(e->d_name)) continue;
            char sub[PATHLEN];
            snprintf(sub, sizeof sub, "%s/", full);
            lib_detect_dir(sub, depth + 1);
        } else if (is_moflex(e->d_name)) {
            if (has_episode_tag(e->d_name) && depth > 0) {   /* episode: its SHOW is the unit */
                char parent[PATHLEN + NAMELEN];
                snprintf(parent, sizeof parent, "%s", dir);
                size_t pl = strlen(parent); while (pl > 1 && parent[pl - 1] == '/') parent[--pl] = 0;
                if (dt_covered(parent)) continue;            /* single-show folder already listed */
                char pfx[96]; ep_show_prefix(e->d_name, pfx, sizeof pfx);
                if (pfx[0]) {                                /* flat multi-show folder: check the
                                                                virtual "<dir>/<Show>" entry too --
                                                                without this the same episodes were
                                                                flagged "new" on every startup */
                    char vurl[PATHLEN + NAMELEN];
                    snprintf(vurl, sizeof vurl, "%s/%s", parent, pfx);
                    if (dt_covered(vurl)) continue;
                    /* libraries since 61121 key a show by its tidied name ("Show (2009)") or the
                     * name the episode's own info gives -- the file is opened only when neither
                     * name is known, so the startup check stays a directory walk */
                    EpMeta nm; epmeta_from_name(e->d_name, &nm);
                    snprintf(vurl, sizeof vurl, "%s/%s", parent, nm.show);
                    if (nm.show[0] && dt_covered(vurl)) continue;
                    EpMeta fm;
                    if (!scan_skipped(full) && epmeta_get(full, &fm) && fm.show[0]) {
                        snprintf(vurl, sizeof vurl, "%s/%s", parent, fm.show);
                        if (dt_covered(vurl)) continue;
                    }
                }
                int dup = 0;                                 /* count each new show folder once */
                int tracked = s_new_n < NEWLIST_MAX ? s_new_n : NEWLIST_MAX;
                for (int i = 0; i < tracked && !dup; i++) if (!strcmp(s_newlist[i], parent)) dup = 1;
                if (dup) continue;
                if (s_newlist && s_new_n < NEWLIST_MAX) snprintf(s_newlist[s_new_n], sizeof s_newlist[0], "%s", parent);
                s_new_n++;
                continue;
            }
            if (dt_covered(full)) continue;                                /* cheap hash check first */
            if (scan_skipped(full)) continue;                              /* crashed a scan: never open */
            if (depth > 0) {                                               /* an episode its own info names
                                                                              (renamed, no SxxEyy) in a
                                                                              show folder we list: not new */
                char parent[PATHLEN + NAMELEN];
                snprintf(parent, sizeof parent, "%s", dir);
                size_t pl = strlen(parent); while (pl > 1 && parent[pl - 1] == '/') parent[--pl] = 0;
                EpMeta fm;
                if (dt_covered(parent) && epmeta_get(full, &fm)) continue;
            }
            if (cia_is_cia(e->d_name) && !cia_has_moflex(full)) continue;  /* open only NEW CIAs */
            if (s_newlist && s_new_n < NEWLIST_MAX) snprintf(s_newlist[s_new_n], sizeof s_newlist[0], "%s", full);
            s_new_n++;
        }
    }
    closedir(d);
}

/* Append the detected new files straight into the library (no second SD walk). */
static void lib_add_new(void) {
    int tracked = s_new_n < NEWLIST_MAX ? s_new_n : NEWLIST_MAX;
    for (int i = 0; i < tracked && g_lib_n < LIB_MAX; i++) {
        const char *full = s_newlist[i];
        struct stat stq;
        if (!stat(full, &stq) && S_ISDIR(stq.st_mode)) { lib_add_shows_in_dir(full, NULL); continue; }   /* new show folder(s) */
        const char *b = strrchr(full, '/'); b = b ? b + 1 : full;
        { EpMeta em;                                      /* an episode (its own info says so): its show */
          if (ep_meta(full, &em)) {
              char dir[PATHLEN + NAMELEN]; snprintf(dir, sizeof dir, "%.*s", (int)(b - full), full);
              lib_add_shows_in_dir(dir, NULL); continue;
          } }
        CatEntry *c = &g_lib[g_lib_n];
        movieinfo_load(full, c);                          /* .nfo if it already has one */
        snprintf(c->url, sizeof c->url, "%s", full);
        snprintf(c->fname, sizeof c->fname, "%s", b);
        if (!c->name[0]) { snprintf(c->name, sizeof c->name, "%s", b); strip_ext(c->name); }
        if (!c->category[0]) snprintf(c->category, sizeof c->category, "Uncategorized");
        lib_episode_name(c);
        c->is_zip = 0;
        struct stat st;
        if (!stat(full, &st)) { time_t mt = st.st_mtime; struct tm *tmv = localtime(&mt);
            if (tmv) strftime(c->date, sizeof c->date, "%Y-%m-%d", tmv); }
        g_lib_n++;
    }
    lib_save_cache();
}

/* load the library cache into RAM if present, WITHOUT falling back to a full SD scan */
static int lib_load_cache_only(void) {
    if (g_lib_n > 0) return g_lib_n;
    if (!g_lib) g_lib = (CatEntry *)malloc(sizeof(CatEntry) * LIB_MAX);
    if (!g_lib) return 0;
    FILE *f = fopen(LIB_CACHE, "rb");
    if (f) { int magic = 0, n = 0;
        if (fread(&magic, sizeof magic, 1, f) == 1 && magic == LIB_MAGIC &&
            fread(&n, sizeof n, 1, f) == 1 && n > 0 && n <= LIB_MAX &&
            (int)fread(g_lib, sizeof(CatEntry), n, f) == n) g_lib_n = n;
        fclose(f); }
    if (lib_normalize_shows()) lib_save_cache();   /* same cheap heal -- this loader can fill RAM first */
    return g_lib_n;
}

/* Is a file with this name already in the library? (guards against re-downloading.) */
static int lib_has_file(const char *fname) {
    if (!fname || !fname[0]) return 0;
    if (g_lib_n == 0) lib_load_cache_only();
    for (int i = 0; i < g_lib_n; i++) {
        if (g_lib[i].is_zip == 2) continue;   /* shows are folders, not single files */
        if (!strcasecmp(g_lib[i].fname, fname)) return 1;
    }
    return 0;
}

/* Add (or update) a just-downloaded catalog movie in the library so it shows immediately
 * with its info + poster -- no rescan needed. Skips if no library exists yet (the file has a
 * .nfo, so the first library scan will include it correctly). */
static void lib_add_downloaded(const char *path, const CatEntry *src) {
    if (!is_moflex(path)) return;   /* companions (subs, art, nfo) stay on the SD but are not entries */
    if (g_lib_n == 0) { lib_load_cache_only(); if (g_lib_n == 0) return; }  /* no cache -> leave to scan */
    if (!g_lib) return;
    int at = -1;
    for (int i = 0; i < g_lib_n; i++) if (!strcmp(g_lib[i].url, path)) { at = i; break; }  /* re-download */
    if (at < 0) { if (g_lib_n >= LIB_MAX) return; at = g_lib_n++; }
    CatEntry *c = &g_lib[at];
    *c = *src;                                          /* title/genres/category/year/runtime/is3d/desc/art */
    snprintf(c->url, sizeof c->url, "%s", path);        /* local path we play + poster key */
    const char *bn = strrchr(path, '/'); bn = bn ? bn + 1 : path;
    snprintf(c->fname, sizeof c->fname, "%s", bn);
    const char *title = src->title[0] ? src->title : src->name;
    if (title[0]) snprintf(c->name, sizeof c->name, "%s", title);
    else { snprintf(c->name, sizeof c->name, "%s", bn); strip_ext(c->name); }
    if (!c->category[0]) snprintf(c->category, sizeof c->category, "Uncategorized");
    lib_episode_name(c);
    c->is_zip = 0;
    time_t now = time(NULL); struct tm *tmv = localtime(&now);
    if (tmv) strftime(c->date, sizeof c->date, "%Y-%m-%d", tmv);
    lib_save_cache();
}

/* A file that appeared on the card by itself (a Wi-Fi upload): add it to the library and fill in
 * what we can WITHOUT the user having to find it and press Get Info. A SUPER MOFLEX carries its
 * own info, so that costs one local read; anything else falls back to the catalog scrape that
 * Get Info would have run. Returns the library index, or -1. */
static int lib_add_local(const char *path) {
    if (!is_moflex(path)) return -1;
    if (g_lib_n == 0) { lib_load_cache_only(); if (g_lib_n == 0) return -1; }  /* no library yet ->
                                                                               * the first scan gets it */
    if (!g_lib) return -1;
    int at = -1;
    for (int i = 0; i < g_lib_n; i++) if (!strcmp(g_lib[i].url, path)) { at = i; break; }
    if (at < 0) {
        if (g_lib_n >= LIB_MAX) return -1;
        at = g_lib_n++;
        CatEntry *c = &g_lib[at];
        memset(c, 0, sizeof *c);
        snprintf(c->url, sizeof c->url, "%s", path);
        const char *bn = strrchr(path, '/'); bn = bn ? bn + 1 : path;
        snprintf(c->fname, sizeof c->fname, "%s", bn);
        snprintf(c->name, sizeof c->name, "%s", bn); strip_ext(c->name);
        c->is3d = -1;                                     /* unknown: guessed from the name */
        time_t now = time(NULL); struct tm *tmv = localtime(&now);
        if (tmv) strftime(c->date, sizeof c->date, "%Y-%m-%d", tmv);
    }
    CatEntry *e = &g_lib[at];
    char au[48], sb[64];
    if (entry_super(e, au, sizeof au, sb, sizeof sb, NULL)) {   /* self-describing: no network */
        e->super = 1;
        snprintf(e->audio_langs, sizeof e->audio_langs, "%s", au);
        snprintf(e->sub_langs, sizeof e->sub_langs, "%s", sb);
        if (trailer_import_movieinfo(e->url)) lib_refresh_entry(at);
    } else if (!movieinfo_have(e->url)) {
        if (scrape_one(e->url) > 0) lib_refresh_entry(at);      /* the same lookup Get Info does */
    } else lib_refresh_entry(at);
    if (!e->category[0]) snprintf(e->category, sizeof e->category, "Uncategorized");
    lib_episode_name(e);
    lib_save_cache();
    return at;
}

/* After a zip extracts: put its contents in the library. Episode-tagged folders become ONE show
 * entry (with the catalog's info + poster saved against the folder); plain movies add normally. */
static void lib_add_extracted_dir(const char *dir, const CatEntry *src, int depth) {
    if (depth > 4) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e; int eps = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char full[PATHLEN + NAMELEN];
        snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st)) continue;
        if (S_ISDIR(st.st_mode)) lib_add_extracted_dir(full, src, depth + 1);
        else if (is_moflex(e->d_name)) {
            EpMeta em;
            if (ep_meta(full, &em)) eps++;
            else if (src) lib_add_downloaded(full, src);
            else { CatEntry blank; memset(&blank, 0, sizeof blank); lib_add_downloaded(full, &blank); }
        }
    }
    closedir(d);
    if (eps) {
        lib_add_shows_in_dir(dir, src);
        if (src) {   /* persist the show's info (+ poster if fetchable) against the folder path */
            char url[PATHLEN + NAMELEN]; snprintf(url, sizeof url, "%s", dir);
            size_t L = strlen(url); while (L > 1 && url[L - 1] == '/') url[--L] = 0;
            u16 *pb = (u16 *)malloc((size_t)POSTER_W * POSTER_H * sizeof(u16));
            int phave = pb && src->art[0] && poster_get(src->art, src->fname, pb, POSTER_W, POSTER_H);
            movieinfo_save(url, src, phave ? pb : NULL, POSTER_W, POSTER_H);
            free(pb);
        }
    }
}
static void lib_add_extracted(const char *folder, const CatEntry *src) {
    if (g_lib_n == 0) lib_load_cache_only();   /* make sure the cache is in RAM first */
    if (!g_lib) return;
    lib_add_extracted_dir(folder, src, 0);
    lib_save_cache();
}

/* ---- the scrollable movie list for one category/genre filter ----
 * returns LL_BACK (back a level), LL_PLAY (out[] set), or LL_RESCAN (X). */
enum { LL_BACK = 0, LL_PLAY = 1, LL_RESCAN = 2 };
static char s_lib_search[64] = "";   /* active library search query ("" = off) */
static char s_lib_last_cat[32] = "", s_lib_last_genre[32] = "";   /* filters of the last list shown */
static int  s_lib_reopen_ep;                                     /* lib_resume_list: reopen the played episode's show */
static char s_lib_presel[PATHLEN + NAMELEN] = "";                 /* highlight this url on next list open */
static int lib_idxbuf[LIB_MAX];

/* watch status per entry: 0 new, 1 in progress, 2 watched, -1 none (shows). Cached per list
 * visit -- the resume check opens a file, so it runs once per entry, not per redraw. */
static u8 s_vs[LIB_MAX];
/* Aggregate watched status of a CIA's embedded videos: all watched -> watched;
 * any watched/started -> in progress; none -> new. -1 if it has no playable video. */
static int cia_status(const char *path) {
    CiaMoflex list[64];
    int nc = cia_list_moflex(path, list, 64);
    if (nc <= 0) return -1;
    int w = 0, touched = 0;
    for (int i = 0; i < nc; i++) {
        int st = moflex_watched_at(path, list[i].off) ? 2
               : moflex_resume_at(path, list[i].off) > 0 ? 1 : 0;
        if (st == 2) w++;
        if (st) touched = 1;
    }
    return (w == nc) ? 2 : touched ? 1 : 0;
}
static int vid_status(int li) {
    if (s_vs[li] != 0xFF) return (int)s_vs[li] - 1;
    const CatEntry *e = &g_lib[li];
    int st;
    if (e->is_zip == 2) st = show_status(e->name, e->url);   /* aggregate of the episodes */
    else if (cia_is_cia(e->fname)) st = cia_status(e->url);  /* aggregate of the embedded videos */
    else if (moflex_watched(e->url)) st = 2;
    else if (moflex_resume_get(e->url) > 0) st = 1;
    else st = 0;
    s_vs[li] = (u8)(st + 1);
    return st;
}
static void draw_status(int x, int y, int st) {
    if (st == 2) {          /* watched: green check */
        u16 g = UI_RGB(70, 220, 110);
        for (int i = 0; i < 3; i++) ui_px(x + i, y + 4 + i, g), ui_px(x + i, y + 5 + i, g);
        for (int i = 0; i < 5; i++) ui_px(x + 3 + i, y + 6 - i, g), ui_px(x + 3 + i, y + 7 - i, g);
    } else if (st == 1) {   /* in progress: orange half-filled box */
        u16 o = UI_RGB(255, 170, 60);
        ui_frame_round(x, y, 9, 9, 2, o, 1);
        ui_fill(x + 1, y + 1, 4, 7, o);
    } else if (st == 0) {   /* new: small cyan dot */
        ui_fill_round(x + 2, y + 2, 5, 5, 2, UI_RGB(80, 200, 255));
    }
}

/* A library row's poster. A TV show's own art is keyed by its folder -- or, when several shows share
 * one folder, by the show's name -- so art made for the folder stopped showing the moment a second
 * show joined it, while each episode (keyed by its own file) still had its picture. A show with
 * nothing under its own key now borrows its first episode's poster. */
static int lib_entry_poster(const CatEntry *e, u16 *poster) {
    if (movieinfo_poster(e->url, poster, POSTER_W, POSTER_H)) return 1;
    if (e->is_zip != 2) return 0;
    char ep[PATHLEN + NAMELEN];
    if (!show_first_episode(e, ep, sizeof ep)) return 0;
    if (!movieinfo_have(ep)) trailer_import_movieinfo(ep);   /* a SUPER MOFLEX carries its own (local read) */
    return movieinfo_poster(ep, poster, POSTER_W, POSTER_H);
}
static int library_list(const char *filt_cat, const char *filt_genre, u16 *poster, int *sortmode, char *out, size_t cap) {
    /* remember where we are so BACK from the player can reopen this exact list */
    snprintf(s_lib_last_cat, sizeof s_lib_last_cat, "%s", filt_cat);
    snprintf(s_lib_last_genre, sizeof s_lib_last_genre, "%s", filt_genre);
ll_rebuild:;   /* X-search inside the list jumps back here with s_lib_search set */
    memset(s_vs, 0xFF, sizeof s_vs);
    int *idx = lib_idxbuf, ni = 0;
    int super_only = !strcmp(filt_genre, "\x01SUPER");
    for (int i = 0; i < g_lib_n; i++) {
        if (filt_cat[0] && strcasecmp(lib_disp_cat(&g_lib[i]), filt_cat)) continue;
        if (super_only) { if (!g_lib[i].super) continue; }
        else if (filt_genre[0] && !genre_match(g_lib[i].genres, filt_genre)) continue;
        if (s_lib_search[0] && !ci_contains(g_lib[i].name, s_lib_search)) continue;   /* search box */
        idx[ni++] = i;
    }
    if (ni == 0) {
#ifdef SOLO_PLAYER
        msg_screen("VIDEOS", s_lib_search[0] ? "No videos match that search." : "Nothing here.");
#else
        msg_screen("LIBRARY", s_lib_search[0] ? "No videos match that search." : "Nothing here.");
#endif
        if (s_lib_search[0]) { s_lib_search[0] = 0; goto ll_rebuild; }   /* back to the unfiltered list */
        return LL_BACK;
    }
    g_scat = g_lib; g_smode = *sortmode; qsort(idx, ni, sizeof(int), idx_cmp);

    int csel = 0, cscroll = 0, redraw = 1, hfu = 0, hfd = 0, reopen_ep = 0;
    if (s_lib_presel[0]) {   /* BACK from the player: highlight the movie that was playing */
        for (int i = 0; i < ni; i++) {
            CatEntry *e = &g_lib[idx[i]];
            size_t ul = strlen(e->url);
            if (!strcmp(e->url, s_lib_presel)) { csel = i; break; }
            if (e->is_zip == 2 && !strncmp(s_lib_presel, e->url, ul) && s_lib_presel[ul] == '/') {   /* the SHOW of a played episode */
                csel = i;
                if (s_lib_reopen_ep) { reopen_ep = 1; snprintf(s_ep_presel, sizeof s_ep_presel, "%s", s_lib_presel); }
                break;
            }
        }
        s_lib_presel[0] = 0;   /* one-shot (the follow logic scrolls it into view) */
    }
    s_lib_reopen_ep = 0;
    int shown = -1, phave = 0, settle = 0;
    int td = 0, tx0 = 0, ty0 = 0, tsc0 = 0, tmv = 0, tbar = 0, result = -1, marq_off = 0;
    Fling fl = {0};
    while (aptMainLoop() && result < 0) {
        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld(), ku = hidKeysUp();
        if ((k & KEY_B) || go_home(k)) { result = LL_BACK; break; }
        int play = 0, info = 0;
        if (reopen_ep) { reopen_ep = 0; play = 1; }   /* back from an episode: straight into its show's episode list */
        /* the d-pad moves through the list; the circle pad scrolls the description (desc_scroll_input) */
        if (nav_repeat(k, kh, KEY_DDOWN, &hfd)) { if (csel < ni - 1) csel++; redraw = 1; }   /* (KEY_DOWN/UP include the circle pad) */
        if (nav_repeat(k, kh, KEY_DUP, &hfu))   { if (csel > 0) csel--; redraw = 1; }
        if (desc_scroll_input(k)) redraw = 1;
        if (k & KEY_RIGHT) { csel += BR_ROWS; if (csel > ni - 1) csel = ni - 1; redraw = 1; }
        if (k & KEY_LEFT)  { csel -= BR_ROWS; if (csel < 0) csel = 0; redraw = 1; }
        if (k & KEY_R) { char cc = firstc(g_lib[idx[csel]].name); int i = csel;
            while (i < ni && firstc(g_lib[idx[i]].name) == cc) i++; if (i < ni) csel = i; redraw = 1; }
        if (k & KEY_L) { int i = csel; char cc = firstc(g_lib[idx[i]].name);
            while (i > 0 && firstc(g_lib[idx[i - 1]].name) == cc) i--;
            if (i == csel && i > 0) { i--; char p = firstc(g_lib[idx[i]].name);
                while (i > 0 && firstc(g_lib[idx[i - 1]].name) == p) i--; }
            csel = i; redraw = 1; }
        if (k & KEY_A) play = 1;
        if (k & KEY_X) {   /* search WITHIN this view (whatever category/genre is filtered) */
            char q[64];
            if (kbd_text("Search", q, sizeof q)) { snprintf(s_lib_search, sizeof s_lib_search, "%s", q); goto ll_rebuild; }
            redraw = 1;
        }
        if (k & KEY_Y) { *sortmode = (*sortmode + 1) % 4; g_smode = *sortmode;
            qsort(idx, ni, sizeof(int), idx_cmp); csel = 0; cscroll = 0; shown = -1; redraw = 1; }
        if (csel < cscroll) cscroll = csel;
        if (csel >= cscroll + BR_ROWS) cscroll = csel - BR_ROWS + 1;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { td = 1; tx0 = tp.px; ty0 = tp.py; tsc0 = cscroll; tmv = fling_down(&fl, tp.py); tbar = (tp.px >= UI_W - 14 && tp.py >= BR_LIST_Y && tp.py < 206); }
        else if ((kh & KEY_TOUCH) && td) {
            int maxs = ni > BR_ROWS ? ni - BR_ROWS : 0;
            if (tbar) { int th = BR_ROWS * BR_ROWH - 6, rel = tp.py - BR_LIST_Y; if (rel < 0) rel = 0; if (rel > th) rel = th;
                int ns = th ? maxs * rel / th : 0; if (ns != cscroll) { cscroll = ns; csel = cscroll; redraw = 1; } tmv = 1;
            } else { int dy = tp.py - ty0; if (dy > 6 || dy < -6) tmv = 1; fling_drag(&fl, tp.py);
                if (tmv && maxs) { int ns = tsc0 - dy / BR_ROWH; if (ns < 0) ns = 0; if (ns > maxs) ns = maxs;
                    if (ns != cscroll) { cscroll = ns; KEEP_IN_VIEW(csel, cscroll, BR_ROWS, ni); redraw = 1; } } }
        } else if ((ku & KEY_TOUCH) && td) { td = 0; fling_up(&fl, tmv && !tbar);
            if (!tmv) {
                if (ty0 >= 210 && ty0 < 236) {               /* PLAY / INFO / SORT */
                    if (tx0 < 104) play = 1;
                    else if (tx0 < 208) info = 1;
                    else { *sortmode = (*sortmode + 1) % 4; g_smode = *sortmode;
                        qsort(idx, ni, sizeof(int), idx_cmp); csel = 0; cscroll = 0; shown = -1; redraw = 1; }
                } else if (ty0 >= BR_LIST_Y) { int i = cscroll + (ty0 - BR_LIST_Y) / BR_ROWH;
                    if (i >= 0 && i < ni && i < cscroll + BR_ROWS) {
                        if (i == csel) play = 1; else { csel = i; redraw = 1; } }   /* tap to select, tap again to play */
                }
            }
        }
        if (ni > BR_ROWS && fling_step(&fl, k, kh, &cscroll, ni - BR_ROWS, BR_ROWH)) { KEEP_IN_VIEW(csel, cscroll, BR_ROWS, ni); redraw = 1; }
        if (result >= 0) break;
        if (play) {
            CatEntry *pe = &g_lib[idx[csel]];
            struct stat pst;   /* robust: treat ANY directory entry as a show, however it was created */
            int is_show = pe->is_zip == 2 || (!stat(pe->url, &pst) && S_ISDIR(pst.st_mode));
            if (is_show) {     /* a TV show: open the episode list inside its folder */
                int pr = show_pick_episode(pe->name, pe->url, out, cap);
                if (pr == 1) { result = LL_PLAY; break; }
                if (pr < 0) msg_screen("EPISODES", "No episodes found in\nthis show's folder.");
                redraw = 1;    /* backed out of the episode list -> stay on the library list */
            } else { snprintf(out, cap, "%s", pe->url); result = LL_PLAY; break; }
        }
#ifdef SOLO_PLAYER
        if (info) { result = LL_BACK; break; }                   /* EXIT: the solo loop asks */
#else
        if (info) { lib_getinfo_menu(idx, ni, csel); shown = -1; redraw = 1; }   /* This / All-missing */
#endif
        if (csel != shown) { redraw = 1; phave = 0; settle = 0;
                             g_desc_scroll = 0; }   /* moved -> reload poster, rewind the blurb */
        /* Don't hit the SD for a poster while scrolling: a no-artwork ("Uncategorized") item
         * costs 3 failed FAT lookups (.p565/.jpg/.png) that would stall a held scroll. Load
         * only once the list has settled and no nav key is held / no drag is in progress. */
        int scrolling = (kh & (NAV_UP | NAV_DOWN)) || td;
        if (!scrolling && phave == 0 && ++settle >= 4) {
            phave = (poster && lib_entry_poster(&g_lib[idx[csel]], poster)) ? 1 : 2;
            redraw = 1;
        }
        {   /* reveal-then-reset marquee of the selected title */
            int nr = 0, avail = (UI_W - 16) - 46 - (g_lib[idx[csel]].year > 0 ? 40 : 0);
            marq_off = (csel >= cscroll && csel < cscroll + BR_ROWS)
                     ? marquee_off(csel, ui_text_w(1, g_lib[idx[csel]].name), avail, &nr) : 0;
            if (nr) redraw = 1;
        }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
#ifdef SOLO_PLAYER   /* a film's own app: its videos, always all of them */
            ui_text(10, 8, 2, UI_NEON, "VIDEOS");
#else
            ui_text(10, 8, 2, UI_NEON, "LIBRARY");
#endif
            char hdr[24]; snprintf(hdr, sizeof hdr, "%d / %d", csel + 1, ni);
            ui_text(UI_W - (int)strlen(hdr) * 8 - 10, 12, 1, UI_NEONP, hdr);
            const char *fg = !strcmp(filt_genre, "\x01SUPER") ? "SUPER MOFLEX" : filt_genre;
        char sh[80]; snprintf(sh, sizeof sh, "%s%s%s", filt_cat[0] ? filt_cat : "All", fg[0] ? " / " : "", fg);
#ifdef SOLO_PLAYER
            if (s_lib_search[0]) snprintf(sh, sizeof sh, "Search: %s", s_lib_search);   /* (else nothing to say) */
            else sh[0] = 0;
#endif
            if (sh[0]) ui_text_left_fit(10, 30, 1, UI_NEONC, sh, UI_W - 20);
            ui_fill_round(8, 42, UI_W - 16, 1, 0, TH_LINE);
            for (int r = 0; r < BR_ROWS; r++) { int i = cscroll + r; if (i >= ni) break;
                const CatEntry *ce = &g_lib[idx[i]];
                int ry = BR_LIST_Y + r * BR_ROWH, rw = UI_W - 16, rh = BR_ROWH - 4, selrow = (i == csel);
                if (selrow) { ui_glow_round(8, ry, rw, rh, 7, UI_NEON, 3, 16);
                    ui_vgrad_round(8, ry, rw, rh, 7, TH_SEL, TH_SELLO);
                    ui_frame_round(8, ry, rw, rh, 7, UI_NEON, 1); }
                icon_movie(18, ry + 3, UI_NEONC);
                { int st = vid_status(idx[i]); if (st >= 0) draw_status(9, ry + (rh - 9) / 2, st); }   /* first in the row */
                int tx = 46, txr = UI_W - 16, ty = ry + (rh - 8) / 2;
                char yr[8] = "";
                if (ce->year > 0) { snprintf(yr, sizeof yr, "%d", ce->year); txr -= 40; }   /* reserve room for the year */
                int tw = ui_text_w(1, ce->name);
                u16 tc = selrow ? UI_WHITE : UI_INK;
                if (tw <= txr - tx) ui_text(tx, ty, 1, tc, ce->name);
                else if (selrow) ui_text_clipped(tx - marq_off, ty, 1, tc, ce->name, tx, txr);
                else ui_text_left_fit(tx, ty, 1, tc, ce->name, txr - tx);   /* cut with ".." (on a whole character) */
                if (yr[0]) ui_text(UI_W - 16 - ui_text_w(1, yr), ty, 1, selrow ? UI_NEONC : UI_GRAY, yr);
                /* (no "S" for a SUPER MOFLEX here any more: the top screen says SUPER for the selected
                 * one, and the marker only took room from long titles -- and the marquee, which didn't
                 * count it, stopped two letters short of their end) */
            }
            if (ni > BR_ROWS) { int th = BR_ROWS * BR_ROWH - 6, ty = BR_LIST_Y, maxs = ni - BR_ROWS;
                int hh = th * BR_ROWS / ni; if (hh < 12) hh = 12; int hy = ty + (th - hh) * cscroll / maxs;
                ui_fill_round(UI_W - 6, ty, 3, th, 1, TH_TRACK);
                ui_fill_round(UI_W - 6, hy, 3, hh, 1, UI_NEON); }
            const char *sm = *sortmode == 0 ? "Sort: Title" : *sortmode == 1 ? "Sort: Year"
                           : *sortmode == 2 ? "Sort: Date" : "Sort: Watched";
            ui_button(8, 210, 96, 26, "PLAY", 0, UI_NEON);
#ifdef SOLO_PLAYER
            ui_button(108, 210, 100, 26, "EXIT", 0, UI_NEONC);   /* (the info comes with the film: nothing to fetch) */
#else
            ui_button(108, 210, 100, 26, "INFO", 0, UI_NEONC);
#endif
            ui_button(212, 210, 100, 26, sm, 0, UI_NEONP);
            ui_present();
            draw_info_top(&g_lib[idx[csel]], phave == 1 ? poster : NULL);
            shown = csel; redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    s_lib_search[0] = 0;   /* an in-list search never leaks into the next list view */
    return result < 0 ? LL_BACK : result;
}

/* Browse the library: category -> (View All / Pick a Genre) -> list. Back steps down one level. */
static void lib_rescan_interactive(void);   /* rescan + report new count + offer art/info (below) */

static int library_view(char *out, size_t cap) {
    if (lib_load() == 0) {
        msg_screen("LIBRARY", "No movies found on the SD card.\nDownload or add some first.");
        return 0;
    }
    gfxSet3D(false);
    u16 *poster = (u16 *)malloc((size_t)POSTER_W * POSTER_H * sizeof(u16));
    int sortmode = 0, chose = 0;

    while (aptMainLoop() && !chose) {
        static char cats[24][32]; int ncat = lib_distinct_categories(cats, 24);
        qsort(cats, ncat, 32, strrow_cmp);
        static char cdisp[24][64];
        for (int k = 0; k < ncat; k++) {
            int n = 0;
            for (int i = 0; i < g_lib_n; i++) if (!strcasecmp(lib_disp_cat(&g_lib[i]), cats[k])) n++;
            snprintf(cdisp[k], 64, "%.48s (%d)", cats[k], n);
        }
        char sub[24]; snprintf(sub, sizeof sub, "%d videos", g_lib_n);
        int c = catalog_pick("LIBRARY", sub, cdisp, ncat, 1, "* Rescan Library");
        if (c == -1) break;                                   /* B -> leave the library */
        if (c == -3) { lib_rescan_interactive(); if (g_lib_n == 0) { msg_screen("LIBRARY", "No videos found."); break; } continue; }
        if (c == -4) {                                        /* X -> search the whole library */
            char q[64];
            if (kbd_text("Search your library", q, sizeof q)) {
                snprintf(s_lib_search, sizeof s_lib_search, "%s", q);
                int r = library_list("", "", poster, &sortmode, out, cap);
                s_lib_search[0] = 0;
                if (r == LL_PLAY) chose = 1;
                else if (r == LL_RESCAN) lib_rescan();
            }
            continue;
        }

        int rescan = 0;
        if (c == -2) {                                        /* Show All -> list; back -> category */
            int r = library_list("", "", poster, &sortmode, out, cap);
            if (r == LL_PLAY) chose = 1; else if (r == LL_RESCAN) rescan = 1;
        } else {                                              /* a category */
            char fc[32]; snprintf(fc, sizeof fc, "%s", cats[c]);
            static char gens[64][32]; int ng = distinct_genres(g_lib, g_lib_n, fc, gens, 64);
            for (int gi = 0; gi < ng; )   /* "Moflex" is a format, not a genre -> hide it */
                if (!strcasecmp(gens[gi], "Moflex")) { for (int gj = gi; gj < ng - 1; gj++) memcpy(gens[gj], gens[gj + 1], 32); ng--; }
                else gi++;
            qsort(gens, ng, 32, strrow_cmp);
            if (ng == 0) {                                    /* no genres -> straight to the list */
                int r = library_list(fc, "", poster, &sortmode, out, cap);
                if (r == LL_PLAY) chose = 1; else if (r == LL_RESCAN) rescan = 1;
            } else {
                int sub_back = 0;
                while (!sub_back && !chose && !rescan && aptMainLoop()) {
                    const char *mi[2] = { "View All", "Pick a Genre" };
                    int mm = ui_menu(fc, NULL, mi, 2);
                    if (mm < 0) { sub_back = 1; break; }       /* back -> category list */
                    if (mm == 0) {                             /* View All of this category */
                        int r = library_list(fc, "", poster, &sortmode, out, cap);
                        if (r == LL_PLAY) chose = 1; else if (r == LL_RESCAN) rescan = 1;
                    } else {                                   /* Pick a Genre */
                        static char gdisp[66][64]; int gb = 0;   /* SUPER MOFLEX = top genre */
                        int nsc = 0;
                        for (int i = 0; i < g_lib_n; i++)
                            if (g_lib[i].super && !strcasecmp(lib_disp_cat(&g_lib[i]), fc)) nsc++;
                        if (nsc) { snprintf(gdisp[0], 64, "SUPER MOFLEX (%d)", nsc); gb = 1; }
                        for (int k = 0; k < ng; k++) {
                            int n = 0;
                            for (int i = 0; i < g_lib_n; i++)
                                if (!strcasecmp(lib_disp_cat(&g_lib[i]), fc) && genre_match(g_lib[i].genres, gens[k])) n++;
                            snprintf(gdisp[gb + k], 64, "%.48s (%d)", gens[k], n);
                        }
                        int gen_back = 0;
                        while (!gen_back && !chose && !rescan && aptMainLoop()) {
                            int g = catalog_pick("GENRE", fc, gdisp, ng + gb, 0, NULL);
                            if (g < 0) { gen_back = 1; break; }         /* back -> View All / Pick a Genre */
                            int r = (gb && g == 0) ? library_list(fc, "\x01SUPER", poster, &sortmode, out, cap)
                                                   : library_list(fc, gens[g - gb], poster, &sortmode, out, cap);
                            if (r == LL_PLAY) chose = 1; else if (r == LL_RESCAN) rescan = 1;
                            s_pick_init = g;   /* back from the list -> re-show the GENRE picker HERE */
                        }
                    }
                }
            }
        }
        if (c >= 0) s_pick_init = c + 1;   /* B-back re-highlights this category (+1: Show All row) */
        if (rescan) lib_rescan();                             /* categories may change -> rebuild at the top */
    }
    branding_show();
    free(poster);
    return chose ? 1 : 0;
}

/* Enter any URL on the keyboard and download it straight to a chosen folder (cia, moflex, anything). */
static void download_url_direct(void) {
    char url[CAT_URLLEN] = "";
    SwkbdState s;
    swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, -1);
    swkbdSetHintText(&s, "File URL: https://... (.cia/.moflex/any)");
    if (swkbdInputText(&s, url, sizeof(url)) != SWKBD_BUTTON_RIGHT || !url[0]) return;
    /* default filename = last path segment of the URL, minus any ?query/#frag */
    char fname[NAMELEN];
    const char *slash = strrchr(url, '/'); const char *nm = slash ? slash + 1 : url;
    snprintf(fname, sizeof(fname), "%s", nm);
    char *cut = strpbrk(fname, "?#"); if (cut) *cut = 0;
    if (!fname[0]) snprintf(fname, sizeof(fname), "download.bin");
    /* let the user confirm/rename the save filename */
    swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, -1);
    swkbdSetHintText(&s, "Save as (filename)");
    swkbdSetInitialText(&s, fname);
    if (swkbdInputText(&s, fname, sizeof(fname)) != SWKBD_BUTTON_RIGHT || !fname[0]) return;
    fat_sanitize(fname);
    if (!fname[0]) return;
    char destdir[PATHLEN];
    if (!pick_folder(destdir, sizeof(destdir))) return;
    char dest[PATHLEN + NAMELEN];
    snprintf(dest, sizeof(dest), "%s%s", destdir, fname);
    snprintf(g_dl_name, sizeof(g_dl_name), "%s", fname);
    g_last_prog = 0;
    if (!download_resume_check(url)) return;   /* B on the prompt -> back */
    s_sleep_pending = 0;
    aptSetSleepAllowed(false);                 /* direct downloads survive a closed lid too */
    dl_wifi_hold(1);
    bool ok = download_to_file(url, dest, dl_progress, NULL);
    sleep_reallow();
    dl_wifi_hold(0);
    if (!ok) { download_cancel_msg(url); return; }   /* progress saved; offers DELETE FILE, B keeps it */
    size_t fl = strlen(fname);
    if (fl > 4 && !strcasecmp(fname + fl - 4, ".zip") && file_is_zip(dest) &&
        confirm("Extract the zip now?\n(No = keep the .zip file)")) {
        char stem[NAMELEN]; snprintf(stem, sizeof(stem), "%s", fname); stem[fl - 4] = 0;
        char folder[PATHLEN + NAMELEN]; snprintf(folder, sizeof(folder), "%s%s", destdir, stem);
        ui_begin(GFX_BOTTOM); ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
        ui_text_center(UI_W / 2, 100, 2, UI_NEON, "Extracting...");
        ui_text_fit(UI_W / 2, 130, 1, UI_DIM, stem, UI_W - 16); ui_present();
        gfxFlushBuffers(); gfxSwapBuffers();
        int tot = 0;
        int nf = unzip_to_dir_cb(dest, folder, &tot, unzip_prog);
        if (nf > 0 && nf == tot) remove(dest);   /* partial extraction must keep the source zip */
        char m[96];
        if (nf > 0 && nf == tot) snprintf(m, sizeof m, "Extracted %d file%s.", nf, nf == 1 ? "" : "s");
        else if (nf > 0)         snprintf(m, sizeof m, "Extracted %d of %d files.", nf, tot);
        else if (nf < 0)         snprintf(m, sizeof m, "Extraction canceled.\nThe zip file was kept.");
        else                     snprintf(m, sizeof m, tot == 0 ? "Could not open the zip." : "Extract FAILED.");
        if (nf > 0) lib_add_extracted(folder, NULL);
        msg_screen("DOWNLOAD", m);
    } else {
        msg_screen("DOWNLOAD", "Download complete.");
    }
}

static void download_screen(void) {
    load_sources();
    int m = 0, top = 0, redraw = 1, tdown = 0, tx0 = 0, ty0 = 0, tmoved = 0, tsc0 = 0;
    Fling fl = {0};
    const int VIS = 5, bx = 16, bw = UI_W - 32, bh = 26, gap = 6, y0 = 56;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld(), ku = hidKeysUp();
        int total = nsources + 2;   /* + URL download + add source */
        if ((k & KEY_B) || go_home(k)) break;
        { static int hd, hu;
          if (nav_repeat(k, kh, NAV_DOWN, &hd)) { m = (m + 1) % total; redraw = 1; }
          if (nav_repeat(k, kh, NAV_UP, &hu))   { m = (m - 1 + total) % total; redraw = 1; } }
        if (k & KEY_X && m >= BUILTIN_SOURCES && m < nsources) {   /* remove a user-added source */
            if (confirm("Remove this source?")) { remove_source(m); total = nsources + 2; if (m >= total) m = total - 1; }
            redraw = 1;
        }
        int act = -1;
        if (k & KEY_A) act = m;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { tdown = 1; tx0 = tp.px; ty0 = tp.py; tsc0 = top; tmoved = fling_down(&fl, tp.py); }
        else if ((kh & KEY_TOUCH) && tdown) { if (abs(tp.px - tx0) > 8 || abs(tp.py - ty0) > 8) tmoved = 1;
            fling_drag(&fl, tp.py);
            if (tmoved && total > VIS) { int maxs = total - VIS, ns = tsc0 - (tp.py - ty0) / (bh + gap);   /* drag the list */
                if (ns < 0) ns = 0; if (ns > maxs) ns = maxs; if (ns != top) { top = ns; KEEP_IN_VIEW(m, top, VIS, total); redraw = 1; } } }
        else if ((ku & KEY_TOUCH) && tdown) { tdown = 0; fling_up(&fl, tmoved);
            if (!tmoved) for (int r = 0; r < VIS; r++) { int i = top + r; if (i >= total) break;
                int by = y0 + r * (bh + gap);
                if (tx0 >= bx && tx0 < bx + bw && ty0 >= by && ty0 < by + bh) { m = i; act = i; break; } }
        }
        if (total > VIS && fling_step(&fl, k, kh, &top, total - VIS, bh + gap)) { KEEP_IN_VIEW(m, top, VIS, total); redraw = 1; }
        if (act >= 0) {
            if (act < nsources) catalog_browse(&sources[act]);
            else if (act == nsources) download_url_direct();
            else add_source_swkbd();
            load_sources(); redraw = 1;
        }
        if (m < top) top = m; if (m >= top + VIS) top = m - VIS + 1;
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_center(UI_W / 2, 12, 2, UI_NEON, "DOWNLOAD");
            ui_text_center(UI_W / 2, 34, 1, UI_NEONP, "choose a source");
            ui_glow_round(28, 48, UI_W - 56, 2, 1, UI_NEON, 3, 30);
            ui_fill_round(28, 48, UI_W - 56, 2, 1, UI_NEON);
            for (int r = 0; r < VIS; r++) { int i = top + r; if (i >= total) break;
                int by = y0 + r * (bh + gap); char lbl[64];
                if (i < nsources) snprintf(lbl, sizeof lbl, "%s%s", sources[i].name, i >= BUILTIN_SOURCES ? "  *" : "");
                else if (i == nsources) snprintf(lbl, sizeof lbl, "+ Download from URL");
                else snprintf(lbl, sizeof lbl, "+ Add source");
                ui_button(bx, by, bw, bh, lbl, i == m, i >= nsources ? UI_NEONC : UI_NEON);
            }
            ui_text_center(UI_W / 2, 224, 1, UI_DIM, "* added by you   X removes");
            ui_present(); redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
}

/* ---------- ADD MOVIES menu ---------- */

/* Reusable neon menu page: title (+ optional subtitle) + vertical touch buttons.
 * Returns the chosen index, or -1 on B/cancel. Draws the bottom screen only. */
static int s_menu_start;   /* the row ui_menu opens on (once; back to 0 after) -- a menu re-opened
                            * after a row that cycles a value stays on that row */
static int ui_menu(const char *title, const char *subtitle, const char *const *items, int n) {
    int sel = s_menu_start > 0 && s_menu_start < n ? s_menu_start : 0, redraw = 1, tdown = 0, tx0 = 0, ty0 = 0, tmoved = 0;
    s_menu_start = 0;
    int bx = 24, bw = UI_W - 48, y0 = subtitle ? 74 : 62;
    /* adaptive pitch: every item must fit on screen (6+ items overflowed the fixed 40px rows) */
    int avail = 234 - y0;
    int pitch = n > 0 ? avail / n : 40; if (pitch > 40) pitch = 40;
    int bh = pitch - 6; if (bh > 32) bh = 32; if (bh < 16) bh = 16;
    int gap = pitch - bh;
    int hfu = 0, hfd = 0;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld(), ku = hidKeysUp();
        if ((k & KEY_B) || go_home(k)) return -1;
        if (nav_repeat(k, kh, NAV_DOWN, &hfd)) { sel = (sel + 1) % n; redraw = 1; }
        if (nav_repeat(k, kh, NAV_UP, &hfu))   { sel = (sel + n - 1) % n; redraw = 1; }
        if (k & KEY_A) return sel;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { tdown = 1; tx0 = tp.px; ty0 = tp.py; tmoved = 0; }
        else if ((kh & KEY_TOUCH) && tdown) { if (abs(tp.px - tx0) > 8 || abs(tp.py - ty0) > 8) tmoved = 1; }
        else if ((ku & KEY_TOUCH) && tdown) { tdown = 0;
            if (!tmoved) for (int i = 0; i < n; i++) { int by = y0 + i * (bh + gap);
                if (tx0 >= bx && tx0 < bx + bw && ty0 >= by && ty0 < by + bh) return i; }
        }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_center_fit(UI_W / 2, 14, 2, UI_NEON, title, UI_W - 16);   /* long names (Plex libraries) shrink to fit */
            ui_glow_round(28, 40, UI_W - 56, 2, 1, UI_NEON, 3, 34);
            ui_fill_round(28, 40, UI_W - 56, 2, 1, UI_NEON);
            if (subtitle && subtitle[0]) ui_text_fit(UI_W / 2, 50, 1, UI_NEONC, subtitle, UI_W - 16);
            for (int i = 0; i < n; i++) { int by = y0 + i * (bh + gap);
                ui_button(bx, by, bw, bh, items[i], i == sel, UI_NEON); }
            ui_present(); redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    return -1;
}

/* Does this .srt actually contain a webpage? (the server 200s its site page for missing files) */
static int srt_is_html(const char *path) {
    FILE *sf = fopen(path, "rb");
    if (!sf) return 0;
    unsigned char hd[8] = {0};
    fread(hd, 1, sizeof hd, sf); fclose(sf);
    int i = (hd[0] == 0xEF && hd[1] == 0xBB && hd[2] == 0xBF) ? 3 : 0;
    while (i < 7 && (hd[i] == ' ' || hd[i] == '\r' || hd[i] == '\n' || hd[i] == '\t')) i++;
    return hd[i] == '<';
}
/* Fetch a catalog-listed subtitle and save it as <movie>.srt so it auto-loads at playback.
 * Keeps a good existing .srt; REPLACES one that turns out to be an HTML catch-all page.
 * Used when a download finishes and by Get Info (grab subs without redownloading the movie).
 * Returns: 1 downloaded, 2 already had real subtitles, 0 none available / failed. */
static int fetch_sub(const char *moviepath, const char *suburl) {
    if (!suburl || !suburl[0]) return 0;
    char sdest[PATHLEN + NAMELEN]; snprintf(sdest, sizeof sdest, "%s", moviepath);
    char *dot = strrchr(sdest, '.');
    if (!dot || (size_t)(dot - sdest) + 5 >= sizeof sdest) return 0;
    memcpy(dot, ".srt", 5);
    struct stat st;
    if (stat(sdest, &st) == 0) {
        if (st.st_size > 0 && !srt_is_html(sdest)) return 2;   /* real subtitles already there */
        remove(sdest);                                         /* junk -> refetch */
    }
    if (!download_to_file(suburl, sdest, NULL, NULL)) return 0;
    if (srt_is_html(sdest)) { remove(sdest); return 0; }   /* server sent its site page */
    return 1;
}
static int s_scrape_sub = 0;   /* what the last scrape_one did about subtitles (fetch_sub code) */

/* Run the queue front to back. B during a download pauses the queue (partial kept for resume). */
/* Main-thread finalizer: post-process a finished background download, then chain
 * the next queue item. Returns 1 when something changed (caller should redraw). */
static int dlw_poll(void) {
    if (!s_dlw_active || !s_dlw_finished) return 0;
    s_dlw_active = 0; s_dlw_finished = 0;
    /* An item just finished: fresh timer -> the idle_scan relight invariant lights the screens
     * on the next pumped frame (first extraction chunk / next menu frame), so completion and
     * extraction never run invisibly on idle-dark LCDs. */
    s_idle_last = osGetTime();
    if (!s_dlw_ok) {   /* cancelled or failed: keep the item + partial data for resume */
        sleep_reallow();                     /* lid closed -> naps; lid open -> deferred (race-safe) */
        dl_wifi_hold(0);
        if (!s_dlw_stop) dl_led(1, 0);       /* real failure: red light so a closed lid still tells you */
        if (s_dlw_stop) qtoast("Download paused");
        else if (download_write_failed()) qtoast("Download failed - SD full?");
        else if (download_last_http() >= 400) {   /* e.g. 404 = the file is missing on the server */
            char m[40]; snprintf(m, sizeof m, "Download failed: HTTP %ld", download_last_http());
            qtoast(m);
        } else qtoast("Download failed");
        return 1;
    }
    QItem q = s_dlw_item;
    char dest[PATHLEN + NAMELEN];
    size_t dl = strlen(q.dest);
    snprintf(dest, sizeof dest, "%s%s%s", q.dest, (dl && q.dest[dl - 1] == '/') ? "" : "/", q.fname);
    CatEntry e; memset(&e, 0, sizeof e);
    snprintf(e.name, sizeof e.name, "%s", q.name);
    snprintf(e.title, sizeof e.title, "%s", q.name);
    snprintf(e.fname, sizeof e.fname, "%s", q.fname);
    snprintf(e.url, sizeof e.url, "%s", q.url);
    snprintf(e.art, sizeof e.art, "%s", q.art);
    snprintf(e.category, sizeof e.category, "%s", q.category);
    e.is3d = -1; e.is_zip = q.is_zip;
    size_t fl = strlen(dest);
    if (q.is_zip && fl > 4 && !strcasecmp(dest + fl - 4, ".zip") && file_is_zip(dest)) {
        char folder[PATHLEN + NAMELEN];
        snprintf(folder, sizeof folder, "%.*s", (int)(fl - 4), dest);
        int tot = 0;
        int nf = unzip_to_dir_cb(dest, folder, &tot, unzip_prog);   /* brief modal extract screen */
        if (nf > 0 && nf < tot) {   /* partial (e.g. SD filled): keep the zip so a retry can finish */
            lib_add_extracted(folder, &e);
            char pm[96]; snprintf(pm, sizeof pm, "Extracted %d of %d files.\nThe zip was kept -- use MANAGE ->\nEXTRACT ZIP to retry.", nf, tot);
            msg_screen("DOWNLOAD", pm);
        }
        else if (nf > 0) { remove(dest); lib_add_extracted(folder, &e); }
        else if (nf < 0)   /* user canceled mid-extract: zip intact, finish any time from MANAGE */
            msg_screen("DOWNLOAD", "Extraction canceled.\nThe zip was kept -- use MANAGE ->\nEXTRACT ZIP to finish later.");
        else {   /* a silent failure here stranded zips with no explanation -- say it, keep the zip */
            char em[96];
            snprintf(em, sizeof em, "Downloaded, but extracting failed.\nThe zip was kept -- use MANAGE ->\nEXTRACT ZIP to retry.");
            msg_screen("DOWNLOAD", em);
        }
    } else {
        fix_download_ext(dest, sizeof dest);
        u16 *pb = (u16 *)malloc((size_t)POSTER_W * POSTER_H * sizeof(u16));
        int phave = pb && e.art[0] && poster_get(e.art, e.fname, pb, POSTER_W, POSTER_H);
        movieinfo_save(dest, &e, phave ? pb : NULL, POSTER_W, POSTER_H);
        free(pb);
        lib_add_downloaded(dest, &e);
        fetch_sub(dest, q.sub);   /* catalog-listed .srt -> <movie>.srt (silent, tiny) */
    }
    queue_remove_url(q.url);
    if (queue_count() > 0) dlw_start();   /* chain the next item (sleep stays denied) */
    else {
        qtoast("Queue complete");
        dl_wifi_hold(0);
        dl_led(0, 1);                     /* green: all done (keeps blinking through sleep) */
        if (dl_lid_closed() && s_dlw_after == 1) dl_power_off();
        else sleep_reallow();             /* lid closed -> drifts into sleep; open -> deferred re-allow
                                             * (granting it at this exact instant raced a reopening lid
                                             * and could sleep the console with the lid open) */
    }
    return 1;
}

/* Live view of the active background download: the classic progress screen
 * (bar, size downloaded vs file size, percent) with CANCEL underneath.
 * B backs out and the download keeps running. */
static void dlw_detail_screen(void) {
    dl_led(0, 0);
    while (aptMainLoop() && s_dlw_active) {
        if (dlw_poll()) return;   /* finished while we were watching */
        hidScanInput();
        u32 k = hidKeysDown();
        if (k & KEY_B) return;
        int cancel = (k & KEY_A) ? 1 : 0;
        if (k & KEY_TOUCH) { touchPosition tp; hidTouchRead(&tp);
            if (tp.py >= 206 && tp.py < 234 && tp.px >= 110 && tp.px < 210) cancel = 1; }
        if (cancel) { dlw_stop_wait(); return; }
        u32 d = s_dlw_done, t = s_dlw_total;
        ui_begin(GFX_BOTTOM);
        ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
        ui_text_center(UI_W / 2, 12, 2, UI_NEON, "DOWNLOADING");
        ui_glow_round(28, 40, UI_W - 56, 2, 1, UI_NEON, 3, 30);
        ui_fill_round(28, 40, UI_W - 56, 2, 1, UI_NEON);
        { int tw = ui_text_w(1, s_dlw_item.name), avail = UI_W - 16, nr = 0;
          if (tw <= avail) ui_text_center(UI_W / 2, 68, 1, UI_NEONC, s_dlw_item.name);
          else { int mq = marquee_off(4400000, tw, avail, &nr);
                 ui_text_clipped(8 - mq, 68, 1, UI_NEONC, s_dlw_item.name, 8, UI_W - 8); } }
        int bx = 20, bw = UI_W - 40, by = 104, bh = 16;
        ui_fill_round(bx, by, bw, bh, bh / 2, TH_TRACK);
        char pl[48];
        if (t) {
            int fw = (int)((long long)bw * d / t); if (fw > 0) ui_fill_round(bx, by, fw, bh, bh / 2, UI_NEON);
            int pct = (int)((u64)d * 100 / t);
            if (t >= 1048576) snprintf(pl, sizeof pl, "%lu / %lu MB   %d%%", (unsigned long)(d / 1048576), (unsigned long)(t / 1048576), pct);
            else              snprintf(pl, sizeof pl, "%lu / %lu KB   %d%%", (unsigned long)(d / 1024), (unsigned long)(t / 1024), pct);
        } else snprintf(pl, sizeof pl, "%lu KB", (unsigned long)(d / 1024));
        ui_text_center(UI_W / 2, by + bh + 8, 1, UI_INK, pl);
        char spd[40]; snprintf(spd, sizeof spd, "%d.%02d Mbps  (%d KB/s)", s_dlw_mbps_x100 / 100, s_dlw_mbps_x100 % 100, s_dlw_mbps_x100 * 10 / 8);
        ui_text_center(UI_W / 2, by + bh + 26, 1, UI_NEON, spd);
        if (t > d && s_dlw_mbps_x100 > 0) {   /* remaining bytes / smoothed speed */
            u32 bps = (u32)s_dlw_mbps_x100 * 1250u;   /* Mbps*100 -> bytes/s */
            u32 es = (t - d) / (bps ? bps : 1);
            char eta[32];
            if (es >= 3600) snprintf(eta, sizeof eta, "ETA %luh %02lum", (unsigned long)(es / 3600), (unsigned long)(es % 3600 / 60));
            else            snprintf(eta, sizeof eta, "ETA %lu:%02lu", (unsigned long)(es / 60), (unsigned long)(es % 60));
            ui_text_center(UI_W / 2, by + bh + 46, 1, UI_NEONC, eta);
        }
        ui_text_center(UI_W / 2, by + bh + 64, 1, UI_DIM, "B - back (keeps downloading)");
        ui_button(110, 206, 100, 28, "CANCEL", 0, UI_RED);
        ui_present();
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
}

/* Queue screen: pending items in order; A on the active download opens the live
 * progress view (with Cancel). Others: Move to Top / Remove. */
static void queue_screen(void) {
    dl_led(0, 0);   /* the user came to look -> the done/failed notification light served its purpose */
    for (;;) {
        dlw_poll();
        queue_load();
        if (s_qn == 0) { msg_screen("DOWNLOAD QUEUE", "The queue is empty.\nA downloads now (in background);\nSELECT queues for later."); return; }
        static char names[QUEUE_MAX][64];
        for (int i = 0; i < s_qn; i++) {
            if (s_dlw_active && !strcmp(s_q[i].url, (const char *)s_dlw_item.url)) {
                if (s_dlw_total) snprintf(names[i], 64, "> %.40s  %d%%", s_q[i].name, (int)((u64)100 * s_dlw_done / s_dlw_total));
                else             snprintf(names[i], 64, "> %.48s ...", s_q[i].name);
            } else snprintf(names[i], 64, "%d. %.58s", i + 1, s_q[i].name);
        }
        char sub[40];
        snprintf(sub, sizeof sub, "%d item%s%s", s_qn, s_qn == 1 ? "" : "s", s_dlw_active ? "  -  downloading" : "  -  not downloading");
        /* while downloading you can close the lid and walk away -- the transfer keeps running; the
         * extra row picks what a CLOSED lid does once the queue empties (open lid: you're there) */
        static const char *after_lbl[2] = { "* Done + lid closed: sleep", "* Done + lid closed: POWER OFF" };
        int c = catalog_pick("DOWNLOAD QUEUE", sub, names, s_qn, 0, s_dlw_active ? after_lbl[s_dlw_after] : "* Start Downloads");
        if (c == -1) return;
        if (c == -3) { if (s_dlw_active) s_dlw_after ^= 1; else dlw_start(); continue; }
        if (c < 0) continue;
        s_pick_init = c;   /* after the action, come back to the same row (clamped if it was removed) */
        if (s_dlw_active && !strcmp(s_q[c].url, (const char *)s_dlw_item.url)) {
            dlw_detail_screen();   /* live bar + sizes, CANCEL button, B = back */
        } else {
            const char *items[2] = { "Move to Top", "Remove" };
            int a = ui_menu("QUEUE ITEM", s_q[c].name, items, 2);
            if (a == 0) queue_move_top(c);
            else if (a == 1) {
                char rurl[512]; snprintf(rurl, sizeof rurl, "%s", s_q[c].url);
                long long part = download_partial_bytes(rurl);   /* leftover .part bytes, if any */
                queue_remove(c);
                if (part > 0 && prompt2("REMOVE", "Delete the partial download too?\n(KEEP saves it to resume later.)",
                                        "DELETE", "KEEP") == 0)
                    download_discard_partial(rurl);
            }
        }
    }
}

static void add_movies_menu(void) {
    for (;;) {
        char qlab[40]; snprintf(qlab, sizeof qlab, "DOWNLOAD QUEUE  (%d)", queue_count());
        const char *items[3] = { "DOWNLOAD  (catalog / URL)", "UPLOAD  (over Wi-Fi)", qlab };
        int c = ui_menu("ADD VIDEO", NULL, items, 3);
        if (c < 0) break;
        if (c == 0) download_screen(); else if (c == 1) upload_screen(); else queue_screen();
    }
}

/* ---------- MANAGE menu (move / delete) ---------- */

/* ---- metadata scraper: fill moviedata/ from the catalogs already known to the app
 * (Clownsec first, then Zackk, then user-added sources) -- no external DB, no API keys. ---- */
static void local_stem(const char *path, char *o, size_t cap) {   /* basename without extension */
    const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
    snprintf(o, cap, "%s", b);
    char *d = strrchr(o, '.');
    /* strip KNOWN media extensions only: cutting at any last '.' truncated dotted show/folder
     * names ("The Super Mario Bros. Super Show!" -> "The Super Mario Bros") so Get Info could
     * never match them against the catalog */
    if (d && d != o && (!strcasecmp(d, ".moflex") || !strcasecmp(d, ".mp4") || !strcasecmp(d, ".cia") ||
                        !strcasecmp(d, ".zip") || !strcasecmp(d, ".m4v") || !strcasecmp(d, ".mov")))
        *d = 0;
}
static int four_digits(const char *p) {
    return isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]) &&
           isdigit((unsigned char)p[2]) && isdigit((unsigned char)p[3]);
}
static int year_val(const char *p) { return (p[0]-'0')*1000 + (p[1]-'0')*100 + (p[2]-'0')*10 + (p[3]-'0'); }

/* position of a TV episode marker "SxxExx" at a word boundary, or NULL. Everything from here on
 * (the episode number + episode title) is dropped so a local episode reduces to its show name. */
static const char *episode_pos(const char *name) {
    for (const char *p = name; *p; p++) {
        if (p != name && isalnum((unsigned char)p[-1])) continue;
        if ((p[0] == 's' || p[0] == 'S') && isdigit((unsigned char)p[1])) {
            const char *q = p + 1; while (isdigit((unsigned char)*q)) q++;
            if ((*q == 'e' || *q == 'E') && isdigit((unsigned char)q[1])) return p;
        }
    }
    return NULL;
}

/* Split a movie/show name into a normalized title (letters+digits, lower-case) and a year.
 * ALL bracketed groups -- (Extended), (Subtitled), (3D), (2001), [HD] -- are dropped, and the
 * title is taken from the text BEFORE the year. So "Black Hawk Down (Extended) (2001) (3D)" and
 * "Black Hawk Down (2001)" both reduce to title="blackhawkdown", year="2001"; a TV episode
 * "Doctor Who (2005) Season 1 ..." and a catalog "Doctor Who (2005) (3D) - Season 1" both reduce
 * to "doctorwho"/"2005". Punctuation (dashes, colons, dots) is stripped either way. */
static void parse_title_year(const char *name, char *tnorm, size_t cap, char yr[5]) {
    yr[0] = 0;
    const char *ypos = NULL;
    for (const char *p = name; *p; p++)                     /* parenthesized year preferred */
        if (p[0] == '(' && four_digits(p + 1) && p[5] == ')') {
            int y = year_val(p + 1); if (y >= 1900 && y <= 2099) { memcpy(yr, p + 1, 4); yr[4] = 0; ypos = p; break; }
        }
    if (!yr[0])                                             /* else a bare year token */
        for (const char *p = name; *p; p++)
            if (four_digits(p) && !isdigit((unsigned char)p[4]) && (p == name || !isdigit((unsigned char)p[-1]))) {
                int y = year_val(p); if (y >= 1900 && y <= 2099) { memcpy(yr, p, 4); yr[4] = 0; ypos = p; break; }
            }
    const char *end = ypos ? ypos : name + strlen(name);
    const char *epos = episode_pos(name);                  /* TV episode -> keep only the show name */
    if (epos && epos < end) end = epos;
    size_t j = 0; int depth = 0;
    for (const char *p = name; p < end; p++) {
        char c = *p;
        if (c == '(' || c == '[' || c == '{') { depth++; continue; }
        if (c == ')' || c == ']' || c == '}') { if (depth > 0) depth--; continue; }
        if (depth > 0) continue;                            /* skip anything inside brackets */
        if (isalnum((unsigned char)c) && j + 1 < cap) tnorm[j++] = (char)tolower((unsigned char)c);
    }
    tnorm[j] = 0;
}
static int scr_match(const char *localstem, const CatEntry *e) {
    char lt[256], et[256], ft[256], tt[256], ly[5], ey[5], fy[5], ty[5];
    parse_title_year(localstem, lt, sizeof lt, ly);
    if (!lt[0]) return 0;
    parse_title_year(e->name, et, sizeof et, ey);
    char fstem[NAMELEN]; snprintf(fstem, sizeof fstem, "%s", e->fname);
    char *d = strrchr(fstem, '.'); if (d) *d = 0;
    parse_title_year(fstem, ft, sizeof ft, fy);
    parse_title_year(e->title, tt, sizeof tt, ty);          /* the clean show/movie title (no "Season N [ZIP]") */

    char ls[262], es[262], fs[262], ts[270];                /* "titleyear" keys */
    snprintf(ls, sizeof ls, "%s%s", lt, ly);
    snprintf(es, sizeof es, "%s%s", et, ey);
    snprintf(fs, sizeof fs, "%s%s", ft, fy);
    if (e->year > 0) snprintf(ts, sizeof ts, "%s%d", tt, e->year);   /* title[] has no year -> use the year field */
    else             snprintf(ts, sizeof ts, "%s%s", tt, ty);
    if (!strcmp(ls, es) || !strcmp(ls, fs) || !strcmp(ls, ts)) return 1;   /* title+year match (movies & TV) */
    /* no year in the filename -> title-only match (2). A remake shares the title, so scr_find()
     * decides between same-titled entries of different years instead of taking the first. */
    if (!ly[0] && strlen(lt) >= 4 && (!strcmp(lt, et) || !strcmp(lt, ft) || !strcmp(lt, tt))) return 2;
    /* TV folders carry qualifiers the catalog title lacks ("Uzumaki - Season 1"): cut the name at a
     * word-boundary "Season" and retry everything with the shorter stem. Titles that BEGIN with
     * "Season" ("Season of the Witch") are untouched -- the cut must leave a real prefix. */
    for (const char *p = localstem + 1; *p; p++)
        if (!isalnum((unsigned char)p[-1]) && !strncasecmp(p, "season", 6) && !isalpha((unsigned char)p[6])) {
            size_t L = (size_t)(p - localstem);
            while (L > 0 && (localstem[L - 1] == ' ' || localstem[L - 1] == '-')) L--;
            if (L >= 4) {
                char cut[256]; snprintf(cut, sizeof cut, "%.*s", (int)L, localstem);
                return scr_match(cut, e);   /* depth 1: the prefix holds no further "Season" */
            }
            break;
        }
    return 0;
}
/* A catalog entry's year: the year field, else whatever its name carries. 0 = unknown. */
static int cat_year(const CatEntry *e) {
    if (e->year > 0) return e->year;
    char t[256], y[5]; parse_title_year(e->name, t, sizeof t, y);
    return y[0] ? atoi(y) : 0;
}
/* Length of a local moflex in whole minutes (0 = unknown: a folder, an mp4, unreadable). */
static int file_minutes(const char *path) {
    static MfxDemux m;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    int64_t us = 0;
    if (mfx_open_auto(&m, f, path) == 0) { us = m.duration_us; mfx_close(&m); }
    fclose(f);
    return us > 0 ? (int)((us + 30000000) / 60000000) : 0;
}
/* Pick the catalog entry for a local movie, or -1. A title+year match wins outright. A yearless
 * file that matches same-titled entries of DIFFERENT years ("The Lion King" 1994 and 2019) is a
 * remake collision: the file's own length picks the film (runtime within 10%), and if that cannot
 * single one out it stays unmatched -- no info beats the wrong film's poster and description. */
static int scr_find(const char *moviepath, const char *lstem, const char *hint, const CatEntry *cat, int nc) {
    int first = -1, year0 = 0, mixed = 0;
    for (int i = 0; i < nc; i++) {
        int r = scr_match(lstem, &cat[i]);
        if (!r && hint && hint[0]) r = scr_match(hint, &cat[i]);   /* hint only when the file says nothing:
                                                                     * it is the CACHED name, maybe the wrong film's */
        if (r == 1) return i;
        if (r != 2) continue;
        if (first < 0) first = i;
        int y = cat_year(&cat[i]);
        if (y) { if (!year0) year0 = y; else if (y != year0) mixed = 1; }
    }
    if (first < 0 || !mixed) return first;              /* none, or one film listed more than once */
    int mins = file_minutes(moviepath);
    if (mins <= 0) return -1;
    int pick = -1, pick_year = 0;
    for (int i = first; i < nc; i++) {
        int r = scr_match(lstem, &cat[i]);
        if (!r && hint && hint[0]) r = scr_match(hint, &cat[i]);
        if (r != 2 || cat[i].runtime <= 0) continue;
        int tol = cat[i].runtime / 10; if (tol < 3) tol = 3;
        if (abs(mins - cat[i].runtime) > tol) continue;
        int y = cat_year(&cat[i]);
        if (pick < 0) { pick = i; pick_year = y; }
        else if (y != pick_year) return -1;                /* two films of that length too: don't guess */
    }
    return pick;
}
/* Fetch a catalog entry's poster into pb, with one retry for transient network failures.
 * Returns 1 if a poster was decoded, 0 if there's no art or the download kept failing. */
static int fetch_poster(const CatEntry *e, u16 *pb) {
    if (!pb || !e->art[0]) return 0;
    if (poster_get(e->art, e->fname, pb, POSTER_W, POSTER_H)) return 1;
    return poster_get(e->art, e->fname, pb, POSTER_W, POSTER_H);   /* retry once */
}

/* Try to find + save catalog metadata for ONE movie (forces a refresh; used by X:Get info).
 * Returns 1 = saved with poster, 2 = saved but the poster wouldn't download, 0 = no catalog
 * matched, -1 = every catalog download failed, -2 = out of memory. The distinct failure codes
 * exist because all three used to read "No catalog had this title" -- undiagnosable. */
static int scrape_one_stem(const char *moviepath, const char *name_hint) {
    s_scrape_sub = 0;
    /* SUPER MOFLEX: the file may carry its own library info + poster -- no network needed */
    if (trailer_import_movieinfo(moviepath)) return 3;   /* imported from the file's own trailer */
    load_sources();
    char lstem[192]; local_stem(moviepath, lstem, sizeof lstem);
    u16 *pb = (u16 *)malloc((size_t)POSTER_W * POSTER_H * sizeof(u16));
    if (!pb) return -2;
    CatEntry *cat = NULL;
    int found = 0, fetched = 0;
    for (int s = 0; s < nsources && !found; s++) {
        printf("\x1b[2J\x1b[H=== GET INFO ===\n\nChecking %.28s ...\n", sources[s].name);
        gfxFlushBuffers(); gfxSwapBuffers();
        char *json = NULL; size_t len = 0;
        if (!download_to_mem(sources[s].url, &json, &len, 32 * 1024 * 1024)) continue;
        fetched = 1;
        free(cat); cat = NULL;
        int nc = catalog_parse_alloc(json, sources[s].kind, sources[s].dl_base, sources[s].art_base, &cat);
        free(json);
        if (nc < 0) nc = 0;
        int i = scr_find(moviepath, lstem, name_hint, cat, nc);
        if (i >= 0) {
            int poster_ok = fetch_poster(&cat[i], pb);
            movieinfo_save(moviepath, &cat[i], poster_ok ? pb : NULL, POSTER_W, POSTER_H);
            s_scrape_sub = fetch_sub(moviepath, cat[i].sub);   /* subs without redownloading */
            found = poster_ok ? 1 : 2;
        }
    }
    free(pb); free(cat);
    return found ? found : (fetched ? 0 : -1);
}
/* A show recorded on a nested season folder has a path stem like "Season 1" -- useless for
 * matching -- while its display NAME carries the real show title. Library Get Info passes the
 * name as a second candidate; plain path-based callers use the stem alone. */
static int scrape_one(const char *moviepath) { return scrape_one_stem(moviepath, NULL); }
/* Batch: fill in every movie in the current folder that is MISSING metadata (skips ones that
 * already have art + description). Each catalog is fetched only once. */
static void scrape_folder(void) {
    load_sources();
    CatEntry *cat = NULL;
    u16 *pb = (u16 *)malloc((size_t)POSTER_W * POSTER_H * sizeof(u16));
    static char done[MAXE];
    int todo = 0;
    for (int i = 0; i < nentries; i++) {
        done[i] = 1;
        if (!entries[i].is_dir && is_moflex(entries[i].name)) {
            char full[PATHLEN + NAMELEN]; snprintf(full, sizeof full, "%s%s", cwd, entries[i].name);
            if (!movieinfo_have(full)) { done[i] = 0; todo++; }   /* skip ones that already have info */
        }
    }
    int got = 0;
    if (!pb || todo == 0) {
        msg_screen("GET INFO", todo == 0 ? "Every movie here already has info." : "Out of memory.");
        free(pb); free(cat); return;
    }
    int cancelled = 0;
    for (int s = 0; s < nsources && got < todo && !cancelled; s++) {
        printf("\x1b[2J\x1b[H=== GET INFO (all) ===\n\nFetching %.24s catalog...\n(%d/%d matched)\n",
               sources[s].name, got, todo);
        gfxFlushBuffers(); gfxSwapBuffers();
        char *json = NULL; size_t len = 0;
        if (!download_to_mem(sources[s].url, &json, &len, 32 * 1024 * 1024)) continue;
        free(cat); cat = NULL;
        int nc = catalog_parse_alloc(json, sources[s].kind, sources[s].dl_base, sources[s].art_base, &cat);
        free(json);
        if (nc < 0) nc = 0;
        int scanned = 0;
        for (int i = 0; i < nentries && got < todo; i++) {
            if (done[i]) continue;
            hidScanInput();
            if (hidKeysDown() & KEY_B) { cancelled = 1; break; }
            scanned++;
            /* live progress (redraw in place, no flash) -- shown while this title's poster downloads */
            printf("\x1b[H=== GET INFO (all) ===\x1b[K\n\nSource: %.24s\x1b[K\nMatched: %d / %d\x1b[K\n"
                   "Checking %d: %.28s\x1b[K\n\nB: cancel\x1b[K\n\x1b[J",
                   sources[s].name, got, todo, scanned, entries[i].name);
            gfxFlushBuffers(); gfxSwapBuffers();
            char full[PATHLEN + NAMELEN]; snprintf(full, sizeof full, "%s%s", cwd, entries[i].name);
            char lstem[192]; local_stem(full, lstem, sizeof lstem);
            int c = scr_find(full, lstem, NULL, cat, nc);
            if (c >= 0) {
                int poster_ok = fetch_poster(&cat[c], pb);
                movieinfo_save(full, &cat[c], poster_ok ? pb : NULL, POSTER_W, POSTER_H);
                fetch_sub(full, cat[c].sub);
                done[i] = 1; got++;          /* matched (priority-first); a missing poster is
                                              * refetched next run since movieinfo_have needs one */
            }
        }
    }
    free(pb); free(cat);
    char m[128]; snprintf(m, sizeof m, "%sMatched %d of %d movie%s.\n%s",
           cancelled ? "Cancelled.\n" : "", got, todo, todo == 1 ? "" : "s",
           (got < todo && !cancelled) ? "(no catalog match for the rest)" : "");
    msg_screen("GET INFO", m);
}

/* Library GET INFO: refresh just this movie, in place. */
static void lib_scrape_one(int i) {
    CatEntry *e = &g_lib[i];
    /* SUPER MOFLEX (file OR a show whose episodes carry trailers): import locally, no network */
    char au[48], sb[64]; int nsub = 0;
    if (entry_super(e, au, sizeof au, sb, sizeof sb, &nsub)) {
        char rep[PATHLEN + NAMELEN];
        if (e->is_zip == 2) { if (!show_first_episode(e, rep, sizeof rep)) rep[0] = 0; }
        else snprintf(rep, sizeof rep, "%s", e->url);
        int ok = e->is_zip == 2 ? trailer_import_movieinfo_key(rep, e->url, 1)
                                 : trailer_import_movieinfo(e->url);
        if (ok) lib_refresh_entry(i);
        /* we just probed the trailer: keep what it told us on the entry, so the (S) badge and
         * the Audio/Subs lines survive a Get Info without waiting for the next full rescan */
        e->super = 1;
        snprintf(e->audio_langs, sizeof e->audio_langs, "%s", au);
        snprintf(e->sub_langs, sizeof e->sub_langs, "%s", sb);
        lib_save_cache();
        char m[200];
        snprintf(m, sizeof m, "SUPER MOFLEX detected.\nInfo + artwork loaded from the file.\nAudio: %s\nSubtitles: %d language%s",
                 au[0] ? au : "-", nsub, nsub == 1 ? "" : "s");
        msg_screen("SUPER MOFLEX", m);
        return;
    }
    char path[CAT_URLLEN]; snprintf(path, sizeof path, "%s", e->url);
    int r = scrape_one_stem(path, e->name);
    if (r > 0) { lib_refresh_entry(i); lib_save_cache(); }
    char m[160];
    snprintf(m, sizeof m, "%s%s",
             r == 1 ? "Info + artwork saved."
           : r == 2 ? "Info saved, but the poster\ndidn't download. Try again for the art."
           : r == -1 ? "Could not download the catalog.\nCheck the connection and try again."
           : r == -2 ? "Out of memory.\nRestart the app and try again."
                    : "No catalog had this title.",
             r <= 0 ? "" : s_scrape_sub == 1 ? "\nSubtitles downloaded."
                     : s_scrape_sub == 2 ? "\nSubtitles already present." : "\nNo subtitles in the catalog.");
    msg_screen("GET INFO", m);
}

/* Library GET INFO (batch): fill in every movie in the current list that's MISSING info. */
static void lib_scrape_missing(int *idx, int ni) {
    if (osGetWifiStrength() == 0) {   /* nothing here can work offline; do not spend the timeouts */
        msg_screen("GET INFO", "No wireless connection.\nConnect to wifi and try again.");
        return;
    }
    load_sources();
    CatEntry *cat = NULL;
    u16 *pb = (u16 *)malloc((size_t)POSTER_W * POSTER_H * sizeof(u16));
    static char done[LIB_MAX];
    int todo = 0;
    for (int i = 0; i < ni; i++) {
        done[i] = movieinfo_have(g_lib[idx[i]].url) ? 1 : 0;
        if (!done[i] && trailer_import_movieinfo(g_lib[idx[i]].url)) { done[i] = 1; lib_refresh_entry(idx[i]); }
        if (!done[i]) todo++;
    }
    if (!pb || todo == 0) {
        msg_screen("GET INFO", todo == 0 ? "Every movie here already has info." : "Out of memory.");
        free(pb); free(cat); return;
    }
    int got = 0, cancelled = 0;
    for (int s = 0; s < nsources && got < todo && !cancelled; s++) {
        printf("\x1b[2J\x1b[H=== GET INFO (all) ===\n\nFetching %.24s catalog...\n(%d/%d matched)\n",
               sources[s].name, got, todo);
        gfxFlushBuffers(); gfxSwapBuffers();
        char *json = NULL; size_t len = 0;
        if (!download_to_mem(sources[s].url, &json, &len, 32 * 1024 * 1024)) continue;
        free(cat); cat = NULL;
        int nc = catalog_parse_alloc(json, sources[s].kind, sources[s].dl_base, sources[s].art_base, &cat);
        free(json);
        if (nc < 0) nc = 0;
        int scanned = 0;
        for (int i = 0; i < ni && got < todo; i++) {
            if (done[i]) continue;
            hidScanInput();
            if (hidKeysDown() & KEY_B) { cancelled = 1; break; }
            scanned++;
            printf("\x1b[H=== GET INFO (all) ===\x1b[K\n\nSource: %.24s\x1b[K\nMatched: %d / %d\x1b[K\n"
                   "Checking %d: %.28s\x1b[K\n\nB: cancel\x1b[K\n\x1b[J",
                   sources[s].name, got, todo, scanned, g_lib[idx[i]].name);
            gfxFlushBuffers(); gfxSwapBuffers();
            char lstem[192]; local_stem(g_lib[idx[i]].url, lstem, sizeof lstem);
            int c = scr_find(g_lib[idx[i]].url, lstem, NULL, cat, nc);
            if (c >= 0) {
                int poster_ok = fetch_poster(&cat[c], pb);
                movieinfo_save(g_lib[idx[i]].url, &cat[c], poster_ok ? pb : NULL, POSTER_W, POSTER_H);
                fetch_sub(g_lib[idx[i]].url, cat[c].sub);
                lib_refresh_entry(idx[i]);
                done[i] = 1; got++;
            }
        }
    }
    free(pb); free(cat);
    lib_save_cache();
    char m[128]; snprintf(m, sizeof m, "%sMatched %d of %d movie%s.\n%s",
           cancelled ? "Cancelled.\n" : "", got, todo, todo == 1 ? "" : "s",
           (got < todo && !cancelled) ? "(no catalog match for the rest)" : "");
    msg_screen("GET INFO", m);
}

/* Rescan Library button: same experience as the startup flow -- say how many new videos were
 * found, then offer art & info for whatever is missing it. */
static void lib_rescan_interactive(void) {
    int before = g_lib_n;
    lib_rescan();
    int added = g_lib_n - before; if (added < 0) added = 0;
    char found[64];
    if (added > 0) snprintf(found, sizeof found, "%d new video%s added.", added, added == 1 ? "" : "s");
    else           snprintf(found, sizeof found, "No new videos found.");
    int *idx = (int *)malloc(sizeof(int) * (g_lib_n ? g_lib_n : 1)); int ni = 0;
    if (idx) for (int j = 0; j < g_lib_n; j++) if (!movieinfo_have(g_lib[j].url)) {
        if (g_lib[j].is_zip == 2) {   /* SHOW folder: series info from any episode's trailer */
            if (show_collect_eps(g_lib[j].name, g_lib[j].url) > 0 &&
                trailer_import_movieinfo_key(s_epfile[0], g_lib[j].url, 1)) { lib_refresh_entry(j); continue; }
        } else if (trailer_import_movieinfo(g_lib[j].url)) { lib_refresh_entry(j); continue; }
        idx[ni++] = j;
    }
    if (ni > 0) {
        char body[192];
        if (osGetWifiStrength() == 0) {
            /* Offering a download with no wireless is offering something that cannot work: the
             * catalogue fetch burns its 20s connect timeout per source and then reports
             * "matched 0", which reads like a failure of the app rather than an absence of
             * network. Say what is actually wrong and let them get on with it. */
            snprintf(body, sizeof body, "%s\n%d video%s missing art & info,\n"
                     "but there is no wireless connection.\n"
                     "Connect to wifi and use\nRescan Library to fetch it.",
                     found, ni, ni == 1 ? "" : "s");
            msg_screen("LIBRARY", body);
        } else {
            snprintf(body, sizeof body, "%s\n%d video%s missing art & info.\nDownload art & info?",
                     found, ni, ni == 1 ? "" : "s");
            if (prompt2("LIBRARY", body, "DOWNLOAD", "SKIP") == 0) lib_scrape_missing(idx, ni);
        }
    } else msg_screen("LIBRARY", found);
    free(idx);
}

/* ---- startup: detect movies added outside the app (browser download, PC copy, upload) and offer
 * a rescan; after rescanning, offer art + info download for the new arrivals. ---- */
static int startup_detect_poll(void);
/* Channel-aware update check: ONE ELF serves all three CIA identities, so the channel comes from
 * our own TitleID at runtime (UniqueID 0xf8a2c stable / 0xf8a2d beta / 0xf8a2e mp4). Each build
 * compares against ITS OWN release's latest.txt -- the beta used to check the production number
 * and never noticed newer beta builds. (3DSX/HBL has no matching UniqueID -> stable URL.) */
#define LATEST_URL_STABLE "https://github.com/brainphreak/clownsec-moflex-player/releases/download/v1.0/latest.txt"
#define LATEST_URL_BETA   "https://github.com/brainphreak/clownsec-moflex-player/releases/download/v1.1.0-beta/latest.txt"
#define LATEST_URL_MP4    "https://github.com/brainphreak/clownsec-moflex-player/releases/download/mp4-beta/latest.txt"
/* engine test channel (UniqueID 0xf8a2f, builds made with TEST_CHANNEL=1): installs beside the
 * official app and only ever updates from its own release */
#define LATEST_URL_TEST   "https://github.com/brainphreak/clownsec-moflex-player/releases/download/engine-test/latest.txt"
/* The same files are mirrored on clownsec.com in GitHub's layout (<release tag>/latest.txt with the
 * channel's .cia/.3dsx beside it): when GitHub's release downloads fail (they 504'd for hours on
 * 2026-11-08 and every player silently saw "no update"), the check and the download fall back. */
#define LATEST_URL_STABLE_M "https://www.clownsec.com/player/v1.0/latest.txt"
#define LATEST_URL_BETA_M   "https://www.clownsec.com/player/v1.1.0-beta/latest.txt"
#define LATEST_URL_MP4_M    "https://www.clownsec.com/player/mp4-beta/latest.txt"
#define LATEST_URL_TEST_M   "https://www.clownsec.com/player/engine-test/latest.txt"
#define UPD_SOURCES 2                 /* 0 = GitHub, 1 = clownsec.com mirror */
static int s_upd_src = 0;             /* the source whose latest.txt answered: download from it first */
static const char *latest_url_n(int src) {
#ifdef UPDATE_TEST_URL
    (void)src;
    return UPDATE_TEST_URL;
#endif
#ifdef TEST_CHANNEL
    return src ? LATEST_URL_TEST_M : LATEST_URL_TEST;   /* the .3dsx too: HBL has no TitleID to tell */
#endif
    u64 tid = 0;
    APT_GetProgramID(&tid);
    u32 uid = (u32)((tid >> 8) & 0xFFFFF);
    if (uid == 0xf8a2f) return src ? LATEST_URL_TEST_M : LATEST_URL_TEST;
    if (uid == 0xf8a2d) return src ? LATEST_URL_BETA_M : LATEST_URL_BETA;
    if (uid == 0xf8a2e) return src ? LATEST_URL_MP4_M : LATEST_URL_MP4;
    return src ? LATEST_URL_STABLE_M : LATEST_URL_STABLE;
}
static char s_upd[24] = ""; static int s_upd_shown = 0;
static char s_upd_md5[33] = "";   /* latest.txt line 2 (optional): MD5 of the channel's .cia */
static int s_upd_quit = 0;        /* an update installed: home_gui returns so main() exits */
static volatile int s_dtw_exit = 1;   /* worker thread fully finished (fetch included) */
/* Parse a leading "MAJOR.MINOR" out of s WITHOUT scanf (no newlib locale involvement). */
static void ver_parse(const char *s, int *a, int *b) {
    int *cur = a; *a = *b = 0;
    for (; *s; s++) {
        if (*s >= '0' && *s <= '9') *cur = *cur * 10 + (*s - '0');
        else if (*s == '.' && cur == a) cur = b;
        else break;
    }
}
static volatile int s_upd_answered;   /* a source gave a real version this check (manual check) */
static int s_upd_tries = 8;             /* rounds before giving up (a manual check asks twice) */
static void update_check(void) {   /* worker thread; printf-free so it can't hit the locale fault */
    for (int try = 0; try < s_upd_tries && !s_dt_abort; try++) {
        if (try) for (int w = 0; w < 50 && !s_dt_abort; w++) svcSleepThread(100 * 1000 * 1000LL);   /* 5s, abortable */
        if (osGetWifiStrength() == 0) continue;   /* offline or still associating -> retry, never block */
        char *buf = NULL; size_t len = 0;
        int ld = 0, ln = 0, cd = 0, cn = 0, src;
        /* A server error still "downloads": GitHub's 504 is a 92-byte HTML page that parses as
         * version 0. Only a body that starts with a real "MAJOR.MINOR" counts as an answer;
         * anything else tries the mirror, then the next round. */
        /* Ask EVERY source and keep the newest answer: GitHub's download link is cached for minutes
         * after a release, so a stale-but-valid reply from it hid an update the mirror already had. */
        int best_src = -1;
        for (src = 0; src < UPD_SOURCES && !s_dt_abort; src++) {
            char *b = NULL; size_t bl = 0; int d = 0, n = 0;
            if (download_to_mem(latest_url_n(src), &b, &bl, 256) && b) {
                b[bl < 255 ? bl : 255] = 0;
                ver_parse(b, &d, &n);
                if (b[0] >= '0' && b[0] <= '9' && d > 0 && (best_src < 0 || d > ld || (d == ld && n > ln))) {
                    free(buf); buf = b; b = NULL; len = bl; ld = d; ln = n; best_src = src;
                }
            }
            free(b);
        }
        if (!buf) continue;                       /* no source answered -> retry */
        s_upd_answered = 1;
        src = best_src;
        s_upd_src = src;
        ver_parse(BUILD_TAG, &cd, &cn);
        if (ld > cd || (ld == cd && ln > cn)) {   /* copy "MAJOR.MINOR" verbatim, no snprintf */
            int j = 0;
            for (const char *pp = buf; *pp && j < (int)sizeof s_upd - 1; pp++) {
                if ((*pp >= '0' && *pp <= '9') || *pp == '.') s_upd[j++] = *pp; else break;
            }
            s_upd[j] = 0;
            /* line 2, when published: the CIA's MD5. Builds before the self-updater read only the
             * leading number, so the extra line never confused them. */
            const char *nl = strchr(buf, '\n');
            if (nl) {
                int k = 0;
                for (const char *pp = nl + 1; *pp && k < 32; pp++) {
                    char c = *pp;
                    if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
                    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) s_upd_md5[k++] = c;
                    else if (k) break;
                }
                s_upd_md5[k == 32 ? 32 : 0] = 0;
            }
        }
        free(buf);
        return;
    }
}
static void detect_worker(void *arg) {
    (void)arg;
    /* No automatic SD walk on boot anymore: it contended the card during resume (20s+ starts) and
     * formatting non-ASCII filenames on this libctru thread crashed. Files added from a computer are
     * picked up by the manual "Rescan Library". This worker now only runs the tiny update check. */
    if (!s_dt_abort) update_check();
    s_dt_done = 1;
    s_dtw_exit = 1;
}

static void startup_new_movie_check(void) {
    if (lib_load_cache() == 0) {
        /* FIRST RUN: no library yet -- the most important time to create it. */
        if (prompt2("VIDEO LIBRARY", "No video library yet.\nScan the SD card for videos now?",
                    "SCAN", "LATER") != 0) return;
        lib_rescan();
        if (g_lib_n == 0) { msg_screen("LIBRARY", "No videos found on the SD card.\nDownload or add some first."); return; }
        int *idx = (int *)malloc(sizeof(int) * g_lib_n); int ni = 0;   /* offer art+info for all missing */
        if (idx) {
            for (int j = 0; j < g_lib_n; j++) if (!movieinfo_have(g_lib[j].url)) {
                if (g_lib[j].is_zip == 2) {
                    if (show_collect_eps(g_lib[j].name, g_lib[j].url) > 0 &&
                        trailer_import_movieinfo_key(s_epfile[0], g_lib[j].url, 1)) { lib_refresh_entry(j); continue; }
                } else if (trailer_import_movieinfo(g_lib[j].url)) { lib_refresh_entry(j); continue; }
                idx[ni++] = j;
            }
            if (ni > 0) {
                if (prompt2("GET INFO", "Download art & info?", "DOWNLOAD", "SKIP") == 0) lib_scrape_missing(idx, ni);
            }
            free(idx);
        }
        return;
    }

    /* Library exists: do NOT auto-scan the SD on boot. Walking a 256GB card on a background thread
     * made resume slow (card contention) and was fragile; the manual "Rescan Library" covers files
     * added from a computer. We still kick off the tiny printf-free update check in the background. */
    s_new_n = 0; s_newlist = NULL; s_dt_hash = NULL;
    s_dt_done = 0; s_dt_abort = 0; s_dt_consumed = 0; s_dtw_exit = 0;
    s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (!threadCreate(detect_worker, NULL, 32 * 1024, prio + 1, -2, true)) {
        s_dt_done = 1; s_dtw_exit = 1;   /* couldn't thread -> skip (never fetch on the main thread) */
    }
}

/* ---- self-update: fetch this channel's CIA, check it, install it over ourselves, restart ----
 * The asset sits beside latest.txt in the same release, named per channel. A .3dsx run from the
 * Homebrew Launcher cannot install a CIA (and has no title to relaunch), so it overwrites its own
 * .3dsx instead -- the path HBL launched it from is argv[0]. */
#define UPD_CIA_TMP  "sdmc:/moflex_player/update.cia"
#define UPD_3DSX_TMP "sdmc:/moflex_player/update.3dsx"
extern int __system_argc;
extern char **__system_argv;
static void upd_asset_url(char *out, size_t n, const char *ext, int src) {
    const char *lu = latest_url_n(src), *sl = strrchr(lu, '/');
    int base = sl ? (int)(sl - lu) + 1 : 0;
    u64 tid = 0; APT_GetProgramID(&tid);
    u32 uid = (u32)((tid >> 8) & 0xFFFFF);
    const char *nm = uid == 0xf8a2d ? "clownsec_player_beta" : uid == 0xf8a2e ? "clownsec_player_mp4" : "clownsec_player";
#ifdef TEST_CHANNEL
    nm = "clownsec_player_test";
#else
    if (uid == 0xf8a2f) nm = "clownsec_player_test";
#endif
    snprintf(out, n, "%.*s%s%s", base, lu, nm, ext);
}
static void upd_screen(const char *title, const char *line, int pct) {
    ui_begin(GFX_BOTTOM);
    ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
    ui_text_center_fit(UI_W / 2, 12, 2, UI_NEON, title, UI_W - 16);   /* long names (Plex libraries) shrink to fit */
    ui_glow_round(28, 40, UI_W - 56, 2, 1, UI_NEON, 3, 30);
    ui_fill_round(28, 40, UI_W - 56, 2, 1, UI_NEON);
    ui_text_center(UI_W / 2, 68, 1, UI_NEONC, line);
    if (pct >= 0) {
        int bx = 20, bw = UI_W - 40, by = 104, bh = 16;
        ui_fill_round(bx, by, bw, bh, bh / 2, TH_TRACK);
        int fw = bw * pct / 100; if (fw > 0) ui_fill_round(bx, by, fw, bh, bh / 2, UI_NEON);
        char pl[16]; snprintf(pl, sizeof pl, "%d%%", pct);
        ui_text_center(UI_W / 2, by + bh + 8, 1, UI_INK, pl);
    }
    ui_text_center(UI_W / 2, 180, 1, UI_DIM, "Do not turn off the system.");
    ui_present();
    gfxFlushBuffers(); gfxSwapBuffers();
}
/* 1 when the file's MD5 matches the 32-hex `want`, or when no MD5 was published (AM still checks
 * every content hash in the CIA against its TMD, so a damaged CIA fails the install either way). */
static int upd_md5_ok(const char *path, const char *want) {
    if (!want[0]) return 1;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char *buf = (unsigned char *)malloc(64 * 1024), dg[16];
    if (!buf) { fclose(f); return 0; }
    mbedtls_md5_context c; mbedtls_md5_init(&c); mbedtls_md5_starts_ret(&c);
    size_t n;
    while ((n = fread(buf, 1, 64 * 1024, f)) > 0) mbedtls_md5_update_ret(&c, buf, n);
    mbedtls_md5_finish_ret(&c, dg); mbedtls_md5_free(&c);
    free(buf); fclose(f);
    char hex[33];
    for (int i = 0; i < 16; i++) snprintf(hex + i * 2, 3, "%02x", dg[i]);
    return strcmp(hex, want) == 0;
}
static int upd_cia_install(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    const size_t CH = 128 * 1024;
    u8 *buf = (u8 *)malloc(CH);
    if (!buf || sz <= 0 || R_FAILED(amInit())) { free(buf); fclose(f); return 0; }
    Handle h; int ok = 0;
    if (R_SUCCEEDED(AM_StartCiaInstall(MEDIATYPE_SD, &h))) {
        u64 off = 0; ok = 1; u64 last = 0;
        size_t n;
        while ((n = fread(buf, 1, CH, f)) > 0) {
            u32 wr = 0;
            if (R_FAILED(FSFILE_Write(h, &wr, off, buf, (u32)n, 0)) || wr != n) { ok = 0; break; }
            off += n;
            u64 now = osGetTime();
            if (now - last >= 100) { last = now; upd_screen("INSTALLING", "Clownsec Player", (int)(off * 100 / (u64)sz)); }
        }
        if (ok && (long)off != sz) ok = 0;
        if (ok) ok = R_SUCCEEDED(AM_FinishCiaInstall(h));
        else AM_CancelCIAInstall(h);
    }
    amExit(); free(buf); fclose(f);
    return ok;
}
/* Returns 1 when the new build is on the card and the app should exit (it relaunches itself). */
static int self_update_(void);
static int self_update(void) {
    s_idle_hold = 1;                 /* no screens-off while it downloads, checks and installs */
    int r = self_update_();
    s_idle_hold = 0;
    return r;
}
static int self_update_(void) {
    int hbl = envIsHomebrew();
    const char *self = (hbl && __system_argc > 0 && __system_argv && __system_argv[0] &&
                        !strncmp(__system_argv[0], "sdmc:/", 6)) ? __system_argv[0] : NULL;
    if (hbl && !self) {
        msg_screen("UPDATE", "Can't find this .3dsx on the SD card.\nRedownload it via the QR / FBI.");
        return 0;
    }
    {   /* a power cut mid-install leaves no working player: insist on charge */
        u8 lvl = 5, chg = 1;
        if (R_SUCCEEDED(ptmuInit())) { PTMU_GetBatteryLevel(&lvl); PTMU_GetBatteryChargeState(&chg); ptmuExit(); }
        if (lvl < 2 && !chg) { msg_screen("UPDATE", "Battery is low.\nPlug in the charger and try again."); return 0; }
    }
    {   /* room for the download, and for the system to install it */
        u32 fr, tot;
        if (sd_space_mb(&fr, &tot) && fr < 40) {
            char m[160];
            snprintf(m, sizeof m, "The SD card is too full to update:\n%lu MB free (about 40 MB needed).\n\nDelete a video or two, then try\nagain.", (unsigned long)fr);
            msg_screen("UPDATE", m);
            return 0;
        }
    }
    /* read latest.txt again: the startup check may be hours old, and a build published since
     * then replaced the file at the same URL -- its download then failed the OLD build's MD5
     * every time ("The download was damaged") until the app was restarted */
    upd_screen("CHECKING", "Clownsec Player", -1);
    if (s_dtw_exit) { int t = s_upd_tries; s_upd_tries = 1; update_check(); s_upd_tries = t; }
    char url[256];
    const char *tmp = hbl ? UPD_3DSX_TMP : UPD_CIA_TMP;
    mkdir("sdmc:/moflex_player", 0777);
    snprintf(g_dl_name, sizeof g_dl_name, "Clownsec Player %s", s_upd);
    s_sleep_pending = 0;
    aptSetSleepAllowed(false);
    dl_wifi_hold(1);
    /* the source that answered the check first, then the other one: a CIA that fails on GitHub
     * (or arrives damaged) gets a second chance from the mirror. Both serve the same file, so the
     * one MD5 from latest.txt checks either. */
    bool got = false; int md5_bad = 0;
    long http = 0;
    /* A source crawling below 16 KB/s for 20 s (the whole file would take 7+ minutes) gives way to
     * the other one; the last source is never cut off for speed. CANCEL stops the update outright
     * -- it used to just move on to the next source, so it looked like it did nothing. */
    /* Each source gets 2 attempts, then the other one, twice round (GitHub, mirror, GitHub,
     * mirror): a bad connection to one moves on in seconds instead of 5 attempts with backoff --
     * minutes on one server, which looked like a hang. The screen says which server it is. */
    int cancelled = 0;
    const int tries = 2 * UPD_SOURCES;
    download_set_tries(2);
    for (int k = 0; k < tries && !got; k++) {
        int src = (s_upd_src + k) % UPD_SOURCES;
        upd_asset_url(url, sizeof url, hbl ? ".3dsx" : ".cia", src);
        remove(tmp);
        download_discard_partial(url);   /* same URL every release: never resume an older build's bytes */
        g_last_prog = 0;
        s_dl_cancelled = s_dl_too_slow = 0; s_dl_win_t = 0;
        snprintf(g_dl_name, sizeof g_dl_name, "Clownsec Player %s (from %s)", s_upd, src == 0 ? "GitHub" : "clownsec.com");
        s_dl_slow_kbs = k + 1 < tries ? 16 : 0;   /* only the very last try is never cut off for speed */
        got = download_to_file(url, tmp, dl_progress, NULL);
        s_dl_slow_kbs = 0;
        if (!got && s_dl_cancelled) { cancelled = 1; download_discard_partial(url); break; }
        if (!got) { http = download_last_http(); download_discard_partial(url); continue; }
        upd_screen("CHECKING", "Clownsec Player", -1);
        if (!upd_md5_ok(tmp, s_upd_md5)) { got = false; md5_bad = 1; remove(tmp); }
    }
    download_set_tries(0);
    dl_wifi_hold(0);
    if (cancelled) {
        remove(tmp); sleep_reallow();
        msg_screen("UPDATE", "Update cancelled.\nNothing was changed.");
        return 0;
    }
    if (!got && md5_bad) {
        sleep_reallow();
        msg_screen("UPDATE", "The download was damaged.\nNothing was changed. Try again.");
        return 0;
    }
    if (!got) {
        sleep_reallow();
        char m[96];
        if (http == 404) snprintf(m, sizeof m, "The update file isn't published yet.\nTry again later.");
        else snprintf(m, sizeof m, "The download stopped.\nNothing was changed.");
        msg_screen("UPDATE", m);
        return 0;
    }
    int ok;
    if (hbl) {   /* swap the .3dsx in place; the old one stays until the new one is whole */
        char bak[PATHLEN + NAMELEN];
        snprintf(bak, sizeof bak, "%s.old", self);
        remove(bak);
        ok = rename(self, bak) == 0;
        if (ok && rename(tmp, self) != 0) { rename(bak, self); ok = 0; }
        if (ok) remove(bak);
    } else {
        upd_screen("INSTALLING", "Clownsec Player", 0);
        ok = upd_cia_install(tmp);
    }
    remove(tmp);
    sleep_reallow();
    if (!ok) { msg_screen("UPDATE", "The install failed.\nThe current version is unchanged."); return 0; }
    char m[96];
    if (hbl) snprintf(m, sizeof m, "Updated to %s.\nStart it again from the\nHomebrew Launcher.", s_upd);
    else {   /* a CIA relaunches itself: a short countdown (A restarts now), no button to press */
        aptSetChainloaderToSelf();
        for (int left = 3; left > 0 && aptMainLoop(); left--) {
            snprintf(m, sizeof m, "Updated to %s. Restarting in %d...", s_upd, left);
            msg_screen_nowait("UPDATE INSTALLED", m);
            int a = 0;
            for (int f = 0; f < 60 && aptMainLoop(); f++) {
                hidScanInput();
                if (hidKeysDown() & KEY_A) { a = 1; break; }
                gspWaitForVBlank();
            }
            if (a) break;
        }
        return 1;
    }
    msg_screen_btn("UPDATE INSTALLED", m, "OKAY");
    return 1;
}

static int startup_detect_poll(void);
/* Tap on the version: check now instead of only at start-up. 1 = an update installed (exit). */
static int update_check_now(void) {
    if (!s_upd[0]) {
        if (!s_dtw_exit) { msg_screen("UPDATES", "Already checking for an update.\nTry again in a moment."); return 0; }
        s_upd_answered = 0; s_upd_tries = 2;
        s_dt_done = 0; s_dt_abort = 0; s_dt_consumed = 1; s_dtw_exit = 0;   /* consumed: no new-video prompt */
        s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        if (!threadCreate(detect_worker, NULL, 32 * 1024, prio + 1, -2, true)) { s_dtw_exit = 1; return 0; }
        msg_screen_nowait("UPDATES", "Checking for updates...\n\nB - cancel");
        while (aptMainLoop() && !s_dtw_exit) {
            hidScanInput();
            if (hidKeysDown() & KEY_B) s_dt_abort = 1;   /* the worker stops at its next step */
            svcSleepThread(50 * 1000 * 1000LL);
        }
        s_upd_tries = 8;
        if (s_dt_abort) return 0;
        if (!s_upd[0]) {
            char m[96];
            if (s_upd_answered) snprintf(m, sizeof m, "You're up to date.\n\nThis is build %s.", BUILD_TAG);
            else snprintf(m, sizeof m, "Couldn't reach the update server.\nIs Wi-Fi on?");
            msg_screen("UPDATES", m);
            return 0;
        }
    }
    s_upd_shown = 0;                     /* offer it (again) */
    startup_detect_poll();
    return s_upd_quit;
}

/* Home screen polls this once per frame; runs the prompts when the background walk lands. */
static int startup_detect_poll(void) {
    if (s_upd[0] && !s_upd_shown) {   /* newer build published */
        s_upd_shown = 1;
        char um[96];
        snprintf(um, sizeof um, "A newer build is available:\n%s (you have %s).\nInstall it now?", s_upd, BUILD_TAG);
        if (prompt2("UPDATE AVAILABLE", um, "UPDATE", "LATER") == 0 && self_update())   /* once per session */
            s_upd_quit = 1;
        return 1;
    }
    if (s_dt_consumed || !s_dt_done) return 0;
    s_dt_consumed = 1;
    free(s_dt_hash); s_dt_hash = NULL;
    if (s_new_n == 0) { free(s_newlist); s_newlist = NULL; return 0; }

    char msg[200];
    {   /* name the finds so "it keeps finding something" is diagnosable at a glance */
        char n1[40] = "", n2[40] = "";
        int tracked = s_new_n < NEWLIST_MAX ? s_new_n : NEWLIST_MAX;
        for (int i = 0, shown = 0; i < tracked && shown < 2; i++, shown++) {
            const char *b = strrchr(s_newlist[i], '/'); b = b ? b + 1 : s_newlist[i];
            char nm[64]; snprintf(nm, sizeof nm, "%s", b); strip_ext(nm);
            snprintf(shown == 0 ? n1 : n2, 40, "%.38s", nm);
        }
        if (s_new_n == 1)      snprintf(msg, sizeof msg, "Found:\n%s\nAdd it to the Library?", n1);
        else if (s_new_n == 2) snprintf(msg, sizeof msg, "Found:\n%s\n%s\nAdd them to the Library?", n1, n2);
        else                   snprintf(msg, sizeof msg, "Found %d new videos, e.g.:\n%s\n%s\nAdd them to the Library?",
                                        s_new_n, n1, n2);
    }
    if (prompt2("NEW VIDEOS", msg, "ADD", "LATER") != 0) { free(s_newlist); s_newlist = NULL; return 1; }
    int before = g_lib_n;
    if (s_new_n <= NEWLIST_MAX) lib_add_new();   /* instant: append the found files, no second walk */
    else lib_rescan();                           /* too many to have tracked -> full rescan */
    int added = g_lib_n - before; if (added < 0) added = 0;

    /* offer art + info for the new arrivals that don't have any yet. A recorded FOLDER maps to the
     * show entries it produced (real url OR virtual "<dir>/<Show>" children). */
    static int idx[NEWLIST_MAX]; int ni = 0;
    int tracked = s_new_n < NEWLIST_MAX ? s_new_n : NEWLIST_MAX;
    for (int i = 0; i < tracked; i++) {
        size_t pl = strlen(s_newlist[i]);
        for (int j = 0; j < g_lib_n && ni < NEWLIST_MAX; j++) {
            int match = !strcmp(g_lib[j].url, s_newlist[i]) ||
                        (g_lib[j].is_zip == 2 && !strncmp(g_lib[j].url, s_newlist[i], pl) && g_lib[j].url[pl] == '/');
            if (!match || movieinfo_have(g_lib[j].url)) continue;
            int dup = 0;
            for (int k = 0; k < ni; k++) if (idx[k] == j) dup = 1;
            if (!dup) idx[ni++] = j;
        }
    }
    free(s_newlist); s_newlist = NULL;
    char am[96];
    snprintf(am, sizeof am, "%d video%s added to the Library.", added, added == 1 ? "" : "s");
    if (ni == 0) { msg_screen("NEW VIDEOS", am); return 1; }   /* always confirm what happened */
    snprintf(am + strlen(am), sizeof am - strlen(am), "\nDownload art & info?");
    if (prompt2("NEW VIDEOS", am, "DOWNLOAD", "SKIP") == 0) lib_scrape_missing(idx, ni);
    return 1;
}

/* Edit a library entry's info by hand (re-organize genres/categories on the console).
 * Fields edit via the keyboard (pre-filled); SAVE persists to the .nfo (poster untouched). */
static void lib_edit_menu(int li) {
    if (li < 0 || li >= g_lib_n) return;
    CatEntry e = g_lib[li];   /* edit a copy; nothing changes until SAVE */
    for (;;) {
        char i0[48], i1[44], i2[48], i3[24];
        snprintf(i0, sizeof i0, "Name: %.36s", e.name);
        snprintf(i1, sizeof i1, "Category: %.28s", e.category);
        snprintf(i2, sizeof i2, "Genres: %.34s", e.genres);
        snprintf(i3, sizeof i3, "Year: %d", e.year);
        const char *items[6] = { i0, i1, i2, i3, "SAVE", "Cancel" };
        int c = ui_menu("EDIT INFO", e.fname, items, 6);
        if (c < 0 || c == 5) return;
        if (c == 4) {
            movieinfo_save(e.url, &e, NULL, 0, 0);   /* NULL poster = keep the existing art */
            lib_refresh_entry(li);
            lib_save_cache();
            msg_screen("EDIT INFO", "Saved.");
            return;
        }
        SwkbdState s;
        char buf[160]; char yb[8];
        if (c == 3) { swkbdInit(&s, SWKBD_TYPE_NUMPAD, 1, 4); snprintf(yb, sizeof yb, "%d", e.year); swkbdSetInitialText(&s, yb); }
        else {
            swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, -1);
            swkbdSetInitialText(&s, c == 0 ? e.name : c == 1 ? e.category : e.genres);
        }
        swkbdSetHintText(&s, c == 0 ? "Name" : c == 1 ? "Category (e.g. Movies, TV Shows)"
                          : c == 2 ? "Genres (comma separated)" : "Year");
        if (swkbdInputText(&s, buf, sizeof buf) != SWKBD_BUTTON_RIGHT) continue;
        if (c == 0 && buf[0]) { snprintf(e.name, sizeof e.name, "%s", buf);
                                snprintf(e.title, sizeof e.title, "%s", buf); }   /* title is what persists */
        else if (c == 1 && buf[0]) snprintf(e.category, sizeof e.category, "%s", buf);
        else if (c == 2) snprintf(e.genres, sizeof e.genres, "%s", buf);
        else if (c == 3) e.year = atoi(buf);
    }
}

/* Mark every embedded video in a CIA watched/unwatched in one shot. */
static void cia_watched_set_all(const char *path, int on) {
    CiaMoflex list[64];
    int nc = cia_list_moflex(path, list, 64);
    for (int i = 0; i < nc; i++) moflex_watched_set_at(path, list[i].off, on);
}

static void lib_getinfo_menu(int *idx, int ni, int csel) {
    (void)ni;   /* batch fetch lives in the rescan flow now */
    const CatEntry *ce = &g_lib[idx[csel]];
    int is_cia = cia_is_cia(ce->fname);
    int watched = ce->is_zip != 2 && (is_cia ? cia_status(ce->url) == 2 : moflex_watched(ce->url));
    const char *items[3] = { "Download Info", "Edit Info", watched ? "Mark Unwatched" : "Mark Watched" };
    int nit = ce->is_zip == 2 ? 2 : 3;   /* shows: no single watched flag */
    int c = ui_menu("VIDEO INFO", ce->name, items, nit);   /* B backs out */
    if (c == 0) {
        /* never silently overwrite hand edits: confirm before re-downloading existing info */
        if (movieinfo_have(ce->url) &&
            prompt2("DOWNLOAD INFO", "Info already exists for this video.\nUpdating replaces any edits.",
                    "UPDATE", "KEEP") != 0) return;
        lib_scrape_one(idx[csel]);
    } else if (c == 1) lib_edit_menu(idx[csel]);
    else if (c == 2) {
        if (is_cia) cia_watched_set_all(ce->url, !watched);
        else moflex_watched_set(ce->url, !watched);
        s_vs[idx[csel]] = 0xFF;
    }
}

/* GET INFO chooser (X in Open Video): fetch metadata for just this movie, or every movie in
 * the folder that's missing it. */
static void getinfo_menu(void) {
    if (nentries == 0) return;
    int is_movie = !entries[sel].is_dir && is_moflex(entries[sel].name);
    const char *items[2]; int act[2]; int n = 0;
    if (is_movie) { items[n] = "Download Info";          act[n++] = 0; }
    items[n] = "Download All Missing Here"; act[n++] = 1;
    int c = ui_menu("VIDEO INFO", is_movie ? entries[sel].name : NULL, items, n);   /* B backs out */
    if (c < 0) return;
    int a = act[c];
    if (a == 0) {
        char full[PATHLEN + NAMELEN]; snprintf(full, sizeof full, "%s%s", cwd, entries[sel].name);
        /* never silently overwrite existing/edited info */
        if (movieinfo_have(full) &&
            prompt2("DOWNLOAD INFO", "Info already exists for this video.\nUpdating replaces any edits.",
                    "UPDATE", "KEEP") != 0) return;
        int r = scrape_one(full);
        char m[160];
        snprintf(m, sizeof m, "%s%s",
                 r == 3 ? "Loaded from the SUPER MOFLEX file.\nInfo + artwork are self-contained."
               : r == 1 ? "Info + artwork saved."
               : r == 2 ? "Info saved, but the poster\ndidn't download. Try again for the art."
               : r == -1 ? "Could not download the catalog.\nCheck the connection and try again."
               : r == -2 ? "Out of memory.\nRestart the app and try again."
                        : "No catalog had this title.",
                 r <= 0 ? "" : (r == 3) ? "" : s_scrape_sub == 1 ? "\nSubtitles downloaded."
                         : s_scrape_sub == 2 ? "\nSubtitles already present." : "\nNo subtitles in the catalog.");
        msg_screen("DOWNLOAD INFO", m);
    } else if (a == 1) {
        scrape_folder();
    }
}

static void manage_menu(void) {
    if (nentries == 0) return;
    char full[PATHLEN + NAMELEN];
    snprintf(full, sizeof(full), "%s%s", cwd, entries[sel].name);
    size_t fl0 = strlen(entries[sel].name);
    int is_zipf = !entries[sel].is_dir && fl0 > 4 && !strcasecmp(entries[sel].name + fl0 - 4, ".zip");
    const char *items[5]; int n = 0, act[5];
    items[n] = "RENAME"; act[n++] = 0;
    items[n] = "DELETE"; act[n++] = 1;
    items[n] = "MOVE (cut)"; act[n++] = 2;
    if (is_zipf) { items[n] = "EXTRACT ZIP"; act[n++] = 3; }
    items[n] = "CANCEL"; act[n++] = -1;
    int mi = ui_menu("MANAGE", entries[sel].name, items, n);
    int c = (mi >= 0 && mi < n) ? act[mi] : -1;
    if (c == 0) {   /* rename in place (keyboard pre-filled with the current name) */
        char nn[NAMELEN];
        SwkbdState s;
        swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, -1);
        swkbdSetHintText(&s, "New name");
        swkbdSetInitialText(&s, entries[sel].name);
        if (swkbdInputText(&s, nn, sizeof nn) == SWKBD_BUTTON_RIGHT && nn[0] && strcmp(nn, entries[sel].name)) {
            char nf[PATHLEN + NAMELEN];
            snprintf(nf, sizeof nf, "%s%s", cwd, nn);
            if (rename(full, nf) == 0) scan();
            else msg_screen("RENAME", "Could not rename\n(name in use or invalid).");
        }
    }
    else if (c == 1) { if (confirm("Delete this item?")) { remove(full); scan(); } }
    else if (c == 2) {
        snprintf(move_src, sizeof(move_src), "%s", full);
        snprintf(move_name, sizeof(move_name), "%s", entries[sel].name);
        move_pending = 1;
    }
    else if (c == 3) {   /* extract a zip in place (e.g. a queue download whose auto-extract failed) */
        if (!file_is_zip(full)) { msg_screen("EXTRACT", "This is not a valid zip file\n(or it is incomplete)."); return; }
        char folder[PATHLEN + NAMELEN];
        size_t fl = strlen(full);
        snprintf(folder, sizeof folder, "%.*s", (int)(fl - 4), full);
        int tot = 0;
        int nf = unzip_to_dir_cb(full, folder, &tot, unzip_prog);
        char m[96];
        if (nf > 0 && nf == tot) snprintf(m, sizeof m, "Extracted %d file%s.", nf, nf == 1 ? "" : "s");
        else if (nf > 0)         snprintf(m, sizeof m, "Extracted %d of %d files.", nf, tot);
        else if (nf < 0)         snprintf(m, sizeof m, "Extraction canceled.\nThe zip file was kept.");
        else                     snprintf(m, sizeof m, tot == 0 ? "Could not open the zip." : "Extract FAILED.");
        if (nf > 0) {
            lib_add_extracted(folder, NULL);
            if (prompt2("EXTRACT", "Done. Delete the zip file now?", "DELETE", "KEEP") == 0) remove(full);
        }
        msg_screen("EXTRACT", m);
        scan();
    }
}

static void do_paste(void) {
    char dest[PATHLEN + NAMELEN];
    snprintf(dest, sizeof(dest), "%s%s", cwd, move_name);
    if (strcmp(dest, move_src) != 0) rename(move_src, dest);
    move_pending = 0;
    scan();
}

/* play a movie file, then restore the menu screens. returns the play result. */
/* Choose which embedded moflex to play when a CIA holds several. Returns index, or -1 = back. */
static int pick_moflex(const char *ciapath, const CiaMoflex *list, int n) {
    int sel = 0, top = 0, redraw = 1, tdown = 0, tx0 = 0, ty0 = 0, tsc0 = 0, tmoved = 0;
    Fling fl = {0};
    const int VIS = 5, ry0 = 54, rh = 30, gap = 4;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld(), ku = hidKeysUp();
        if (k & KEY_B) return -1;
        { static int hd, hu;
          if (nav_repeat(k, kh, NAV_DOWN, &hd)) { if (sel < n - 1) sel++; redraw = 1; }
          if (nav_repeat(k, kh, NAV_UP, &hu))   { if (sel > 0) sel--; redraw = 1; } }
        if (k & KEY_A) return sel;
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { tdown = 1; tx0 = tp.px; ty0 = tp.py; tsc0 = top; tmoved = fling_down(&fl, tp.py); }
        else if ((kh & KEY_TOUCH) && tdown) { int dy = tp.py - ty0;
            if (dy > 6 || dy < -6) tmoved = 1; fling_drag(&fl, tp.py);
            if (tmoved && n > VIS) { int maxs = n - VIS, ns = tsc0 - dy / (rh + gap);
                if (ns < 0) ns = 0; if (ns > maxs) ns = maxs; if (ns != top) { top = ns; KEEP_IN_VIEW(sel, top, VIS, n); redraw = 1; } } }
        else if ((ku & KEY_TOUCH) && tdown) { tdown = 0; fling_up(&fl, tmoved);
            if (!tmoved) for (int r = 0; r < VIS; r++) { int i = top + r; if (i >= n) break;
                int by = ry0 + r * (rh + gap);
                if (ty0 >= by && ty0 < by + rh) return i; } }
        if (n > VIS && fling_step(&fl, k, kh, &top, n - VIS, rh + gap)) { KEEP_IN_VIEW(sel, top, VIS, n); redraw = 1; }
        if (sel < top) top = sel; if (sel >= top + VIS) top = sel - VIS + 1;
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_center(UI_W / 2, 12, 2, UI_NEON, "CHOOSE VIDEO");
            char sub[32]; snprintf(sub, sizeof sub, "%d in this CIA", n);
            ui_text_center(UI_W / 2, 34, 1, UI_NEONP, sub);
            ui_glow_round(28, 48, UI_W - 56, 2, 1, UI_NEON, 3, 30);
            ui_fill_round(28, 48, UI_W - 56, 2, 1, UI_NEON);
            for (int r = 0; r < VIS; r++) { int i = top + r; if (i >= n) break;
                int by = ry0 + r * (rh + gap), selrow = (i == sel), rw = UI_W - 16;
                if (selrow) { ui_glow_round(8, by, rw, rh, 7, UI_NEON, 3, 16);
                    ui_vgrad_round(8, by, rw, rh, 7, TH_SEL, TH_SELLO);
                    ui_frame_round(8, by, rw, rh, 7, UI_NEON, 1); }
                icon_movie(18, by + (rh - 16) / 2, UI_NEONC);
                { int st = moflex_watched_at(ciapath, list[i].off) ? 2
                        : moflex_resume_at(ciapath, list[i].off) > 0 ? 1 : 0;
                  draw_status(6, by + (rh - 9) / 2, st); }   /* watched badge, like the library rows */
                char nm[64]; snprintf(nm, sizeof nm, "%s", list[i].name); strip_ext(nm);
                char sz[16]; snprintf(sz, sizeof sz, "%lldMB", (long long)(list[i].size / 1000000));
                int nmax = (rw - 46 - (int)strlen(sz) * 8 - 16) / 8;
                if (nmax > 0 && (int)strlen(nm) > nmax) nm[nmax] = 0;
                ui_text(46, by + (rh - 8) / 2, 1, selrow ? UI_WHITE : UI_INK, nm);
                ui_text(8 + rw - (int)strlen(sz) * 8 - 8, by + (rh - 8) / 2, 1, UI_DIM, sz);
            }
            if (n > VIS) { int th = VIS * (rh + gap) - gap, ty = ry0, maxs = n - VIS;
                int hh = th * VIS / n; if (hh < 12) hh = 12; int hy = ty + (th - hh) * top / maxs;
                ui_fill_round(UI_W - 6, ty, 3, th, 1, TH_TRACK);
                ui_fill_round(UI_W - 6, hy, 3, hh, 1, UI_NEON); }
            ui_present(); redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    return -1;
}

/* ---------- play in Nintendo's 3D Movie Player (Old 3DS) ----------
 * The Old 3DS struggles with our decoder, but the stock 3D Movie Player plays moflex in hardware --
 * it only looks in the ROOT of the SD card, though, and has no folders. So with this setting on,
 * picking a movie moves THAT ONE FILE to sdmc:/ (a FAT rename: instant, no copy), notes where it
 * came from, and jumps to the Movie Player. The next start of this app moves it home again BEFORE
 * the library loads, so the library never sees it missing. The state file is written and flushed
 * BEFORE the move: a power cut between the two leaves a note for a file that never left, which the
 * restore treats as already home. Title IDs as in 3ds-moflex-launcher. */
#define EXTPLAY_CFG   "sdmc:/moflex_player/extplayer.cfg"
#define EXTPLAY_STATE "sdmc:/moflex_player/extplay_state.txt"
/* -1 = ask at every play (the default), 0 = always ours, 1 = always the 3D Movie Player */
/* Per KIND of movie, -1 = ask at play time, 0 = always ours, 1 = always the 3D Movie Player.
 * 3D is what stutters on an Old 3DS, so it asks by default; 2D plays fine here and goes straight
 * to our player unless someone opts in (say, for an unusually heavy 2D encode). */
static int g_extplay3d = -1, g_extplay2d = 0;
static int g_extplay_ok = 0;                  /* Old 3DS only: a New 3DS plays everything fine */
static void extplay_load(void) {
    bool isnew = false; APT_CheckNew3DS(&isnew);
    g_extplay_ok = !isnew;
    FILE *f = fopen(EXTPLAY_CFG, "rb");
    int v3 = -1, v2 = 0;
    if (f) {
        /* "3d 2d"; a file from build 61008.18 holds one value, which was asked about 3D files */
        if (fscanf(f, "%d", &v3) != 1 || v3 < -1 || v3 > 1) v3 = -1;
        if (fscanf(f, "%d", &v2) != 1 || v2 < -1 || v2 > 1) v2 = 0;
        fclose(f);
    }
    /* the file survives an SD card moving to a New 3DS; the mode does not (read through
     * g_extplay_ok everywhere, so the saved choice is still there if the card moves back) */
    g_extplay3d = v3; g_extplay2d = v2;
}
static void extplay_save(void) {
    mkdir("sdmc:/moflex_player", 0777);
    FILE *f = fopen(EXTPLAY_CFG, "wb");
    if (f) { fprintf(f, "%d %d\n", g_extplay3d, g_extplay2d); fclose(f); }
}
/* 3D or not, cheapest answer first: the file's .nfo flag (a super moflex's, imported), the
 * library entry's flag, then "3D" in the filename. A name WITHOUT "3D" proves nothing --
 * Nintendo's own files (Dinosaur Office) have neither an .nfo nor "3D" in the name -- so only
 * then is the video itself read: the same left/right interleave test playback uses
 * (mfx_detect_stereo), ~2 s of packets, once, at play time. */
static int movie_is_3d(const char *path) {
    static CatEntry c;
    memset(&c, 0, sizeof c);
    movieinfo_load(path, &c);
    if (c.is3d >= 0) return c.is3d;
    if (g_lib)
        for (int i = 0; i < g_lib_n; i++)
            if (!strcmp(g_lib[i].url, path) && g_lib[i].is3d >= 0) return g_lib[i].is3d;
    memset(&c, 0, sizeof c);
    const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
    snprintf(c.fname, sizeof c.fname, "%s", b);
    if (cat_is_3d(&c)) return 1;
    static MfxDemux m;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    int st = 0;
    if (mfx_open_auto(&m, f, path) == 0) { st = mfx_detect_stereo(&m); mfx_close(&m); }
    fclose(f);
    return st;
}
static const char *extplay_mode_name(int v) {
    return v < 0 ? "ASK" : v ? "NINTENDO PLAYER" : "CLOWNSEC PLAYER";
}
/* X on home: one row per kind of movie, each opening the three choices */
static void extplay_choose(void) {
    if (!g_extplay_ok) return;
    for (;;) {
        char r3[40], r2[40];
        snprintf(r3, sizeof r3, "3D MOVIES: %s", extplay_mode_name(g_extplay3d));
        snprintf(r2, sizeof r2, "2D MOVIES: %s", extplay_mode_name(g_extplay2d));
        const char *rows[3] = { r3, r2, "DONE" };
        int k = ui_menu("PLAY MOVIES WITH", "Nintendo Player: no subs or 2nd audio", rows, 3);
        if (k != 0 && k != 1) return;
        const char *it[4] = { "ASK EVERY TIME", "ALWAYS CLOWNSEC PLAYER", "ALWAYS NINTENDO PLAYER", "CANCEL" };
        int c = ui_menu(k == 0 ? "3D MOVIES" : "2D MOVIES", "Nintendo Player: no subs or 2nd audio", it, 4);
        if (c >= 0 && c <= 2) {
            if (k == 0) g_extplay3d = c - 1; else g_extplay2d = c - 1;
            extplay_save();
        }
    }
}
/* Which player for this movie, Old 3DS: 1 = 3D Movie Player, 0 = ours, -1 = backed out.
 * Asked at the moment it matters -- pressing play -- unless an ALWAYS answer was saved. */
static int extplay_pick(int is3d) {
    if (!g_extplay_ok) return 0;
    int *mode = is3d ? &g_extplay3d : &g_extplay2d;
    if (*mode == 0 || *mode == 1) return *mode;
    int c = prompt2("OLD 3DS",
                    is3d ? "3D movies may stutter in the\nClownsec Player on an Old 3DS. The\nNintendo Player plays smoothly, but\nhas no subtitles or 2nd audio track."
                         : "The Nintendo Player plays smoothly,\nbut has no subtitles or 2nd\naudio track.",
                    "NINTENDO", "CLOWNSEC");
    if (c < 0) return -1;
    int use = (c == 0);
    int a = prompt2(use ? "NINTENDO PLAYER" : "CLOWNSEC PLAYER",
                    is3d ? "Always play 3D movies this way?\n\nChange it later in Settings\n(X on the home screen)."
                         : "Always play 2D movies this way?\n\nChange it later in Settings\n(X on the home screen).",
                    "ALWAYS", "JUST ONCE");
    if (a == 0) { *mode = use; extplay_save(); }
    return use;
}
static int extplay_find(u64 *tid, FS_MediaType *mt) {
    static const u64 ids[] = {
        0x0004000000036A00ULL,   /* CIA-installed */
        0x0004001000021A00ULL,   /* USA (preinstalled) */
        0x0004001000021B01ULL,   /* EUR */
        0x0004001000020F00ULL,   /* JPN */
    };
    static const FS_MediaType mts[] = { MEDIATYPE_SD, MEDIATYPE_NAND };
    if (R_FAILED(amInit())) return 0;
    int found = 0;
    for (int m = 0; m < 2 && !found; m++)
        for (int i = 0; i < 4 && !found; i++) {
            AM_TitleEntry te; u64 id = ids[i];
            if (R_SUCCEEDED(AM_GetTitleInfo(mts[m], 1, &id, &te))) { *tid = id; *mt = mts[m]; found = 1; }
        }
    amExit();
    return found;
}
/* Startup: put back a movie the last session lent to the Movie Player. Never overwrites: if a
 * file of that name has appeared at home meanwhile, the returning one gets a " (2)" name. */
static void extplay_restore(void) {
    FILE *f = fopen(EXTPLAY_STATE, "rb");
    if (!f) return;
    char home[PATHLEN + NAMELEN] = "", root[PATHLEN + NAMELEN] = "";
    if (fgets(home, sizeof home, f)) { char *nl = strchr(home, '\n'); if (nl) *nl = 0; }
    if (fgets(root, sizeof root, f)) { char *nl = strchr(root, '\n'); if (nl) *nl = 0; }
    fclose(f);
    struct stat st;
    int in_root = root[0] && stat(root, &st) == 0;
    int at_home = home[0] && stat(home, &st) == 0;
    if (in_root && !at_home) {
        if (rename(root, home) != 0) {
            msg_screen("NINTENDO PLAYER", "Could not move the movie back\nfrom the SD card root.\nIt is still in sdmc:/");
            return;                                   /* keep the note: try again next start */
        }
    } else if (in_root && at_home) {
        char alt[PATHLEN + NAMELEN];
        size_t L = strlen(home);
        const char *dot = (L > 7) ? home + L - 7 : home + L;   /* ".moflex" */
        snprintf(alt, sizeof alt, "%.*s (2)%s", (int)(dot - home), home, dot);
        if (stat(alt, &st) == 0 || rename(root, alt) != 0) {
            msg_screen("NINTENDO PLAYER", "A movie in the SD card root has the\nsame name as one in your library.\nLeft it in sdmc:/ -- nothing\nwas overwritten.");
        } else {
            msg_screen("NINTENDO PLAYER", "A file with the same name appeared\nin the movie's folder, so it came\nback with \" (2)\" added to its name.");
        }
    } else if (!in_root && !at_home) {
        msg_screen("NINTENDO PLAYER", "The movie lent to the Nintendo Player\nis no longer on the SD card\n(deleted or moved outside the app).");
    }
    remove(EXTPLAY_STATE);
}
/* Every .moflex in the SD root shows up in the Movie Player's list, not just the one being lent.
 * At STARTUP on an Old 3DS -- after the lent movie is home, BEFORE the library is built or
 * loaded for the session -- offer to file root movies into sdmc:/moflex_movies/ (with their
 * poster/subtitle companions). Doing it later, after a first scan had indexed them in the root,
 * left the library pointing at the old place. A cache from an earlier session is loaded first so
 * known entries follow the move. Never overwrites: a clash stays in the root. */
#define TIDY_DIR "sdmc:/moflex_movies"
static void extplay_tidy_root(void) {
    if (!g_extplay_ok || (g_extplay3d == 0 && g_extplay2d == 0)) return;   /* never lends: root is harmless */
    static char names[256][NAMELEN];
    int n = 0;
    DIR *d = opendir("sdmc:/");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && n < 256) {
        size_t L = strlen(e->d_name);
        if (L <= 7 || strcasecmp(e->d_name + L - 7, ".moflex")) continue;
        snprintf(names[n++], NAMELEN, "%s", e->d_name);
    }
    closedir(d);
    if (n == 0) return;
    char m[200];
    snprintf(m, sizeof m, "%d movie%s in the SD card root.\nThe Nintendo Player lists all of\nthem every time. Move %s to\nsdmc:/moflex_movies/ ?",
             n, n == 1 ? " is" : "s are", n == 1 ? "it" : "them");
    if (prompt2("SD CARD ROOT", m, "MOVE", "LEAVE") != 0) return;
    lib_load_cache();                                 /* so known entries follow (0 = none yet: fine) */
    mkdir(TIDY_DIR, 0777);
    static const char *const comp[] = { ".jpg", ".srt", ".ass", ".ssa" };
    int moved = 0, kept = 0;
    for (int i = 0; i < n; i++) {
        char from[PATHLEN + NAMELEN], to[PATHLEN + NAMELEN];
        struct stat st;
        snprintf(from, sizeof from, "sdmc:/%s", names[i]);
        snprintf(to, sizeof to, TIDY_DIR "/%s", names[i]);
        if (stat(to, &st) == 0 || rename(from, to) != 0) { kept++; continue; }
        lib_note_renamed(from, to);
        moved++;
        size_t L = strlen(names[i]) - 7;                 /* companions: same name, other extension */
        for (int c = 0; c < 4; c++) {
            char cf[PATHLEN + NAMELEN], ct[PATHLEN + NAMELEN];
            snprintf(cf, sizeof cf, "sdmc:/%.*s%s", (int)L, names[i], comp[c]);
            snprintf(ct, sizeof ct, TIDY_DIR "/%.*s%s", (int)L, names[i], comp[c]);
            if (stat(cf, &st) == 0 && stat(ct, &st) != 0) rename(cf, ct);
        }
    }
    if (kept) {
        snprintf(m, sizeof m, "Moved %d movie%s. %d could not be\nmoved (same name already in\nmoflex_movies) and stayed put.",
                 moved, moved == 1 ? "" : "s", kept);
        msg_screen("SD CARD ROOT", m);
    }
}

/* Lend path to the Movie Player. Returns 1 when the jump is under way (the app must now exit),
 * 0 when it did not happen (a message was shown; the file is where it was). */
static int extplay_launch(const char *path) {
    u64 tid = 0; FS_MediaType mt = MEDIATYPE_SD;
    if (!extplay_find(&tid, &mt)) {
        msg_screen("NINTENDO PLAYER", "The Nintendo Player (3D Movie\nPlayer) is not installed. Playing\nin the Clownsec Player instead.");
        return 0;
    }
    const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
    char root[PATHLEN + NAMELEN];
    snprintf(root, sizeof root, "sdmc:/%s", b);
    int moved = 0;
    if (strcasecmp(root, path) != 0) {               /* already in the root: nothing to move */
        struct stat st;
        if (stat(root, &st) == 0) {
            msg_screen("NINTENDO PLAYER", "A file with this name is already\nin the SD card root. Move or delete\nit first. Playing in the\nClownsec Player instead.");
            return 0;
        }
        mkdir("sdmc:/moflex_player", 0777);
        FILE *f = fopen(EXTPLAY_STATE, "wb");
        if (!f) { msg_screen("NINTENDO PLAYER", "Could not save the restore note.\nPlaying in the\nClownsec Player instead."); return 0; }
        fprintf(f, "%s\n%s\n", path, root);
        fflush(f); fsync(fileno(f)); fclose(f);
        if (rename(path, root) != 0) {
            remove(EXTPLAY_STATE);
            msg_screen("NINTENDO PLAYER", "Could not move the movie to the\nSD card root. Playing in the\nClownsec Player instead.");
            return 0;
        }
        moved = 1;
    }
    /* NOT APT_PrepareToDoApplicationJump + APT_DoApplicationJump from here: with current libctru
     * the app's own shutdown then closes to the HOME menu and the jump never lands (seen on an
     * Old 3DS: we exited, the Movie Player did not start). The chainloader hands the jump to
     * aptExit(), which performs it as the LAST step of a normal exit. extplay_find() already
     * confirmed the title is installed. */
    (void)moved;
    aptSetChainloader(tid, (u8)mt);
    /* The exit (stopping the SD walk, the update fetch, networking) and the Movie Player's own
     * boot take a while on an Old 3DS; without this the screen sat frozen on the last prompt.
     * Nothing draws after this, so it stays up until the Movie Player takes over. */
    ui_begin(GFX_BOTTOM);
    ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
    ui_text_center(UI_W / 2, 70, 2, UI_NEON, "OPENING");
    ui_text_center(UI_W / 2, 100, 1, UI_NEONC, "Nintendo Player");
    ui_text_center(UI_W / 2, 140, 1, UI_INK, "This may take a moment...");
    ui_present();
    gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    return 1;
}

static int g_play_to_browser = 0;   /* set by a browser (Big Top, Plex) that redraws its own top screen */
/* a server video opening: what it's doing, under the video's name (moflex_set_status_hook) */
static void open_status_draw(const char *msg) { msg_screen_nowait(g_now_playing[0] ? g_now_playing : "BIG TOP", msg); }
static MoflexResult play_movie(const char *path) {
    /* a Big Top video streams from the server: none of the card checks below apply to it */
    int remote = !strncmp(path, "bigtop:", 7);
    /* filenames with FAT-illegal characters list fine but can never be OPENED -- offer to fix */
    if (!remote) { const char *b0 = strrchr(path, '/'); b0 = b0 ? b0 + 1 : path;
      static char fixed[PATHLEN + NAMELEN];
      if (fat_has_illegal(b0)) {
          if (prompt2("FILENAME", "This name has characters the 3DS\ncannot open (* ? \" < > | :).\nRename it and play?", "RENAME", "BACK") != 0)
              return MOFLEX_QUIT_BACK;
          if (!fat_rescue(path, fixed, sizeof fixed)) {
              msg_screen("FILENAME", "Rename failed -- please rename the\nfile on a computer instead.");
              return MOFLEX_QUIT_BACK;
          }
          lib_note_renamed(path, fixed);   /* keep the library entry pointed at the new name */
          path = fixed;
      } }
    if (!remote) {   /* a library / recently-played entry still pointing where the file USED to be */
        struct stat st0;
        if (stat(path, &st0) != 0) {
            msg_screen("FILE NOT FOUND", "This video is not where it was. It may\nhave been moved, renamed or deleted.\n\n"
                       "If you moved it: Library > Rescan\nLibrary, or open it from Filesystem.");
            branding_show();
            return MOFLEX_QUIT_BACK;
        } }
    cia_clear_selection();
    const char *title_src = path; char titlebuf[NAMELEN];
    if (!remote && cia_is_cia(path)) {
        CiaMoflex list[64];
        int nc = cia_list_moflex(path, list, 64);
        if (nc == 0) {
            int why = cia_last_error();
            if (why == CIA_ERR_OPEN)
                msg_screen("FILE NOT FOUND", "This CIA could not be opened. It may\nhave been moved, renamed or deleted.\n\n"
                           "If you moved it: Library > Rescan\nLibrary, or open it from Filesystem.");
            else if (why == CIA_ERR_SHORT)
                msg_screen("INCOMPLETE FILE", "This CIA is shorter than it should be:\nthe download or copy did not finish.\n\n"
                           "Copy or download it again.");
            else if (why == CIA_ERR_ENCRYPTED)
                msg_screen("ENCRYPTED CIA", "This CIA's content is encrypted, so\nthe video inside cannot be read.\n\n"
                           "Only unencrypted movie CIAs play.");
            else if (why == CIA_ERR_NOT_CIA)
                msg_screen("NOT A CIA", "This file is named .cia but is not a\nCIA (or it is damaged).\n\nDownload it again.");
            else
                msg_screen("NOT A MOVIE", "This CIA has no video inside --\nit is an app or a game, not a movie.");
            branding_show();
            return MOFLEX_QUIT_BACK;
        }
        int sel = 0;
        if (nc > 1) {                                   /* several videos -> let the user choose */
            sel = pick_moflex(path, list, nc);
            if (sel < 0) { branding_show(); return MOFLEX_QUIT_BACK; }
        }
        /* title = the embedded movie's real name (from movie_title.csv); only fall back to the CIA's own
         * filename for a lone unnamed moflex (nicer than a bare "movie"). */
        { size_t L = strlen(list[sel].name);
          int raw = (L > 7 && !strcasecmp(list[sel].name + L - 7, ".moflex"));
          if (!raw || nc > 1) { snprintf(titlebuf, sizeof titlebuf, "%s", list[sel].name); title_src = titlebuf; } }
        cia_set_selection(path, list[sel].off, list[sel].size, title_src == titlebuf ? titlebuf : NULL);
    }
    snprintf(g_now_playing_path, sizeof(g_now_playing_path), "%s", path);
#ifndef SOLO_PLAYER        /* (a film's own app: those lists belong to the main player, and its films aren't on the SD) */
    lastplay_save(path);   /* survive app restarts */
    recent_add(path);      /* RECENTLY PLAYED list */
#endif
    { const char *base = strrchr(title_src, '/'); base = base ? base + 1 : title_src;
      snprintf(g_now_playing, sizeof(g_now_playing), "%s", base);
      size_t L = strlen(g_now_playing);   /* hide extension in the title */
      if (L > 7 && !strcasecmp(g_now_playing + L - 7, ".moflex")) g_now_playing[L - 7] = 0;
      else if (L > 4 && !strcasecmp(g_now_playing + L - 4, ".zip")) g_now_playing[L - 4] = 0;
      else if (L > 4 && !strcasecmp(g_now_playing + L - 4, ".mp4")) g_now_playing[L - 4] = 0;
      else if (L > 4 && !strcasecmp(g_now_playing + L - 4, ".cia")) g_now_playing[L - 4] = 0; }
    if (s_dlw_active) {   /* playback and downloads fight over the SD card + CPU: pause first */
        if (prompt2("DOWNLOAD ACTIVE", "Playing pauses the current\ndownload (progress is kept).", "PLAY", "BACK") != 0) {
            cia_clear_selection(); branding_show(); return MOFLEX_QUIT_BACK;
        }
        dlw_stop_wait();
        s_dlw_resume_ask = 1;   /* offer to resume once we are back on the home screen */
    }
    /* Movie Player mode: plain .moflex only (it cannot open a CIA or an MP4). It keeps its own
     * resume point, so ours is not asked about. */
    if (g_extplay_ok && !remote && !cia_is_cia(path)) {
        size_t L = strlen(path);
        if (L > 7 && !strcasecmp(path + L - 7, ".moflex")) {
            int use = extplay_pick(movie_is_3d(path));
            if (use < 0) { cia_clear_selection(); branding_show(); return MOFLEX_QUIT_BACK; }
            if (use && extplay_launch(path)) {
                cia_clear_selection();
                return MOFLEX_QUIT_EXIT;              /* jumping: unwind and exit cleanly */
            }
        }
    }
    { long long rp = moflex_resume_get(path);   /* pre-played -> resume, start fresh, or back out */
      if (remote && btp_active()) msg_screen_nowait(g_now_playing, "Catching up with the others...\n\nB: cancel");
      else if (rp > 3000000) {   /* (watching together: where the party is, no question) */
          int rc = resume_prompt(g_now_playing, rp);
          if (rc < 0) { cia_clear_selection(); branding_show(); return MOFLEX_QUIT_BACK; }   /* B -> back */
          if (rc == 0) moflex_resume_clear(path);                                            /* start over */
          /* the question would stay on screen through the open: say it's on its way */
          if (remote) msg_screen_nowait(g_now_playing, rc == 0 ? "Starting from the beginning...\n\nB: cancel"
                                                              : "Finding where you left off...\n\nB: cancel");
      } }
    /* stop the background SD walk from fighting the movie for the card (slow loads/resumes) */
    int was_scanning = !s_dt_done && !s_dt_consumed;
    if (was_scanning) { s_dt_pause = 1;
        for (int w = 0; w < 6 && !s_dt_paused && !s_dt_done; w++) svcSleepThread(30 * 1000 * 1000LL); }  /* let it park (<=180ms) */
    MoflexResult r;
    { size_t L = strlen(path);   /* .mp4 -> the New-3DS hardware H.264 path; everything else -> moflex */
      if (L > 4 && !strcasecmp(path + L - 4, ".mp4")) r = mp4_play(path);
      else r = moflex_play(path); }
    if (was_scanning) s_dt_pause = 0;   /* resume the walk now that we are back on the menu */
    if (r == MOFLEX_ERROR && !moflex_open_cancelled()) msg_screen("PLAY", "Could not play this file.\nIt does not look like a\nvalid moflex video.");
    cia_clear_selection();
    consoleInit(GFX_BOTTOM, NULL);
    gfxSetDoubleBuffering(GFX_BOTTOM, false);
    /* back to a browser: it draws the movie's info on top itself, so no logo in between */
    if (!g_play_to_browser) branding_show();   /* restore the 3D logo on the top screen */
    g_play_to_browser = 0;
    return r;
}

/* ---------- browser (used by OPEN and MANAGE) ---------- */
/* returns: 1 = exit app, 0 = back to the player home, 2 = a file was picked (sel_out set) */

/* ---------- graphical (touch) Open-Video browser ---------- */
typedef struct { int x, y, w, h; const char *label; u16 accent; } ActBtn;
static ActBtn g_act[3] = {   /* .accent set live at draw time (theme colours aren't compile-time constant) */
    {   8, 210, 94, 26, "OPEN", 0 },
    { 112, 210, 94, 26, "INFO", 0 },
    { 216, 210, 96, 26, "Back", 0 },
};
static void icon_folder(int x, int y, u16 c) {
    ui_fill_round(x, y, 9, 4, 1, c);          /* tab */
    ui_fill_round(x, y + 3, 20, 13, 3, c);    /* body */
}
static void icon_movie(int x, int y, u16 c) {
    ui_frame_round(x, y + 1, 20, 14, 3, c, 1);
    ui_play(x + 11, y + 8, 8, c);
}
static void icon_file(int x, int y, u16 c) {   /* generic document (manage: non-movie files) */
    ui_frame_round(x + 2, y, 16, 16, 2, c, 1);
    ui_fill_round(x + 5, y + 4, 10, 1, 0, c);
    ui_fill_round(x + 5, y + 7, 10, 1, 0, c);
    ui_fill_round(x + 5, y + 10, 7, 1, 0, c);
}
static void strip_ext(char *d) {
    size_t L = strlen(d);
    if (L > 7 && !strcasecmp(d + L - 7, ".moflex")) d[L - 7] = 0;
    else if (L > 4 && !strcasecmp(d + L - 4, ".zip")) d[L - 4] = 0;
    else if (L > 4 && !strcasecmp(d + L - 4, ".cia")) d[L - 4] = 0;
}
static void browser_draw_gfx(int mode) {
    int manage = (mode == MODE_MANAGE);
    ui_begin(GFX_BOTTOM);
    ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
    ui_text(10, 8, 2, UI_NEON, manage ? "MANAGE" : "FILESYSTEM");
    if (manage && move_pending) ui_text(UI_W - 96, 9, 1, UI_NEONC, "MOVE ready");
    else if (!manage) ui_text(UI_W - 98, 9, 1, s_show_hidden ? UI_NEONP : UI_DIM,
                              s_show_hidden ? "Y: hide sys" : "Y: show all");
    if (!manage) ui_text(UI_W - 98, 19, 1, show_ext() ? UI_NEONP : UI_DIM, show_ext() ? "L: hide .ext" : "L: show .ext");
    /* current path (tail-trimmed to fit) */
    char pth[64]; int mc = (UI_W - 20) / 8;
    if ((int)strlen(cwd) > mc) snprintf(pth, sizeof pth, "...%s", cwd + strlen(cwd) - (mc - 3));
    else snprintf(pth, sizeof pth, "%s", cwd);
    ui_text(10, 30, 1, UI_DIM, pth);
    ui_fill_round(8, 42, UI_W - 16, 1, 0, TH_LINE);

    int maxs = nentries > BR_ROWS ? nentries - BR_ROWS : 0;
    if (scroll > maxs) scroll = maxs; if (scroll < 0) scroll = 0;
    if (nentries == 0) ui_text_center(UI_W / 2, 116, 1, UI_DIM, "(nothing here)");
    for (int r = 0; r < BR_ROWS; r++) {
        int i = scroll + r; if (i >= nentries) break;
        int ry = BR_LIST_Y + r * BR_ROWH, rw = UI_W - 16, rh = BR_ROWH - 4, selrow = (i == sel);
        if (selrow) {
            ui_glow_round(8, ry, rw, rh, 7, UI_NEON, 3, 16);
            ui_vgrad_round(8, ry, rw, rh, 7, TH_SEL, TH_SELLO);
            ui_frame_round(8, ry, rw, rh, 7, UI_NEON, 1);
        }
        if (entries[i].is_dir)      icon_folder(18, ry + 3, UI_RGB(240, 205, 110));
        else if (is_moflex(entries[i].name)) icon_movie(18, ry + 3, UI_NEONC);
        else                        icon_file(18, ry + 3, UI_DIM);
        char disp[NAMELEN]; snprintf(disp, sizeof disp, "%s", entries[i].name);
        if (!entries[i].is_dir && !manage && !show_ext()) strip_ext(disp);   /* manage shows real filenames */
        int tx = 46, txr = UI_W - 16, ty = ry + (rh - 8) / 2, tw = ui_text_w(1, disp);
        u16 tc = selrow ? UI_WHITE : UI_INK;
        if (tw <= txr - tx) {
            ui_text(tx, ty, 1, tc, disp);
        } else if (selrow) {   /* marquee the selected long title (reveal, then reset) */
            ui_text_clipped(tx - g_mq_off, ty, 1, tc, disp, tx, txr);
        } else {
            ui_text_left_fit(tx, ty, 1, tc, disp, txr - tx);   /* cut with ".." (on a whole character) */
        }
    }
    if (nentries > BR_ROWS) {   /* scrollbar */
        int th = BR_ROWS * BR_ROWH - 6, ty = BR_LIST_Y;
        int hh = th * BR_ROWS / nentries; if (hh < 12) hh = 12;
        int hy = ty + (th - hh) * scroll / maxs;
        ui_fill_round(UI_W - 6, ty, 3, th, 1, TH_TRACK);
        ui_fill_round(UI_W - 6, hy, 3, hh, 1, UI_NEON);
    }
    const char *bl0 = manage ? (move_pending ? "PASTE" : "EDIT") : "OPEN";
    const char *bl1 = manage ? (s_manage_movies_only ? "MOVIES" : "ALL") : "INFO";
    ui_button(g_act[0].x, g_act[0].y, g_act[0].w, g_act[0].h, bl0, 0, UI_NEON);
    ui_button(g_act[1].x, g_act[1].y, g_act[1].w, g_act[1].h, bl1, 0, UI_NEONC);
    ui_button(g_act[2].x, g_act[2].y, g_act[2].w, g_act[2].h, "Back", 0, UI_NEONP);
    ui_present();
}
static void browser_redraw(int mode) { browser_draw_gfx(mode); }
#define BR_FOLLOW() do { \
        if (sel < scroll) scroll = sel; else if (sel >= scroll + BR_ROWS) scroll = sel - BR_ROWS + 1; } while (0)

static int browser(int mode, char *sel_out, size_t sel_cap) {
    s_filter_movies = (mode != MODE_MANAGE) ? 1 : s_manage_movies_only;   /* play=movies; manage=toggle */
    scan();
    if (s_presel[0]) {   /* BACK from the player: highlight + scroll to the movie that was playing */
        for (int i = 0; i < nentries; i++)
            if (!strcmp(entries[i].name, s_presel)) { sel = i; break; }
        s_presel[0] = 0;
        BR_FOLLOW();
    }
    browser_redraw(mode);
    if (mode == MODE_PLAY) gfxSet3D(false);   /* top becomes a 2D poster/info panel while browsing */
    int hfu = 0, hfd = 0;
    int top_sel = -1, top_settle = 0, top_pending = 1;   /* debounced top-screen render (play mode) */
    int tdown = 0, tx0 = 0, ty0 = 0, tsc0 = 0, tmoved = 0;   /* touch state (play mode) */
    Fling fl = {0};
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown();
        u32 kh = hidKeysHeld();
        u32 ku = hidKeysUp();
        if (k & KEY_START) { if (mode == MODE_PLAY) branding_show(); return 1; }

        if (nentries) {
            if (nav_repeat(k, kh, NAV_DOWN, &hfd)) { if (sel < nentries - 1) sel++; BR_FOLLOW(); browser_redraw(mode); }
            if (nav_repeat(k, kh, NAV_UP,   &hfu)) { if (sel > 0) sel--;           BR_FOLLOW(); browser_redraw(mode); }
            if (k & KEY_RIGHT) { sel += BR_ROWS; if (sel > nentries - 1) sel = nentries - 1; BR_FOLLOW(); browser_redraw(mode); }
            if (k & KEY_LEFT)  { sel -= BR_ROWS; if (sel < 0) sel = 0; BR_FOLLOW(); browser_redraw(mode); }
        }
        if (k & KEY_SELECT) { scan(); browser_redraw(mode); top_pending = 1; top_sel = -1; }
        if (k & KEY_Y) {
            if (mode == MODE_MANAGE) {   /* toggle: all files vs movies only */
                s_manage_movies_only = !s_manage_movies_only;
                s_filter_movies = s_manage_movies_only;
                if (sel > 0) sel = 0;
                scan(); browser_redraw(mode);
            } else {                     /* play mode: reveal / hide system folders + dotfiles */
                s_show_hidden = !s_show_hidden;
                sel = 0; scroll = 0; scan(); browser_redraw(mode); top_pending = 1; top_sel = -1;
            }
        }
        if ((k & KEY_L) && mode == MODE_PLAY) { show_ext_toggle(); browser_redraw(mode); }
        if (k & KEY_R && move_pending) { do_paste(); browser_redraw(mode); }
        if (k & KEY_B) {
            if (at_root()) { if (mode == MODE_PLAY) branding_show(); return 0; }   /* leave -> home menu */
            go_up(); browser_redraw(mode); top_pending = 1; top_sel = -1;
        }
        if (k & KEY_X && nentries) {
            if (mode == MODE_PLAY) getinfo_menu();   /* Open Video: X = Get Info (Manage lives in its own screen) */
            else                   manage_menu();
            scan(); browser_redraw(mode); top_pending = 1; top_sel = -1;
        }
        if (k & KEY_A && nentries) {
            if (entries[sel].is_dir) {
                enter_dir(entries[sel].name);
                browser_redraw(mode); top_pending = 1; top_sel = -1;
            } else if (mode == MODE_MANAGE) {
                manage_menu(); scan(); browser_redraw(mode);
            } else {   /* MODE_PLAY: hand the selection back to main to play */
                if (sel_out) snprintf(sel_out, sel_cap, "%s%s", cwd, entries[sel].name);
                return 2;
            }
        }
        /* ---- touch: drag to scroll, tap a row, tap an action button (both modes) ---- */
        {
            touchPosition tp; hidTouchRead(&tp);
            if (k & KEY_TOUCH) { tdown = 1; tx0 = tp.px; ty0 = tp.py; tsc0 = scroll; tmoved = fling_down(&fl, tp.py); }
            else if ((kh & KEY_TOUCH) && tdown) {
                int dy = tp.py - ty0;
                if (dy > 6 || dy < -6) tmoved = 1;
                fling_drag(&fl, tp.py);
                if (tmoved && nentries > BR_ROWS) {
                    int maxs = nentries - BR_ROWS, ns = tsc0 - dy / BR_ROWH;
                    if (ns < 0) ns = 0; if (ns > maxs) ns = maxs;
                    if (ns != scroll) { scroll = ns; KEEP_IN_VIEW(sel, scroll, BR_ROWS, nentries); browser_redraw(mode); }
                }
            } else if ((ku & KEY_TOUCH) && tdown) {
                tdown = 0;
                fling_up(&fl, tmoved);
                if (!tmoved) {
                    int acted = 0;
                    for (int i = 0; i < 3 && !acted; i++) {   /* action buttons */
                        ActBtn *b = &g_act[i];
                        if (tx0 < b->x || tx0 >= b->x + b->w || ty0 < b->y || ty0 >= b->y + b->h) continue;
                        acted = 1;
                        if (i == 2) {   /* Back */
                            if (at_root()) { if (mode == MODE_PLAY) branding_show(); return 0; }
                            go_up(); browser_redraw(mode); top_pending = 1; top_sel = -1;
                        } else if (i == 1) {   /* INFO (play) / FILTER (manage) */
                            if (mode == MODE_MANAGE) { s_manage_movies_only = !s_manage_movies_only;
                                s_filter_movies = s_manage_movies_only; sel = 0; scroll = 0; scan(); browser_redraw(mode); }
                            else if (nentries) { getinfo_menu(); scan(); browser_redraw(mode); top_pending = 1; top_sel = -1; }
                        } else {   /* i==0: OPEN (play) / PASTE|EDIT (manage) */
                            if (mode == MODE_MANAGE) {
                                if (move_pending) { do_paste(); browser_redraw(mode); }
                                else if (nentries) { manage_menu(); scan(); browser_redraw(mode); }
                            } else if (nentries) {
                                if (entries[sel].is_dir) { enter_dir(entries[sel].name); browser_redraw(mode); top_pending = 1; top_sel = -1; }
                                else { if (sel_out) snprintf(sel_out, sel_cap, "%s%s", cwd, entries[sel].name); return 2; }
                            }
                        }
                    }
                    if (!acted && ty0 >= BR_LIST_Y && nentries) {   /* tap a list row */
                        int i = scroll + (ty0 - BR_LIST_Y) / BR_ROWH;
                        if (i >= 0 && i < nentries && i < scroll + BR_ROWS) {
                            if (i != sel) {   /* first tap: just select (so you can then tap INFO / OPEN) */
                                sel = i; top_sel = -1; top_pending = 1; browser_redraw(mode);
                            } else {          /* tap the already-selected row: open it */
                                top_sel = -1; top_pending = 1;
                                if (entries[i].is_dir) { enter_dir(entries[i].name); browser_redraw(mode); }
                                else if (mode == MODE_MANAGE) { manage_menu(); scan(); browser_redraw(mode); }
                                else { if (sel_out) snprintf(sel_out, sel_cap, "%s%s", cwd, entries[i].name); return 2; }
                            }
                        }
                    }
                }
            }
        }
        if (nentries > BR_ROWS && fling_step(&fl, k, kh, &scroll, nentries - BR_ROWS, BR_ROWH)) {
            KEEP_IN_VIEW(sel, scroll, BR_ROWS, nentries); browser_redraw(mode); }
        /* marquee: reveal the selected row's long title, then reset (both modes) */
        {
            int nr = 0;
            if (nentries && sel >= scroll && sel < scroll + BR_ROWS) {
                char d[NAMELEN]; snprintf(d, sizeof d, "%s", entries[sel].name);
                if (!entries[sel].is_dir && mode == MODE_PLAY && !show_ext()) strip_ext(d);
                marquee_off(1000000 + sel, ui_text_w(1, d), (UI_W - 16) - 46, &nr);
            } else marquee_off(-2, 0, 0, &nr);
            if (nr) browser_redraw(mode);
        }
        /* debounced top-screen panel for the highlighted entry (play mode only) */
        if (mode == MODE_PLAY) {
            if (sel != top_sel) { top_sel = sel; top_settle = 0; top_pending = 1; }
            if (top_pending && ++top_settle >= 5) {
                if (!nentries) branding_show_2d();
                else {
                    char full[PATHLEN + NAMELEN];
                    snprintf(full, sizeof full, "%s%s", cwd, entries[sel].name);
                    browser_show_top(entries[sel].is_dir, entries[sel].name, full);
                }
                top_pending = 0;
            }
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    return 1;
}

/* ---------- graphical home screen (mockup: title, play, seek bar, 3 buttons) --- */
/* returns 0=OPEN, 1=ADD MOVIES, 2=MANAGE, -1=exit */

typedef struct { int x, y, w, h; const char *label; int choice; } HomeBtn;
static HomeBtn g_btns[3] = {
    {   8, 200,  94, 32, "OPEN VIDEO", 0 },
    { 110, 200, 100, 32, "MANAGE",     2 },
    { 218, 200,  94, 32, "ADD VIDEO", 1 },
};
#define HOME_PCX (UI_W / 2)   /* PLAY circle centre */
#define HOME_PCY 120
#define HOME_PR  27

/* the little theme swatch on the home screen (tap it, or press Y, to open Themes) */
#define THSW_X 8
#define THSW_Y 6
#define THSW_W 54
#define THSW_H 16

/* What the theme looks like on a whole screen: a menu, a list with one row picked, a progress
 * bar and a dialog's buttons, all in the live palette. Any button or a tap closes it. */
static void theme_full_preview(void) {
    ui_begin(GFX_BOTTOM);
    ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
    ui_text_center(UI_W / 2, 12, 2, UI_NEON, "PREVIEW");
    ui_glow_round(28, 38, UI_W - 56, 2, 1, UI_NEON, 3, 30);
    ui_fill_round(28, 38, UI_W - 56, 2, 1, UI_NEON);
    static const char *const rows[3] = { "Movies", "TV Shows", "Settings" };
    for (int i = 0; i < 3; i++) ui_button(24, 50 + i * 32, UI_W - 48, 26, rows[i], i == 0, UI_NEONC);
    ui_text(24, 152, 1, UI_INK, "Playing  0:42:10");
    ui_text(UI_W - 24 - ui_text_w(1, "1:38:00"), 152, 1, UI_DIM, "1:38:00");
    ui_fill_round(24, 166, UI_W - 48, 8, 4, TH_TRACK);
    ui_fill_round(24, 166, (UI_W - 48) * 43 / 100, 8, 4, UI_NEON);
    ui_button(24, 190, 128, 30, "PLAY", 1, UI_NEON);
    ui_button(UI_W - 152, 190, 128, 30, "CANCEL", 0, UI_NEONP);
    ui_text_center(UI_W / 2, 228, 1, UI_DIM, "any button - back");
    ui_present();
    for (int f = 0; aptMainLoop(); f++) {
        hidScanInput();
        if (f > 10 && (hidKeysDown() & (KEY_A | KEY_B | KEY_X | KEY_Y | KEY_START | KEY_SELECT | KEY_TOUCH))) break;
        gspWaitForVBlank();
    }
}

/* CUSTOM colour editor. Its own chrome is fixed (stays readable whatever colours you pick); a
 * preview panel shows every colour of the live theme (each text in its own colour, the three
 * accents, a picked row, a progress bar), and its PLAY button (or SELECT) opens a full-screen
 * preview. Sliders follow the stylus while it is held (or step with left/right).
 * Y / UNDO and X / REDO walk back and forth through the changes; RESET puts every colour back to
 * the defaults (asking first, and it can be undone). A (or SAVE) keeps the colours and makes
 * Custom the theme; B (or CANCEL) puts back the colours and the theme from before -- asking
 * first when something was changed. Returns 1 when the colours were saved. */
#define CE_HIST 40
static int custom_editor(void) {
    int prev = theme_current();
    int ne = theme_elem_count(); if (ne > 16) ne = 16;
    static u8 hist[CE_HIST][16][3];         /* hist[0..hlen-1]; the colours now = hist[hpos] */
    int hpos = 0, hlen = 1;
    for (int e = 0; e < ne; e++) for (int c = 0; c < 3; c++) hist[0][e][c] = (u8)theme_custom_get(e, c);
    theme_set(theme_custom_index());        /* activate Custom so the preview is live */
    int elem = 0, ch = 0, redraw = 1, saved = 0, drag = -1, stepping = 0;
    /* fixed editor chrome (deliberately NOT themed) */
    const u16 CBG = UI_RGB(14,15,20), CFG = UI_RGB(232,236,244), CMUT = UI_RGB(120,128,145),
              CACC = UI_RGB(70,210,255), CTRK = UI_RGB(40,42,52), COFF = UI_RGB(70,74,88);
    const u16 chcol[3] = { UI_RGB(255,90,90), UI_RGB(90,220,110), UI_RGB(96,150,255) };
    const int TKX = 44, TKW = 208, ROWY = 58, ROWH = 27;
    const int PVX = 12, PVY = ROWY + 3 * ROWH + 2, PVW = UI_W - 24, PVH = 66;   /* preview panel */
    const int PBW = 64, PBH = 22, PBX = PVX + PVW - PBW - 8, PBY = PVY + 22;   /* its PLAY button */
    const int BTY = 211, BTH = 26, BTW = 58, BTG = 4, BTX0 = (UI_W - 5 * BTW - 4 * BTG) / 2;
    static const char *const blbl[5] = { "CANCEL", "Y UNDO", "X REDO", "RESET", "SAVE" };   /* B / A as everywhere */
    #define CE_LOAD(i) do { for (int e_ = 0; e_ < ne; e_++) for (int c_ = 0; c_ < 3; c_++) \
        theme_custom_set(e_, c_, hist[i][e_][c_]); } while (0)
    while (aptMainLoop()) {
        hidScanInput();
        u32 kd = hidKeysDown(), kr = hidKeysDownRepeat(), kh = hidKeysHeld();
        int act = 0;                        /* 1 save, -1 cancel, 2 full preview, 3 undo, 4 redo, 5 reset */
        int changed_now = 0;
        if (kd & (KEY_A | KEY_START)) act = 1;
        if (kd & KEY_B) act = -1;
        if (kd & KEY_SELECT) act = 2;
        if (kd & KEY_Y) act = 3;
        if (kd & KEY_X) act = 4;
        if (kd & KEY_L) { elem = (elem + ne - 1) % ne; redraw = 1; }
        if (kd & KEY_R) { elem = (elem + 1) % ne;      redraw = 1; }
        if (kr & NAV_UP)   { ch = (ch + 2) % 3; redraw = 1; }
        if (kr & NAV_DOWN) { ch = (ch + 1) % 3; redraw = 1; }
        if (kr & KEY_LEFT)  { theme_custom_set(elem, ch, theme_custom_get(elem, ch) - 3); stepping = 1; redraw = 1; }
        if (kr & KEY_RIGHT) { theme_custom_set(elem, ch, theme_custom_get(elem, ch) + 3); stepping = 1; redraw = 1; }
        if (stepping && !(kh & (KEY_LEFT | KEY_RIGHT))) { stepping = 0; changed_now = 1; }   /* one undo step per press */
        touchPosition t; hidTouchRead(&t);
        int tx = t.px, ty = t.py;
        if (kd & KEY_TOUCH) {
            if (ty < 52) {                                /* element arrows */
                if (tx < 60)       { elem = (elem + ne - 1) % ne; redraw = 1; }
                else if (tx > 260) { elem = (elem + 1) % ne;      redraw = 1; }
            }
            for (int c = 0; c < 3; c++) {                 /* touch a slider: it follows the stylus */
                int y = ROWY + c * ROWH;
                if (ty >= y - 5 && ty < y + 21 && tx >= TKX - 16 && tx < TKX + TKW + 16) { drag = c; ch = c; redraw = 1; }
            }
            if (tx >= PBX && tx < PBX + PBW && ty >= PBY && ty < PBY + PBH) act = 2;
            if (ty >= BTY && ty < BTY + BTH)
                for (int i = 0; i < 5; i++) { int x = BTX0 + i * (BTW + BTG);
                    if (tx >= x && tx < x + BTW) act = i == 0 ? -1 : i == 1 ? 3 : i == 2 ? 4 : i == 3 ? 5 : 1; }
        }
        if (drag >= 0) {
            if (kh & KEY_TOUCH) {
                int v = (tx - TKX) * 255 / TKW; if (v < 0) v = 0; if (v > 255) v = 255;
                if (v != theme_custom_get(elem, drag)) { theme_custom_set(elem, drag, v); redraw = 1; }
            } else { drag = -1; changed_now = 1; }
        }
        if (changed_now) {                    /* a finished change becomes one undo step */
            int diff = 0;
            for (int e = 0; e < ne; e++) for (int c = 0; c < 3; c++) if (theme_custom_get(e, c) != hist[hpos][e][c]) diff = 1;
            if (diff) {
                if (hpos == CE_HIST - 1) { memmove(hist[0], hist[1], sizeof hist[0] * (CE_HIST - 1)); hpos--; }
                hpos++; hlen = hpos + 1;
                for (int e = 0; e < ne; e++) for (int c = 0; c < 3; c++) hist[hpos][e][c] = (u8)theme_custom_get(e, c);
                redraw = 1;
            }
        }
        if (act == 3 && drag < 0 && hpos > 0)        { hpos--; CE_LOAD(hpos); redraw = 1; }
        if (act == 4 && drag < 0 && hpos < hlen - 1) { hpos++; CE_LOAD(hpos); redraw = 1; }
        if (act == 5) {
            if (prompt2d("RESET ALL?", "Put every color back to\nthe Clownsec colors?\n(UNDO brings yours back.)", "RESET", "KEEP", 1) == 0) {
                theme_custom_reset();
                int diff = 0;
                for (int e = 0; e < ne; e++) for (int c = 0; c < 3; c++) if (theme_custom_get(e, c) != hist[hpos][e][c]) diff = 1;
                if (diff) {
                    if (hpos == CE_HIST - 1) { memmove(hist[0], hist[1], sizeof hist[0] * (CE_HIST - 1)); hpos--; }
                    hpos++; hlen = hpos + 1;
                    for (int e = 0; e < ne; e++) for (int c = 0; c < 3; c++) hist[hpos][e][c] = (u8)theme_custom_get(e, c);
                }
            }
            redraw = 1;
        }
        if (act == 2) { theme_full_preview(); redraw = 1; }
        if (act == 1) { saved = 1; break; }
        if (act == -1) {
            int changed = 0;
            for (int e = 0; e < ne; e++) for (int c = 0; c < 3; c++)
                if (theme_custom_get(e, c) != hist[0][e][c]) changed = 1;
            /* A leaves without the changes; B goes back to editing */
            if (!changed || prompt2("LEAVE?", "Your color changes will not\nbe saved.", "LEAVE", "KEEP EDITING") == 0) break;
            redraw = 1;
        }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_clear(CBG);
            ui_text_center(UI_W / 2, 8, 2, CACC, "CUSTOM COLORS");
            /* element selector */
            ui_text(20, 32, 2, CMUT, "<");
            ui_text_center(UI_W / 2 - 8, 32, 2, CFG, theme_elem_name(elem));
            ui_text(UI_W - 30, 32, 2, CMUT, ">");
            { u16 ec = UI_RGB(theme_custom_get(elem,0), theme_custom_get(elem,1), theme_custom_get(elem,2));
              ui_fill_round(UI_W - 70, 32, 30, 16, 4, ec); ui_frame_round(UI_W - 70, 32, 30, 16, 4, CMUT, 1); }
            /* R/G/B sliders */
            for (int c = 0; c < 3; c++) {
                int y = ROWY + c * ROWH;
                ui_text(22, y, 2, c == ch ? CACC : CFG, c == 0 ? "R" : c == 1 ? "G" : "B");
                ui_fill_round(TKX, y + 4, TKW, 8, 4, CTRK);
                int val = theme_custom_get(elem, c);
                int fw = val * TKW / 255;
                if (fw > 0) ui_fill_round(TKX, y + 4, fw, 8, 4, chcol[c]);
                int kx = TKX + fw;
                ui_fill_round(kx - 4, y + 1, 8, 14, 4, c == ch ? CACC : CFG);
                char vb[8]; snprintf(vb, sizeof vb, "%d", val);
                ui_text(TKX + TKW + 8, y, 2, CFG, vb);
            }
            /* preview panel: every colour of the live theme, each text in its own colour */
            ui_vgrad_round(PVX, PVY, PVW, PVH, 8, TH_BG1, UI_BG);
            ui_frame_round(PVX, PVY, PVW, PVH, 8, TH_LINE, 1);
            {   static const char *const tn[4] = { "Bright text", "Text", "Muted", "Danger" };
                const u16 tc[4] = { UI_WHITE, UI_INK, UI_DIM, UI_RED };
                int x = PVX + 8;
                for (int i = 0; i < 4; i++) { ui_text(x, PVY + 6, 1, tc[i], tn[i]); x += ui_text_w(1, tn[i]) + 12; } }
            ui_button(PVX + 8,   PVY + 22, 52, PBH, "Movie", 1, UI_NEON);    /* a picked row */
            ui_button(PVX + 64,  PVY + 22, 52, PBH, "Show", 0, UI_NEONP);
            ui_fill_round(PVX + 124, PVY + 27, 12, 12, 4, UI_NEON);           /* the three accents */
            ui_fill_round(PVX + 140, PVY + 27, 12, 12, 4, UI_NEONP);
            ui_fill_round(PVX + 156, PVY + 27, 12, 12, 4, UI_NEONC);
            ui_button(PBX, PBY, PBW, PBH, "PLAY", 1, UI_NEON);
            ui_fill_round(PVX + 8, PVY + 52, PVW - 16, 6, 3, TH_TRACK);      /* a progress bar */
            ui_fill_round(PVX + 8, PVY + 52, (PVW - 16) * 43 / 100, 6, 3, UI_NEON);
            /* CANCEL / UNDO / REDO / RESET / SAVE in the editor's own colours */
            for (int i = 0; i < 5; i++) {
                int x = BTX0 + i * (BTW + BTG);
                int off = (i == 1 && hpos == 0) || (i == 2 && hpos >= hlen - 1);
                u16 fc = off ? COFF : i == 4 ? CACC : CFG;
                ui_fill_round(x, BTY, BTW, BTH, 6, CTRK);
                ui_frame_round(x, BTY, BTW, BTH, 6, i == 4 ? CACC : off ? COFF : CMUT, 1);
                ui_text_center(x + BTW / 2, BTY + 9, 1, fc, blbl[i]);
            }
            ui_present(); redraw = 0;
        }
        gspWaitForVBlank();
    }
    #undef CE_LOAD
    if (saved) { theme_save(); return 1; }
    for (int e = 0; e < ne; e++) for (int c = 0; c < 3; c++) theme_custom_set(e, c, hist[0][e][c]);
    theme_set(prev);                                      /* cancelled: the theme from before */
    return 0;
}

/* THEMES picker: a live-previewing list -- moving the selection recolors the whole UI. A (or a
 * second tap on the picked row) keeps it and saves; B puts back the theme from before, so
 * themes can be looked at without changing anything. X edits Custom. */
static void themes_screen(void) {
    int n = theme_count();
    int orig = theme_current();
    int sel = orig;
    int redraw = 1;
    const int ROW_Y0 = 44, ROW_H = 21;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown();
        if (k & (KEY_A | KEY_START)) { theme_save(); return; }
        if (k & KEY_B) break;
        if (k & KEY_X) {                                   /* edit Custom: SAVE there applies it */
            theme_set(sel);
            if (custom_editor()) { orig = theme_current(); sel = orig; }
            else sel = theme_current();
            redraw = 1;
        }
        { static int hd, hu; u32 kh = hidKeysHeld();
          if (nav_repeat(k, kh, NAV_DOWN, &hd)) { sel = (sel + 1) % n;     theme_set(sel); redraw = 1; }
          if (nav_repeat(k, kh, NAV_UP, &hu))   { sel = (sel + n - 1) % n; theme_set(sel); redraw = 1; } }
        if (k & KEY_TOUCH) {
            touchPosition t; hidTouchRead(&t);
            int i = ((int)t.py - ROW_Y0) / ROW_H;
            if ((int)t.py >= ROW_Y0 && i >= 0 && i < n) {
                if (i == sel) { theme_save(); return; }   /* tap the picked one again: apply */
                sel = i; theme_set(sel); redraw = 1;
            }
        }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_center(UI_W / 2, 14, 2, UI_NEON, "THEMES");
            for (int i = 0; i < n; i++) {
                int ry = ROW_Y0 + i * ROW_H;
                if (i == sel) {
                    ui_fill_round(10, ry, UI_W - 20, ROW_H - 3, 6, TH_SEL);
                    ui_frame_round(10, ry, UI_W - 20, ROW_H - 3, 6, UI_NEON, 1);
                }
                u16 a, a2, a3, bg;
                theme_preview(i, &a, &a2, &a3, &bg);
                int sx = 18, sy = ry + 3, sw = 30, sh = ROW_H - 9;
                ui_fill_round(sx, sy, sw, sh, 3, bg);
                ui_frame_round(sx, sy, sw, sh, 3, TH_LINE, 1);
                ui_fill_round(sx + 4,  sy + sh / 2 - 2, 5, 5, 2, a);
                ui_fill_round(sx + 12, sy + sh / 2 - 2, 5, 5, 2, a2);
                ui_fill_round(sx + 20, sy + sh / 2 - 2, 5, 5, 2, a3);
                char nm[40];
                snprintf(nm, sizeof nm, "%s%s", theme_name(i), i == orig ? "  (current)" : "");
                ui_text(58, ry + 5, 1, i == sel ? UI_WHITE : UI_INK, nm);
            }
            ui_text_center(UI_W / 2, 224, 1, UI_DIM, "A apply   B cancel   X edit custom");
            ui_present(); redraw = 0;
        }
        gspWaitForVBlank();
    }
    theme_set(orig);                                       /* B: nothing changes */
}

/* ---------- PLAYBACK DEFAULTS (X on home -> SETTINGS) ----------
 * What a video with no settings of its own starts with: audio language, subtitles on/off and
 * their look. A scrolling list of fixed-height rows -- however many rows there are, each keeps a
 * readable height and nothing is squeezed off the bottom. Saved on the way out. */
#define DEFS_ROWS 9
#define DEFS_VIS  6
#define DEFS_Y0   46
#define DEFS_RH   23
static const char *defs_subs_name(int m) {
    static const char *const N[MOFLEX_DEF_SUBS_N] = { "As found", "Always on", "Off", "Foreign audio" };
    return m >= 0 && m < MOFLEX_DEF_SUBS_N ? N[m] : "?";
}
static void defs_value(const MoflexDefaults *d, int r, char *v, size_t cap) {
    switch (r) {
        case 0: snprintf(v, cap, "%s", moflex_lang_name(d->alang)); break;
        case 1: snprintf(v, cap, "%s", defs_subs_name(d->subs)); break;
        case 2: snprintf(v, cap, "%s", moflex_lang_name(d->slang)); break;
        case 3: snprintf(v, cap, "%d / %d", d->size, moflex_sub_size_max()); break;
        case 4: snprintf(v, cap, "%d px up", d->pos); break;
        case 5: snprintf(v, cap, "%s", d->font ? "Pixel" : "System"); break;
        case 6: snprintf(v, cap, "%+d", d->depth); break;
        default: v[0] = 0; break;
    }
}
static const char *const DEFS_LABEL[DEFS_ROWS] = {
    "Audio", "Subtitles", "Sub language", "Size", "Position", "Font", "3D depth",
    "COPY FROM LAST VIDEO", "RESET TO ORIGINAL" };
/* two help lines for the selected row (each fits the 320px screen at scale 1) */
static void defs_help(const MoflexDefaults *d, int r, const char **h1, const char **h2) {
    static const char *const SUBS1[MOFLEX_DEF_SUBS_N] = {
        "A downloaded .srt shows; built-in", "Subtitles start on whenever the",
        "Subtitles start off. Turn them on", "On when the audio isn't in your" };
    static const char *const SUBS2[MOFLEX_DEF_SUBS_N] = {
        "subtitles wait until you turn them on.", "video has any.",
        "from the player's CC menu.", "sub language (English if First)." };
    switch (r) {
        case 0: *h1 = "Played when the video has it,";    *h2 = "otherwise its first audio track."; break;
        case 1: *h1 = SUBS1[d->subs]; *h2 = SUBS2[d->subs]; break;
        case 2: *h1 = "Built-in track picked when a video"; *h2 = "has subtitles in several languages."; break;
        case 6: *h1 = "3D videos only. - pulls subtitles"; *h2 = "toward you, + pushes them back."; break;
        case 7: *h1 = "Use the subtitle look you set";     *h2 = "on the last video you played."; break;
        case 8: *h1 = "Back to the player's original";     *h2 = "settings."; break;
        default: *h1 = "Videos you've already adjusted";  *h2 = "keep their own settings."; break;
    }
}
/* step row r by dir (+1/-1); step > 1 only for position (held d-pad ramps up) */
static void defs_step(MoflexDefaults *d, int r, int dir, int step) {
    int nl = moflex_lang_count();
    switch (r) {
        case 0: d->alang = (d->alang + nl + dir) % nl; break;
        case 1: d->subs = (d->subs + MOFLEX_DEF_SUBS_N + dir) % MOFLEX_DEF_SUBS_N; break;
        case 2: d->slang = (d->slang + nl + dir) % nl; break;
        case 3: d->size += dir; if (d->size < 1) d->size = 1;
                if (d->size > moflex_sub_size_max()) d->size = moflex_sub_size_max(); break;
        case 4: d->pos += dir * step; if (d->pos < 0) d->pos = 0;
                if (d->pos > moflex_sub_pos_max()) d->pos = moflex_sub_pos_max(); break;
        case 5: d->font = !d->font; break;
        case 6: d->depth += dir; if (d->depth < -16) d->depth = -16; if (d->depth > 16) d->depth = 16; break;
    }
}
/* the two action rows; returns 1 when the values changed */
static int defs_action(MoflexDefaults *d, int r) {
    if (r == 7) {
        char last[PATHLEN + NAMELEN] = "";
        if (g_now_playing_path[0]) snprintf(last, sizeof last, "%s", g_now_playing_path);
        else { FILE *f = fopen(RECENT_FILE, "rb");
               if (f) { if (fgets(last, sizeof last, f)) { char *nl = strchr(last, '\n'); if (nl) *nl = 0; }
                        fclose(f); } }
        if (!last[0]) { msg_screen("COPY FROM LAST VIDEO", "Nothing played yet."); return 0; }
        if (!moflex_defaults_from_movie(last, d)) {
            msg_screen("COPY FROM LAST VIDEO", "The last video has no subtitle\nsettings of its own yet.\nAdjust them in the player first.");
            return 0;
        }
        msg_screen("COPY FROM LAST VIDEO", "Copied: subtitles on/off, size,\nposition, font and 3D depth.");
        return 1;
    }
    if (r == 8) {
        if (prompt2("RESET DEFAULTS", "Put every default back to the\nplayer's original settings?", "RESET", "CANCEL") != 0) return 0;
        moflex_defaults_reset(d);
        return 1;
    }
    return 0;
}
/* screen state, kept across preview sessions (an action row leaves the preview for its dialog) */
typedef struct {
    MoflexDefaults d;
    int sel, top, redraw, hfu, hfd, hlr, tdown, tx0, ty0, ttop0, tmoved, act;
    Fling fl;
} DefsUI;
static void defs_draw(const DefsUI *u) {
    ui_begin(GFX_BOTTOM);
    ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
    ui_text_center(UI_W / 2, 8, 2, UI_NEON, "PLAYBACK DEFAULTS");
    ui_text_center(UI_W / 2, 28, 1, UI_NEONP, "For videos you haven't adjusted");
    ui_fill_round(28, 40, UI_W - 56, 2, 1, UI_NEON);
    for (int r = 0; r < DEFS_VIS && u->top + r < DEFS_ROWS; r++) {
        int i = u->top + r, by = DEFS_Y0 + r * DEFS_RH, bh = DEFS_RH - 3, rw = UI_W - 24;
        if (i >= 7) { ui_button(12, by, rw, bh, DEFS_LABEL[i], i == u->sel, UI_NEONP); continue; }
        if (i == u->sel) {
            ui_glow_round(12, by, rw, bh, 6, UI_NEON, 3, 16);
            ui_vgrad_round(12, by, rw, bh, 6, TH_SEL, TH_SELLO);
            ui_frame_round(12, by, rw, bh, 6, UI_NEON, 1);
        } else ui_frame_round(12, by, rw, bh, 6, TH_LINE, 1);
        ui_text(22, by + (bh - 8) / 2, 1, i == u->sel ? UI_WHITE : UI_INK, DEFS_LABEL[i]);
        char v[32]; defs_value(&u->d, i, v, sizeof v);
        char vv[40]; snprintf(vv, sizeof vv, i == u->sel ? "< %s >" : "%s", v);
        ui_text(12 + rw - 10 - ui_text_w(1, vv), by + (bh - 8) / 2, 1, UI_NEONC, vv);
    }
    {   /* scrollbar: the list is longer than the screen */
        int th = DEFS_VIS * DEFS_RH - 3, hh = th * DEFS_VIS / DEFS_ROWS;
        int hy = DEFS_Y0 + (th - hh) * u->top / (DEFS_ROWS - DEFS_VIS);
        ui_fill_round(UI_W - 6, DEFS_Y0, 3, th, 1, TH_TRACK);
        ui_fill_round(UI_W - 6, hy, 3, hh, 1, UI_NEON);
    }
    const char *h1, *h2; defs_help(&u->d, u->sel, &h1, &h2);
    ui_text_center(UI_W / 2, 190, 1, UI_INK, h1);
    ui_text_center(UI_W / 2, 202, 1, UI_INK, h2);
    ui_text_center(UI_W / 2, 224, 1, UI_DIM, "d-pad: choose & change    B: done");
    ui_present();
}
/* one frame of input (+ a repaint when something changed). 1 = done, 2 = run action u->act */
static int defs_frame(void *ctx, unsigned k, unsigned kh, unsigned ku, int tx, int ty, int *drew) {
    DefsUI *u = (DefsUI *)ctx;
    if (k & (KEY_B | KEY_START)) return 1;
    if (nav_repeat(k, kh, NAV_DOWN, &u->hfd)) { u->sel = (u->sel + 1) % DEFS_ROWS; u->redraw = 1; }
    if (nav_repeat(k, kh, NAV_UP, &u->hfu))   { u->sel = (u->sel + DEFS_ROWS - 1) % DEFS_ROWS; u->redraw = 1; }
    /* left/right change the value; held, position walks faster the longer it is held */
    int lr = (kh & (KEY_RIGHT | KEY_CPAD_RIGHT)) ? 1 : (kh & (KEY_LEFT | KEY_CPAD_LEFT)) ? -1 : 0;
    if (!lr) u->hlr = 0;
    else if (u->sel < 7) {
        int fire = 0, step = 1;
        if (k & (KEY_LEFT | KEY_RIGHT | KEY_CPAD_LEFT | KEY_CPAD_RIGHT)) { fire = 1; u->hlr = 0; }
        else if (++u->hlr > 16 && (u->sel == 3 || u->sel == 4 || u->sel == 6) && u->hlr % 3 == 0) {
            fire = 1; if (u->sel == 4) step = u->hlr > 60 ? 10 : u->hlr > 30 ? 5 : 1; }
        if (fire) { defs_step(&u->d, u->sel, lr, step); u->redraw = 1; }
    }
    if (k & KEY_A) {
        if (u->sel >= 7) { u->act = u->sel; return 2; }
        defs_step(&u->d, u->sel, 1, 1); u->redraw = 1;
    }
    if (k & KEY_TOUCH) { u->tdown = 1; u->tx0 = tx; u->ty0 = ty; u->ttop0 = u->top; u->tmoved = fling_down(&u->fl, ty); }
    else if ((kh & KEY_TOUCH) && u->tdown) {   /* drag the list */
        int dy = ty - u->ty0;
        if (dy > 6 || dy < -6) u->tmoved = 1;
        fling_drag(&u->fl, ty);
        if (u->tmoved) { int ns = u->ttop0 - dy / DEFS_RH;
            if (ns < 0) ns = 0; if (ns > DEFS_ROWS - DEFS_VIS) ns = DEFS_ROWS - DEFS_VIS;
            if (ns != u->top) { u->top = ns; KEEP_IN_VIEW(u->sel, u->top, DEFS_VIS, DEFS_ROWS); u->redraw = 1; } }
    }
    else if ((ku & KEY_TOUCH) && u->tdown) {
        u->tdown = 0;
        fling_up(&u->fl, u->tmoved);
        int r = (u->ty0 - DEFS_Y0) / DEFS_RH;
        if (!u->tmoved && u->ty0 >= DEFS_Y0 && r < DEFS_VIS && u->top + r < DEFS_ROWS) {
            int i = u->top + r;
            if (i >= 7) { u->sel = i; u->act = i; return 2; }
            if (i != u->sel) u->sel = i;   /* first tap on a setting selects it */
            else defs_step(&u->d, i, u->tx0 < UI_W / 2 ? -1 : 1, 1);   /* left half -, right half + */
            u->redraw = 1;
        }
    }
    if (fling_step(&u->fl, k, kh, &u->top, DEFS_ROWS - DEFS_VIS, DEFS_RH)) { KEEP_IN_VIEW(u->sel, u->top, DEFS_VIS, DEFS_ROWS); u->redraw = 1; }
    if (u->sel < u->top) { u->top = u->sel; u->redraw = 1; }
    if (u->sel >= u->top + DEFS_VIS) { u->top = u->sel - DEFS_VIS + 1; u->redraw = 1; }
    if (u->redraw) { defs_draw(u); u->redraw = 0; *drew = 1; }
    return 0;
}
/* the software screens after the preview had the GPU: same restore as after playing a movie */
static void defs_screens_restore(void) {
    consoleInit(GFX_BOTTOM, NULL);
    gfxSetDoubleBuffering(GFX_BOTTOM, false);
    branding_show();
}
static void playback_defaults_screen(void) {
    DefsUI u; memset(&u, 0, sizeof u);
    moflex_defaults_get(&u.d);
    MoflexDefaults orig = u.d;
    for (;;) {
        u.redraw = 1; u.tdown = 0;
        int c = moflex_defaults_preview(&u.d, defs_frame, &u);
        if (c == -1) return;              /* the app is closing */
        if (c == -2) {                    /* no GPU for the preview: the same screen without it */
            defs_screens_restore();
            while (aptMainLoop()) {
                hidScanInput();
                touchPosition tp; hidTouchRead(&tp);
                int drew = 0;
                c = defs_frame(&u, hidKeysDown(), hidKeysHeld(), hidKeysUp(), tp.px, tp.py, &drew);
                if (c) break;
                gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
            }
            if (!c) return;
        }
        defs_screens_restore();
        if (c == 2) { defs_action(&u.d, u.act); continue; }
        break;
    }
    if (memcmp(&u.d, &orig, sizeof u.d)) moflex_defaults_set(&u.d);
}
/* ---------- PLEX (local network) ----------
 * Settings (address + optional token), then library -> show -> season -> episode lists from the
 * server, then playback through stream_play: Plex transcodes to H.264 + AAC at the top screen's
 * size and the MP4 engine plays it with the usual panel and menus. New 3DS only. */
/* Link with a code at plex.tv/link (no token typing), then pick the account's server on this
 * network. 1 = linked and a server chosen. */
static int plex_link(PlexCfg *c) {
    msg_screen_nowait("LINK WITH PLEX", "Contacting plex.tv...");
    long long id = 0; char code[16];
    if (!plex_pin_start(c, &id, code)) {
        char m[160]; snprintf(m, sizeof m, "Could not reach plex.tv.\n%s", plex_error());
        msg_screen("LINK WITH PLEX", m); return 0;
    }
    char token[64] = ""; int got = 0;
    u64 next = 0, t0 = osGetTime();
    int redraw = 1;
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_B) return 0;
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_center(UI_W / 2, 14, 2, UI_NEON, "LINK WITH PLEX");
            ui_fill_round(28, 42, UI_W - 56, 2, 1, UI_NEON);
            ui_text_center(UI_W / 2, 58, 1, UI_INK, "On your phone or computer, go to");
            ui_text_center(UI_W / 2, 76, 2, UI_NEONC, "plex.tv/link");
            ui_text_center(UI_W / 2, 100, 1, UI_INK, "and enter this code:");
            ui_text_center(UI_W / 2, 122, 5, UI_WHITE, code);
            ui_text_center(UI_W / 2, 186, 1, UI_DIM, "Waiting for the code to be entered...");
            ui_text_center(UI_W / 2, 224, 1, UI_DIM, "B: cancel");
            ui_present(); redraw = 0;
        }
        u64 now = osGetTime();
        if (now >= next) {
            next = now + 2000;
            int r = plex_pin_poll(c, id, token, sizeof token);
            if (r > 0) { got = 1; break; }
            if (r < 0 || now - t0 > 15 * 60 * 1000) { msg_screen("LINK WITH PLEX", "The code expired.\nTry again."); return 0; }
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    if (!got) return 0;
    snprintf(c->account, sizeof c->account, "%s", token);   /* the account link, kept apart */
    if (!c->url[0] || !c->token[0]) snprintf(c->token, sizeof c->token, "%s", token);
    plex_cfg_save(c);
    return 1;
}

/* Pick one of the linked account's servers (own first, then friends' shared ones) -- each at
 * whichever of its addresses answers from here: home network, or its remote-access address when
 * away. Switching never needs a new link: plex.tv gives each server's own access token. */
static int plex_choose_server(PlexCfg *c) {
    if (!c->account[0] && !c->token[0]) { msg_screen("CHOOSE SERVER", "Link your Plex account first."); return 0; }
    msg_screen_nowait("CHOOSE SERVER", "Finding your Plex servers...\n(this can take a few seconds)");
    PlexServer sv[8]; int n = plex_servers(c, sv, 8);
    if (n < 0) { char m[160]; snprintf(m, sizeof m, "Could not reach plex.tv.\n%s", plex_error()); msg_screen("CHOOSE SERVER", m); return 0; }
    if (n == 0) { msg_screen("CHOOSE SERVER", "None of your Plex servers answered.\n\nAway from home, the server needs\nRemote Access turned on -- or use\nENTER ADDRESS instead."); return 0; }
    char lbl[8][80]; const char *rows[9];
    for (int i = 0; i < n; i++) {
        snprintf(lbl[i], sizeof lbl[i], "%s%s", sv[i].name, sv[i].owned ? "" : " (SHARED)");
        rows[i] = lbl[i];
    }
    rows[n] = "CANCEL";
    int pick = ui_menu("CHOOSE SERVER", "Your Plex servers", rows, n + 1);
    if (pick < 0 || pick >= n) return 0;
    snprintf(c->url, sizeof c->url, "%s", sv[pick].url);
    snprintf(c->token, sizeof c->token, "%s", sv[pick].token);
    snprintf(c->name, sizeof c->name, "%s", sv[pick].name);
    snprintf(c->machine, sizeof c->machine, "%s", sv[pick].machine);
    plex_cfg_save(c);
    return 1;
}
/* plex_list, but if the saved server no longer answers at its address (chosen at home, now away
 * -- or the other way round) find it again through the account and retry once. Long listings
 * show how far along they are. */
static char s_plex_load_title[96];
static void plex_load_progress(int got, int total) {
    char m[64];
    if (total > 0) snprintf(m, sizeof m, "Loading... %d of %d", got, total);
    else snprintf(m, sizeof m, "Loading... %d", got);
    msg_screen_nowait(s_plex_load_title, m);
}
static int plex_list_here(PlexCfg *c, const char *path, PlexItem **it, const char *title) {
    snprintf(s_plex_load_title, sizeof s_plex_load_title, "%s", title);
    plex_set_progress(plex_load_progress);
    int n = plex_list(c, path, it);
    if (n < 0 && plex_unreachable() && c->account[0] && (c->machine[0] || c->name[0])) {
        msg_screen_nowait(title, "The server didn't answer.\nLooking for it at another address...");
        if (plex_relocate(c)) { free(*it); *it = NULL; n = plex_list(c, path, it); }
    }
    plex_set_progress(NULL);
    return n;
}
static void plex_test(PlexCfg *c) {
    if (!c->url[0]) { msg_screen("PLEX SERVER", "Choose a server first."); return; }
    msg_screen_nowait("PLEX SERVER", "Connecting...");
    PlexItem *it = NULL; int n = plex_list_here(c, "/library/sections", &it, "PLEX SERVER");
    free(it);
    char m[200];
    if (n >= 0) snprintf(m, sizeof m, "Connected to %s.\n%d librar%s found.", c->name[0] ? c->name : "the server",
                         n, n == 1 ? "y" : "ies");
    else snprintf(m, sizeof m, "Could not connect.\n%s", plex_error());
    msg_screen("PLEX SERVER", m);
}

static void plex_setup(void) {
    PlexCfg c; plex_cfg_load(&c);
    if (!c.account[0] && c.token[0]) {        /* a link from before the account was kept apart */
        msg_screen_nowait("PLEX SERVER", "Checking your Plex link...");
        if (plex_token_is_account(&c, c.token)) {
            snprintf(c.account, sizeof c.account, "%s", c.token);
            plex_cfg_save(&c);
        }
    }
    for (;;) {
        char r0[64], r1[96], r2[48];
        const char *u = c.url; if (!strncmp(u, "http://", 7)) u += 7;   /* https:// stays visible */
        snprintf(r0, sizeof r0, "ACCOUNT: %s", c.account[0] ? "LINKED" : "NOT LINKED");
        snprintf(r1, sizeof r1, "SERVER: %s", !c.url[0] ? "(none)" : c.name[0] ? c.name : u);
        snprintf(r2, sizeof r2, "TOKEN: %s", c.token[0] ? "SET" : "NONE");
        const char *rows[5] = { r0, r1, r2, "TEST CONNECTION", "DONE" };
        int k = ui_menu("PLEX SERVER", "Your Plex account and server", rows, 5);
        if (k < 0 || k == 4) return;
        if (k == 0) {                                          /* ACCOUNT */
            int any = c.account[0] || c.token[0] || c.url[0];   /* anything to forget */
            const char *it[3] = { c.account[0] ? "LINK AGAIN (NEW CODE)" : "LINK WITH PLEX.TV (CODE)",
                                  "SIGN OUT (FORGET ALL)", "CANCEL" };
            int a = ui_menu("PLEX ACCOUNT", c.account[0] ? "This 3DS is linked to Plex" : "Link with a code at plex.tv/link",
                            it, any ? 3 : 1);
            if (a == 0) { if (plex_link(&c) && plex_choose_server(&c)) plex_test(&c); }
            else if (a == 1 && any) {
                if (prompt2("SIGN OUT", "Forget the Plex account, server\nand token on this 3DS?", "SIGN OUT", "KEEP") == 0) {
                    c.url[0] = 0; c.token[0] = 0; c.account[0] = 0; c.name[0] = 0; c.machine[0] = 0;
                    plex_cfg_save(&c);
                }
            }
        } else if (k == 1) {                                   /* SERVER */
            const char *it[3] = { "CHOOSE FROM MY ACCOUNT", "ENTER ADDRESS", "CANCEL" };
            int a = ui_menu("PLEX SERVER", r1, it, 3);
            if (a == 0) { if (plex_choose_server(&c)) plex_test(&c); }
            else if (a == 1) {
                SwkbdState s; char buf[128];
                swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, -1);
                swkbdSetHintText(&s, "e.g. 192.168.1.20 or https://plex.example.com");
                swkbdSetInitialText(&s, u);
                if (swkbdInputText(&s, buf, sizeof buf) != SWKBD_BUTTON_RIGHT || !buf[0]) continue;
                char *b = buf; while (*b == ' ') b++;
                { size_t L = strlen(b); while (L && (b[L - 1] == ' ' || b[L - 1] == '/')) b[--L] = 0; }
                if (!strncasecmp(b, "https://", 8))   /* a secure address (reverse proxy, custom URL): as typed, port 443 unless given */
                    snprintf(c.url, sizeof c.url, "https://%s", b + 8);
                else {
                    if (!strncasecmp(b, "http://", 7)) b += 7;
                    if (strchr(b, ':')) snprintf(c.url, sizeof c.url, "http://%s", b);   /* port given */
                    else snprintf(c.url, sizeof c.url, "http://%s:32400", b);
                }
                c.name[0] = 0; c.machine[0] = 0;   /* typed: never moved by plex_relocate */
                if (c.account[0] && !c.token[0]) snprintf(c.token, sizeof c.token, "%s", c.account);
                plex_cfg_save(&c); plex_cfg_load(&c);
                plex_test(&c);
            }
        } else if (k == 2) {                                   /* TOKEN (manual setups) */
            SwkbdState s; char buf[64];
            swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, -1);
            swkbdSetHintText(&s, "Plex token (leave empty for none)");
            swkbdSetInitialText(&s, c.token);
            if (swkbdInputText(&s, buf, sizeof buf) != SWKBD_BUTTON_RIGHT) continue;
            char *b = buf; while (*b == ' ') b++;
            snprintf(c.token, sizeof c.token, "%s", b);
            plex_cfg_save(&c);
        } else if (k == 3) plex_test(&c);
    }
}

typedef struct {
    PlexCfg c; PlexItem it; char session[24]; int burn;
    long long part;
    PlexAudio aud[8]; int naud;
    char alang[8][8], aname[8][48];
    /* an embedded text track Plex copies out while the video plays (started once subtitles are on) */
    long long fetch_id, fetch_select; PlexSubFetch *fetch; int fetch_tried;
    /* the subtitle tracks (CC menu's Track row) and Plex's selection: put back as found */
    PlexSub subs[16]; int nsub, cur; char sname[16][48];
    long long orig_sel, plex_sel; int is3d;
} PlexPlay;
static void plex_src_set_burn(void *ctx, int on) { ((PlexPlay *)ctx)->burn = on; }
static void plex_src_set_audio(void *ctx, int idx) {
    PlexPlay *p = (PlexPlay *)ctx;
    if (idx < 0 || idx >= p->naud) return;
    plex_log("audio: switching to track %lld, %s", p->aud[idx].id, p->aname[idx]);
    plex_select_audio(&p->c, p->part, p->aud[idx].id);       /* the next stream plays it */
    plex_log("audio: the server now has track %lld selected", plex_selected_audio(&p->c, p->it.rating));
}
static int plex_src_subs_take(void *ctx, long long now_us, char *buf, int cap) {
    PlexPlay *p = (PlexPlay *)ctx;
    if (!p->fetch && !p->fetch_tried && p->fetch_id && moflex_subs_on()) {
        p->fetch_tried = 1;
        p->fetch = plex_subs_fetch_start(&p->c, p->it.rating, now_us / 1000000, p->part, p->fetch_select);
        if (p->fetch && p->fetch_select) p->plex_sel = p->fetch_select;
    }
    return p->fetch ? plex_subs_fetch_take(p->fetch, buf, cap) : 0;
}
/* Make track idx the one shown: a text file (external, or a saved copy of an embedded one) loads
 * as a file; an embedded text track without a copy streams in; a picture track is burned in by
 * the server (2D only). Returns STREAM_SUB_* flags; path gets a file to load. */
static int plex_sub_apply(PlexPlay *p, int idx, char *path, int cap) {
    path[0] = 0;
    if (idx < 0 || idx >= p->nsub) return 0;
    if (p->fetch) {                       /* the previous track's fetch: keep it if it finished */
        char cp[96]; plex_sub_cache_path(&p->c, p->fetch_id, cp, sizeof cp);
        plex_subs_fetch_finish(p->fetch, cp); p->fetch = NULL;
    }
    p->fetch_id = 0; p->fetch_select = 0; p->fetch_tried = 0;
    int was_burn = p->burn, fl = 0; p->burn = 0;
    long long was_sel = p->plex_sel;
    const PlexSub *s = &p->subs[idx]; p->cur = idx;
    int text = plex_sub_is_text(s->codec);
    if (s->key[0] && text) {              /* an external text file: drawn by the player */
        snprintf(path, (size_t)cap, "sdmc:/moflex_player/.plexsub.%s", strcmp(s->codec, "srt") ? s->codec : "srt");
        if (plex_download(&p->c, s->key, path)) fl = STREAM_SUB_FILE; else path[0] = 0;
    } else if (plex_sub_fetchable(s->codec)) {   /* embedded SRT-type text: drawn by the player (both eyes in 3D) */
        char cp[96]; plex_sub_cache_path(&p->c, s->id, cp, sizeof cp);
        FILE *cf = fopen(cp, "rb");
        if (cf) { fclose(cf); snprintf(path, (size_t)cap, "%s", cp); fl = STREAM_SUB_FILE; }   /* fetched before */
        else { p->fetch_id = s->id; p->fetch_select = s->id == p->plex_sel ? 0 : s->id; fl = STREAM_SUB_ARRIVE; }
    } else if (!p->is3d) {                /* a picture track, or embedded ASS (Plex won't copy that out): burned in */
        if (s->id == p->plex_sel || plex_select_sub(&p->c, p->part, s->id)) {
            p->plex_sel = s->id; p->burn = 1; fl = STREAM_SUB_BURN;
        }
    }
    plex_log("subtitles: track %lld (%s%s) -> %s", s->id, s->codec, s->key[0] ? ", external" : "",
             fl & STREAM_SUB_FILE ? "file" : fl & STREAM_SUB_ARRIVE ? "fetched while playing" :
             fl & STREAM_SUB_BURN ? "burned in" : "not shown");
    /* the picture changes when burning starts or stops -- or moves to another picture track */
    if (was_burn != p->burn || (p->burn && was_sel != p->plex_sel)) fl |= STREAM_SUB_RESTART;
    return fl;
}
static int plex_src_set_sub(void *ctx, int idx, long long now_us, char *path, int cap) {
    (void)now_us;                         /* the fetch starts from where playback is, via subs_take */
    return plex_sub_apply((PlexPlay *)ctx, idx, path, cap);
}
static HttpStream *plex_src_open(void *ctx, long long at_us, int fmt) {
    PlexPlay *p = (PlexPlay *)ctx;
    /* burned-in subtitles would straddle both eyes of a side-by-side frame */
    return plex_stream_open(&p->c, p->it.rating, at_us, fmt != 0, p->burn && fmt == 0, p->session);
}
static void plex_src_close(void *ctx, HttpStream *s) {
    PlexPlay *p = (PlexPlay *)ctx;
    hs_close(s);
    plex_stream_stop(&p->c, p->session); p->session[0] = 0;
}
/* timeline reports go out on their own thread: a request mid-playback must not stall a frame */
typedef struct { PlexCfg c; char rating[16]; char state[12]; long long pos, dur; } PlexRep;
static void plex_rep_thread(void *a) {
    PlexRep *r = (PlexRep *)a;
    plex_timeline(&r->c, r->rating, r->state, r->pos, r->dur);
    free(r);
}
static void plex_src_report(void *ctx, const char *state, long long pos_us) {
    PlexPlay *p = (PlexPlay *)ctx;
    PlexRep *r = (PlexRep *)malloc(sizeof *r); if (!r) return;
    r->c = p->c; snprintf(r->rating, sizeof r->rating, "%s", p->it.rating);
    snprintf(r->state, sizeof r->state, "%s", state);
    r->pos = pos_us / 1000; r->dur = p->it.duration_ms;
    if (!strcmp(state, "stopped")) { plex_rep_thread(r); return; }   /* last word: wait for it */
    s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (!threadCreate(plex_rep_thread, r, 16 * 1024, 0x3F, -2, true)) free(r);
    (void)prio;
}
static const char *plex_src_error(void *ctx) { (void)ctx; return plex_error(); }

/* 3D layout of a Plex item, from the item alone (a "3D" library can hold 2D copies too): the
 * edition says it ("2D" / "3D Half SBS" / "3D Full SBS"); else "3D"/"SBS" in the edition or the
 * title, laid out full SBS when the frame is double-wide and half SBS otherwise; else a
 * double-wide frame is full SBS; else 2D. */
static int plex_fmt(const PlexItem *it, int lib3d) {
    (void)lib3d;
    if (ci_contains(it->edition, "full sbs") || ci_contains(it->edition, "fsbs")) return 1;
    if (ci_contains(it->edition, "half sbs") || ci_contains(it->edition, "hsbs") ||
        ci_contains(it->edition, "half-sbs")) return 2;
    int wide = it->width && it->height && it->width * 10 > it->height * 30;   /* not 2.76:1 scope films */
    if (ci_contains(it->edition, "2d")) return 0;
    if (ci_contains(it->edition, "sbs") || ci_contains(it->edition, "3d") ||
        ci_contains(it->title, " 3d") || ci_contains(it->title, "sbs"))
        return wide ? 1 : 2;
    return wide ? 1 : 0;
}
/* returns the player's result (MOFLEX_QUIT_EXIT = the app is closing). from_us >= 0: start there
 * without asking (RESUME on the home card); < 0: offer Plex's resume point. */
static MoflexResult plex_play(const PlexCfg *c, const PlexItem *it, int lib3d, long long from_us) {
    static PlexPlay p;
    p.c = *c; p.it = *it; p.session[0] = 0; p.burn = 0;
    p.part = 0; p.naud = 0; p.fetch_id = 0; p.fetch_select = 0; p.fetch = NULL; p.fetch_tried = 0;
    p.nsub = 0; p.cur = 0; p.orig_sel = 0; p.plex_sel = 0; p.is3d = 0;
    long long start = from_us > 0 ? from_us : 0;
    if (from_us < 0 && it->offset_ms > 10000 && (it->duration_ms <= 0 || it->offset_ms < it->duration_ms - 30000)) {
        long t = (long)(it->offset_ms / 1000);
        char m[80]; snprintf(m, sizeof m, "Resume from %ld:%02ld:%02ld?", t / 3600, (t / 60) % 60, t % 60);
        int a = prompt2(it->title, m, "RESUME", "START OVER");
        if (a < 0) return MOFLEX_QUIT_BACK;
        if (a == 0) start = it->offset_ms * 1000;
    }
    char key[40]; snprintf(key, sizeof key, "plex:%s", it->rating);
    char title[128];
    if (!strcmp(it->type, "episode") && it->index)
        snprintf(title, sizeof title, "S%02dE%02d %s", it->parent_index, it->index, it->title);
    else snprintf(title, sizeof title, "%s", it->title);
    /* ---- subtitles: which track (Playback Defaults), and how (drawn by us / burned by Plex) ---- */
    int fmt = plex_fmt(it, lib3d);
    static char subfile[96]; subfile[0] = 0;
    PlexSub *subs = p.subs; long long part = 0; char alang[8] = "";
    /* the steps before the playback screen say what they're doing: the playback screen stays
     * dark until the first frame, so a slow or refusing server must be visible HERE */
    {   char lw[200]; snprintf(lw, sizeof lw, "Playing \"%s\" (item %s) from %s, start %llds, 3D fmt %d",
                               it->title, it->rating, c->url, start / 1000000, plex_fmt(it, lib3d));
        plex_log_begin(lw); }
    msg_screen_nowait(it->title, "Getting the video's details...");
    int ns = plex_item_streams(c, it->rating, subs, 16, &part, alang, sizeof alang, p.aud, 8, &p.naud);
    p.part = part;
    /* audio: the track Plex has selected for this item -- unless Playback Defaults names a
     * language that track isn't and another one is (then that becomes Plex's choice too) */
    int asel = 0;
    for (int i = 0; i < p.naud; i++) if (p.aud[i].selected) asel = i;
    {   MoflexDefaults d; moflex_defaults_get(&d);
        if (p.naud > 1 && d.alang > 0 && !moflex_lang_match(p.aud[asel].lang, d.alang))
            for (int i = 0; i < p.naud; i++)
                if (moflex_lang_match(p.aud[i].lang, d.alang)) {
                    if (plex_select_audio(c, part, p.aud[i].id)) asel = i;
                    break;
                }
    }
    for (int i = 0; i < p.naud; i++) {
        /* Plex names a track in its language's own script ("日本語 (Opus Stereo)"), which the
         * player's font can't draw: name it from the language code instead */
        const PlexAudio *a = &p.aud[i];
        const char *ln = plex_lang_name(a->lang);
        char par[32]; plex_paren(a->title, par, sizeof par);
        char base[40]; snprintf(base, sizeof base, "%s", ln[0] ? ln : a->lang[0] ? a->lang : "Track");
        if (!ln[0] && !a->lang[0] && a->title[0] && (unsigned char)a->title[0] < 0x80)
            snprintf(base, sizeof base, "%.39s", a->title);              /* no language: Plex's name, if readable */
        if (a->name[0] && !ci_contains(base, a->name))
            snprintf(p.aname[i], sizeof p.aname[i], "%.16s - %.14s%s%.12s%s", base, a->name,
                     par[0] ? " (" : "", par, par[0] ? ")" : "");
        else
            snprintf(p.aname[i], sizeof p.aname[i], "%.30s%s%.14s%s", base, par[0] ? " (" : "", par, par[0] ? ")" : "");
        snprintf(p.alang[i], sizeof p.alang[i], "%s", a->lang);
    }
    if (p.naud > 0) snprintf(alang, sizeof alang, "%s", p.aud[asel].lang);
    if (ns < 0 && part == 0) {
        char m[240]; snprintf(m, sizeof m, "The server didn't send the video's\ndetails.\n\n%s\n\nDetails: moflex_player/stream_log.txt", plex_error());
        plex_log_end(); msg_screen("PLEX", m); return MOFLEX_QUIT_BACK;
    }
    {   int saved = moflex_fmt_load_key(key); if (saved >= 0) fmt = saved; }   /* the Format row's choice */
    int burnable = 0, subs_on = moflex_subs_wanted(key, alang);   /* the PLAYER's switch decides */
    int pick = -1;
    p.is3d = fmt != 0;
    if (ns > 0) {
        MoflexDefaults d; moflex_defaults_get(&d);
        int sel = -1;
        p.nsub = ns;
        for (int i = 0; i < ns; i++) {
            if (subs[i].selected) { sel = i; p.orig_sel = p.plex_sel = subs[i].id; }
            char cu[12]; snprintf(cu, sizeof cu, "%s", subs[i].codec);
            for (char *q = cu; *q; q++) if (*q >= 'a' && *q <= 'z') *q -= 32;
            const char *ln = plex_lang_name(subs[i].lang);   /* Plex's own title may be in a script we can't draw */
            const char *t = ln[0] ? ln : subs[i].lang[0] ? subs[i].lang
                          : (subs[i].title[0] && (unsigned char)subs[i].title[0] < 0x80) ? subs[i].title : "Track";
            /* the file's own track name says what Plex's title hides: two "English" tracks are
             * often the full one and a forced-only one */
            const char *nm = subs[i].name;
            if (nm[0] && !ci_contains(t, nm))
                snprintf(p.sname[i], sizeof p.sname[i], "%.20s - %.14s [%s]", t, nm, cu);
            else
                snprintf(p.sname[i], sizeof p.sname[i], "%.30s%s [%s]", t,
                         subs[i].forced && !ci_contains(t, "forced") ? " Forced" : "", cu);
        }
        /* the track to use whenever subtitles are on: Plex's own selection, else the preferred
         * language (not a forced-only track), else the first */
        const char *want = d.slang > 0 ? moflex_lang_code(d.slang) : "ENG";
        pick = sel;
        for (int i = 0; i < ns && pick < 0; i++) if (!subs[i].forced && !strcasecmp(subs[i].lang, want)) pick = i;
        if (pick < 0) pick = 0;
        msg_screen_nowait(it->title, "Getting subtitles...");
        int fl = plex_sub_apply(&p, pick, subfile, sizeof subfile);
        if (fl & STREAM_SUB_BURN) { burnable = 1; p.burn = subs_on; }
    }

    /* will the server make the stream? (it answers why not -- shown here, not on a dark screen) */
    {   int sfmt = moflex_fmt_load_key(key); if (sfmt < 0) sfmt = plex_fmt(it, lib3d);
        msg_screen_nowait(it->title, "Asking the server to prepare\nthe video...");
        if (!plex_stream_check(c, it->rating, start, sfmt != 0, p.burn && sfmt == 0)) {
            char m[260]; snprintf(m, sizeof m, "The server can't stream this.\n\n%s\n\nDetails: moflex_player/stream_log.txt", plex_error());
            plex_log_end(); msg_screen("PLEX", m);
            if (p.plex_sel != p.orig_sel) plex_select_sub(c, part, p.orig_sel);
            return MOFLEX_QUIT_BACK;
        }
        msg_screen_nowait(it->title, "Starting the video...\n(the screen stays dark until it\narrives -- up to 30 seconds)");
    }
    /* the home card now offers THIS item (survives restarts like a local file) */
    snprintf(g_now_playing_path, sizeof g_now_playing_path, "%s", key);
    snprintf(g_now_playing, sizeof g_now_playing, "%s", title);
    lastplay_save(key);
    {   FILE *g = fopen(PLEXLAST_FILE, "wb");
        if (g) { fprintf(g, "%d\n%s\n", lib3d, title); fclose(g); } }
    StreamSrc s = { &p, title, key, it->duration_ms * 1000, start, plex_fmt(it, lib3d),
                    plex_src_open, plex_src_close, plex_src_report, plex_src_error, subfile,
                    burnable, subs_on, plex_src_set_burn,
                    p.naud, asel, (const char (*)[8])p.alang, (const char (*)[48])p.aname, plex_src_set_audio,
                    p.nsub > 0 ? plex_src_subs_take : NULL,
                    p.nsub, pick, (const char (*)[48])p.sname, plex_src_set_sub };
    MoflexResult r = stream_play(&s);
    if (p.fetch) {                        /* keep a whole track for next time */
        char cp[96]; plex_sub_cache_path(c, p.fetch_id, cp, sizeof cp);
        plex_subs_fetch_finish(p.fetch, cp); p.fetch = NULL;
    }
    if (p.plex_sel != p.orig_sel) plex_select_sub(c, part, p.orig_sel);   /* leave Plex's choice as it was */
    plex_log_end();
    consoleInit(GFX_BOTTOM, NULL);
    gfxSetDoubleBuffering(GFX_BOTTOM, false);
    branding_show();
    if (r != MOFLEX_QUIT_EXIT && stream_last_error()[0]) msg_screen("PLEX", stream_last_error());
    return r;
}
static int plex_playable(const PlexItem *it) {
    return !strcmp(it->type, "movie") || !strcmp(it->type, "episode") || !strcmp(it->type, "clip") ||
           !strcmp(it->type, "video");
}
/* Top screen for the highlighted Plex row: the local library's info view -- poster (the server
 * resizes it; cached on the card like catalog art), title, year, genres, rating, runtime, summary. */
static const PlexItem *s_plex_items = NULL; static int s_plex_n = 0;
static PlexCfg s_plex_cfg;
/* one poster download at a time, off the UI thread; the picker repaints when it lands */
static volatile int s_pf_busy = 0;
static char s_pf_url[640], s_pf_key[200];                /* the last one asked for (never twice) */
static void plex_poster_thread(void *a) {
    (void)a;
    static u16 buf[POSTER_W * POSTER_H];
    poster_get(s_pf_url, s_pf_key, buf, POSTER_W, POSTER_H);   /* lands in the card's art cache */
    s_pf_busy = 0; s_pick_top_refresh = 1;
}
static void plex_draw_top(int i) {
    if (!s_plex_items || i < 0 || i >= s_plex_n) return;
    const PlexItem *e = &s_plex_items[i];
    CatEntry m; memset(&m, 0, sizeof m);
    if (!strcmp(e->type, "episode") && e->index)
        snprintf(m.name, sizeof m.name, "S%02dE%02d %s", e->parent_index, e->index, e->title);
    else if (e->year) snprintf(m.name, sizeof m.name, "%s (%d)", e->title, e->year);
    else snprintf(m.name, sizeof m.name, "%s", e->title);
    snprintf(m.title, sizeof m.title, "%s", e->title);
    if (e->crating[0] && e->genres[0]) snprintf(m.genres, sizeof m.genres, "%s  %s", e->crating, e->genres);
    else snprintf(m.genres, sizeof m.genres, "%s", e->crating[0] ? e->crating : e->genres);
    snprintf(m.desc, sizeof m.desc, "%s", e->summary);
    if (!m.desc[0] && e->edition[0]) snprintf(m.desc, sizeof m.desc, "Edition: %s", e->edition);
    snprintf(m.category, sizeof m.category, "Plex");
    m.year = e->year;
    m.runtime = (int)(e->duration_ms / 60000);
    m.is3d = (ci_contains(e->edition, "3d") || ci_contains(e->edition, "sbs")) ? 1 : 0;
    static u16 art[POSTER_W * POSTER_H];
    int have = 0;
    if (e->poster[0] && strncmp(e->poster, "/:/resources", 12)) {   /* skip Plex's stock section icons */
        char key[200]; snprintf(key, sizeof key, "plex%s", e->poster);   /* the thumb path is versioned */
        have = poster_cached(key, art, POSTER_W, POSTER_H);
        /* not on the card yet: fetch it in the background so the list keeps moving (it used to
         * download right here, holding the buttons for a second per row over a slow link) */
        if (!have && !s_pf_busy && strcmp(key, s_pf_key)) {
            plex_art_url(&s_plex_cfg, e->poster, POSTER_W, POSTER_H, s_pf_url, sizeof s_pf_url);
            snprintf(s_pf_key, sizeof s_pf_key, "%s", key);
            s_pf_busy = 1;
            if (!threadCreate(plex_poster_thread, NULL, 128 * 1024, 0x3F, -2, true)) s_pf_busy = 0;
        }
    }
    draw_info_top(&m, have ? art : NULL);
}

/* RESUME on the home card for a Plex item: fetch it fresh, start at the saved point. 1 = exit app */
static int plex_resume_home(void) {
    PlexCfg c;
    if (!plex_cfg_load(&c)) { msg_screen("PLEX", "No Plex server is set up."); return 0; }
    const char *rk = g_now_playing_path + 5;
    int lib3d = 0;
    {   FILE *g = fopen(PLEXLAST_FILE, "rb"); char ln[16] = "";
        if (g) { if (fgets(ln, sizeof ln, g)) lib3d = atoi(ln); fclose(g); } }
    msg_screen_nowait("PLEX", "Connecting...");
    char path[64]; snprintf(path, sizeof path, "/library/metadata/%s", rk);
    PlexItem *it = NULL; int n = plex_list_here(&c, path, &it, "PLEX");
    if (n <= 0) { free(it); char m[160]; snprintf(m, sizeof m, "Could not reach the Plex server.\n%s", plex_error()); msg_screen("PLEX", m); return 0; }
    PlexItem pick = it[0]; free(it);
    long long at = moflex_resume_get(g_now_playing_path);          /* where it stopped on THIS 3DS */
    if (at <= 0 && pick.offset_ms > 10000) at = pick.offset_ms * 1000;   /* else Plex's own point */
    return plex_play(&c, &pick, lib3d, at > 0 ? at : 0) == MOFLEX_QUIT_EXIT;
}

/* 1 = the app is closing */
static int plex_browse(void) {
    PlexCfg c;
    if (!plex_cfg_load(&c)) {
        if (prompt2("PLEX", "No Plex server is set up yet.\n\nSET UP links this 3DS to your Plex\naccount with a short code.",
                    "SET UP", "BACK") != 0) return 0;
        plex_setup();
        if (!plex_cfg_load(&c)) return 0;
    }
    int lib3d = 0;                            /* inside a library named "...3D..." */
    static char path[8][192], ttl[8][96];
    int depth = 0, presel[8] = { 0 };
    static char filt[8][64];                  /* X: a search typed at each level ("" = none) */
    for (int d = 0; d < 8; d++) filt[d][0] = 0;
    /* each level's list is kept while you're below it, so going back never downloads it again;
     * a whole library (stamp > 0) is also kept on the SD card for next time */
    PlexItem *lst[8] = { 0 }; int lstn[8] = { 0 }; long long stamp[8] = { 0 };
    #define PLEX_BROWSE_DONE(rv) do { for (int d_ = 0; d_ < 8; d_++) free(lst[d_]); return (rv); } while (0)
    #define PLEX_UP() do { free(lst[depth]); lst[depth] = NULL; if (depth == 0) PLEX_BROWSE_DONE(0); depth--; } while (0)
    snprintf(path[0], sizeof path[0], "/library/sections");
    snprintf(ttl[0], sizeof ttl[0], "%s", c.name[0] ? c.name : "PLEX");   /* which server this is */
    for (;;) {
        if (!lst[depth]) {
            msg_screen_nowait(ttl[depth], "Loading...");
            PlexItem *got = NULL;
            int k = plex_cache_load(&c, path[depth], stamp[depth], &got);
            if (k < 0) {
                k = plex_list_here(&c, path[depth], &got, ttl[depth]);
                if (k > 0) plex_cache_save(&c, path[depth], stamp[depth], got, k);
            }
            if (k < 0) { msg_screen("PLEX", plex_error()); PLEX_UP(); continue; }
            if (k == 0) { free(got); msg_screen(ttl[depth], "Nothing here."); PLEX_UP(); continue; }
            lst[depth] = got; lstn[depth] = k;
        }
        PlexItem *it = lst[depth]; int n = lstn[depth];
        char (*names)[64] = (char (*)[64])malloc((size_t)n * 64);
        int *map = (int *)malloc((size_t)n * sizeof(int));     /* shown row -> list index */
        if (!names || !map) { free(names); free(map); PLEX_BROWSE_DONE(0); }
        int shown = 0;
        for (int i = 0; i < n; i++) {
            const PlexItem *e = &it[i];
            if (filt[depth][0] && !ci_contains(e->title, filt[depth])) continue;
            map[shown] = i;
            const char *mark = (plex_playable(e) && e->viewed) ? "* " : "";
            char *nm = names[shown++];
            if (!strcmp(e->type, "episode"))
                snprintf(nm, 64, "%s%d. %s", mark, e->index, e->title);
            else if (e->year && (!strcmp(e->type, "movie") || !strcmp(e->type, "show")))
                snprintf(nm, 64, "%s%s (%d)%s%s%s", mark, e->title, e->year,
                         e->edition[0] ? " [" : "", e->edition, e->edition[0] ? "]" : "");
            else snprintf(nm, 64, "%s%s%s%s%s", mark, e->title,
                          e->edition[0] ? " [" : "", e->edition, e->edition[0] ? "]" : "");
        }
        if (filt[depth][0] && shown == 0) {
            free(names); free(map);
            char m[120]; snprintf(m, sizeof m, "Nothing here matches\n\"%s\".", filt[depth]);
            msg_screen(ttl[depth], m);
            filt[depth][0] = 0; continue;
        }
        /* the highlighted row survives a search: find the same item among the rows shown */
        s_pick_init = 0;
        for (int r = 0; r < shown; r++) if (map[r] == presel[depth]) { s_pick_init = r; break; }
        char sub[80] = "";
        if (filt[depth][0]) snprintf(sub, sizeof sub, "Search: %s  (B clears)", filt[depth]);
        /* the info view reads the rows it is shown: hand it the filtered items */
        PlexItem *view = it;
        if (filt[depth][0]) {
            view = (PlexItem *)malloc((size_t)shown * sizeof(PlexItem));
            if (view) for (int r = 0; r < shown; r++) view[r] = it[map[r]];
            else view = it;
        }
        s_plex_items = view; s_plex_n = view == it ? n : shown; s_plex_cfg = c;
        s_pick_top = plex_draw_top;           /* poster + info for the highlighted row */
        gfxSet3D(false);                      /* the info view is 2D: the 3D logo must not stay in the right eye */
        int sel = catalog_pick(ttl[depth], sub[0] ? sub : NULL, names, shown, 0, NULL);
        s_plex_items = NULL; s_plex_n = 0;
        if (view != it) free(view);
        /* the top keeps the last info until the next list draws its own (no logo flash) */
        free(names);
        if (sel == -4) {                      /* X: search this list (B clears it) */
            free(map);
            char q[64]; snprintf(q, sizeof q, "%s", filt[depth]);
            if (kbd_text("Search", q, sizeof q)) snprintf(filt[depth], sizeof filt[depth], "%s", q);
            continue;
        }
        if (sel < 0 || sel >= shown) {
            free(map);
            if (filt[depth][0]) { filt[depth][0] = 0; continue; }   /* B: drop the search first */
            PLEX_UP(); if (depth == 0) lib3d = 0; continue;
        }
        sel = map[sel]; free(map);
        presel[depth] = sel;
        PlexItem pick = it[sel];
        if (plex_playable(&pick)) {
            /* the list may be a saved copy: take the resume point fresh from the server */
            {   char mp[64]; snprintf(mp, sizeof mp, "/library/metadata/%s", pick.rating);
                PlexItem *fr = NULL;
                if (plex_list(&c, mp, &fr) > 0) { pick.offset_ms = fr[0].offset_ms; pick.viewed = fr[0].viewed; }
                free(fr); }
            if (plex_play(&c, &pick, lib3d, -1) == MOFLEX_QUIT_EXIT) PLEX_BROWSE_DONE(1);
            /* small lists (a season's episodes) reload for the new watched marks; a whole library
             * just marks what was played */
            if (n < 200) { free(lst[depth]); lst[depth] = NULL; }
            else {
                PlexItem *fr = NULL; char mp[64]; snprintf(mp, sizeof mp, "/library/metadata/%s", pick.rating);
                if (plex_list(&c, mp, &fr) > 0) { it[sel].viewed = fr[0].viewed; it[sel].offset_ms = fr[0].offset_ms; }
                free(fr);
            }
        } else if (depth < 7 && pick.key[0]) {
            if (depth == 0) lib3d = ci_contains(pick.title, "3d");
            depth++; presel[depth] = 0; filt[depth][0] = 0;
            free(lst[depth]); lst[depth] = NULL;
            stamp[depth] = depth == 1 ? pick.stamp : 0;     /* a whole library: cache it */
            snprintf(path[depth], sizeof path[depth], "%s", pick.key);
            snprintf(ttl[depth], sizeof ttl[depth], "%s", pick.title);
        }
    }
    #undef PLEX_UP
    #undef PLEX_BROWSE_DONE
}

static void bt_setup(void);   /* the Big Top server screen (defined with BIG TOP below) */
/* X on home: everything that is a setting rather than a video */
/* ---- the SD card's space, and SYSTEM INFO ----
 * A full card stalls the 3DS's file system on every write (the poster cache, resume points, an
 * update's download), which looked like the player hanging: say so instead. */
static int sd_space_mb(u32 *free_mb, u32 *total_mb) {
    FS_ArchiveResource r;
    if (R_FAILED(FSUSER_GetSdmcArchiveResource(&r))) return 0;
    u64 cl = (u64)r.clusterSize;
    *free_mb = (u32)(((u64)r.freeClusters * cl) >> 20);
    *total_mb = (u32)(((u64)r.totalClusters * cl) >> 20);
    return 1;
}
#define SD_LOW_MB 300
/* once per run, from the home screen: a card this full makes everything that writes crawl */
static void sd_space_warn_once(void) {
    static int done = 0;
    if (done) return;
    done = 1;
    u32 fr, tot;
    if (!sd_space_mb(&fr, &tot) || fr >= SD_LOW_MB) return;
    char m[200];
    snprintf(m, sizeof m, "The SD card is almost full:\n%lu MB free of %lu MB.\n\nPosters, resume points and updates\nneed room -- with too little, the\nplayer slows to a crawl. Delete a\nvideo or two.",
             (unsigned long)fr, (unsigned long)tot);
    msg_screen("SD CARD ALMOST FULL", m);
}

static void bt_cfg_load_name(char *out, int cap) {   /* "NAME\n  http://addr:port" */
    BtCfg c;
    if (bt_cfg_load(&c)) snprintf(out, cap, "%.26s\n  %.34s", c.name[0] ? c.name : "?", c.url);
    else snprintf(out, cap, "none");
}

/* Settings > SYSTEM INFO */
static void system_info_screen(void) {
    char m[700], ip[32] = "not connected", sd[64] = "unknown", bt[96], bat[32] = "unknown";
    bool isnew = false; APT_CheckNew3DS(&isnew);
    u32 addr = (u32)gethostid();
    if (addr && osGetWifiStrength() > 0)
        snprintf(ip, sizeof ip, "%lu.%lu.%lu.%lu", (unsigned long)(addr & 255), (unsigned long)((addr >> 8) & 255),
                 (unsigned long)((addr >> 16) & 255), (unsigned long)(addr >> 24));
    u32 fr, tot;
    if (sd_space_mb(&fr, &tot))
        snprintf(sd, sizeof sd, "%lu of %lu MB free%s", (unsigned long)fr, (unsigned long)tot, fr < SD_LOW_MB ? " LOW" : "");
    {   u8 lvl = 0, chg = 0;
        if (R_SUCCEEDED(ptmuInit())) {
            PTMU_GetBatteryLevel(&lvl); PTMU_GetBatteryChargeState(&chg); ptmuExit();
            snprintf(bat, sizeof bat, "%d/5%s", lvl, chg ? ", charging" : "");
        } }
#ifdef SOLO_PLAYER
    (void)bt;
    snprintf(m, sizeof m, "Player: CLOWNSEC %s\n3DS: %s\nSD card: %s\nBattery: %s",
             BUILD_TAG, isnew ? "New 3DS" : "Old 3DS", sd, bat);
#else
    bt_cfg_load_name(bt, sizeof bt);
    snprintf(m, sizeof m, "Player: %s\n3DS: %s\nIP address: %s\nWi-Fi: %d/3 bars\nSD card: %s\nBattery: %s\nBig Top: %s",
             BUILD_TAG, isnew ? "New 3DS" : "Old 3DS", ip, osGetWifiStrength(), sd, bat, bt);
#endif
    msg_screen("SYSTEM INFO", m);
}

static void settings_menu(void) {
    for (;;) {
        char r1[40], r2[40]; const char *rows[8]; int act[8], n = 0;
        rows[n] = "PLAYBACK DEFAULTS"; act[n++] = 0;
        if (s_idle_sel < 0) idle_cfg_load();
        snprintf(r2, sizeof r2, "SCREENS OFF AFTER: %s", idle_name(s_idle_sel)); rows[n] = r2; act[n++] = 4;
#ifndef SOLO_PLAYER   /* a film's own app: only what playing needs */
        {   bool isnew = false; APT_CheckNew3DS(&isnew);   /* Plex needs a New 3DS (H.264) */
            if (isnew) { rows[n] = "PLEX SERVER"; act[n++] = 2; } }
        rows[n] = "BIG TOP SERVER"; act[n++] = 3;
        if (g_extplay_ok) { snprintf(r1, sizeof r1, "OLD 3DS: PLAY MOVIES WITH..."); rows[n] = r1; act[n++] = 1; }
#endif
        rows[n] = "SYSTEM INFO"; act[n++] = 5;
        rows[n] = "DONE"; act[n++] = -1;
        int c = ui_menu("SETTINGS", NULL, rows, n);   /* (no subtitle: the rows say what's here) */
        if (c < 0 || act[c] < 0) return;
        if (act[c] == 0) playback_defaults_screen();
        else if (act[c] == 2) plex_setup();
        else if (act[c] == 3) bt_setup();
        else if (act[c] == 4) { idle_cfg_set((s_idle_sel + 1) % IDLE_N); s_menu_start = c; }   /* each press: the next time */
        else if (act[c] == 5) system_info_screen();
        else extplay_choose();
    }
}

static void home_draw(int bsel, long long rpos) {
    ui_begin(GFX_BOTTOM);
    ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);   /* dark gradient backdrop */

    int loaded = g_now_playing[0] != 0;

    /* title + neon divider */
    ui_text_center(UI_W / 2, 12, 2, UI_NEON, "CLOWNSEC");
    /* the build stamp is the version (the "v1.0" above it never changed); a newer published build
     * (checked in the background at startup) shows UPDATE in that top line -- under the stamp it
     * ran into the "(X: SETTINGS)" line */
    if (s_upd[0]) ui_text(UI_W - 6 - ui_text_w(1, "UPDATE"), 3, 1, UI_RGB(255, 170, 60), "UPDATE");
    { const char *bt = BUILD_TAG;
      ui_text(UI_W - 6 - ui_text_w(1, bt), 14, 1, UI_DIM, bt); }

    /* theme swatch button (tap or press Y) */
    {
        u16 a, a2, a3, bg; theme_preview(theme_current(), &a, &a2, &a3, &bg);
        ui_fill_round(THSW_X, THSW_Y, THSW_W, THSW_H, 4, UI_BG2);
        ui_frame_round(THSW_X, THSW_Y, THSW_W, THSW_H, 4, TH_LINE, 1);
        ui_fill_round(THSW_X + 6,  THSW_Y + 5, 6, 6, 2, a);
        ui_fill_round(THSW_X + 15, THSW_Y + 5, 6, 6, 2, a2);
        ui_fill_round(THSW_X + 24, THSW_Y + 5, 6, 6, 2, a3);
        ui_text(THSW_X + 36, THSW_Y + 4, 1, UI_DIM, "Y");
    }
    ui_text_center(UI_W / 2, 32, 1, UI_NEONP, "3DS VIDEO PLAYER  (X: SETTINGS)");
    ui_glow_round(28, 46, UI_W - 56, 2, 1, UI_NEON, 3, 34);
    ui_fill_round(28, 46, UI_W - 56, 2, 1, UI_NEON);

    /* now-playing card */
    int cx = 16, cy = 58, cw = UI_W - 32, ch = 128;
    ui_fill_round(cx, cy, cw, ch, 12, UI_BG2);
    ui_frame_round(cx, cy, cw, ch, 12, TH_LINE, 1);

    if (loaded) {
        int tw = ui_text_w(1, g_now_playing), avail = cw - 16, nr = 0;
        if (tw <= avail) { ui_text_center(UI_W / 2, cy + 12, 1, UI_NEONC, g_now_playing); marquee_off(-7, 0, 0, &nr); }
        else {   /* long titles auto-scroll, like the library rows */
            int mq = marquee_off(4200000, tw, avail, &nr);
            int x0 = (UI_W - avail) / 2;
            ui_text_clipped(x0 - mq, cy + 12, 1, UI_NEONC, g_now_playing, x0, x0 + avail);
        }
        if (nr) g_home_marq_dirty = 1;
    } else {
        ui_text_center(UI_W / 2, cy + 12, 1, UI_DIM, "No video loaded");
    }

    /* big glowing PLAY circle */
    int pcx = HOME_PCX, pcy = HOME_PCY, R = HOME_PR;
    u16 pcol = loaded ? UI_NEON : UI_INK;
    ui_glow_round(pcx - R, pcy - R, 2 * R, 2 * R, R, pcol, 6, 22);
    ui_vgrad_round(pcx - R, pcy - R, 2 * R, 2 * R, R, UI_BG2, TH_BG1);
    ui_frame_round(pcx - R, pcy - R, 2 * R, 2 * R, R, pcol, 2);
    ui_play(pcx + 3, pcy, 22, pcol);

    ui_text_center(pcx, cy + ch - 30, 1, UI_INK, loaded ? "PLAY / RESUME" : "PLAY - choose a video");
    if (loaded && rpos > 0) {
        long t = (long)(rpos / 1000000);
        char rt[40]; snprintf(rt, sizeof(rt), "resume at %ld:%02ld", t / 60, t % 60);
        ui_text_center(pcx, cy + ch - 16, 1, UI_DIM, rt);
    }

    /* three neon buttons */
    for (int i = 0; i < 3; i++) {
        HomeBtn *b = &g_btns[i];
        ui_button(b->x, b->y, b->w, b->h, b->label, i == bsel, UI_NEON);
    }
}

/* ---- WHAT'S NEW: shown once per release note (not per build). Bump WHATSNEW_ID with new notes. ---- */
#define WHATSNEW_ID   "61119-2"
#define WHATSNEW_SEEN "sdmc:/moflex_player/whatsnew_seen.txt"
static const char *const k_whatsnew[] = {
    "A new playback engine on every 3DS: smoother video, steady frame pacing, and seeking with a picture preview while you drag.",
    "Old 3DS: 2D and 3D moflex now play smoothly, from the SD card and streamed from Big Top.",
    "CLOWNSEC Big Top: stream the movies on your computer to the 3DS. MP4 and MKV work too (an Old 3DS gets them as live moflex).",
    "Plex: browse and play your Plex server's movies and shows (New 3DS).",
    "SUPER MOFLEX: up to 8 audio tracks, and other versions of a film (VIDEO > Version), each with its own default audio.",
    "Faster file browser, quicker menus and volume while playing. Tap the version on the home screen to check for an update.",
    "Found a bug? Report it to bugs@clownsec.com",
};
#define WN_CW    37          /* characters per line (8 px font, 12 px margins) */
#define WN_LINES 13          /* visible body lines between the rule and the button */
static void whatsnew_maybe_show(void) {
    char seen[40] = "";
    FILE *f = fopen(WHATSNEW_SEEN, "r");
    if (f) { if (!fgets(seen, sizeof seen, f)) seen[0] = 0; fclose(f); }
    seen[strcspn(seen, "\r\n")] = 0;
    if (!strcmp(seen, WHATSNEW_ID)) return;
    const int np = (int)(sizeof k_whatsnew / sizeof k_whatsnew[0]);
    int plines[8], total = 0;
    for (int i = 0; i < np; i++) {
        int y = 0; plines[i] = ui_text_wrap_from(0, &y, 1, UI_INK, k_whatsnew[i], WN_CW, 0, 0);
        total += plines[i] + (i + 1 < np ? 1 : 0);   /* a blank line between paragraphs */
    }
    int scroll = 0, maxscroll = total > WN_LINES ? total - WN_LINES : 0;
    int redraw = 1, tdown = 0, tx0 = 0, ty0 = 0, hd = 0, hu = 0;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), ku = hidKeysUp();
        if (k & (KEY_A | KEY_B)) break;
        u32 kh = hidKeysHeld();   /* hold to scroll, as the file lists */
        if (nav_repeat(k, kh, NAV_DOWN, &hd) && scroll < maxscroll) { scroll++; redraw = 1; }
        if (nav_repeat(k, kh, NAV_UP, &hu) && scroll > 0) { scroll--; redraw = 1; }
        touchPosition tp; hidTouchRead(&tp);
        if (k & KEY_TOUCH) { tdown = 1; tx0 = tp.px; ty0 = tp.py; }
        else if ((ku & KEY_TOUCH) && tdown) { tdown = 0; if (ty0 >= 206 && ty0 < 234 && tx0 >= 110 && tx0 < 210) break; }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_center_fit(UI_W / 2, 14, 2, UI_NEON, "WHAT'S NEW", UI_W - 16);
            ui_glow_round(28, 42, UI_W - 56, 2, 1, UI_NEON, 3, 30);
            ui_fill_round(28, 42, UI_W - 56, 2, 1, UI_NEON);
            int y = 56, line = 0, room = WN_LINES;            /* line = index into the whole text */
            for (int i = 0; i < np && room > 0; i++) {
                int skip = scroll > line ? scroll - line : 0;  /* lines of this paragraph above the window */
                if (skip < plines[i]) {
                    int y0 = y;
                    ui_text_wrap_from(12, &y, 1, UI_INK, k_whatsnew[i], WN_CW, room, skip);
                    room -= (y - y0) / 10;
                }
                line += plines[i];
                if (i + 1 < np) { if (line >= scroll && room > 0) { y += 10; room--; } line++; }   /* paragraph gap */
            }
            if (scroll < maxscroll) ui_text(12, 194, 1, UI_NEON, "v more");
            if (scroll > 0) ui_text(UI_W - 12 - 8 * 6, 194, 1, UI_NEON, "^ back");
            ui_button(110, 206, 100, 28, "OKAY", 0, UI_NEONP);
            ui_present(); redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    mkdir("sdmc:/moflex_player", 0777);
    f = fopen(WHATSNEW_SEEN, "w");
    if (f) { fputs(WHATSNEW_ID "\n", f); fclose(f); }
}

static int home_gui(void) {
    static int bsel = 0;   /* remember the highlighted button across screens (B back keeps it) */
    static int s_whatsnew_done = 0;
    g_go_home = 0;          /* START from a list: arrived */
    if (!s_whatsnew_done) { s_whatsnew_done = 1; whatsnew_maybe_show(); }
    sd_space_warn_once();   /* a nearly full card makes every write crawl: say so once */
    int redraw = 1;
    if (startup_detect_poll()) redraw = 1;   /* background new-video check landed while we were away */
    /* read the resume position ONCE (not every frame -- that hammered the SD card) */
    long long rpos = g_now_playing_path[0] ? moflex_resume_get(g_now_playing_path) : 0;
    while (aptMainLoop()) {
        if (startup_detect_poll()) redraw = 1;
        if (s_upd_quit) return -1;   /* new build installed: exit so it can relaunch */
        if (dlw_poll()) redraw = 1;   /* finalize background downloads while on home */
        if (s_dlw_resume_ask) {
            s_dlw_resume_ask = 0;
            if (queue_count() > 0 && prompt2("DOWNLOAD QUEUE", "Resume the paused downloads?", "RESUME", "LATER") == 0) dlw_start();
            redraw = 1;
        }
        hidScanInput();
        u32 k = hidKeysDown();
        if (k & KEY_START) return -1;
        if (k & KEY_Y) { themes_screen(); redraw = 1; }
        if (k & KEY_X) { settings_menu(); redraw = 1; }
        if (k & KEY_RIGHT) { bsel = (bsel + 1) % 3; redraw = 1; }
        if (k & KEY_LEFT)  { bsel = (bsel + 2) % 3; redraw = 1; }
        if (k & KEY_A) return g_btns[bsel].choice;

        if (k & KEY_TOUCH) {
            touchPosition t; hidTouchRead(&t);
            if (t.px >= THSW_X && t.px < THSW_X + THSW_W &&
                t.py >= THSW_Y && t.py < THSW_Y + THSW_H) { themes_screen(); redraw = 1; continue; }
            if (t.px >= UI_W - 90 && t.py < 36) {   /* the version (top right): check for an update now */
                if (update_check_now()) return -1;
                redraw = 1; continue;
            }
            for (int i = 0; i < 3; i++) {
                HomeBtn *b = &g_btns[i];
                if (t.px >= b->x && t.px < b->x + b->w && t.py >= b->y && t.py < b->y + b->h)
                    return b->choice;
            }
            /* PLAY button: resume the loaded movie, or open the browser if none */
            if (t.px > HOME_PCX - HOME_PR - 6 && t.px < HOME_PCX + HOME_PR + 6 &&
                t.py > HOME_PCY - HOME_PR - 6 && t.py < HOME_PCY + HOME_PR + 6)
                return g_now_playing_path[0] ? 3 : 0;
        }

        if (redraw) {               /* only redraw on change, not every frame */
            home_draw(bsel, rpos);
            if (g_home_marq_dirty) { g_home_marq_dirty = 0; redraw = 1; }
            ui_present();           /* offscreen -> fb in one shot (no flicker) */
            redraw = 0;
        }
        gspWaitForVBlank();
    }
    return -1;
}

/* OPEN VIDEO chooser: Library (categorized) or Filesystem (folders). Returns 0 = back, 1 = Library, -1 = cancel. */
/* pick from the recently-played list (most recent first; missing files pruned). 1 = picked. */
static int recent_pick(char *out, size_t cap) {
    static char paths[RECENT_MAX][PATHLEN + NAMELEN];
    static char names[RECENT_MAX][64]; int n = 0;
    FILE *f = fopen(RECENT_FILE, "rb");
    if (f) {
        char ln[PATHLEN + NAMELEN];
        while (n < RECENT_MAX && fgets(ln, sizeof ln, f)) {
            char *nl = strchr(ln, '\n'); if (nl) *nl = 0;
            struct stat st;
            if (!ln[0] || stat(ln, &st)) continue;   /* deleted since -> drop from the list */
            snprintf(paths[n], sizeof paths[0], "%s", ln);
            const char *b = strrchr(ln, '/'); b = b ? b + 1 : ln;
            char nm[64]; snprintf(nm, sizeof nm, "%s", b); strip_ext(nm);
            snprintf(names[n], 64, "%.62s", nm); n++;
        }
        fclose(f);
    }
    if (n == 0) { msg_screen("RECENTLY PLAYED", "Nothing played yet."); return 0; }
    int c = catalog_pick("RECENTLY PLAYED", NULL, names, n, 0, NULL);
    if (c < 0) return 0;
    snprintf(out, cap, "%s", paths[c]);
    return 1;
}


/* ---------- CLOWNSEC BIG TOP (moflex from a computer on the network) ----------
 * The server is the Big Top app (Windows / macOS / Linux). Moflex files stream as they are --
 * the server converts nothing -- through a "bigtop:" path that the playback engine opens over
 * HTTP (moflex_set_open_hook -> bt_open_media). */
static void bt_draw_top(int i);
static const BtItem *s_bt_items = NULL; static int s_bt_n = 0;
/* B during a Big Top wait (HOME keeps working too) */
static int bt_b_pressed(void) {
    if (!aptMainLoop()) return 1;
    hidScanInput();
    return (hidKeysDown() & KEY_B) != 0;
}
static BtCfg s_bt_cfg;

/* "192.168.1.20" / "192.168.1.20:32500" / "http://..." -> a full base URL */
static void bt_norm_url(const char *in, char *out, int cap) {
    while (*in == ' ') in++;
    char host[120]; snprintf(host, sizeof host, "%s", strncmp(in, "http://", 7) ? in : in + 7);
    size_t L = strlen(host); while (L && (host[L - 1] == '/' || host[L - 1] == ' ')) host[--L] = 0;
    snprintf(out, (size_t)cap, strchr(host, ':') ? "http://%s" : "http://%s:32500", host);
}

/* TEST CONNECTION: 8 MB from Big Top through the same reader a live video uses -- how fast and
 * how steadily the computer's data reaches this console. A live video keeps about a second of
 * pictures in hand, so a pause longer than that shows as a stutter however fast the rest is. */
typedef struct { int ok, cancelled; long http; unsigned long long bytes; u64 connect_ms, ms, maxgap_ms; int gaps500; } BtNet;
static void bt_nettest_run(const char *base, BtNet *r, int show) {
    memset(r, 0, sizeof *r);
    char url[200]; snprintf(url, sizeof url, "%s/api/nettest?kb=8192", base);
    bt_add_key(url, sizeof url);
    HttpStream *hs = hs_open_core(url, NULL, 1024 * 1024, 1);
    if (!hs) return;
    static uint8_t buf[64 * 1024];
    u64 t0 = osGetTime(), first = 0, last = 0, shown = 0;
    while (aptMainLoop()) {
        size_t n = hs_read(hs, buf, sizeof buf);
        u64 now = osGetTime();
        if (n) {
            if (!first) first = now;
            else {
                u64 gap = now - last;
                if (gap > r->maxgap_ms) r->maxgap_ms = gap;
                if (gap > 500) r->gaps500++;
            }
            last = now; r->bytes += n;
        }
        if (hs_done(hs) && !hs_buffered(hs)) break;
        if (now - t0 > 30000) break;
        if (show && now - shown > 300) {
            shown = now;
            char m[160]; snprintf(m, sizeof m, "Testing the connection to Big Top...\n\n%llu of 8192 KB\n\nB: cancel", r->bytes / 1024);
            msg_screen_nowait("TEST CONNECTION", m);
        }
        hidScanInput();
        if (show && (hidKeysDown() & KEY_B)) { r->cancelled = 1; break; }
        if (!n) svcSleepThread(2 * 1000 * 1000);
    }
    r->http = hs_http(hs);
    hs_close(hs);
    r->connect_ms = first ? first - t0 : 0;
    r->ms = (first && last > first) ? last - first : 0;
    r->ok = r->bytes > 256 * 1024 && r->ms > 0;
}
static void bt_nettest(const BtCfg *c) {
    BtNet r; bt_nettest_run(c->url, &r, 1);
    if (r.cancelled) return;
    if (!r.ok) {
        char m[300];
        snprintf(m, sizeof m, "The test didn't get through.\n\n%s\n\nIs Big Top running, and is it version\n261121 or newer (Settings > Update)?",
                 r.http >= 400 ? "Big Top answered with an error." : "Big Top sent nothing.");
        msg_screen("TEST CONNECTION", m);
        return;
    }
    unsigned kbs = (unsigned)(r.bytes / 1024 * 1000 / r.ms);
    /* what a live Old 3DS stream averages (busy scenes more): 3D ~150-250 KB/s, 2D ~half */
    const char *v3 = kbs >= 400 ? "plenty of room" : kbs >= 250 ? "enough; very busy scenes may be tight" : "too slow: it will stutter";
    const char *v2 = kbs >= 200 ? "plenty of room" : kbs >= 125 ? "enough" : "too slow: it will stutter";
    char steady[160];
    if (r.maxgap_ms >= 1000)
        snprintf(steady, sizeof steady, "Pauses: up to %.1f s (%d over half a second).\nPauses over a second stutter, whatever\nthe speed: move closer to the router.",
                 r.maxgap_ms / 1000.0, r.gaps500);
    else if (r.maxgap_ms >= 500)
        snprintf(steady, sizeof steady, "Pauses: up to %.1f s -- close to the limit.", r.maxgap_ms / 1000.0);
    else
        snprintf(steady, sizeof steady, "Steady: no pause over half a second.");
    char m[600];
    snprintf(m, sizeof m, "%s\n\nSpeed: %u KB/s\n%s\n\n3D video: %s\n2D video: %s", c->name[0] ? c->name : c->url, kbs, steady, v3, v2);
    msg_screen("TEST CONNECTION", m);
}

static void bt_setup(void) {
    for (;;) {
        BtCfg c; int have = bt_cfg_load(&c);
        char sub[120];
        snprintf(sub, sizeof sub, "%s", have ? (c.name[0] ? c.name : c.url) : "No server chosen yet");
        const char *rows[5] = { "FIND SERVERS ON THIS WI-FI", "ENTER ADDRESS", "TEST CONNECTION", "FORGET THIS SERVER", "DONE" };
        const char *rows0[3] = { "FIND SERVERS ON THIS WI-FI", "ENTER ADDRESS", "DONE" };
        int k = have ? ui_menu("BIG TOP SERVER", sub, rows, 5) : ui_menu("BIG TOP SERVER", sub, rows0, 3);
        if (k < 0 || (!have && k == 2) || (have && k == 4)) return;
        if (have && k == 2) { bt_nettest(&c); continue; }
        if (have && k == 3) k = 2;                 /* FORGET, below */
        if (k == 0) {
            msg_screen_nowait("BIG TOP SERVER", "Looking for Big Top on this Wi-Fi...");
            BtServer sv[8]; int n = bt_discover(sv, 8, 2500);
            if (n <= 0) {
                msg_screen("BIG TOP SERVER", "No Big Top server answered.\n\nIs Big Top running on the computer,\nand allowed through its firewall?\n\n"
                                             "Or choose ENTER ADDRESS and type\nthe address its setup page shows.");
                continue;
            }
            int pick = 0;
            if (n > 1) {
                char names[8][64];
                for (int i = 0; i < n; i++) snprintf(names[i], 64, "%s", sv[i].name[0] ? sv[i].name : sv[i].url);
                pick = catalog_pick("CHOOSE A SERVER", NULL, names, n, 0, NULL);
                if (pick < 0) continue;
            }
            snprintf(c.url, sizeof c.url, "%s", sv[pick].url); snprintf(c.name, sizeof c.name, "%s", sv[pick].name);
            snprintf(c.id, sizeof c.id, "%s", sv[pick].id);
            c.key[0] = 0; bt_set_key("");              /* on this Wi-Fi: no key needed */
            bt_cfg_save(&c);
            char m[200]; snprintf(m, sizeof m, "Using %s\n%s", c.name, c.url);
            msg_screen("BIG TOP SERVER", m);
            return;
        }
        if (k == 1) {
            char in[96] = "";
            if (!kbd_text("Big Top address, e.g. 192.168.1.20", in, sizeof in)) continue;
            char url[128]; bt_norm_url(in, url, sizeof url);
            msg_screen_nowait("BIG TOP SERVER", "Connecting...\n\nB: cancel");
            BtServer info;
            char key[40] = "";
            bt_set_key(!strcmp(url, c.url) ? c.key : "");   /* the same server again: its key */
            if (!strcmp(url, c.url)) snprintf(key, sizeof key, "%s", c.key);
            int ok = bt_ping(url, &info);
            /* from outside the home Big Top asks for its access key (Settings shows it) */
            for (int tries = 0; !ok && (bt_last_code() == 401) && tries < 3; tries++) {
                char in2[40] = "";
                if (!kbd_text("Access key (Big Top's Settings)", in2, sizeof in2)) break;
                bt_set_key(in2); snprintf(key, sizeof key, "%s", in2);
                msg_screen_nowait("BIG TOP SERVER", "Connecting...\n\nB: cancel");
                ok = bt_ping(url, &info);
            }
            if (!ok) { char m[300]; snprintf(m, sizeof m, "No Big Top at %s\n\n%s", url, bt_error()); msg_screen("BIG TOP SERVER", m);
                       bt_set_key(c.key); continue; }
            snprintf(c.url, sizeof c.url, "%s", url); snprintf(c.name, sizeof c.name, "%s", info.name);
            snprintf(c.id, sizeof c.id, "%s", info.id);
            snprintf(c.key, sizeof c.key, "%s", key);
            bt_cfg_save(&c);
            char m[200]; snprintf(m, sizeof m, "Using %s\n%s", c.name, c.url);
            msg_screen("BIG TOP SERVER", m);
            return;
        }
        if (k == 2 && have) { c.url[0] = c.name[0] = c.id[0] = c.key[0] = 0; bt_set_key(""); bt_cfg_save(&c); }
    }
}

/* Play one video: the server's resume point is offered (it knows where this console -- or this
 * console before a reinstall -- stopped), then progress goes back to it. 1 = the app is closing. */
/* ---- Big Top: MP4/MKV/AVI, transcoded by the server to the stream the Plex path plays ---- */
typedef struct {
    BtCfg c; char id[40];
    int audio;                      /* index into t.aname (-1: the file's default) */
    int burn, burn_sel, is3d;       /* burn: a picture track is burned in (2D); burn_sel: which */
    BtTracks t;
    BtSub subs[16]; int ntext;      /* text tracks (sidecar files + the file's own): files we draw */
    int nsub, cur; char sname[24][48];
    char err[200];
} BtPlay;
static void bts_set_burn(void *ctx, int on) { ((BtPlay *)ctx)->burn = on; }
static void bts_set_audio(void *ctx, int idx) {
    BtPlay *p = (BtPlay *)ctx;
    if (idx >= 0 && idx < p->t.n_audio) p->audio = idx;   /* the player restarts the stream */
}
/* track idx of the CC list: text tracks first (downloaded, drawn by the player -- both eyes in
 * 3D), then picture tracks (burned in by the server, 2D only) */
static int bts_apply(BtPlay *p, int idx, char *path, int cap) {
    path[0] = 0;
    if (idx < 0 || idx >= p->nsub) return 0;
    int was_burn = p->burn, was_sel = p->burn_sel, fl = 0;
    p->burn = 0; p->cur = idx;
    if (idx < p->ntext) {
        snprintf(path, (size_t)cap, "sdmc:/moflex_player/.btsub.%s", p->subs[idx].ext[0] ? p->subs[idx].ext : "srt");
        if (bt_sub_download(&p->c, p->id, p->subs[idx].n, path)) fl = STREAM_SUB_FILE; else path[0] = 0;
    } else if (!p->is3d) {
        p->burn = 1; p->burn_sel = idx - p->ntext; fl = STREAM_SUB_BURN;
    }
    if (was_burn != p->burn || (p->burn && was_sel != p->burn_sel)) fl |= STREAM_SUB_RESTART;
    return fl;
}
static int bts_set_sub(void *ctx, int idx, long long now_us, char *path, int cap) {
    (void)now_us; return bts_apply((BtPlay *)ctx, idx, path, cap);
}
static HttpStream *bts_open(void *ctx, long long at_us, int fmt) {
    BtPlay *p = (BtPlay *)ctx;
    p->is3d = fmt != 0;
    HttpStream *s = bt_stream_open(&p->c, p->id, at_us / 1000, fmt,
                                   p->audio, (p->burn && fmt == 0) ? p->burn_sel : -1);
    if (!s) snprintf(p->err, sizeof p->err, "%s", bt_error());
    return s;
}
static void bts_close(void *ctx, HttpStream *s) { (void)ctx; hs_close(s); }
typedef struct { BtCfg c; char id[40]; char state[12]; long long pos, dur; } BtRep;
static void bt_rep_thread(void *a) {
    BtRep *r = (BtRep *)a;
    bt_progress(&r->c, r->id, r->pos, r->dur, r->state);
    free(r);
}
static long long s_bts_dur;
static void bts_report(void *ctx, const char *state, long long pos_us) {
    BtPlay *p = (BtPlay *)ctx;
    BtRep *r = (BtRep *)malloc(sizeof *r); if (!r) return;
    r->c = p->c; snprintf(r->id, sizeof r->id, "%s", p->id); snprintf(r->state, sizeof r->state, "%s", state);
    r->pos = pos_us / 1000; r->dur = s_bts_dur;
    if (!strcmp(state, "stopped")) { bt_rep_thread(r); return; }   /* the last word: wait for it */
    if (!threadCreate(bt_rep_thread, r, 16 * 1024, 0x3F, -2, true)) free(r);
}
/* watching together: the party this playback follows ("" = none) */
static char s_party[8];
static int bts_party_tick(void *ctx, long long cur_us, int playing, int loading, long long *seek_us, int *play) {
    (void)ctx;
    int f = btp_tick(cur_us, playing, loading, seek_us, play), out = 0;
    if (f & BTP_PLAY) out |= STREAM_PARTY_PLAY;
    if (f & BTP_SEEK) out |= STREAM_PARTY_SEEK;
    return out;
}
static void bts_party_local(void *ctx, int playing, long long pos_us) { (void)ctx; btp_local(playing, pos_us); }
static const char *bts_error(void *ctx) {
    BtPlay *p = (BtPlay *)ctx;
    return p->err[0] ? p->err : "Big Top didn't send the video. Is FFmpeg working on the Big Top computer?";
}
static MoflexResult bt_stream_play_(const BtCfg *c, const BtItem *it, const char *title);
static MoflexResult bt_stream_play(const BtCfg *c, const BtItem *it, const char *title) {
    char lw[200]; snprintf(lw, sizeof lw, "Big Top: \"%.60s\" (item %s)%s", title, it->id, it->live ? ", mirroring" : "");
    stream_log_begin(lw);
    MoflexResult r = bt_stream_play_(c, it, title);
    plex_log_end();
    return r;
}
static MoflexResult bt_stream_play_(const BtCfg *c, const BtItem *it, const char *title) {
    static BtPlay p;
    memset(&p, 0, sizeof p);
    p.c = *c; snprintf(p.id, sizeof p.id, "%s", it->id); p.audio = -1; p.burn_sel = -1;
    msg_screen_nowait(title, "Getting the video's details...\n\nB: cancel");
    BtItem fresh;
    long long pos_ms = bt_item(c, it->id, &fresh) ? fresh.pos : it->pos;
    if (bt_cancelled()) return MOFLEX_QUIT_BACK;
    long long dur_ms = it->dur > 0 ? it->dur : (long long)it->runtime * 60000;
    s_bts_dur = dur_ms;
    if (!bt_tracks(c, it->id, &p.t)) { if (!bt_cancelled()) msg_screen("BIG TOP", bt_error()); return MOFLEX_QUIT_BACK; }
    if (p.t.err[0]) { msg_screen("BIG TOP", p.t.err); return MOFLEX_QUIT_BACK; }
    long long start = 0;
    if (s_party[0]) {                                     /* watching together: where the others are */
        msg_screen_nowait(title, "Joining the others...\n\nB: cancel");
        btp_lead_hint(6000);                              /* a first guess: a New 3DS's H.264 stream starts in seconds */
        if (!btp_join(c, s_party)) { if (!bt_cancelled()) msg_screen("WATCHING TOGETHER", "That party has ended, or Big Top\ncouldn't be reached."); return MOFLEX_QUIT_BACK; }
    } else if (!it->live && pos_ms > 10000 && (dur_ms <= 0 || pos_ms < dur_ms - 30000)) {
        long t = (long)(pos_ms / 1000);
        char m[80]; snprintf(m, sizeof m, "Resume from %ld:%02ld:%02ld?", t / 3600, (t / 60) % 60, t % 60);
        int a = prompt2(title, m, "RESUME", "START OVER");
        if (a < 0) return MOFLEX_QUIT_BACK;
        if (a == 0) start = pos_ms * 1000;
    }
    char key[48]; snprintf(key, sizeof key, "bigtop:%s", it->id);
    /* the frame's layout: what the server says, the Format row's choice over it */
    int fmt = 0;
    if (it->is3d) fmt = !strcmp(it->layout, "fsbs") ? 1 : 2;
    /* audio: the file's default, unless Playback Defaults names a language another track is */
    int asel = p.t.audio_def >= 0 ? p.t.audio_def : 0;
    {   MoflexDefaults d; moflex_defaults_get(&d);
        if (p.t.n_audio > 1 && d.alang > 0 && !moflex_lang_match(p.t.alang[asel], d.alang))
            for (int i = 0; i < p.t.n_audio; i++)
                if (moflex_lang_match(p.t.alang[i], d.alang)) { asel = i; p.audio = i; break; }
    }
    const char *alang = p.t.n_audio > 0 ? p.t.alang[asel] : "";
    {   int saved = moflex_fmt_load_key(key); if (saved >= 0 && (saved != 3 || moflex_conv3d_get())) fmt = saved; }
    p.is3d = fmt != 0;
    /* subtitles: the text tracks (sidecar files + the file's own), then the picture ones */
    int ns = 0;
    if (!it->live) {                                      /* mirroring has none */
        msg_screen_nowait(title, "Getting subtitles...\n(B: start without them)");
        ns = bt_subs(c, it->id, p.subs, 16);
    }
    p.ntext = ns > 0 ? ns : 0;
    for (int i = 0; i < p.ntext; i++)
        snprintf(p.sname[i], sizeof p.sname[i], "%.36s%s [%s]", p.subs[i].label[0] ? p.subs[i].label : "Default",
                 p.subs[i].forced && !ci_contains(p.subs[i].label, "forced") ? " Forced" : "", p.subs[i].ext);
    p.nsub = p.ntext;
    for (int i = 0; i < p.t.n_burn && p.nsub < 24; i++, p.nsub++)
        snprintf(p.sname[p.nsub], sizeof p.sname[0], "%.38s [burn]", p.t.bname[i]);
    static char subfile[64]; subfile[0] = 0;
    int burnable = 0, subs_on = moflex_subs_wanted(key, alang), pick = -1;
    if (p.nsub > 0) {
        MoflexDefaults d; moflex_defaults_get(&d);
        int want = d.slang > 0 ? d.slang : 1;
        for (int i = 0; i < p.ntext && pick < 0; i++) {   /* the preferred language, not forced-only */
            char tok[16]; snprintf(tok, sizeof tok, "%s", p.subs[i].label);
            char *q = strpbrk(tok, ". -"); if (q) *q = 0;
            if (!p.subs[i].forced && moflex_lang_match(tok, want)) pick = i;
        }
        if (pick < 0) pick = 0;
        int fl = bts_apply(&p, pick, subfile, sizeof subfile);
        if (fl & STREAM_SUB_BURN) { burnable = 1; p.burn = subs_on; }
    }
    msg_screen_nowait(title, it->live ? "Starting the screen..." : "Starting the video...\n(the screen stays dark until it\narrives)");
    StreamSrc s = { &p, title, key, dur_ms * 1000, start, fmt,
                    bts_open, bts_close, bts_report, bts_error, subfile,
                    burnable, subs_on, bts_set_burn,
                    p.t.n_audio, asel, (const char (*)[8])p.t.alang, (const char (*)[48])p.t.aname, bts_set_audio,
                    NULL,
                    p.nsub, pick, (const char (*)[48])p.sname, bts_set_sub };
    s.live = it->live;
    if (btp_active()) {                                   /* in step: from where the party is right now */
        s.start_us = btp_target_ms() * 1000;              /* ahead of the party: it waits there for them */
        s.party_tick = bts_party_tick; s.party_local = bts_party_local;
    }
    MoflexResult r = stream_play(&s);
    btp_leave();
    consoleInit(GFX_BOTTOM, NULL);
    gfxSetDoubleBuffering(GFX_BOTTOM, false);
    branding_show();
    if (r != MOFLEX_QUIT_EXIT && stream_last_error()[0]) msg_screen("BIG TOP", stream_last_error());
    return r;
}

/* 2D to 3D: what the Big Top being browsed says it can do (/api/server), read when BIG TOP opens */
static BtServer s_bt_srv; static int s_bt_srv_ok;
/* for this video on this 3DS: 0 = not offered, 1 = offered (the server's test showed it keeps up),
 * 2 = it can be turned on in VIDEO > Format, with a warning (the test said too slow) */
static int bt_conv_level(const BtItem *it) {
    if (!s_bt_srv_ok || !s_bt_srv.conv3d || !it->conv3d || it->is3d) return 0;
    bool isn = false; APT_CheckNew3DS(&isn);
    return (isn ? s_bt_srv.conv3d_new : s_bt_srv.conv3d_old) ? 1 : 2;
}
static int bt_play_(const BtCfg *c, const BtItem *it, const char *title);
static int bt_play(const BtCfg *c, const BtItem *it, const char *title) {
    /* the server's abilities are read when BIG TOP opens; if that check didn't get through (busy
     * server, a network hiccup), 2D -> 3D was hidden for the whole visit: ask again before playing */
    if (!s_bt_srv_ok && it->conv3d && !it->is3d) s_bt_srv_ok = bt_ping(c->url, &s_bt_srv);
    int cl = bt_conv_level(it);
    if (it->live) {  /* mirroring: its own screen switches 2D / 2D->3D / side by side -- no question */
        BtItem fresh;
        if (!bt_item(c, it->id, &fresh)) fresh = *it;
        char host[128] = "";
        const char *h = strstr(c->url, "://"); h = h ? h + 3 : c->url;
        snprintf(host, sizeof host, "%s", h);
        char *colon = strchr(host, ':'); if (colon) *colon = 0;
        char *slash = strchr(host, '/'); if (slash) *slash = 0;
        mirror_setup(host, fresh.token, fresh.mouse, cl == 1, title);
        moflex_conv3d_set(cl);
        int r = bt_play_(c, it, title);
        moflex_conv3d_set(0);
        mirror_off();
        return r;
    }
    if (cl == 1) {   /* offered: ask every time, last time's answer highlighted (asking only once
                      * locked the video to its first answer -- VIDEO > Format was the only way out) */
        char key[48]; snprintf(key, sizeof key, "bigtop:%s", it->id);
        int was = moflex_fmt_load_key(key);
        int a = prompt2d(title, "Big Top can turn this 2D video\ninto 3D while it plays.", "PLAY IN 3D", "PLAY IN 2D",
                         was == 0 ? 1 : 0);
        if (a < 0) return 0;
        moflex_fmt_save_key(key, a == 0 ? 3 : 0);
    }
    moflex_conv3d_set(cl);
    int r = bt_play_(c, it, title);
    moflex_conv3d_set(0);
    return r;
}
static int bt_play_(const BtCfg *c, const BtItem *it, const char *title) {
    int live = 0;
    if (it->stream) {
        bool isn = false; APT_CheckNew3DS(&isn);
        if (isn) return bt_stream_play(c, it, title) == MOFLEX_QUIT_EXIT;   /* H.264 in hardware */
        live = 1;   /* Old 3DS: no H.264 decoder -- Big Top encodes moflex as it plays */
    }
    static char path[300];
    bt_media_path(c, it, title, path, sizeof path);
    BtItem fresh;                                         /* the list may be minutes old */
    msg_screen_nowait(title, "Getting the video's details...\n\nB: cancel");
    long long pos_ms = bt_item(c, it->id, &fresh) ? fresh.pos : it->pos;
    if (bt_cancelled()) return 0;
    int party = 0;
    if (s_party[0]) {                                     /* watching together: where the others are */
        msg_screen_nowait(title, "Joining the others...\n\nB: cancel");
        /* a first guess at how long this 3DS takes to start: an Old 3DS's live encode takes a while */
        btp_lead_hint(live ? 25000 : 4000);
        if (!btp_join(c, s_party)) { if (!bt_cancelled()) msg_screen("WATCHING TOGETHER", "That party has ended, or Big Top\ncouldn't be reached."); return 0; }
        party = 1; pos_ms = btp_target_ms();             /* ahead of the party: it waits there for them */
    }
    if (live) {
        int fmt = 0;                                      /* the frame's shape, the Format row's choice over it */
        if (it->is3d) fmt = !strcmp(it->layout, "fsbs") ? 1 : 2;
        char key[48]; snprintf(key, sizeof key, "bigtop:%s", it->id);
        { int saved = moflex_fmt_load_key(key); if (saved >= 0 && (saved != 3 || moflex_conv3d_get())) fmt = saved; }
        long long dur_ms = it->dur > 0 ? it->dur : (long long)it->runtime * 60000;
        /* the stream starts where playback will: the resume point, so the engine's resume seek
         * lands on the stream's own start instead of restarting the encoder */
        bt_live_arm(it->id, fmt, dur_ms, pos_ms > (party ? 0 : 10000) ? pos_ms : 0);
        moflex_live_fmt_set(fmt);                         /* VIDEO > Format can change it while playing */
    }
    if (pos_ms > (party ? 0 : 10000) && !it->live) moflex_resume_save(path, pos_ms * 1000);
    else moflex_resume_clear(path);
    /* subtitle files beside the video on the server: into moviedata/ under the video's name, where
     * the player looks for a movie's subtitles -- the default track (or the preferred language)
     * as "<name>.srt" so it loads by itself, the rest labelled for CC > Load subtitle file... */
    {   BtSub subs[16]; int ns = it->live ? 0 : bt_subs(c, it->id, subs, 16);
        if (ns > 0) {
            msg_screen_nowait(title, "Getting subtitles...\n(B: start without them)");
            const char *bn = strrchr(path, '/'); bn = bn ? bn + 1 : path;
            char stem[200]; snprintf(stem, sizeof stem, "%s", bn);
            char *dot = strrchr(stem, '.'); if (dot) *dot = 0;
            mkdir("sdmc:/moflex_player/moviedata", 0777);
            static const char *const ex[3] = { "srt", "ass", "ssa" };
            char fn[320];
            for (int k = 0; k < 3; k++) {         /* last time's copies: a file gone from the server goes */
                snprintf(fn, sizeof fn, "sdmc:/moflex_player/moviedata/%s.%s", stem, ex[k]); remove(fn);
            }
            int def = -1;
            for (int i = 0; i < ns && def < 0; i++) if (!subs[i].label[0]) def = i;
            if (def < 0) {                        /* no plain one: the preferred language, not forced */
                MoflexDefaults d; moflex_defaults_get(&d);
                for (int i = 0; i < ns && def < 0; i++) {
                    char tok[16]; snprintf(tok, sizeof tok, "%s", subs[i].label);
                    char *q = strpbrk(tok, ". "); if (q) *q = 0;
                    if (!subs[i].forced && moflex_lang_match(tok, d.slang > 0 ? d.slang : 1)) def = i;
                }
            }
            for (int i = 0; i < ns; i++) {
                if (i == def) snprintf(fn, sizeof fn, "sdmc:/moflex_player/moviedata/%s.%s", stem, subs[i].ext);
                else {
                    char lab[48]; snprintf(lab, sizeof lab, "%s", subs[i].label);
                    for (char *q = lab; *q; q++) if (strchr("/\\:*?\"<>|", *q)) *q = '-';
                    snprintf(fn, sizeof fn, "sdmc:/moflex_player/moviedata/%s.%s.%s", stem, lab[0] ? lab : "track", subs[i].ext);
                }
                if (!bt_sub_download(c, it->id, subs[i].n, fn) && bt_cancelled()) break;   /* B: the rest too */
            }
        }
    }
    /* the first seconds are the player reading the start (and end) of the file over Wi-Fi */
    msg_screen_nowait(title, "Connecting to Big Top...\n\nB: cancel");
    httpfile_reset();
    moflex_open_cancellable(1);       /* B while the first reads wait gives up (the engine clears it once playing) */
    g_play_to_browser = 1;
    moflex_watched_set(path, 0);      /* the engine sets it again when this playback finishes */
    moflex_live_set(it->live);
    if (party) {                                          /* in step: from where the party is right now */
        /* the place the stream was opened at (a live stream starts there): the party catches up */
        if (pos_ms > 0) moflex_resume_save(path, pos_ms * 1000); else moflex_resume_clear(path);
        moflex_party_set(btp_tick, btp_local);            /* BTP_PLAY/SEEK == MOFLEX_PARTY_PLAY/SEEK */
    }
    MoflexResult r = play_movie(path);
    moflex_live_set(0);
    if (party) { moflex_party_set(NULL, NULL); btp_leave(); }
    int open_cut = moflex_open_cancelled();
    moflex_open_cancellable(0);
    bt_live_disarm();
    moflex_live_fmt_set(-1);
    if (open_cut) { httpfile_drop_cache(); return 0; }   /* B before the video started: just back */
    if (live && r == MOFLEX_ERROR) {
        msg_screen("BIG TOP", "Big Top couldn't stream this video\nto an Old 3DS.\n\nOld 3DS streaming of MP4/MKV needs\na Big Top with the moflex encoder.");
        return 0;
    }
    httpfile_drop_cache();                                /* the video's kept blocks: memory back */
    if (it->live) {                                       /* mirroring: nothing to remember */
        if (httpfile_gave_up() == 2 || r == MOFLEX_EOF)
            msg_screen("BIG TOP", "The screen stream from Big Top stopped.\n\nIs the computer still on and on\nthis Wi-Fi?");
        return r == MOFLEX_QUIT_EXIT;
    }
    long long at = moflex_resume_get(path);               /* where the engine stopped (0 = the end) */
    long long dur = (long long)it->runtime * 60000;
    int gave_up = httpfile_gave_up();
    if (gave_up) {
        /* a read gave up, which the engine takes for the end of the file: not watched, and the
         * place it was is the last one the server heard (it may have been mid-seek) */
        moflex_resume_save(path, pos_ms * 1000);
        if (gave_up == 2) msg_screen("BIG TOP", "Lost the connection to Big Top.\n\nIs the computer still on and on\nthis Wi-Fi?");
    } else if (r == MOFLEX_EOF || moflex_watched(path)) {
        /* played to the end. With no next episode on the SD card the engine parks on the last
         * frame and B returns QUIT_BACK, with the resume point cleared -- that used to report
         * "stopped at 0" and Big Top never marked the episode watched */
        bt_progress(c, it->id, dur, dur, "stopped"); bt_watched(c, it->id, 1);
    }
    else if (r != MOFLEX_QUIT_EXIT || at > 0) bt_progress(c, it->id, at / 1000, dur, "stopped");
    return r == MOFLEX_QUIT_EXIT;
}

static void bt_row(const BtItem *e, char *out) {
    const char *mark = e->watched ? "* " : "";
    if (!strcmp(e->type, "lib")) snprintf(out, 64, "%s", e->title);
    else if (!strcmp(e->type, "episode")) snprintf(out, 64, "%s%d. %s", mark, e->episode, e->title);
    else if (!strcmp(e->type, "season")) snprintf(out, 64, "%s  (%d/%d)", e->title, e->seen, e->episodes);
    else if (!strcmp(e->type, "show")) snprintf(out, 64, "%s%s%.0d%s", e->title, e->year ? " (" : "", e->year, e->year ? ")" : "");
    else if (!strcmp(e->type, "group")) {   /* a film and its extras */
        char yr[12] = ""; if (e->year) snprintf(yr, sizeof yr, " (%d)", e->year);
        snprintf(out, 64, "%s%.40s%s  +%d", mark, e->title, yr, e->episodes);
    }
    else if (e->year) snprintf(out, 64, "%s%s (%d)", mark, e->title, e->year);
    else snprintf(out, 64, "%s%s", mark, e->title);
}

/* the top screen for the highlighted row: the same info view as the library and Plex */
static void bt_draw_top(int i) {
    if (!s_bt_items || i < 0 || i >= s_bt_n) return;
    const BtItem *e = &s_bt_items[i];
    CatEntry m; memset(&m, 0, sizeof m);
    if (!strcmp(e->type, "lib")) {
        snprintf(m.name, sizeof m.name, "%s", e->title);
        snprintf(m.desc, sizeof m.desc, "%d movies, %d shows", e->episodes, e->seen);
        snprintf(m.category, sizeof m.category, "Big Top");
        draw_info_top(&m, NULL);
        return;
    }
    if (!strcmp(e->type, "episode")) snprintf(m.name, sizeof m.name, "S%02dE%02d %s", e->season, e->episode, e->title);
    else if (e->year) snprintf(m.name, sizeof m.name, "%s (%d)", e->title, e->year);
    else snprintf(m.name, sizeof m.name, "%s", e->title);
    snprintf(m.title, sizeof m.title, "%s", e->title);
    snprintf(m.genres, sizeof m.genres, "%s", e->genres);
    snprintf(m.desc, sizeof m.desc, "%s", e->summary);
    if (!strcmp(e->type, "group")) {      /* say there are extras, under the film's own summary */
        char x[48]; snprintf(x, sizeof x, "[%d extra%s inside]", e->episodes, e->episodes == 1 ? "" : "s");
        snprintf(m.desc, sizeof m.desc, "%s%s%.380s", x, e->summary[0] ? " " : "", e->summary);   /* the wrap has no line breaks */
    } else if (!m.desc[0] && e->episodes) snprintf(m.desc, sizeof m.desc, "%d episodes, %d watched", e->episodes, e->seen);
    snprintf(m.category, sizeof m.category, "Big Top");
    m.year = e->year; m.runtime = e->runtime; m.is3d = e->is3d;
    if (e->fmt[0]) {   /* what the file is, and how it reaches this console */
        bool isnew = false; APT_CheckNew3DS(&isnew);
        if (!e->stream) snprintf(m.fmt, sizeof m.fmt, "%s", e->fmt);
        else snprintf(m.fmt, sizeof m.fmt, "%s - %s", e->fmt, isnew ? "H.264 stream" : "encoded live");
    }
    if (e->party[0]) g_info_tip = "A: join them (watching together)";
    else if (!strcmp(e->type, "movie") || !strcmp(e->type, "episode")) g_info_tip = "Y: watch together with others";
    static u16 art[POSTER_W * POSTER_H];
    int have = 0;
    if (e->poster) {
        char key[96];
        snprintf(key, sizeof key, "bigtop_%s_%s", s_bt_cfg.id, e->id);
        for (char *q = key; *q; q++) if (*q == '/') *q = '_';
        have = poster_cached(key, art, POSTER_W, POSTER_H);
        if (!have && !s_pf_busy && strcmp(key, s_pf_key)) {   /* fetched in the background (see Plex) */
            bt_poster_url(&s_bt_cfg, e, POSTER_W, POSTER_H, s_pf_url, sizeof s_pf_url);
            snprintf(s_pf_key, sizeof s_pf_key, "%s", key);
            s_pf_busy = 1;
            if (!threadCreate(plex_poster_thread, NULL, 128 * 1024, 0x3F, -2, true)) s_pf_busy = 0;
        }
    }
    draw_info_top(&m, have ? art : NULL);
}

/* OPEN VIDEO -> BIG TOP: libraries -> movies and shows -> seasons -> episodes. 1 = exit app. */
/* ---- a Big Top library: CATEGORY -> VIEW ALL / PICK A GENRE -> GENRE, as the card's library ---- */
static const char *const k_bt_cat[4] = { "Movies", "TV Shows", "Shorts", "Music Videos" };
static int bt_cat_of(const BtItem *e) {
    if (!strcmp(e->type, "show")) return 1;
    if (!strcmp(e->kind, "short")) return 2;
    if (!strcmp(e->kind, "musicvideo")) return 3;
    return 0;
}
/* the distinct genres of category cat (-1 = all), sorted; returns how many */
static int bt_genres(const BtItem *it, int n, int cat, char (*out)[32], int cap) {
    int ng = 0;
    for (int i = 0; i < n; i++) {
        if (cat >= 0 && bt_cat_of(&it[i]) != cat) continue;
        char g[96]; snprintf(g, sizeof g, "%s", it[i].genres);
        char *save = NULL;
        for (char *t = strtok_r(g, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            while (*t == ' ') t++;
            size_t L = strlen(t); while (L && t[L - 1] == ' ') t[--L] = 0;
            if (!L || !strcasecmp(t, "Moflex")) continue;   /* a format, not a genre */
            int dup = 0; for (int k = 0; k < ng; k++) if (!strcasecmp(out[k], t)) { dup = 1; break; }
            if (!dup && ng < cap) snprintf(out[ng++], 32, "%s", t);
        }
    }
    qsort(out, ng, 32, strrow_cmp);
    return ng;
}
/* The filter for a library's titles. start: 0 = the categories, 1 = cat's genre list, 2 = cat's
 * VIEW ALL / PICK A GENRE (where B from a list of titles comes back to). Returns 1 with *cat
 * (-1 = everything) and gen ("" = all genres), 0 = B out of the library. */
static int bt_filter_pick(const char *lib, const BtItem *it, int n, int *cat, char *gen, int gencap, int start) {
    int cnt[4] = { 0 };
    for (int i = 0; i < n; i++) cnt[bt_cat_of(&it[i])]++;
    int idx[4], nc = 0;
    for (int c = 0; c < 4; c++) if (cnt[c]) idx[nc++] = c;
    static char gens[64][32];
    if (start != 0 && *cat < 0) start = 0;
    for (;;) {
        if (start == 0) {
            if (nc <= 1 && bt_genres(it, n, -1, gens, 64) == 0) { *cat = -1; gen[0] = 0; return 2; }   /* nothing to choose: skipped */
            static char cdisp[4][64];
            for (int k = 0; k < nc; k++) snprintf(cdisp[k], 64, "%s (%d)", k_bt_cat[idx[k]], cnt[idx[k]]);
            char sub[32]; snprintf(sub, sizeof sub, "%d titles", n);
            s_pick_init = 0; for (int k = 0; k < nc; k++) if (idx[k] == *cat) s_pick_init = k;
            gfxSet3D(false);
            int k = catalog_pick(lib, sub, cdisp, nc, 1, NULL);
            if (k == -1) return 0;                                   /* B: out of the library */
            if (k == -2) { *cat = -1; gen[0] = 0; return 1; }        /* Show All */
            if (k < 0 || k >= nc) continue;
            *cat = idx[k]; gen[0] = 0;
            start = 2;
        }
        int ng = bt_genres(it, n, *cat, gens, 64);
        if (ng == 0) { gen[0] = 0; return 1; }                        /* no genres: its titles */
        if (start == 2) {
            const char *mi[2] = { "VIEW ALL", "PICK A GENRE" };
            int mm = ui_menu(k_bt_cat[*cat], NULL, mi, 2);
            if (mm < 0) { start = 0; continue; }                     /* B: the categories */
            if (mm == 0) { gen[0] = 0; return 1; }
            start = 1;
        }
        static char gdisp[64][64];
        int pre = 0;
        for (int k = 0; k < ng; k++) {
            int c = 0;
            for (int i = 0; i < n; i++) if (bt_cat_of(&it[i]) == *cat && genre_match(it[i].genres, gens[k])) c++;
            snprintf(gdisp[k], 64, "%.48s (%d)", gens[k], c);
            if (!strcasecmp(gens[k], gen)) pre = k;
        }
        s_pick_init = pre;
        gfxSet3D(false);
        int g = catalog_pick("GENRE", k_bt_cat[*cat], gdisp, ng, 0, NULL);
        if (g < 0 || g >= ng) { start = 2; continue; }               /* B: VIEW ALL / PICK A GENRE */
        snprintf(gen, (size_t)gencap, "%s", gens[g]);
        return 1;
    }
}

static int bt_browse(void) {
    BtCfg c;
    if (!bt_cfg_load(&c)) {
        if (prompt2("BIG TOP", "No Big Top server is set up yet.\n\nBig Top streams the moflex files on\nyour computer to this 3DS.",
                    "SET UP", "BACK") != 0) return 0;
        bt_setup();
        if (!bt_cfg_load(&c)) return 0;
    }
    s_bt_cfg = c;
    s_bt_srv_ok = bt_ping(c.url, &s_bt_srv);   /* what it can do (2D to 3D); quick */
    static char path[6][320], ttl[6][96], filt[6][64];
    int depth = 0, presel[6] = { 0 };
    BtItem *lst[6] = { 0 }; int lstn[6] = { 0 };
    for (int d = 0; d < 6; d++) filt[d][0] = 0;
    /* a library's level: its category / genre filter, and whether it was picked yet (0 = pick, from
     * fstart: 0 categories, 1 genres, 2 view all / pick a genre) */
    int fcat[6], fset[6] = { 0 }, fstart[6] = { 0 }; static char fgen[6][32];
    int fauto[6] = { 0 };   /* the picker had nothing to choose (skipped): B leaves the library */
    for (int d = 0; d < 6; d++) { fcat[d] = -1; fgen[d][0] = 0; }
    #define BT_IS_LIB(d) (!strncmp(path[d], "/api/libraries/", 15))
    #define BT_DONE(rv) do { for (int d_ = 0; d_ < 6; d_++) free(lst[d_]); return (rv); } while (0)
    #define BT_UP() do { free(lst[depth]); lst[depth] = NULL; if (depth == 0) BT_DONE(0); depth--; } while (0)
    snprintf(ttl[0], sizeof ttl[0], "%s", c.name[0] ? c.name : "BIG TOP");
    path[0][0] = 0;                                       /* level 0: the libraries */
    for (;;) {
        if (!lst[depth]) {
            msg_screen_nowait(ttl[depth], "Loading...\n\nB: cancel");
            BtItem *got = NULL;
            if (!strncmp(path[depth], "/api/youtube/", 13)) {     /* YouTube answers in a few seconds; the first time, a minute */
                msg_screen_nowait(ttl[depth], "Asking YouTube...\n\nThe first search takes a minute: Big Top\nsets YouTube up.\n\nB: cancel");
                bt_set_timeout(240);
            }
            int k = depth == 0 ? bt_libraries(&c, &got) : bt_list(&c, path[depth], &got);
            if (k < 0 && bt_cancelled()) { free(got); if (depth == 0) BT_DONE(0); BT_UP(); continue; }   /* B: back out */
            if (k < 0) {
                free(got);
                if (depth == 0 && prompt2("BIG TOP", bt_error(), "CHANGE SERVER", "BACK") == 0) {
                    bt_setup(); if (!bt_cfg_load(&c)) BT_DONE(0);
                    s_bt_cfg = c; snprintf(ttl[0], sizeof ttl[0], "%s", c.name[0] ? c.name : "BIG TOP");
                    continue;
                }
                if (depth > 0) msg_screen("BIG TOP", bt_error());
                BT_UP(); continue;
            }
            if (k == 0) {
                free(got);
                msg_screen(ttl[depth], depth == 0 ? "This server has no libraries yet.\n\nAdd your moflex folders in Big Top's\nsetup page on the computer."
                                                  : "Nothing here.");
                BT_UP(); continue;
            }
            /* a library with one movie list and no shows still goes through this level */
            lst[depth] = got; lstn[depth] = k;
        }
        BtItem *it = lst[depth]; int n = lstn[depth];
        if (BT_IS_LIB(depth) && !fset[depth]) {
            int fr = bt_filter_pick(ttl[depth], it, n, &fcat[depth], fgen[depth], sizeof fgen[depth], fstart[depth]);
            if (!fr) { fstart[depth] = 0; BT_UP(); continue; }
            fset[depth] = 1; fauto[depth] = (fr == 2); presel[depth] = -1;
        }
        int lib_f = BT_IS_LIB(depth) && fset[depth] && (fcat[depth] >= 0 || fgen[depth][0]);
        char (*names)[64] = (char (*)[64])malloc((size_t)n * 64);
        int *map = (int *)malloc((size_t)n * sizeof(int));
        if (!names || !map) { free(names); free(map); BT_DONE(0); }
        int shown = 0;
        for (int i = 0; i < n; i++) {
            if (filt[depth][0] && !ci_contains(it[i].title, filt[depth])) continue;
            if (lib_f && fcat[depth] >= 0 && bt_cat_of(&it[i]) != fcat[depth]) continue;
            if (lib_f && fgen[depth][0] && !genre_match(it[i].genres, fgen[depth])) continue;
            map[shown] = i; bt_row(&it[i], names[shown]); shown++;
        }
        if (filt[depth][0] && shown == 0) {
            free(names); free(map);
            char m[120]; snprintf(m, sizeof m, "Nothing here matches\n\"%s\".", filt[depth]);
            msg_screen(ttl[depth], m); filt[depth][0] = 0; continue;
        }
        s_pick_init = 0;
        for (int r = 0; r < shown; r++) if (map[r] == presel[depth]) { s_pick_init = r; break; }
        char sub[80] = "";
        if (filt[depth][0]) snprintf(sub, sizeof sub, "Search: %s  (B clears)", filt[depth]);
        else if (lib_f) snprintf(sub, sizeof sub, "%s%s%s", fcat[depth] >= 0 ? k_bt_cat[fcat[depth]] : "All",
                                 fgen[depth][0] ? " - " : "", fgen[depth]);
        /* the top screen reads row r as view[r]: any filter (a search, a category, a genre) needs the
         * shown rows' own list -- with only the search one built, a category or genre list showed
         * another item's info on top (playing used `map`, so the right film still played) */
        BtItem *view = it;
        if (shown != n) {
            view = (BtItem *)malloc((size_t)shown * sizeof(BtItem));
            if (view) for (int r = 0; r < shown; r++) view[r] = it[map[r]]; else view = it;
        }
        s_bt_items = view; s_bt_n = view == it ? n : shown;
        s_pick_top = bt_draw_top;
        for (int r = 0; r < shown; r++)                   /* Y: watch together, for a film or episode */
            if (!it[map[r]].party[0] && (!strcmp(it[map[r]].type, "movie") || !strcmp(it[map[r]].type, "episode"))) { s_pick_yok = 1; break; }
        gfxSet3D(false);
        int sel = catalog_pick(ttl[depth], sub[0] ? sub : NULL, names, shown, 0, NULL);
        int together = 0;
        if (sel <= -1000) { sel = -1000 - sel; together = 1; }
        s_bt_items = NULL; s_bt_n = 0;
        if (view != it) free(view);
        /* no logo here: the top keeps the last info until the next list draws its own (the logo
         * flashed between every list and after every movie) */
        free(names);
        if (sel == -4) {                                  /* X: search this list */
            free(map);
            char q[64]; snprintf(q, sizeof q, "%s", filt[depth]);
            if (kbd_text("Search", q, sizeof q)) snprintf(filt[depth], sizeof filt[depth], "%s", q);
            continue;
        }
        if (sel < 0 || sel >= shown) {
            free(map);
            if (filt[depth][0]) { filt[depth][0] = 0; continue; }
            if (BT_IS_LIB(depth) && fset[depth] && !fauto[depth]) {   /* B: back to the genre / category it came from */
                fset[depth] = 0;
                fstart[depth] = fgen[depth][0] ? 1 : fcat[depth] >= 0 ? 2 : 0;
                continue;
            }
            BT_UP(); continue;
        }
        sel = map[sel]; free(map);
        presel[depth] = sel;
        BtItem pick = it[sel];
        if (together && (pick.party[0] || (strcmp(pick.type, "movie") && strcmp(pick.type, "episode")))) continue;
        if (!strcmp(pick.type, "ytsearch")) {                      /* the YouTube library's first row */
            static char q[200];
            if (!kbd_text("Search YouTube, or type a link", q, sizeof q) || depth >= 5) continue;
            depth++; presel[depth] = 0; filt[depth][0] = 0;
            fset[depth] = 1; fauto[depth] = 1; fstart[depth] = 0; fcat[depth] = -1; fgen[depth][0] = 0;
            free(lst[depth]); lst[depth] = NULL;
            int o = snprintf(path[depth], sizeof path[depth], "/api/youtube/search?q=");
            for (const unsigned char *p = (const unsigned char *)q; *p && o < (int)sizeof path[depth] - 4; p++) {
                if (isalnum(*p) || strchr("-_.~", *p)) path[depth][o++] = (char)*p;
                else o += snprintf(path[depth] + o, sizeof path[depth] - (size_t)o, "%%%02X", *p);
            }
            path[depth][o] = 0;
            snprintf(ttl[depth], sizeof ttl[depth], "YouTube: %.80s", q);
            continue;
        }
        if (!strcmp(pick.type, "ytvideo")) {                       /* a search's video: into the library, then play */
            msg_screen_nowait("YOUTUBE", "Getting the video ready...\n\nB: cancel");
            char p[64]; snprintf(p, sizeof p, "/api/youtube/item/%s", pick.id);
            bt_set_timeout(120);
            BtItem *got = NULL; int k = bt_list(&c, p, &got);
            if (k == 1) {
                for (int d = 0; d < depth; d++)                    /* the YouTube library lists it now */
                    if (!strcmp(path[d], "/api/libraries/youtube")) { free(lst[d]); lst[d] = NULL; }
                char title[128]; snprintf(title, sizeof title, "%s", got[0].title);
                BtItem v = got[0]; free(got);
                if (bt_play(&c, &v, title)) BT_DONE(1);
            } else {
                free(got);
                if (!bt_cancelled()) msg_screen("YOUTUBE", k < 0 ? bt_error() : "YouTube didn't give this video.");
            }
            free(lst[depth]); lst[depth] = NULL;                   /* reload: "in your library" */
            continue;
        }
        if (!strcmp(pick.type, "movie") || !strcmp(pick.type, "episode")) {
            char title[128];
            if (!strcmp(pick.type, "episode") && depth >= 2)       /* "Show S01E02 Title": unique per video */
                snprintf(title, sizeof title, "%s S%02dE%02d %s", ttl[depth - 1], pick.season, pick.episode, pick.title);
            else snprintf(title, sizeof title, "%s", pick.title);
            if (together) {                                        /* Y: start watching together */
                msg_screen_nowait(title, "Starting a party...\n\nB: cancel");
                const char *src = pick.is3d && pick.layout[0] ? pick.layout : "2d";
                long long dur = pick.dur > 0 ? pick.dur : (long long)pick.runtime * 60000;
                long long at = pick.pos > 10000 && (dur <= 0 || pick.pos < dur - 30000) ? pick.pos : 0;
                char code[8]; int joined = 0;
                if (!btp_start(&c, pick.id, title, src, dur, at, code, sizeof code, &joined)) {
                    if (!bt_cancelled()) msg_screen("WATCHING TOGETHER", "Big Top couldn't start a party.\n\nIs Big Top up to date on the computer?");
                    continue;
                }
                char m[300];
                if (joined) snprintf(m, sizeof m, "Someone is watching this already:\nyou're joining party %s.", code);
                else snprintf(m, sizeof m, "Party %s.\n\nOthers join in Big Top: on a 3DS,\nBig Top > Watching together; in a\nbrowser or headset, Watch together\nin the library.", code);
                msg_screen("WATCHING TOGETHER", m);
                snprintf(pick.party, sizeof pick.party, "%s", code);
            }
            if (pick.party[0]) {                                   /* Watching together: join, in step */
                snprintf(s_party, sizeof s_party, "%s", pick.party);
                int done = bt_play(&c, &pick, title);
                s_party[0] = 0;
                if (done) BT_DONE(1);
                free(lst[depth]); lst[depth] = NULL;               /* reload: who is still watching */
                continue;
            }
            if (bt_play(&c, &pick, title)) BT_DONE(1);
            free(lst[depth]); lst[depth] = NULL;                   /* reload: watched marks, resume points */
        } else if (depth < 5) {
            depth++; presel[depth] = 0; filt[depth][0] = 0;
            fset[depth] = 0; fauto[depth] = 0; fstart[depth] = 0; fcat[depth] = -1; fgen[depth][0] = 0;
            free(lst[depth]); lst[depth] = NULL;
            if (!strcmp(pick.type, "lib")) snprintf(path[depth], sizeof path[depth], "/api/libraries/%s", pick.id);
            else if (!strcmp(pick.type, "show")) snprintf(path[depth], sizeof path[depth], "/api/shows/%s", pick.id);
            else if (!strcmp(pick.type, "group")) snprintf(path[depth], sizeof path[depth], "/api/groups/%s", pick.id);
            else if (!strcmp(pick.type, "season")) {               /* id is "<show>/<n>" */
                char sid[40]; snprintf(sid, sizeof sid, "%s", pick.id);
                char *sl = strchr(sid, '/'); if (sl) *sl = 0;
                snprintf(path[depth], sizeof path[depth], "/api/shows/%s/seasons/%d", sid, pick.season);
            }
            snprintf(ttl[depth], sizeof ttl[depth], "%s", pick.title);
            /* a show with a single season: straight to its episodes */
            if (!strcmp(pick.type, "show")) {
                BtItem *ss = NULL; int ns = bt_list(&c, path[depth], &ss);
                if (ns == 1) {
                    snprintf(path[depth], sizeof path[depth], "/api/shows/%s/seasons/%d", pick.id, ss[0].season);
                    free(ss);
                } else if (ns > 1) { lst[depth] = ss; lstn[depth] = ns; }
                else free(ss);
            }
        }
    }
    #undef BT_UP
    #undef BT_IS_LIB
    #undef BT_DONE
}

static int open_pick(void) {
    int sel = 0, redraw = 1;
    /* Plex sends H.264, which only a New 3DS decodes: an Old 3DS gets BIG TOP across the last row */
    bool isnew = false; APT_CheckNew3DS(&isnew);
    int hd = 0, hu = 0;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown(), kh = hidKeysHeld();
        int dn = nav_repeat(k, kh, NAV_DOWN, &hd), up = nav_repeat(k, kh, NAV_UP, &hu);
        if ((k & KEY_B) || go_home(k)) return -1;
        if (!isnew) {
            if (dn) { if (sel < 4) sel++; redraw = 1; }
            if (up) { if (sel > 0) sel--; redraw = 1; }
            if (k & KEY_A) return sel == 4 ? 5 : sel;
            if (k & KEY_TOUCH) { touchPosition tp; hidTouchRead(&tp);
                for (int i = 0; i < 5; i++) if (tp.py >= 40 + i * 39 && tp.py < 40 + i * 39 + 34)
                    return i == 4 ? 5 : i; }
            if (redraw) {
                ui_begin(GFX_BOTTOM);
                ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
                ui_text_center(UI_W / 2, 12, 2, UI_NEON, "OPEN VIDEO");
                ui_button(34,  40, UI_W - 68, 34, "LIBRARY",         sel == 0, UI_NEON);
                ui_button(34,  79, UI_W - 68, 34, "FILESYSTEM",      sel == 1, UI_NEONP);
                ui_button(34, 118, UI_W - 68, 34, "RECENTLY PLAYED", sel == 2, UI_NEONC);
                ui_button(34, 157, UI_W - 68, 34, "WALK THE AISLE",  sel == 3, UI_NEON);
                ui_button(34, 196, UI_W - 68, 34, "BIG TOP",         sel == 4, UI_NEONC);
                ui_present(); redraw = 0;
            }
            gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
            continue;
        }
        /* five rows; the last is PLEX | BIG TOP side by side (sel 4 / 5) */
        if (dn) { if (sel < 4) sel++; redraw = 1; }
        if (up) { if (sel == 5) sel = 3; else if (sel > 0) sel--; redraw = 1; }
        if (k & KEY_RIGHT) { if (sel == 4) sel = 5; else if (sel < 4) sel++; redraw = 1; }
        if (k & KEY_LEFT)  { if (sel == 5) sel = 4; else if (sel > 0) sel--; redraw = 1; }
        if (k & KEY_A) return sel;
        if (k & KEY_TOUCH) { touchPosition tp; hidTouchRead(&tp);
            for (int i = 0; i < 5; i++) if (tp.py >= 40 + i * 39 && tp.py < 40 + i * 39 + 34)
                return i == 4 && tp.px >= UI_W / 2 ? 5 : i; }
        if (redraw) {
            ui_begin(GFX_BOTTOM);
            ui_vgrad_round(0, 0, UI_W, UI_H, 0, TH_BG1, UI_BG);
            ui_text_center(UI_W / 2, 12, 2, UI_NEON, "OPEN VIDEO");
            ui_button(34,  40, UI_W - 68, 34, "LIBRARY",         sel == 0, UI_NEON);
            ui_button(34,  79, UI_W - 68, 34, "FILESYSTEM",      sel == 1, UI_NEONP);
            ui_button(34, 118, UI_W - 68, 34, "RECENTLY PLAYED", sel == 2, UI_NEONC);
            ui_button(34, 157, UI_W - 68, 34, "WALK THE AISLE",  sel == 3, UI_NEON);
            ui_button(34, 196, (UI_W - 68) / 2 - 4, 34, "PLEX",  sel == 4, UI_NEONP);
            ui_button(UI_W / 2 + 4, 196, (UI_W - 68) / 2 - 4, 34, "BIG TOP", sel == 5, UI_NEONC);
            ui_present(); redraw = 0;
        }
        gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
    }
    return -1;
}

/* OPEN VIDEO: pick a source, then a movie. Returns 0 = home, 1 = exit app, 2 = play out[]. */
/* where the last picked movie came from, so BACK in the player returns to the right place */
enum { PLAY_FROM_BROWSER = 0, PLAY_FROM_HOME = 1, PLAY_FROM_LIBRARY = 2, PLAY_FROM_RECENT = 3,
       PLAY_FROM_STORE = 4 };
static int s_pick_origin = PLAY_FROM_BROWSER;

/* WALK THE AISLE: a case's key is its moviedata key -- the movie's filename without extension --
 * so find the library entry with that name. out may be NULL: the store also asks only "is it
 * here?" to keep deleted movies' leftover moviedata off the shelves. */
static int store_resolve(const char *key, char *out, size_t cap) {
    if (!key || !key[0] || lib_load_cache() <= 0) return 0;
    size_t K = strlen(key);
    for (int i = 0; i < g_lib_n; i++) {
        const char *f = g_lib[i].fname;
        /* the key is the name with its extension off -- or the whole name, for a show folder,
         * whose name may well contain a dot of its own ("Dr. Who") */
        if (strncmp(f, key, K)) continue;
        const char *rest = f + K;
        if (!(rest[0] == 0 || (rest[0] == '.' && strlen(rest) <= 7 && !strchr(rest + 1, '.')))) continue;
        if (!out || !cap) return 1;
        struct stat st;
        if (stat(g_lib[i].url, &st) == 0 && S_ISDIR(st.st_mode))   /* a show: its first episode */
            return show_first_episode(&g_lib[i], out, (int)cap);
        snprintf(out, cap, "%s", g_lib[i].url);
        return 1;
    }
    return 0;
}
/* 1 = picked a movie (out set), 0 = walked out, -1 = app closing */
static int store_pick(char *out, size_t cap) {
    /* The store stocks only movies that are in the library AND have info. Coming here before
     * ever opening LIBRARY meant no library list at all, so every case was filtered out and the
     * shelves stood empty: scan first, exactly as LIBRARY does on its first visit. */
    if (lib_load() <= 0) { msg_screen("WALK THE AISLE", "No movies found on the SD card."); return 0; }
    int have = 0;
    for (int i = 0; i < g_lib_n && !have; i++) have = movieinfo_have(g_lib[i].url);
    if (!have) {
        msg_screen("WALK THE AISLE", "Your movies have no info yet, so the\nshelves would be empty.\n\n"
                                     "Open LIBRARY and use GET INFO,\nthen come back.");
        return 0;
    }
    int r = store_run(store_resolve, out, cap);
    consoleInit(GFX_BOTTOM, NULL);            /* the store drew the bottom as a console */
    gfxSetDoubleBuffering(GFX_BOTTOM, false);
    branding_show();
    return r;
}

static int open_video(char *out, size_t cap) {
    for (;;) {
        int pick = open_pick();
        if (pick < 0) return 0;                                 /* back -> home */
        if (pick == 0) { if (library_view(out, cap)) { s_pick_origin = PLAY_FROM_LIBRARY; return 2; } }
        else if (pick == 2) { if (recent_pick(out, cap)) { s_pick_origin = PLAY_FROM_RECENT; return 2; } }
        else if (pick == 4) {
            /* Plex streams H.264, which only the New 3DS decodes in hardware: say so up front
             * instead of letting an Old 3DS link, browse and only hit the wall at PLAY */
            bool isnew = false; APT_CheckNew3DS(&isnew);
            if (!isnew) msg_screen("PLEX", "Plex streaming needs a New 3DS\n(hardware H.264 video).\n\n"
                                           "This Old 3DS can still play\nmoflex files from LIBRARY.");
            else if (plex_browse()) return 1;
        }
        else if (pick == 5) { if (bt_browse()) return 1; }
        else if (pick == 3) { int r = store_pick(out, cap);
                              if (r < 0) return 1;
                              if (r == 1) { s_pick_origin = PLAY_FROM_STORE; return 2; } }
        else { int r = browser(MODE_PLAY, out, cap);            /* Filesystem */
               if (r == 1) return 1;
               if (r == 2) { s_pick_origin = PLAY_FROM_BROWSER; return 2; } }   /* r==0 backed out -> chooser */
    }
}

/* Play a movie and handle the player's exit buttons. Returns 1 if the app should exit, else 0 (home).
 *  - B / BACK   -> TRUE back: to the home screen if the movie was resumed from home, else re-open the
 *                  file browser at the movie's folder with it highlighted.
 *  - OPEN VIDEO -> the source chooser (Library / Filesystem).
 *  - MANAGE     -> the manage browser, then home.
 *  - ADD VIDEO  -> the add-video menu (download / upload), then home. */
/* Reopen the library EXACTLY where the last movie was picked: same category/genre list, that
 * movie highlighted and scrolled into view. 1 = picked another movie (out set), 0 = backed out. */
static int lib_resume_list(char *out, size_t cap) {
    if (lib_load() == 0) return 0;
    gfxSet3D(false);
    u16 *poster = (u16 *)malloc((size_t)POSTER_W * POSTER_H * sizeof(u16));
    int sortmode = 0;
    snprintf(s_lib_presel, sizeof s_lib_presel, "%s", g_now_playing_path);
    s_lib_reopen_ep = 1;
    int r = library_list(s_lib_last_cat, s_lib_last_genre, poster, &sortmode, out, cap);
    branding_show();
    free(poster);
    return r == LL_PLAY;
}

static int play_and_handle(const char *path, int origin) {
    MoflexResult r = play_movie(path);
    for (;;) {
        char np[PATHLEN + NAMELEN];
        /* Played to the end and it is part of a series -> offer the next episode. Only on a
         * natural EOF: pressing B is a decision to stop, and answering it with "here's more"
         * would be ignoring the user. */
        if (r == MOFLEX_EOF) {
            char nxt[PATHLEN + NAMELEN];
            if (g_now_playing_path[0] &&
                next_episode_path(g_now_playing_path, nxt, sizeof nxt) &&
                next_episode_prompt(g_now_playing_path, nxt)) {
                r = play_movie(nxt);
                continue;
            }
        }
        if (r == MOFLEX_QUIT_OPEN) {
            int b = open_video(np, sizeof np);
            if (b == 1) return 1;
            if (b == 2) { origin = s_pick_origin; r = play_movie(np); continue; }
            return 0;
        }
        if (r == MOFLEX_QUIT_BACK) {
            if (origin == PLAY_FROM_HOME) return 0;              /* back IS the home screen */
            if (origin == PLAY_FROM_STORE) {
                /* to OPEN VIDEO, not straight back into the aisle: walking back in is one tap from
                 * there, and Library / Filesystem / Recent are too, for someone who is done browsing
                 * the shelves (re-entering the aisle also means waiting for it to load) */
                int b2 = open_video(np, sizeof np);
                if (b2 == 1) return 1;
                if (b2 == 2) { origin = s_pick_origin; r = play_movie(np); continue; }
                return 0;
            }
            if (origin == PLAY_FROM_RECENT) {                    /* back to the recents list */
                if (recent_pick(np, sizeof np)) { r = play_movie(np); continue; }
                return 0;                                        /* backed out of recents -> home */
            }
            if (origin == PLAY_FROM_LIBRARY) {                   /* back to the EXACT library list */
                if (lib_resume_list(np, sizeof np)) { r = play_movie(np); continue; }
                if (library_view(np, sizeof np)) { r = play_movie(np); continue; }   /* list backed out -> categories */
                return 0;                                        /* backed out of the library -> home */
            }
            if (g_now_playing_path[0]) browser_preselect_path(g_now_playing_path);   /* highlight that movie */
            int b = browser(MODE_PLAY, np, sizeof np);
            if (b == 1) return 1;
            if (b == 2) { r = play_movie(np); continue; }
            return 0;                                /* backed out to root -> home */
        }
        if (r == MOFLEX_QUIT_MANAGE) { browser(MODE_MANAGE, NULL, 0); return 0; }
        if (r == MOFLEX_QUIT_ADD)    { add_movies_menu(); return 0; }
        return (r == MOFLEX_QUIT_EXIT) ? 1 : 0;      /* EOF -> home; app-close -> exit */
    }
}

/* ---------- SOLO_PLAYER: a film's own app (Moflex Studio packs the player with one or more films in
 * its RomFS, romfs:/films). It opens on the library's SHOW ALL list of those films; B or EXIT asks to
 * leave. No network, updates, SD scan, Big Top, store or downloads; the player's buttons read
 * OPEN VIDEO (back to the list) / SETTINGS / EXIT. Resume, volume and picture settings are the main
 * player's (sdmc:/moflex_player): the same film resumes in either. ---------- */
#ifdef SOLO_PLAYER
#define SOLO_DIR "romfs:/films/"         /* (lib_scan_dir joins dir + name: the slash is needed) */
static void solo_load_library(void) {
    if (!g_lib) g_lib = (CatEntry *)malloc(sizeof(CatEntry) * LIB_MAX);
    if (!g_lib) return;
    g_lib_n = 0; s_scan_stop = 0;
    mkdir("sdmc:/moflex_player", 0777);           /* resume/settings live with the main player's */
    lib_scan_dir(SOLO_DIR, 0);
    for (int i = 0; i < g_lib_n; i++) {           /* the SUPER MOFLEX info + poster, as a scan imports them */
        g_lib[i].super = entry_super(&g_lib[i], g_lib[i].audio_langs, sizeof g_lib[i].audio_langs,
                                     g_lib[i].sub_langs, sizeof g_lib[i].sub_langs, NULL) ? 1 : 0;
        if (!g_lib[i].super || movieinfo_have(g_lib[i].url)) continue;
        char rep[PATHLEN + NAMELEN];
        if (g_lib[i].is_zip == 2) { if (show_first_episode(&g_lib[i], rep, sizeof rep)) trailer_import_movieinfo_key(rep, g_lib[i].url, 1); }
        else trailer_import_movieinfo(g_lib[i].url);
        int sup = g_lib[i].super; char au[48], sb[64];
        snprintf(au, sizeof au, "%s", g_lib[i].audio_langs); snprintf(sb, sizeof sb, "%s", g_lib[i].sub_langs);
        lib_refresh_entry(i);
        g_lib[i].super = sup;
        snprintf(g_lib[i].audio_langs, sizeof g_lib[i].audio_langs, "%s", au);
        snprintf(g_lib[i].sub_langs, sizeof g_lib[i].sub_langs, "%s", sb);
    }
}
/* 1 = leave the app */
static int solo_play(const char *path) {
    MoflexResult r = play_movie(path);
    for (;;) {
        if (r == MOFLEX_EOF && g_now_playing_path[0]) {       /* a series: on to the next episode */
            char nxt[PATHLEN + NAMELEN];
            if (next_episode_path(g_now_playing_path, nxt, sizeof nxt) && next_episode_prompt(g_now_playing_path, nxt)) {
                r = play_movie(nxt); continue;
            }
        }
        if (r == MOFLEX_QUIT_MANAGE) { settings_menu(); return 0; }   /* the SETTINGS button */
        if (r == MOFLEX_QUIT_ADD || r == MOFLEX_QUIT_EXIT) return 1;  /* the EXIT button / app closed */
        return 0;                                                       /* B, OPEN VIDEO, the end: the list */
    }
}
static void solo_main(void) {
    solo_load_library();
    if (g_lib_n == 0) { msg_screen("CLOWNSEC PLAYER", "This app has no films in it."); return; }
    u16 *poster = (u16 *)malloc((size_t)POSTER_W * POSTER_H * sizeof(u16));
    int sortmode = 0;
    while (aptMainLoop()) {
        char path[PATHLEN + NAMELEN];
        gfxSet3D(false);
        if (g_now_playing_path[0]) snprintf(s_lib_presel, sizeof s_lib_presel, "%s", g_now_playing_path);
        int r = library_list("", "", poster, &sortmode, path, sizeof path);
        if (r == LL_PLAY) { if (solo_play(path)) break; continue; }
        if (prompt2("EXIT", "Close this app?", "EXIT", "STAY") == 0) break;
    }
    free(poster);
}
#endif

/* ---------- main ---------- */

#define SOC_BUF_SZ 0x100000
#ifdef LAB_AUTOPLAY
/* Lab build (Moflex Lab Test title): play sdmc:/lab/params.txt's file= from start= for secs=, write
 * the engine's ring_stats line to sdmc:/lab/last.log, and chain-load back to the Moflex Lab Host --
 * so it never strands the console in the HOME Menu. */
extern u64 g_lab_deadline;
extern int g_lab_yqcap, g_lab_y2rsvc, g_lab_y2rthr;
extern int g_lab_noq, g_lab_noflush, g_lab_noov, g_lab_sync, g_lab_fskip, g_lab_ff, g_lab_ffp;
/* libtest=<folder>: the REAL library code on a folder -- which files are episodes, how they group
 * into shows, their order, labels and the next-episode chain -- written to sdmc:/lab/last.log */
static void lab_libtest(const char *dir) {
    FILE *o = fopen("sdmc:/lab/last.log", "w");
    if (!o) return;
    if (!g_lib) g_lib = (CatEntry *)malloc(sizeof(CatEntry) * LIB_MAX);
    g_lib_n = 0;
    epmeta_cache_clear();
    u64 t0 = osGetTime();
    lib_scan_dir(dir, 1);
    fprintf(o, "LIBTEST %s: %d entries in %llu ms\n", dir, g_lib_n, (unsigned long long)(osGetTime() - t0));
    for (int i = 0; i < g_lib_n; i++) {
        CatEntry *c = &g_lib[i];
        fprintf(o, "[%s] name=\"%s\" url=%s category=%s\n", c->is_zip == 2 ? "SHOW" : "FILM", c->name, c->url, c->category);
        if (c->is_zip != 2) continue;
        int n = show_collect_eps(c->name, c->url);
        for (int k = 0; k < n; k++) {
            char lb[160]; next_episode_label(s_epfile[k], lb, sizeof lb);
            const char *b = strrchr(s_epfile[k], '/');
            fprintf(o, "   %d. %-40s <- %s\n", k + 1, lb, b ? b + 1 : s_epfile[k]);
        }
        if (n > 0) {
            char cur[PATHLEN + NAMELEN], nx[PATHLEN + NAMELEN];
            snprintf(cur, sizeof cur, "%s", s_epfile[0]);
            fprintf(o, "   next chain:");
            for (int g = 0; g < 12 && next_episode_path(cur, nx, sizeof nx); g++) {
                const char *b = strrchr(nx, '/'); fprintf(o, " -> %s", b ? b + 1 : nx);
                snprintf(cur, sizeof cur, "%s", nx);
            }
            fprintf(o, "\n");
        }
    }
    fclose(o);
    aptSetChainloader(0x000400000F8A4000ULL, MEDIATYPE_SD);
}
/* dltest=<url>: the app's own download path (download_to_file) on this console: speed, and the
 * longest the progress callback (= the screen, B / CANCEL and HOME) went without a turn */
static u64 s_dlt_last, s_dlt_gap, s_dlt_n; static u32 s_dlt_d;
static bool lab_dlt_cb(void *u, u32 d, u32 t) {
    (void)u; (void)t; u64 now = osGetTime();
    if (s_dlt_last && now - s_dlt_last > s_dlt_gap) s_dlt_gap = now - s_dlt_last;
    s_dlt_last = now; s_dlt_n++; s_dlt_d = d; return true;
}
static void lab_dltest(const char *url) {
    FILE *o = fopen("sdmc:/lab/last.log", "a");
    if (!o) return;
    s_dlt_last = 0; s_dlt_gap = 0; s_dlt_n = 0; s_dlt_d = 0;
    download_discard_partial(url);
    u64 t0 = osGetTime();
    bool ok = download_to_file(url, "sdmc:/lab/dltest.bin", lab_dlt_cb, NULL);
    u64 ms = osGetTime() - t0;
    fprintf(o, "DLTEST %s ok=%d http=%ld bytes=%lu in %llu ms (%.1f KB/s) callbacks=%llu maxgap=%llu ms\n",
            url, ok, download_last_http(), (unsigned long)s_dlt_d, (unsigned long long)ms,
            ms ? s_dlt_d / 1.024 / ms : 0.0, (unsigned long long)s_dlt_n, (unsigned long long)s_dlt_gap);
    fclose(o);
    remove("sdmc:/lab/dltest.bin");
}
static void lab_autoplay(void) {
    char prm[1024] = "", file[512] = "sdmc:/lab/office_head.moflex";
    int startms = -1; int start = 0, secs = 60, dlt = 0, plays = 1, btfmt = 2, nocancel = 0, live = 0;
    char bturl[128] = "", btitem[40] = "";   /* bt= + btitem=: a live Big Top stream instead of a file */
    FILE *p = fopen("sdmc:/lab/params.txt", "r");
    if (p) { size_t n = fread(prm, 1, sizeof prm - 1, p); prm[n] = 0; fclose(p); }
    for (char *l = strtok(prm, "\r\n"); l; l = strtok(NULL, "\r\n")) {
        if (!strncmp(l, "file=", 5)) snprintf(file, sizeof file, "%s", l + 5);
        else if (!strncmp(l, "start=", 6)) start = atoi(l + 6);
        else if (!strncmp(l, "startms=", 8)) startms = atoi(l + 8);
        else if (!strncmp(l, "secs=", 5)) secs = atoi(l + 5);
        else if (!strncmp(l, "plays=", 6)) plays = atoi(l + 6);
        else if (!strncmp(l, "bt=", 3)) snprintf(bturl, sizeof bturl, "%s", l + 3);
        else if (!strncmp(l, "btitem=", 7)) snprintf(btitem, sizeof btitem, "%s", l + 7);
        else if (!strncmp(l, "btfmt=", 6)) btfmt = atoi(l + 6);
        else if (!strncmp(l, "live=", 5)) live = atoi(l + 5);   /* 1: as mirroring plays it (live mode) */
        else if (!strncmp(l, "btextra=", 8)) snprintf(bt_url_extra, sizeof bt_url_extra, "%s", l + 8);
        else if (!strncmp(l, "nocancel=", 9)) nocancel = atoi(l + 9);
        else if (!strncmp(l, "nettest=", 8)) {
            BtNet r; bt_nettest_run(l + 8, &r, 0);
            FILE *o = fopen("sdmc:/lab/last.log", "w");
            if (o) {
                fprintf(o, "NETTEST %s ok=%d http=%ld bytes=%llu connect=%llu ms transfer=%llu ms speed=%llu KB/s maxgap=%llu ms gaps>500ms=%d\n",
                        l + 8, r.ok, r.http, r.bytes, r.connect_ms, r.ms, r.ms ? r.bytes / 1024 * 1000 / r.ms : 0ULL, r.maxgap_ms, r.gaps500);
                fclose(o);
            }
            aptSetChainloader(0x000400000F8A4000ULL, MEDIATYPE_SD);
            return;
        }
        else if (!strncmp(l, "noq=", 4)) g_lab_noq = atoi(l + 4);
        else if (!strncmp(l, "yqcap=", 6)) g_lab_yqcap = atoi(l + 6);
        else if (!strncmp(l, "y2rsvc=", 7)) g_lab_y2rsvc = atoi(l + 7);
        else if (!strncmp(l, "y2rthr=", 7)) g_lab_y2rthr = atoi(l + 7);
        else if (!strncmp(l, "noflush=", 8)) g_lab_noflush = atoi(l + 8);
        else if (!strncmp(l, "noov=", 5)) g_lab_noov = atoi(l + 5);
        else if (!strncmp(l, "sync=", 5)) g_lab_sync = atoi(l + 5);
        else if (!strncmp(l, "fskip=", 6)) g_lab_fskip = atoi(l + 6);
        else if (!strncmp(l, "ff=", 3)) g_lab_ff = atoi(l + 3);
        else if (!strncmp(l, "ffp=", 4)) g_lab_ffp = atoi(l + 4);
        else if (!strncmp(l, "libtest=", 8)) { lab_libtest(l + 8); return; }
        else if (!strncmp(l, "dltest=", 7)) { lab_dltest(l + 7); dlt = 1; }
    }
    if (dlt) { aptSetChainloader(0x000400000F8A4000ULL, MEDIATYPE_SD); return; }
    if (secs < 5) secs = 5;
    if (secs > 600) secs = 600;
    if (plays < 1) plays = 1;
    if (plays > 5) plays = 5;
    BtCfg btc;
    if (bturl[0] && btitem[0]) {             /* as bt_play does it: the path, and the live encoder armed */
        memset(&btc, 0, sizeof btc);
        snprintf(btc.url, sizeof btc.url, "%s", bturl);
        snprintf(btc.id, sizeof btc.id, "lab");
        snprintf(btc.client, sizeof btc.client, "lab3ds");
        BtItem it; memset(&it, 0, sizeof it);
        snprintf(it.id, sizeof it.id, "%s", btitem);
        bt_media_path(&btc, &it, "labtest", file, sizeof file);
    }
    FILE *o = fopen("sdmc:/lab/last.log", "w");
    for (int k = 0; k < plays; k++) {        /* plays=N: the same video N times in one session */
        remove("sdmc:/moflex_player/ring_stats.txt"); remove("sdmc:/moflex_player/sync_probe.txt"); remove("sdmc:/moflex_player/seek_debug.txt");
        if (bturl[0] && btitem[0] && btfmt >= 0) {   /* btfmt=-1: a moflex, read as a file */
            bt_live_arm(btitem, btfmt, 0, (long long)start * 1000);
            moflex_live_fmt_set(btfmt);
        }
        if (bturl[0] && btitem[0]) { httpfile_reset(); if (!nocancel) moflex_open_cancellable(1); }   /* as bt_play does */
        if (startms > 0) moflex_resume_save(file, (long long)startms * 1000LL); else if (start > 0) moflex_resume_save(file, (long long)start * 1000000LL); else moflex_resume_clear(file);
        g_lab_deadline = osGetTime() + (u64)secs * 1000 + 2000;
        u64 t0 = osGetTime();
        moflex_live_set(live);
        int r = (int)moflex_play(file);
        moflex_live_set(0);
        if (bturl[0] && btitem[0]) { moflex_open_cancellable(0); bt_live_disarm(); moflex_live_fmt_set(-1); }
        if (o) {
            fprintf(o, "REAL play %d/%d file=%s start=%d secs=%d result=%d wall=%.1fs heap_free=%u linear_free=%u\n", k + 1, plays,
                    file, start, secs, r, (osGetTime() - t0) / 1000.0, (unsigned)(osGetMemRegionFree(MEMREGION_APPLICATION) / 1024),
                    (unsigned)(linearSpaceFree() / 1024));
            FILE *rs = fopen("sdmc:/moflex_player/ring_stats.txt", "r");
            if (rs) { char ln[4096]; while (fgets(ln, sizeof ln, rs)) fputs(ln, o); fclose(rs); }
            else fputs("(no ring_stats)\n", o);
            FILE *sq = fopen("sdmc:/moflex_player/seek_debug.txt", "r");
            if (sq) { char ln[512]; while (fgets(ln, sizeof ln, sq)) fputs(ln, o); fclose(sq); }
            FILE *sp = fopen("sdmc:/moflex_player/sync_probe.txt", "r");
            if (sp) { char ln[512]; while (fgets(ln, sizeof ln, sp)) fputs(ln, o); fclose(sp); }
            fflush(o);
        }
        if (!aptMainLoop()) break;
    }
    if (o) fclose(o);
    moflex_resume_clear(file);
    aptSetChainloader(0x000400000F8A4000ULL, MEDIATYPE_SD);   /* back to the lab host */
}
#endif
int main(void) {
    /* Initialize newlib's global locale ON THE MAIN THREAD before any worker spawns. The
     * background SD scan snprintf()s every filename on a libctru thread, and __global_locale's
     * wctomb pointer is NULL until locale is touched -- so formatting a filename with a non-ASCII
     * byte on that thread called through NULL (prefetch abort, PC=0). This makes it valid. */
    setlocale(LC_ALL, "C");
    moflex_set_autonext(autonext_has_next);   /* series roll on to the next episode at EOF */
    osSetSpeedupEnable(true);   /* unlock New 3DS 804MHz clock (no-op on old 3DS) */
    gfxInitDefault();
    romfsInit();                /* files shipped inside the app (the store's song) */
    moflex_set_open_hook(bt_open_media);   /* "bigtop:" videos stream from a Big Top server */
    moflex_set_status_hook(open_status_draw);   /* ...and say what the open is waiting on */
    httpfile_set_wait_hook(moflex_seek_wait_hook);
    live_set_wait_hook(moflex_seek_wait_hook);   /* an Old 3DS's live stream: B while it waits too */
    bt_set_cancel(bt_b_pressed);                       /* B cancels a Big Top request the screen waits on */   /* ...and a seek over Wi-Fi can be changed mid-way */
    ndspInit();
    theme_load();               /* restore the saved theme before anything draws */
    moflex_set_idle_step_hook(idle_step_cb);   /* the player's battery menu sets Screens off after */

    /* sockets: init once, shared by the web server (UPLOAD) and curl (DOWNLOAD) */
#ifndef SOLO_PLAYER    /* a film's own app never goes online */
    u32 *soc_buf = (u32 *)memalign(0x1000, SOC_BUF_SZ);
    if (soc_buf) socInit(soc_buf, SOC_BUF_SZ);
    downloader_prime();
#endif   /* instant: real curl_global_init now happens lazily on a worker (keeps startup snappy) */

    gfxSetScreenFormat(GFX_BOTTOM, GSP_RGB565_OES);   /* match ui_gfx (u16) */
    consoleInit(GFX_BOTTOM, NULL);
    gfxSetDoubleBuffering(GFX_BOTTOM, false);
    branding_show();                                  /* 3D CLOWNSEC logo on top */
#ifdef SOLO_PLAYER
    solo_main();
    goto solo_teardown;
#endif
#ifdef LAB_AUTOPLAY
    lab_autoplay();
    goto lab_teardown;
#endif

    extplay_load();
    extplay_restore();           /* FIRST: bring back a movie lent to the 3D Movie Player (any model) */
    extplay_tidy_root();         /* Old 3DS: root movies -> moflex_movies, BEFORE the library loads */
    startup_new_movie_check();   /* movies added outside the app -> offer rescan (+ art/info) */
    lastplay_restore();          /* home boots with the last-played movie ready on PLAY */
    if (queue_count() > 0) {
        char qm[64];
        snprintf(qm, sizeof qm, "%d queued download%s waiting.\nContinue downloading now?",
                 queue_count(), queue_count() == 1 ? "" : "s");
        if (prompt2("DOWNLOAD QUEUE", qm, "DOWNLOAD", "LATER") == 0) dlw_start();   /* runs in background */
    }

    int running = 1;
    while (running && aptMainLoop()) {
        int choice = home_gui();
        if (choice < 0) break;
        if (choice == 0) {                       /* OPEN -> Library/Filesystem chooser -> play -> home */
            char path[PATHLEN + NAMELEN];
            int r = open_video(path, sizeof(path));
            if (r == 1) running = 0;
            else if (r == 2 && play_and_handle(path, s_pick_origin)) running = 0;
        }
        else if (choice == 1) { add_movies_menu(); }
        else if (choice == 2) { if (browser(MODE_MANAGE, NULL, 0) == 1) running = 0; }
        else if (choice == 3) {                  /* PLAY: resume the loaded movie; B goes back HERE */
            if (!strncmp(g_now_playing_path, "plex:", 5)) { if (plex_resume_home()) running = 0; }   /* a Plex stream */
            else if (g_now_playing_path[0] && play_and_handle(g_now_playing_path, PLAY_FROM_HOME)) running = 0;
        }
    }
#ifdef LAB_AUTOPLAY
lab_teardown:
#endif
#ifdef SOLO_PLAYER
solo_teardown:
#endif
#ifndef SOLO_PLAYER   /* (the solo app started none of these: waiting on them would only delay the exit) */
    s_dt_abort = 1;   /* stop the background SD walk before teardown */
    for (int w = 0; w < 20 && !s_dt_done && !s_dt_consumed; w++) svcSleepThread(25 * 1000 * 1000LL);
    for (int w = 0; w < 30 && !s_dtw_exit; w++) svcSleepThread(100 * 1000 * 1000LL);   /* update fetch too */

    dlw_stop_wait();   /* abort any in-flight background download (partial kept) */
    downloader_exit();
    socExit();
#endif
    ndspExit();
    romfsExit();
    gfxExit();
    return 0;
}
