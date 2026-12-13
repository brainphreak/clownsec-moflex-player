/* Clownsec Big Top client. See bigtop.h. */
#include "bigtop.h"
#include "httpfile.h"
#include "livemoflex.h"
#include "moflex_playback.h"   /* moflex_resume_get: where playback will start */
#include "downloader.h"
#include "cJSON.h"
#include <3ds.h>
#include <curl/curl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>

#define BT_CFG   "sdmc:/moflex_player/bigtop.cfg"
#define BT_DPORT 32501
#ifndef SO_BROADCAST
#define SO_BROADCAST 0x0020
#endif

static char g_err[200];
const char *bt_error(void) { return g_err; }
static char g_key[40];
static long g_last_code;
long bt_last_code(void) { return g_last_code; }
void bt_set_key(const char *key) {
    int n = 0;                                   /* as typed: no spaces or dashes, lower case */
    for (const char *p = key ? key : ""; *p && n < (int)sizeof g_key - 1; p++)
        if (*p != ' ' && *p != '-') g_key[n++] = (*p >= 'A' && *p <= 'Z') ? *p + 32 : *p;
    g_key[n] = 0;
}
void bt_add_key(char *url, size_t cap) {
    if (!g_key[0]) return;
    size_t L = strlen(url);
    snprintf(url + L, cap > L ? cap - L : 0, "%ckey=%s", strchr(url, '?') ? '&' : '?', g_key);
}

int bt_cfg_load(BtCfg *c) {
    memset(c, 0, sizeof *c);
    FILE *f = fopen(BT_CFG, "rb");
    if (f) {
        char ln[160]; int i = 0;
        while (fgets(ln, sizeof ln, f) && i < 5) {
            char *nl = strpbrk(ln, "\r\n"); if (nl) *nl = 0;
            if (i == 0) snprintf(c->url, sizeof c->url, "%s", ln);
            if (i == 1) snprintf(c->name, sizeof c->name, "%s", ln);
            if (i == 2) snprintf(c->id, sizeof c->id, "%s", ln);
            if (i == 3) snprintf(c->client, sizeof c->client, "%s", ln);
            if (i == 4) snprintf(c->key, sizeof c->key, "%s", ln);
            i++;
        }
        fclose(f);
    }
    if (!c->client[0]) {                      /* one id per console, made once */
        u64 t = osGetTime();
        snprintf(c->client, sizeof c->client, "3ds-%08lx%04lx", (unsigned long)(t & 0xffffffff),
                 (unsigned long)(svcGetSystemTick() & 0xffff));
        bt_cfg_save(c);
    }
    bt_set_key(c->key);
    return c->url[0] != 0;
}
void bt_cfg_save(const BtCfg *c) {
    mkdir("sdmc:/moflex_player", 0777);
    FILE *f = fopen(BT_CFG, "wb"); if (!f) return;
    fprintf(f, "%s\n%s\n%s\n%s\n%s\n", c->url, c->name, c->id, c->client, c->key);
    fclose(f);
}

/* ---- HTTP ---- */
typedef struct { char *p; size_t n, cap; } Mem;
static size_t on_mem(char *p, size_t sz, size_t nm, void *u) {
    Mem *m = (Mem *)u; size_t k = sz * nm;
    if (m->n + k + 1 > m->cap) {
        if (m->n + k + 1 > (16u << 20)) return 0;
        size_t nc = m->cap ? m->cap : 65536; while (nc < m->n + k + 1) nc *= 2;
        char *g = (char *)realloc(m->p, nc); if (!g) return 0;
        m->p = g; m->cap = nc;
    }
    memcpy(m->p + m->n, p, k); m->n += k; m->p[m->n] = 0;
    return k;
}
/* B cancels a request the screen is waiting on: the app's hook says whether it was pressed. Asked
 * only on the main thread (threadGetCurrent() == NULL there) -- progress reports from a helper
 * thread during playback must never read the buttons. */
