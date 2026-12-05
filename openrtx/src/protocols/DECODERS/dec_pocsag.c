/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * dec_pocsag.c -- pager plug-in. POCSAG: 512 / 1200 / 2400 Bd decoder of the
 * UVLink project (pocsag.c, port of the Portsdown multidec md_pocsag.c).
 * FLEX (flex.c): 1600 / 3200 baud, 2 and 4 levels, listened to at the same
 * time on the same audio. The second line of a card tells the protocol and
 * its rate ("POCSAG 1200", "FLEX 1600/2"). A message repeated by the network
 * (same address and text) updates its card.
 */
#include "protocols/DECODERS/dec_mem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "protocols/DECODERS/decoder.h"
#include "protocols/DECODERS/declog.h"
#include "protocols/DECODERS/pocsag.h"
#include "protocols/DECODERS/flex.h"

static pocsag_t *pg = NULL;
static flex_t   *fx = NULL;       /* optional: POCSAG alone when memory is short */
static dec_dc_t  dc;
static uint32_t  blocks;

static void onMessage(const pocsag_msg_t *m, void *user)
{
    (void) user;
    if(m->partial) return;

    uint32_t key = dec_hash(&m->address, sizeof(m->address), 0);
    key = dec_hash(m->text, strlen(m->text), key);

    declog_entry_t e;
    declog_init(&e, key);
    declog_add(&e, DL_TITLE, "RIC %07lu  F%u", (unsigned long) m->address, m->function);
    declog_add(&e, DL_DIM, "POCSAG %u %s%s", m->baud, m->numeric ? "num" : "alpha",
               m->bad ? "  (errors)" : (m->corrected ? "  (fixed)" : ""));
    if(m->tone_only || (m->text[0] == '\0'))
        declog_add(&e, DL_INFO, "tone only");
    else
        declog_addWrapped(&e, DL_TEXT, m->text);
    declog_push(&e);
}

static void onFlex(const flex_msg_t *m, void *user)
{
    (void) user;
    /* a group enrolment carries no message: the group message follows as a
     * page of its own */
    if(m->type == FLEX_PAGE_INSTRUCTION) return;

    uint32_t key = dec_hash(&m->capcode, sizeof(m->capcode), 0xF1E);
    key = dec_hash(m->text, strlen(m->text), key);

    declog_entry_t e;
    declog_init(&e, key);
    declog_add(&e, DL_TITLE, "CAP %09lu%s", (unsigned long) m->capcode,
               (m->flags & FLEX_F_GROUP) ? " grp" : "");
    declog_add(&e, DL_DIM, "FLEX %u/%u %s%s%s", m->baud, m->levels, flex_page_name(m->type),
               (m->flags & (FLEX_F_MORE | FLEX_F_CONT)) ? " part" : "",
               (m->flags & FLEX_F_BAD) ? " (errors)" : ((m->flags & FLEX_F_FIXED) ? " (fixed)" : ""));
    if((m->type == FLEX_PAGE_TONE) || (m->text[0] == '\0'))
        declog_add(&e, DL_INFO, "tone only");
    else
        declog_addWrapped(&e, DL_TEXT, m->text);
    declog_push(&e);
}

#ifdef PLATFORM_RT950
static float eqA, eqB, eqPx, eqPy;         /* input equaliser, see feed() */
#endif

static bool start(uint32_t rate)
{
    pg = (pocsag_t *) dec_alloc(sizeof(pocsag_t));
    if(pg == NULL) return false;
    pocsag_init(pg, (float) rate, 7, onMessage, NULL);   /* 512 + 1200 + 2400 */
    fx = (flex_t *) dec_alloc(sizeof(flex_t));
    if(fx != NULL) flex_init(fx, (float) rate, onFlex, NULL);
    memset(&dc, 0, sizeof(dc));
    #ifdef PLATFORM_RT950
    /* exp(-2 pi f / rate), to the first order: the rate is 32 kHz */
    eqA  = 1.0f - 6.2831853f * 300.0f / (float) rate;
    eqB  = 1.0f - 6.2831853f * 40.0f  / (float) rate;
    eqPx = 0.0f;
    eqPy = 0.0f;
    #endif
    blocks = 0;
    declog_status(fx ? "POCSAG + FLEX" : "POCSAG (no memory: FLEX)");
    return true;
}

#ifdef PLATFORM_RT950
/*
 * RT-950: the audio reaches the MCU through a high-pass of the board (see
 * OpMode_Decoder.cpp): every bit change comes out as a spike. Its inverse
 * (one stage, 300 Hz, stopped under 40 Hz) gives the bits back for 1200 and
 * 2400 Bd and for FLEX. At 512 Bd the correction of one stage is not enough
 * for bits that long (the response of the board has a second, slower part)
 * and spoils the decoding, while the demodulator reads the spikes as they
 * are: it keeps the uncorrected audio. Checked on the radio with frames at
 * the three speeds (2026-12-05).
 */
static float eqA = 0.0f, eqB = 0.0f, eqPx = 0.0f, eqPy = 0.0f;
#endif

static void feed(const int16_t *adc, size_t n)
{
    if(pg == NULL) return;
    for(size_t i = 0; i < n; i++)
    {
        float v = (float) dec_sample(&dc, adc[i]);
        #ifdef PLATFORM_RT950
        eqPy = eqB * eqPy + v - eqA * eqPx;
        eqPx = v;
        pocsag_sample2(pg, v, eqPy);
        if(fx != NULL) flex_sample(fx, eqPy);
        #else
        pocsag_sample(pg, v);
        if(fx != NULL) flex_sample(fx, v);
        #endif
    }

    if((++blocks % 10) == 0)
    {
        char s[DECLOG_CHARS + 6];
        const char *st = pocsag_synced(pg) ? "POCSAG" :
                         ((fx != NULL) && flex_synced(fx)) ? "FLEX" : "listen";
        snprintf(s, sizeof(s), "%s  P %lu  F %lu", st, (unsigned long) pg->n_msgs,
                 (unsigned long) ((fx != NULL) ? fx->n_msgs : 0));
        declog_status(s);
    }
}

static void stop(void)
{
    if(pg != NULL) pocsag_flush(pg);
    dec_free(pg);
    pg = NULL;
    dec_free(fx);
    fx = NULL;
}

const decoder_t dec_pocsag = { "POCSAG", 32000, start, feed, stop };
