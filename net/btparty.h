/* Watching together on the 3DS: a Big Top party (started in the apps, the browser, VR, or here),
 * followed while this 3DS plays its own stream of the same video. A helper thread asks Big Top
 * for the party's clock about once a second and sends what this 3DS does; the player asks
 * btp_tick each frame what to do. */
#ifndef BTPARTY_H
#define BTPARTY_H

#include "bigtop.h"

/* start a party for this video, paused at pos_ms -- this 3DS starts it playing once its own stream is
 * up. 1 = code[] has its code (*joined: it was a party already watching this title); 0 = failed */
int  btp_start(const BtCfg *c, const char *item_id, const char *name, const char *src, long long dur_ms,
               long long pos_ms, char *code, int codecap, int *joined);
/* join party `code`: 1 = it answered (its place is known), 0 = it has ended / can't be reached */
int  btp_join(const BtCfg *c, const char *code);
void btp_leave(void);                 /* leave it (the others carry on) */
int  btp_active(void);
long long btp_pos_ms(void);           /* where the party is now (an estimate between answers) */
/* where to open this 3DS's stream: the party's place plus how long this 3DS takes to start one
 * (it then waits there, paused, for the party). btp_lead_hint: the first guess, before one is timed */
long long btp_target_ms(void);
void btp_lead_hint(long long ms);

#define BTP_PLAY 1   /* set playing to *play */
#define BTP_SEEK 2   /* go to *seek_us (a new stream there) */
/* each frame: where this 3DS is, whether it plays, whether it is loading (starting / rebuffering:
 * the party waits for it). Answers BTP_* flags. */
int  btp_tick(long long cur_us, int playing, int loading, long long *seek_us, int *play);
/* the viewer here played, paused or seeked: the party's from now on */
void btp_local(int playing, long long pos_us);

#endif