static int (*g_bt_abort)(void);
static int g_bt_cut;
void bt_set_cancel(int (*fn)(void)) { g_bt_abort = fn; }
int  bt_cancelled(void) { return g_bt_cut; }
static int bt_xfer(void *p, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)p; (void)a; (void)b; (void)c; (void)d;
    if (g_bt_abort && g_bt_abort()) { g_bt_cut = 1; return 1; }
    return 0;
}
/* GET (post=1: POST) base+path; body in *out. Returns the HTTP status, -1 when unreachable. */
static long g_req_timeout;               /* seconds for the next bt_req (0 = its quick/normal default) */
void bt_set_timeout(long sec) { g_req_timeout = sec; }
static long bt_req(const char *base, const char *client, const char *path, char **out, int post, int quick) {
    *out = NULL;
    if (!downloader_init()) { snprintf(g_err, sizeof g_err, "Network is not available."); return -1; }
    CURL *e = curl_easy_init(); if (!e) return -1;
    char url[512]; snprintf(url, sizeof url, "%s%s", base, path);
    bt_add_key(url, sizeof url);
    char ch[64]; snprintf(ch, sizeof ch, "X-BigTop-Client: %s", client ? client : "");
    struct curl_slist *hl = curl_slist_append(NULL, ch);
    hl = curl_slist_append(hl, "X-BigTop-Features: groups");   /* a film with extras: one "group" row */
    Mem m = { 0 };
    curl_easy_setopt(e, CURLOPT_URL, url);
    curl_easy_setopt(e, CURLOPT_HTTPHEADER, hl);
    if (post) curl_easy_setopt(e, CURLOPT_POSTFIELDS, "");
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT, quick ? 4L : 8L);
    curl_easy_setopt(e, CURLOPT_TIMEOUT, g_req_timeout > 0 ? g_req_timeout : quick ? 8L : 60L);
    g_req_timeout = 0;
    curl_easy_setopt(e, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_mem);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, &m);
    if (threadGetCurrent() == NULL) {
        g_bt_cut = 0;
        if (g_bt_abort) {
            curl_easy_setopt(e, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(e, CURLOPT_XFERINFOFUNCTION, bt_xfer);
        }
    }
    CURLcode rc = curl_easy_perform(e);
    long code = 0; curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hl); curl_easy_cleanup(e);
    g_last_code = rc == CURLE_OK ? code : -1;
    if (rc == CURLE_ABORTED_BY_CALLBACK && g_bt_cut) {
        snprintf(g_err, sizeof g_err, "Cancelled.");
        free(m.p); return -1;
    }
    if (rc != CURLE_OK) {
        snprintf(g_err, sizeof g_err, "Can't reach Big Top at %s (%s).", base, curl_easy_strerror(rc));
        free(m.p); return -1;
    }
    if (code == 401) snprintf(g_err, sizeof g_err, g_key[0] ? "Big Top didn't accept the access key.\nType it again: Big Top > server > ENTER ADDRESS."
                                                             : "Big Top needs its access key from outside\nthe home: Big Top > server > ENTER ADDRESS.");
    else if (code == 403) snprintf(g_err, sizeof g_err, "Big Top refused: remote access is off.\nTurn it on in Big Top's Settings at home.");
    else if (code == 429) snprintf(g_err, sizeof g_err, "Too many wrong keys: Big Top shut this\nconnection out for 5 minutes.");
    else if (code >= 400 && m.p && m.p[0] && m.p[0] != '<' && m.p[0] != '{')   /* Big Top's own words */
        snprintf(g_err, sizeof g_err, "%.200s", m.p);
    else if (code >= 400) snprintf(g_err, sizeof g_err, "Big Top answered HTTP %ld.", code);
    *out = m.p;
    return code;
}

