#include "movieinfo.h"
#include "store.h"
#include "poster.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>

/* basename of a path (after the last '/') */
static const char *base_of(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* the movie's filename with its extension removed -> the moviedata key (kept verbatim so users
 * can author "<name>.nfo" to match their movie file). Only a real video/season extension is cut:
 * a TV show's key is its folder or show NAME, and "Mr. Robot" / "S.W.A.T." are not extensions
 * (cutting at the last dot made "Mr. Robot" look for Mr.jpg, so its artwork never showed). */
static int media_ext(const char *dot) {
    static const char *const ext[] = { ".moflex", ".mp4", ".cia", ".3dsx", ".zip", ".m4v", ".mkv", ".avi" };
    for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++) if (!strcasecmp(dot, ext[i])) return 1;
    return 0;
}
static void stem_of(const char *moviepath, char *out, size_t cap) {
    snprintf(out, cap, "%s", base_of(moviepath));
    char *dot = strrchr(out, '.');
    if (dot && dot != out && media_ext(dot)) *dot = 0;
}
/* the key builds before the fix cut at ANY last dot: still looked up, so art and info saved under
 * it keep working. Empty when it is the same as the current key. */
static void legacy_stem_of(const char *moviepath, char *out, size_t cap) {
    char cur[192]; stem_of(moviepath, cur, sizeof cur);
    snprintf(out, cap, "%s", base_of(moviepath));
    char *dot = strrchr(out, '.');
    if (dot && dot != out) *dot = 0;
    if (!strcmp(out, cur)) out[0] = 0;
}

static void data_path(const char *moviepath, const char *ext, char *out, size_t cap) {
    char stem[192]; stem_of(moviepath, stem, sizeof stem);
    snprintf(out, cap, "%s/%s%s", MOVIEDATA_DIR, stem, ext);
}
/* 0 = no legacy key for this path */
static int legacy_path(const char *moviepath, const char *ext, char *out, size_t cap) {
    char stem[192]; legacy_stem_of(moviepath, stem, sizeof stem);
    if (!stem[0]) return 0;
    snprintf(out, cap, "%s/%s%s", MOVIEDATA_DIR, stem, ext);
    return 1;
}

static int file_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

/* a moviedata file for this title: the current key's, else the pre-fix key's (out = the hit) */
static int find_data(const char *moviepath, const char *ext, char *out, size_t cap) {
    data_path(moviepath, ext, out, cap);
    if (file_exists(out)) return 1;
    return legacy_path(moviepath, ext, out, cap) && file_exists(out);
}
/* "Complete" = has BOTH a description (.nfo) AND a poster -- so the batch scan skips a title
 * only when it truly has art + info, and retries anything still missing a poster. */
int movieinfo_have(const char *moviepath) {
    char p[320];
    if (!find_data(moviepath, ".nfo", p, sizeof p)) return 0;                  /* need description */
    return find_data(moviepath, ".p565", p, sizeof p) || find_data(moviepath, ".jpg", p, sizeof p) ||
           find_data(moviepath, ".png", p, sizeof p);                          /* need a poster */
}

int movieinfo_load(const char *moviepath, CatEntry *out) {
    memset(out, 0, sizeof *out);
    out->is3d = -1;   /* unknown unless the .nfo says so -> caller falls back to the filename */
    char p[320];
    if (!find_data(moviepath, ".nfo", p, sizeof p)) return 0;
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *nl = strpbrk(line, "\r\n"); if (nl) *nl = 0;
        char *c = strchr(line, ':');
        if (!c) continue;
        *c = 0; const char *key = line, *val = c + 1;
        while (*val == ' ' || *val == '\t') val++;
        if      (!strcasecmp(key, "title"))   { snprintf(out->title, sizeof out->title, "%s", val);
                                                 snprintf(out->name,  sizeof out->name,  "%s", val); }
        else if (!strcasecmp(key, "year"))    out->year    = atoi(val);
        else if (!strcasecmp(key, "runtime")) out->runtime = atoi(val);
        else if (!strcasecmp(key, "genres"))   snprintf(out->genres,   sizeof out->genres,   "%s", val);
        else if (!strcasecmp(key, "category")) snprintf(out->category, sizeof out->category, "%s", val);
        else if (!strcasecmp(key, "desc"))    snprintf(out->desc,   sizeof out->desc,   "%s", val);
        else if (!strcasecmp(key, "3d"))      out->is3d = (!strcasecmp(val, "yes") || val[0] == '1' ||
                                                           !strcasecmp(val, "true")) ? 1 : 0;
    }
    fclose(f);
    if (!out->name[0]) stem_of(moviepath, out->name, sizeof out->name);   /* fall back to the filename */
    snprintf(out->fname, sizeof out->fname, "%s", base_of(moviepath));    /* keeps the 2D/3D badge working */
    struct stat st; if (stat(moviepath, &st) == 0) out->size = (long long)st.st_size;
    return 1;
}

