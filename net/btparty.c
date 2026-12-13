#include "btparty.h"
#include "cJSON.h"
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The party's clock as last read: posMs at local time at_ms (osGetTime), half the trip added. */
static struct {
    LightLock lk;
    int lk_init;
    volatile int on, quit;
    Thread th;
    BtCfg c;
    char code[8];
    int known;                  /* an answer came */
    int ended;                  /* Big Top says it has ended (404) */
    int playing, held;
    long long pos_ms;
    u64 at_ms;
    /* what to send (the thread sends it; newest wins) */
    int send_local, l_playing; long long l_pos_ms;
    int send_wait, wait_now, wait_sent;
    u64 quiet_until;            /* after this 3DS's own change: no corrections until the party has it */
    /* after any seek: the first settled difference is the landing's own error (a moflex lands on a
     * keyframe, up to a few seconds early) -- kept as the baseline, not chased with another seek */
    int measure; long long bias_ms;
    /* catching up (joining, or going to where the party is): this 3DS asks for its stream LEAD ms
     * ahead of the party -- the time it needs to start one -- and then waits, paused, for the party
     * to reach it. The others are not held for it (a hold lasts 15 s at most on Big Top's side, and
     * an Old 3DS's own live encode takes longer than that to start). */
    int catchup; u64 catch_t0;
    int wait_ahead;             /* landed ahead: paused until the party gets here */
    long long lead_ms;
    int play_on_load;           /* this 3DS started the party (paused): it plays once its stream is up */
} P;

#define DRIFT_MS 2500           /* further off than this: go to where the party is */
#define QUIET_MS 2500
#define BIAS_MAX_MS 1000      /* a landing error bigger than this is a real offset: corrected */

static void lock(void)   { if (!P.lk_init) { LightLock_Init(&P.lk); P.lk_init = 1; } LightLock_Lock(&P.lk); }
static void unlock(void) { LightLock_Unlock(&P.lk); }

/* (locked) the party's answer */
static void take(const char *body, u64 sent, u64 got) {
    cJSON *j = cJSON_Parse(body);
    if (!j) return;
    cJSON *v;
    P.playing = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "playing"));
    P.held = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "held"));
    v = cJSON_GetObjectItemCaseSensitive(j, "posMs");
    if (cJSON_IsNumber(v)) {
        P.pos_ms = (long long)v->valuedouble;
        P.at_ms = got - (got - sent) / 2;     /* it was there halfway through the trip */
        P.known = 1;
    }
    cJSON_Delete(j);
}

static long long pos_now(void) {
    if (!P.known) return 0;
    long long p = P.pos_ms;
    if (P.playing && !P.held) p += (long long)(osGetTime() - P.at_ms);
    return p;
}

static void call(const char *method, const char *body) {
    char path[96], *out = NULL;
    snprintf(path, sizeof path, "/app/api/party/%s?client=%s", P.code, P.c.client);
    u64 t0 = osGetTime();
    long code = bt_call(&P.c, method, path, body, &out);
    u64 t1 = osGetTime();
    lock();
    if (code == 404) P.ended = 1;
    else if (code == 200 && out && strcmp(method, "DELETE")) take(out, t0, t1);
    unlock();
    free(out);
}

static void thread(void *a) {
    (void)a;
    u64 next = 0;
    while (!P.quit) {
        char body[160]; body[0] = 0;
        lock();
        if (P.send_local) {
            snprintf(body, sizeof body, "{\"client\":\"%s\",\"playing\":%s,\"posMs\":%lld}",
                     P.c.client, P.l_playing ? "true" : "false", P.l_pos_ms);
            P.send_local = 0;
        } else if (P.send_wait) {
            snprintf(body, sizeof body, "{\"client\":\"%s\",\"waiting\":%s}", P.c.client, P.wait_now ? "true" : "false");
            P.wait_sent = P.wait_now; P.send_wait = 0;
        }
        int ended = P.ended;
        unlock();
        if (ended) break;
        if (body[0]) call("POST", body);
        else if (osGetTime() >= next) { call("GET", NULL); next = osGetTime() + 1000; }
        else svcSleepThread(50 * 1000000LL);
    }
}

/* start a party for this video, paused at pos_ms (this 3DS plays it once its stream is up). Big Top
 * answers with the party's code -- or with the party already watching this title (joined). */
int btp_start(const BtCfg *c, const char *item_id, const char *name, const char *src, long long dur_ms,
              long long pos_ms, char *code, int codecap, int *joined) {
    cJSON *j = cJSON_CreateObject(), *it = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "client", c->client);
    cJSON_AddStringToObject(it, "id", item_id);
    cJSON_AddStringToObject(it, "name", name);
    if (strcmp(src, "2d")) cJSON_AddStringToObject(it, "layout", src);
    cJSON_AddNumberToObject(it, "dur", (double)dur_ms);
    cJSON_AddItemToObject(j, "item", it);
    cJSON_AddStringToObject(j, "src", src);
    cJSON_AddNumberToObject(j, "posMs", (double)pos_ms);
    cJSON_AddBoolToObject(j, "playing", 0);
    char *body = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!body) return 0;
    char *out = NULL;
    long rc = bt_call(c, "POST", "/app/api/party", body, &out);
    free(body);
    int ok = 0;
    if (rc == 200 && out) {
        cJSON *v = cJSON_Parse(out), *id = v ? cJSON_GetObjectItemCaseSensitive(v, "id") : NULL;
        if (cJSON_IsString(id) && id->valuestring[0]) {
            snprintf(code, codecap, "%s", id->valuestring);
            *joined = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(v, "joined"));
            ok = 1;
        }
        cJSON_Delete(v);
    }
    free(out);
    lock(); P.play_on_load = ok && !*joined; unlock();
    return ok;
}