long bt_call(const BtCfg *c, const char *method, const char *path, const char *body, char **out) {
    *out = NULL;
    if (!downloader_init()) return -1;
    CURL *e = curl_easy_init(); if (!e) return -1;
    char url[512]; snprintf(url, sizeof url, "%s%s", c->url, path);
    bt_add_key(url, sizeof url);
    char ch[64]; snprintf(ch, sizeof ch, "X-BigTop-Client: %s", c->client);
    struct curl_slist *hl = curl_slist_append(NULL, ch);
    if (body) hl = curl_slist_append(hl, "Content-Type: application/json");
    Mem m = { 0 };
    curl_easy_setopt(e, CURLOPT_URL, url);
    curl_easy_setopt(e, CURLOPT_HTTPHEADER, hl);
    if (strcmp(method, "GET")) curl_easy_setopt(e, CURLOPT_CUSTOMREQUEST, method);
    if (body) curl_easy_setopt(e, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT, 4L);
    curl_easy_setopt(e, CURLOPT_TIMEOUT, 6L);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_mem);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, &m);
    if (threadGetCurrent() == NULL) {        /* a screen waits on it: B cancels (as bt_req) */
        g_bt_cut = 0;
        if (g_bt_abort) {
            curl_easy_setopt(e, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(e, CURLOPT_XFERINFOFUNCTION, bt_xfer);
        }
    }
    CURLcode rc = curl_easy_perform(e);
    long code = 0; curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hl); curl_easy_cleanup(e);
    if (rc != CURLE_OK) { free(m.p); return -1; }
    *out = m.p;
    return code;
}

static void js(cJSON *o, const char *k, char *dst, size_t cap) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsString(v) && v->valuestring) snprintf(dst, cap, "%s", v->valuestring);
}
static long long jn(cJSON *o, const char *k) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsNumber(v)) return (long long)v->valuedouble;
    if (cJSON_IsTrue(v)) return 1;
    return 0;
}
static void fill(BtItem *it, cJSON *e) {
    memset(it, 0, sizeof *it);
    js(e, "type", it->type, sizeof it->type); js(e, "id", it->id, sizeof it->id);
    js(e, "title", it->title, sizeof it->title); js(e, "genres", it->genres, sizeof it->genres);
    js(e, "summary", it->summary, sizeof it->summary); js(e, "kind", it->kind, sizeof it->kind);
    it->year = (int)jn(e, "year"); it->runtime = (int)jn(e, "runtime"); it->is3d = (int)jn(e, "is3d");
    it->poster = (int)jn(e, "poster"); it->season = (int)jn(e, "season"); it->episode = (int)jn(e, "episode");
    it->episodes = (int)jn(e, "episodes"); it->seen = (int)jn(e, "seen"); it->watched = (int)jn(e, "watched");
    it->super = (int)jn(e, "super"); it->pos = jn(e, "pos"); it->size = jn(e, "size");
    it->stream = (int)jn(e, "stream"); it->dur = jn(e, "dur"); js(e, "layout", it->layout, sizeof it->layout);
    js(e, "fmt", it->fmt, sizeof it->fmt);
    it->conv3d = (int)jn(e, "conv3d");
    it->live = (int)jn(e, "live");
    it->mouse = (int)jn(e, "mouse"); js(e, "inputToken", it->token, sizeof it->token);
    js(e, "party", it->party, sizeof it->party);
}
static int fill_array(cJSON *arr, BtItem **out, const char *force_type) {
    int n = cJSON_GetArraySize(arr);
    BtItem *v = (BtItem *)calloc((size_t)(n ? n : 1), sizeof(BtItem));
    if (!v) { snprintf(g_err, sizeof g_err, "Not enough memory for the list."); return -1; }
    int i = 0; cJSON *e;
    cJSON_ArrayForEach(e, arr) {
        fill(&v[i], e);
        if (force_type) snprintf(v[i].type, sizeof v[i].type, "%s", force_type);
        i++;
    }
    *out = v;
    return i;
}

int bt_ping(const char *url, BtServer *info) {
    char *body = NULL;
    long code = bt_req(url, "", "/api/server", &body, 0, 1);
    int ok = 0;
    if (code == 200 && body) {
        cJSON *r = cJSON_Parse(body);
        char svc[32] = "";
        if (r) js(r, "service", svc, sizeof svc);
        if (r && !strcmp(svc, "clownsec-bigtop")) {
            ok = 1;
            if (info) {
                memset(info, 0, sizeof *info);
                snprintf(info->url, sizeof info->url, "%s", url);
                js(r, "name", info->name, sizeof info->name); js(r, "id", info->id, sizeof info->id);
                js(r, "version", info->version, sizeof info->version);
                info->conv3d = (int)jn(r, "conv3d");
                info->conv3d_old = (int)jn(r, "conv3dOld"); info->conv3d_new = (int)jn(r, "conv3dNew");
            }
        } else if (code == 200) snprintf(g_err, sizeof g_err, "That address isn't a Big Top server.");
        cJSON_Delete(r);
    }
    free(body);
    return ok;
}