/* one key's poster: its decoded .p565 cache, else its .jpg/.png decoded and cached as .p565 */
static int poster_at(const char *stem_path_noext, u16 *out, int pw, int ph) {
    size_t need = (size_t)pw * ph * sizeof(u16);
    char cache[320], img[320];
    snprintf(cache, sizeof cache, "%s.p565", stem_path_noext);
    FILE *cf = fopen(cache, "rb");                    /* decoded-cache hit -> straight read */
    if (cf) { size_t rd = fread(out, 1, need, cf); fclose(cf); if (rd == need) return 1; }

    snprintf(img, sizeof img, "%s.jpg", stem_path_noext);   /* else decode a sidecar image */
    if (!file_exists(img)) { snprintf(img, sizeof img, "%s.png", stem_path_noext); if (!file_exists(img)) return 0; }
    if (!poster_decode_file(img, out, pw, ph)) return 0;

    mkdir("sdmc:/moflex_player", 0777);
    mkdir(MOVIEDATA_DIR, 0777);
    FILE *wf = fopen(cache, "wb");
    if (wf) { fwrite(out, 1, need, wf); fclose(wf); }
    return 1;
}

int movieinfo_poster(const char *moviepath, u16 *out, int pw, int ph) {
    char base[320];
    data_path(moviepath, "", base, sizeof base);      /* the current key first, all of it ... */
    if (poster_at(base, out, pw, ph)) return 1;
    return legacy_path(moviepath, "", base, sizeof base) && poster_at(base, out, pw, ph);   /* ... then the old one */
}

void movieinfo_save(const char *moviepath, const CatEntry *e, const u16 *poster, int pw, int ph) {
    remove(STORE_PACK);   /* WALK THE AISLE's shelf cache now holds stale info: rebuild next visit */
    {   /* ...and the store's own scaled copies of THIS poster, which it never rebuilds by itself:
         * left alone, a corrected movie keeps the wrong film's cover on the shelf */
        char stem[192], c[320]; stem_of(moviepath, stem, sizeof stem);
        static const char *const ext[] = { ".w565", ".t565", ".s565" };
        for (int i = 0; i < 3; i++) { snprintf(c, sizeof c, "sdmc:/moflex_player/store/%s%s", stem, ext[i]); remove(c); }
    }
    mkdir("sdmc:/moflex_player", 0777);
    mkdir(MOVIEDATA_DIR, 0777);

    char p[320]; data_path(moviepath, ".nfo", p, sizeof p);
    FILE *f = fopen(p, "wb");
    if (f) {
        const char *title = e->title[0] ? e->title : e->name;
        fprintf(f, "title: %s\n", title);
        if (e->year)    fprintf(f, "year: %d\n",    e->year);
        if (e->runtime) fprintf(f, "runtime: %d\n", e->runtime);
        if (e->category[0]) fprintf(f, "category: %s\n", e->category);
        if (e->genres[0]) fprintf(f, "genres: %s\n", e->genres);
        if (e->is3d >= 0) fprintf(f, "3d: %s\n", e->is3d ? "yes" : "no");
        if (e->desc[0])   fprintf(f, "desc: %s\n",   e->desc);
        fclose(f);
    }
    if (poster) {
        data_path(moviepath, ".p565", p, sizeof p);
        FILE *pf = fopen(p, "wb");
        if (pf) { fwrite(poster, 1, (size_t)pw * ph * sizeof(u16), pf); fclose(pf); }
    }
}