int btp_join(const BtCfg *c, const char *code) {
    btp_leave();
    lock();
    memset(&P.c, 0, sizeof P.c);
    P.c = *c; snprintf(P.code, sizeof P.code, "%s", code);
    P.known = P.ended = P.send_local = P.send_wait = P.wait_now = P.wait_sent = 0;
    P.quiet_until = 0; P.quit = 0; P.measure = 1; P.bias_ms = 0;   /* the start is a seek too */
    /* the start is a catch-up: this 3DS opens its stream ahead of the party and waits there for it */
    P.catchup = 1; P.catch_t0 = osGetTime(); P.wait_ahead = 0;
    if (P.lead_ms <= 0) P.lead_ms = 5000;
    unlock();
    call("GET", NULL);                       /* joined, and where it is */
    if (!P.known || P.ended) return 0;
    P.th = threadCreate(thread, NULL, 24 * 1024, 0x3F, -2, false);
    if (!P.th) return 0;
    P.on = 1;
    return 1;
}

void btp_leave(void) {
    if (!P.on) return;                       /* (btp_join calls this first: a fresh btp_start's flag stays) */
    P.play_on_load = 0;
    P.quit = 1;
    threadJoin(P.th, U64_MAX); threadFree(P.th); P.th = NULL;
    P.on = 0;
    call("DELETE", NULL);
}

int btp_active(void) { return P.on; }

long long btp_pos_ms(void) { lock(); long long p = pos_now(); unlock(); return p; }

void btp_lead_hint(long long ms) { lock(); P.lead_ms = ms; unlock(); }

/* where this 3DS should open its stream: the party's place plus the time it takes to start one
 * (while the party plays; a paused party is met exactly) */
long long btp_target_ms(void) {
    lock();
    long long p = pos_now() + (P.playing && !P.held ? P.lead_ms : 0);
    unlock();
    return p;
}

void btp_local(int playing, long long pos_us) {
    if (!P.on) return;
    lock();
    long long was = pos_now(), jump = pos_us / 1000 - was;
    P.send_local = 1; P.l_playing = playing; P.l_pos_ms = pos_us / 1000;
    /* the clock here until the party answers with it */
    P.playing = playing; P.held = 0; P.pos_ms = pos_us / 1000; P.at_ms = osGetTime();
    P.quiet_until = osGetTime() + QUIET_MS;
    if (jump > 1000 || jump < -1000) { P.measure = 1; P.bias_ms = 0; }   /* a seek: measure its landing */
    unlock();
}

int btp_tick(long long cur_us, int playing, int loading, long long *seek_us, int *play) {
    if (!P.on) return 0;
    int fl = 0;
    lock();
    /* loading holds the others -- but not while catching up: that's this 3DS's own business */
    int hold = loading && !P.catchup;
    if (hold != P.wait_now) {
        P.wait_now = hold; P.send_wait = (hold != P.wait_sent);
        /* loaded: it was most likely this 3DS the party waited for -- going on from the held place
         * now, not pausing again for the second until Big Top says so */
        if (!hold && P.held) { P.held = 0; P.at_ms = osGetTime(); }
    }
    if (P.known && !P.ended && !loading && osGetTime() >= P.quiet_until) {
        int want = P.playing && !P.held;
        long long pp = pos_now(), d = cur_us / 1000 - pp;
        if (P.catchup) {                       /* opened: how long that took sets the next lead */
            P.catchup = 0;
            long long took = (long long)(osGetTime() - P.catch_t0);
            P.lead_ms = took * 5 / 4 + 1000;
            if (P.lead_ms < 2000) P.lead_ms = 2000;
            if (P.lead_ms > 90000) P.lead_ms = 90000;
            P.measure = 0; P.bias_ms = 0;
            if (want && d > 50 && d < P.lead_ms + DRIFT_MS) P.wait_ahead = 1;   /* early: wait for the party here */
            if (P.play_on_load) {              /* this 3DS's party: it starts now, for everyone */
                P.play_on_load = 0;
                P.send_local = 1; P.l_playing = 1; P.l_pos_ms = cur_us / 1000;
                P.playing = 1; P.held = 0; P.pos_ms = cur_us / 1000; P.at_ms = osGetTime();
                P.quiet_until = osGetTime() + QUIET_MS;
                *play = 1; fl |= BTP_PLAY;
                unlock(); return fl;
            }
        }
        if (P.wait_ahead) {
            if (!want || d <= 40) {            /* the party is here (or paused): go on with it */
                P.wait_ahead = 0;
                if (want != playing) { *play = want; fl |= BTP_PLAY; }
            } else if (d > P.lead_ms + DRIFT_MS) {
                P.wait_ahead = 0;              /* the party went back meanwhile: catch up afresh */
            } else if (playing) { *play = 0; fl |= BTP_PLAY; }
            if (P.wait_ahead || (fl & BTP_PLAY)) { unlock(); return fl; }
        }
        if (P.measure) {
            P.measure = 0;
            if (d <= BIAS_MAX_MS && d >= -BIAS_MAX_MS) P.bias_ms = d;
        }
        d -= P.bias_ms;
        if (d > DRIFT_MS || d < -DRIFT_MS) {
            /* to where the party will be once this 3DS has its stream going, landing paused there */
            *seek_us = (pp + (want ? P.lead_ms : 0)) * 1000; *play = 0; fl |= BTP_SEEK;
            P.quiet_until = osGetTime() + QUIET_MS;
            P.catchup = 1; P.catch_t0 = osGetTime();
            P.measure = 1; P.bias_ms = 0;
        } else if (want != playing) {
            *play = want; fl |= BTP_PLAY;
        }
    }
    unlock();
    return fl;
}