int bt_discover(BtServer *out, int max, int wait_ms) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);   /* the 3DS may not need/know it */
    struct sockaddr_in me; memset(&me, 0, sizeof me);
    me.sin_family = AF_INET; me.sin_port = 0; me.sin_addr.s_addr = INADDR_ANY;
    bind(fd, (struct sockaddr *)&me, sizeof me);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);       /* never a blocking wait */
    static const char q[] = "CLOWNSEC-BIGTOP?";
    struct in_addr ip, mask, bcast;
    struct sockaddr_in to; memset(&to, 0, sizeof to);
    to.sin_family = AF_INET; to.sin_port = htons(BT_DPORT);
    int n = 0;
    u64 end = osGetTime() + (u64)wait_ms, next_send = 0;
    while (osGetTime() < end && n < max) {
        if (osGetTime() >= next_send) {                            /* ask a few times: UDP gets lost */
            if (SOCU_GetIPInfo(&ip, &mask, &bcast) == 0) {
                to.sin_addr = bcast;
                sendto(fd, q, sizeof q - 1, 0, (struct sockaddr *)&to, sizeof to);
            }
            to.sin_addr.s_addr = INADDR_BROADCAST;
            sendto(fd, q, sizeof q - 1, 0, (struct sockaddr *)&to, sizeof to);
            next_send = osGetTime() + 600;
        }
        char buf[512]; struct sockaddr_in from; socklen_t fl = sizeof from;
        int len = recvfrom(fd, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &fl);
        if (len <= 0) { svcSleepThread(20 * 1000 * 1000LL); continue; }
        buf[len] = 0;
        cJSON *r = cJSON_Parse(buf);
        char svc[32] = "";
        if (r) js(r, "service", svc, sizeof svc);
        if (r && !strcmp(svc, "clownsec-bigtop")) {
            BtServer s; memset(&s, 0, sizeof s);
            js(r, "name", s.name, sizeof s.name); js(r, "id", s.id, sizeof s.id);
            js(r, "version", s.version, sizeof s.version);
            int port = (int)jn(r, "port"); if (port <= 0) port = 32500;
            snprintf(s.url, sizeof s.url, "http://%s:%d", inet_ntoa(from.sin_addr), port);
            int dup = 0;
            for (int i = 0; i < n; i++) if (!strcmp(out[i].id, s.id)) dup = 1;
            if (!dup) out[n++] = s;
        }
        cJSON_Delete(r);
    }
    closesocket(fd);
    return n;
}

int bt_libraries(const BtCfg *c, BtItem **out) {
    *out = NULL;
    char *body = NULL;
    long code = bt_req(c->url, c->client, "/api/libraries", &body, 0, 0);
    if (code != 200 || !body) { free(body); return -1; }
    cJSON *r = cJSON_Parse(body); free(body);
    if (!cJSON_IsArray(r)) { cJSON_Delete(r); snprintf(g_err, sizeof g_err, "Big Top sent something unreadable."); return -1; }
    int n = fill_array(r, out, "lib");
    /* the counts, for the row: movies in "episodes", shows in "seen" (fill read neither) */
    int i = 0; cJSON *e;
    cJSON_ArrayForEach(e, r) {
        if (i < n) {
            js(e, "name", (*out)[i].title, sizeof (*out)[i].title);   /* a library sends "name", not "title" */
            (*out)[i].episodes = (int)jn(e, "movies"); (*out)[i].seen = (int)jn(e, "shows");
        }
        i++;
    }
    cJSON_Delete(r);
    return n;
}

/* A list, in pages of BT_PAGE: a big library (thousands of films, each with its summary) was one JSON
 * document of several MB, and its parse tree alone -- ~15 small allocations per film -- ran a New 3DS
 * out of memory ("Not enough memory for the list"). Paged, only one page is ever parsed at once; the
 * items go into one array sized from the server's "total". A server without paging (or a list that
 * isn't paged: a show's seasons) answers everything at once, as before. */
#define BT_PAGE 1000
int bt_list(const BtCfg *c, const char *path, BtItem **out) {
    *out = NULL;
    BtItem *v = NULL; int n = 0, cap = 0, total = -1;
    for (int start = 0; ; ) {
        char p2[400];
        snprintf(p2, sizeof p2, "%s%sstart=%d&size=%d", path, strchr(path, '?') ? "&" : "?", start, BT_PAGE);
        char *body = NULL;
        long code = bt_req(c->url, c->client, p2, &body, 0, 0);
        if (code != 200 || !body) { free(body); free(v); return -1; }
        cJSON *r = cJSON_Parse(body); free(body);
        if (!r) { snprintf(g_err, sizeof g_err, "Big Top sent something unreadable."); free(v); return -1; }
        cJSON *arr = cJSON_GetObjectItemCaseSensitive(r, "items");
        if (!arr) arr = cJSON_GetObjectItemCaseSensitive(r, "seasons");   /* a show: its seasons */
        cJSON *tj = cJSON_GetObjectItemCaseSensitive(r, "total");
        int got = arr ? cJSON_GetArraySize(arr) : 0;
        int paged = cJSON_IsNumber(tj);              /* read now: r is freed below */
        if (total < 0) total = paged ? (int)tj->valuedouble : got;
        if (total < n + got) total = n + got;        /* never smaller than what came */
        if (cap < total) {
            BtItem *nv = (BtItem *)realloc(v, (size_t)(total ? total : 1) * sizeof(BtItem));
            if (!nv) { cJSON_Delete(r); free(v); snprintf(g_err, sizeof g_err, "Not enough memory for the list."); return -1; }
            v = nv; cap = total;
        }
        cJSON *e;
        if (arr) cJSON_ArrayForEach(e, arr) { if (n < cap) fill(&v[n++], e); }
        cJSON_Delete(r);
        /* done: everything came, a page came short, or this server doesn't page (no "total") */
        if (!paged || got == 0 || n >= total || got < BT_PAGE) break;
        start = n;
    }
    if (!v) v = (BtItem *)calloc(1, sizeof(BtItem));
    *out = v;
    return n;
}

int bt_item(const BtCfg *c, const char *id, BtItem *out) {
    char path[96]; snprintf(path, sizeof path, "/api/items/%s", id);
    char *body = NULL;
    long code = bt_req(c->url, c->client, path, &body, 0, 1);
    int ok = 0;
    if (code == 200 && body) {
        cJSON *r = cJSON_Parse(body);
        if (r) { fill(out, r); ok = 1; }
        cJSON_Delete(r);
    }
    free(body);
    return ok;
}

void bt_poster_url(const BtCfg *c, const BtItem *it, int w, int h, char *out, int cap) {
    const char *kind = !strcmp(it->type, "show") ? "shows" : "items";
    char id[40]; snprintf(id, sizeof id, "%s", it->id);
    if (!strcmp(it->type, "season")) {                    /* "<show>/<n>": the show's poster */
        char *sl = strchr(id, '/'); if (sl) *sl = 0;
        kind = "shows";
    }
    snprintf(out, (size_t)cap, "%s/api/%s/%s/poster?w=%d&h=%d", c->url, kind, id, w, h);
    bt_add_key(out, (size_t)cap);
}

void bt_progress(const BtCfg *c, const char *item_id, long long pos_ms, long long dur_ms, const char *state) {
    char path[160], *body = NULL;
    snprintf(path, sizeof path, "/api/items/%s/progress?pos=%lld&dur=%lld&state=%s", item_id, pos_ms, dur_ms, state);
    bt_req(c->url, c->client, path, &body, 1, 1);
    free(body);
}
void bt_watched(const BtCfg *c, const char *item_id, int on) {
    char path[128], *body = NULL;
    snprintf(path, sizeof path, "/api/items/%s/watched?on=%d", item_id, on ? 1 : 0);
    bt_req(c->url, c->client, path, &body, 1, 1);
    free(body);
}

int bt_subs(const BtCfg *c, const char *item_id, BtSub *out, int max) {
    char path[96], *body = NULL;
    snprintf(path, sizeof path, "/api/items/%s/subs", item_id);
    long code = bt_req(c->url, c->client, path, &body, 0, 1);
    if (code != 200 || !body) { free(body); return -1; }
    cJSON *r = cJSON_Parse(body); free(body);
    int n = 0; cJSON *e;
    if (cJSON_IsArray(r)) cJSON_ArrayForEach(e, r) {
        if (n >= max) break;
        BtSub *x = &out[n++]; memset(x, 0, sizeof *x);
        x->n = (int)jn(e, "n"); x->forced = (int)jn(e, "forced");
        js(e, "label", x->label, sizeof x->label); js(e, "ext", x->ext, sizeof x->ext);
    }
    cJSON_Delete(r);
    return n;
}
int bt_sub_download(const BtCfg *c, const char *item_id, int n, const char *dest) {
    char path[112], *body = NULL;
    snprintf(path, sizeof path, "/api/items/%s/subs/%d", item_id, n);
    /* a track inside a big video can take Big Top minutes to read (newer Big Tops answer 503 after a
     * few seconds and keep reading): never hold the film back for it -- 15 s, then without */
    g_req_timeout = 15;
    long code = bt_req(c->url, c->client, path, &body, 0, 0);
    int ok = 0;
    if (code == 200 && body) {
        FILE *f = fopen(dest, "wb");
        if (f) { size_t L = strlen(body); ok = fwrite(body, 1, L, f) == L; fclose(f); }
    }
    free(body);
    return ok;
}

/* ---- playback paths ---- */
static BtCfg g_play_cfg;                 /* the server the last path was made for */
static struct { char id[40]; long long size; } g_sizes[8];
static int g_sizes_next;

void bt_media_path(const BtCfg *c, const BtItem *it, const char *title, char *out, int cap) {
    g_play_cfg = *c;
    int known = 0;
    for (int i = 0; i < 8; i++) if (!strcmp(g_sizes[i].id, it->id)) { g_sizes[i].size = it->size; known = 1; }
    if (!known) {
        snprintf(g_sizes[g_sizes_next].id, sizeof g_sizes[0].id, "%s", it->id);
        g_sizes[g_sizes_next].size = it->size;
        g_sizes_next = (g_sizes_next + 1) % 8;
    }
    /* the title is the path's last part: the player shows it and keys this video's settings by it.
     * '/' would split it, so it goes. */
    char t[100]; snprintf(t, sizeof t, "%s", title && title[0] ? title : it->title);
    /* it also names files on the card (subtitles in moviedata/): nothing FAT can't hold */
    for (char *p = t; *p; p++) if (strchr("/\\:*?\"<>|", *p)) *p = '-';
    snprintf(out, (size_t)cap, "bigtop:/%s/%s/%s.moflex", c->id[0] ? c->id : "server", it->id, t);
}

void bt_path_item(const char *path, char *id, int cap) {
    id[0] = 0;
    if (strncmp(path, "bigtop:/", 8)) return;
    const char *a = strchr(path + 8, '/'); if (!a) return;
    const char *b = strchr(a + 1, '/'); if (!b) return;
    snprintf(id, (size_t)cap, "%.*s", (int)(b - a - 1), a + 1);
}

static struct { int on, fmt; char id[40]; long long dur_ms, start_ms; } g_live;
void bt_live_arm(const char *item_id, int fmt, long long dur_ms, long long start_ms) {
    snprintf(g_live.id, sizeof g_live.id, "%s", item_id);
    g_live.fmt = fmt; g_live.dur_ms = dur_ms; g_live.start_ms = start_ms > 0 ? start_ms : 0;
    g_live.on = 1;
    live_install_hook();
}
char bt_url_extra[64] = "";   /* (the lab: more query options for the live stream, e.g. "&sound=0") */
void bt_live_disarm(void) { g_live.on = 0; }

FILE *bt_open_media(const char *path) {
    char id[40]; bt_path_item(path, id, sizeof id);
    if (!id[0]) return NULL;                         /* not ours: the card */
    if (!g_play_cfg.url[0]) bt_cfg_load(&g_play_cfg);
    if (g_live.on && !strcmp(g_live.id, id)) {      /* encoded as it plays: the live reader */
        int lf = moflex_live_fmt_get();          /* the VIDEO menu's Format choice, if it changed it */
        if (lf >= 0 && lf != g_live.fmt) {
            char key[48]; snprintf(key, sizeof key, "bigtop:%s", id);
            moflex_fmt_save_key(key, lf);           /* remembered for this title */
            g_live.fmt = lf;
        }
        char url[320];
        /* fmt 3 = 2D to 3D: Big Top converts the 2D video and sends a 3D moflex */
        snprintf(url, sizeof url, "%s/api/items/%s/stream.moflex?fmt=%d%s&cursor=%d%s&client=%s",
                 g_play_cfg.url, id, g_live.fmt == 3 ? 0 : g_live.fmt, g_live.fmt == 3 ? "&conv3d=1" : "",
                 mirror_cursor(), bt_url_extra, g_play_cfg.client);
        bt_add_key(url, sizeof url);
        /* start where playback will: the resume point as it is NOW -- after the Resume / Start over
         * prompt, which clears it on Start over (arming with the old point made Start over resume).
         * The same rule as the engine's: past 3 s and not in the last 10 s. */
        long long rp = moflex_resume_get(path), st = 0;
        if (rp > 3000000 && (g_live.dur_ms <= 0 || rp / 1000 < g_live.dur_ms - 10000)) st = rp;
        FILE *f = NULL;
        if (!live_open_dur(url, st, g_live.dur_ms * 1000, &f)) return NULL;
        return f;
    }
    long long size = -1;
    for (int i = 0; i < 8; i++) if (!strcmp(g_sizes[i].id, id) && g_sizes[i].size > 0) size = g_sizes[i].size;
    char url[256]; snprintf(url, sizeof url, "%s/api/items/%s/file", g_play_cfg.url, id);
    bt_add_key(url, sizeof url);
    return httpfile_open(url, size, 0);
}

/* ---- streamed (transcoded) videos ---- */
int bt_tracks(const BtCfg *c, const char *id, BtTracks *t) {
    memset(t, 0, sizeof *t); t->audio_def = -1;
    char path[96]; snprintf(path, sizeof path, "/api/items/%s", id);
    char *body = NULL;
    long code = bt_req(c->url, c->client, path, &body, 0, 1);
    cJSON *r = (code == 200 && body) ? cJSON_Parse(body) : NULL;
    free(body);
    if (!r) return 0;
    js(r, "streamErr", t->err, sizeof t->err);
    cJSON *e;
    cJSON *a = cJSON_GetObjectItemCaseSensitive(r, "audioTracks");
    if (cJSON_IsArray(a)) cJSON_ArrayForEach(e, a) {
        if (t->n_audio >= 8) break;
        int i = t->n_audio++;
        js(e, "lang", t->alang[i], sizeof t->alang[i]); js(e, "name", t->aname[i], sizeof t->aname[i]);
        if (jn(e, "default") && t->audio_def < 0) t->audio_def = i;
    }
    cJSON *b = cJSON_GetObjectItemCaseSensitive(r, "burnSubs");
    if (cJSON_IsArray(b)) cJSON_ArrayForEach(e, b) {
        if (t->n_burn >= 8) break;
        js(e, "name", t->bname[t->n_burn], sizeof t->bname[0]); t->n_burn++;
    }
    cJSON_Delete(r);
    return 1;
}

HttpStream *bt_stream_open(const BtCfg *c, const char *id, long long at_ms, int fmt, int audio, int burn) {
    char url[320];
    /* fmt 3 = 2D to 3D: Big Top converts the 2D video to full side-by-side (drawn as fmt 1) */
    snprintf(url, sizeof url, "%s/api/items/%s/stream.ts?t=%lld&fmt=%d%s&audio=%d&burn=%d&cursor=%d%s&client=%s",
             c->url, id, at_ms > 0 ? at_ms : 0, fmt == 3 ? 1 : fmt, fmt == 3 ? "&conv3d=1" : "", audio, burn,
             mirror_cursor(), mirror_game() ? "&game=1" : "", c->client);
    bt_add_key(url, sizeof url);
    HttpStream *s = hs_open(url, NULL, 2u << 20);
    if (!s) snprintf(g_err, sizeof g_err, "Could not start the stream.");
    return s;
}
