/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * dec_tone.c -- sub-audio tone meter (user, 22/12/2026): the CTCSS tone or
 * the DCS code of the station received, the frequency actually read and
 * the deviation of the tone.
 *
 * The frequency comes from the sub-audio counter of the BK4829 (registers
 * 0x68, 0x69 / 0x6A: read on the radio, 67.0 Hz of a generator gave 0x0566
 * = 66.93 Hz, steady). The chip gives no level: the deviation is measured
 * here, on the raw discriminator audio of the MCU input, by a correlation
 * at the frequency read, over half a second. That input sits behind the
 * high-pass of the board (two first-order stages near 365 Hz, measured
 * 2026-12-06, see dec_pocsag.c), set here from readings of a generator, undone
 * by its formula. Integer arithmetic only (no FPU library here), and the
 * file is left to the slow part of the flash: the samples are summed four
 * by four first.
 */
#include <stdio.h>
#include <string.h>
#include "protocols/DECODERS/decoder.h"
#include "protocols/DECODERS/declog.h"
#include "core/cps.h"
#include "core/dcs.h"

#define TONE_RATE   8000u
#define TONE_DECIM  4u
#define TONE_FS     (TONE_RATE / TONE_DECIM)        /* 2000 Hz               */
#define TONE_WIN    (TONE_FS / 2u)                  /* half a second         */
/* The low cut seen by this meter, from three readings of the user with a
 * generator at 500 Hz of tone deviation (23/12/2026, levels 5.5 / 24.3 /
 * 84.6 counts at 67.0 / 123.0 / 254.1 Hz): the two first-order stages of
 * the board, set at 400 Hz, and one more stage at 70 Hz. Within 5 % on the
 * three. */
#define HP_POLE_C   40000ll                         /* 400 Hz, 0.01 Hz units */
#define HP_POLE_1   7000ll                          /* 70 Hz                 */
#define TONE_BLK    500u                            /* 250 ms, Hann: see window() */
#define TONE_SCALE  64ull                           /* level: 1/64 of a count */

/*
 * Deviation in Hz = level x TONE_K_NUM / TONE_K_DEN, the level being the
 * amplitude of the tone in ADC counts x 8, high-pass undone. To be set with
 * a generator of known tone deviation; 0: not calibrated, the level is
 * shown as it is.
 */
/* those readings: 500 Hz = 307 counts (x 64) once the low cut is undone */
#define TONE_K_NUM  2545ll
#define TONE_K_DEN  100000ll
/* what a repeater takes: about 10 to 20 % of the channel deviation */
#define TONE_DEV_LO 350
#define TONE_DEV_HI 1000

#ifdef PLATFORM_RT950
bool radio_rt950SubScan(uint16_t *ctc, uint16_t *dh, uint16_t *dl);
#else
static bool radio_rt950SubScan(uint16_t *ctc, uint16_t *dh, uint16_t *dl)
{
    (void) ctc; (void) dh; (void) dl;
    return false;
}
#endif

static const int16_t sinT[64] =
{
    0, 1606, 3196, 4756, 6270, 7723, 9102, 10394, 11585, 12665, 13623, 14449, 15137,
    15679, 16069, 16305, 16384, 16305, 16069, 15679, 15137, 14449, 13623, 12665, 11585,
    10394, 9102, 7723, 6270, 4756, 3196, 1606, 0, -1606, -3196, -4756, -6270, -7723,
    -9102, -10394, -11585, -12665, -13623, -14449, -15137, -15679, -16069, -16305,
    -16384, -16305, -16069, -15679, -15137, -14449, -13623, -12665, -11585, -10394,
    -9102, -7723, -6270, -4756, -3196, -1606
};

static dec_dc_t dc;
static int32_t  dAcc;               /* the four samples being summed        */
static uint8_t  dN;
static uint32_t ph, step;           /* reference of the correlation         */
static int64_t  accI, accQ;
static uint64_t pw;                 /* power of the blocks of this window   */
static uint16_t bN;
static uint8_t  pwN;
static uint32_t rawNow;             /* level of this window, low cut NOT undone */
static uint16_t wN;
static uint32_t fWin;               /* frequency of this window, 0.01 Hz    */

/* what is being heard: 0 nothing, 1 a CTCSS tone, 2 a DCS code */
static uint8_t  curType, curIdx, curRun;
static uint8_t  lostRun;
static bool     pushed;
static uint32_t levSum;
static uint8_t  levN;

static uint32_t isqrt64(uint64_t v)
{
    uint64_t r = 0, b = 1ull << 62;
    while(b > v) b >>= 2;
    while(b != 0)
    {
        if(v >= r + b) { v -= r + b; r = (r >> 1) + b; }
        else r >>= 1;
        b >>= 2;
    }
    return (uint32_t) r;
}

/* the DCS selection (1..104 normal, 105..208 inverted) of a 23-bit word as
 * the chip gives it, at any of its 23 rotations; 0 when it is no code */
static uint8_t dcsOf(uint32_t w)
{
    w &= 0x7FFFFFu;
    for(uint8_t r = 0; r < 23; r++)
    {
        for(uint8_t s = 1; s <= DCS_SEL_MAX; s++)
            if(dcs_codeWord(s) == w) return s;
        w = (w >> 1) | ((w & 1u) << 22);
    }
    return 0;
}

static void say(uint8_t type, uint8_t idx, uint32_t fc, uint32_t lev, bool push)
{
    char s[DECLOG_CHARS + 6];
    declog_entry_t e;
    uint32_t key = dec_hash(&type, 1, 0);
    key = dec_hash(&idx, 1, key);
    declog_init(&e, key);

    if(type == 2)
    {
        char n[8];
        dcs_selName(idx, n, sizeof(n));
        snprintf(s, sizeof(s), "DCS %s", n + 1);
        declog_add(&e, DL_TITLE, "DCS %s", n + 1);
        declog_add(&e, DL_INFO, "code %s", (idx > DCS_CODE_COUNT) ? "inverse" : "normal");
    }
    else
    {
        unsigned tn = ctcss_tone[idx];
        int32_t  d  = (int32_t) fc - (int32_t) tn * 10;
        declog_add(&e, DL_TITLE, "CTCSS %u.%u Hz", tn / 10u, tn % 10u);
        declog_add(&e, DL_POS, "lu %lu.%02lu Hz  (%c%ld.%02ld)", (unsigned long) (fc / 100u),
                   (unsigned long) (fc % 100u), (d < 0) ? '-' : '+',
                   (long) (((d < 0) ? -d : d) / 100), (long) (((d < 0) ? -d : d) % 100));
        if(TONE_K_NUM != 0)
        {
            uint32_t dev = (uint32_t) (((int64_t) lev * TONE_K_NUM) / TONE_K_DEN);
            bool     ok  = (dev >= TONE_DEV_LO) && (dev <= TONE_DEV_HI);
            declog_add(&e, ok ? DL_METEO : DL_WARN, "exc %lu.%02lu kHz  %s",
                       (unsigned long) (dev / 1000u), (unsigned long) ((dev % 1000u) / 10u),
                       ok ? "OK" : ((dev < TONE_DEV_LO) ? "KO faible" : "KO fort"));
            declog_add(&e, DL_DIM, "niveau brut %lu", (unsigned long) rawNow);
            snprintf(s, sizeof(s), "%u.%u lu %lu.%02lu e%lu.%02lu", tn / 10u, tn % 10u,
                     (unsigned long) (fc / 100u), (unsigned long) (fc % 100u),
                     (unsigned long) (dev / 1000u), (unsigned long) ((dev % 1000u) / 10u));
        }
        else
        {
            declog_add(&e, DL_DIM, "niveau %lu", (unsigned long) lev);
            snprintf(s, sizeof(s), "%u.%u lu %lu.%02lu n%lu", tn / 10u, tn % 10u,
                     (unsigned long) (fc / 100u), (unsigned long) (fc % 100u),
                     (unsigned long) lev);
        }
    }
    declog_status(s);
    if(push) declog_push(&e);
}

/* every half second: what the chip reads, and the level of this window */
static void window(void)
{
    uint32_t amp = 0;
    if(fWin != 0)
    {
        /* two blocks of 250 ms under a Hann window, added in power. The
         * frequency read by the chip may be 1 Hz off, which a plain
         * correlation over the half second does not stand (254.1 Hz read 7
         * times too low, user 23/12/2026); plain blocks of 100 ms let in
         * what is beside the tone (67 Hz read 19 times too high, same day:
         * the 50 Hz of the mains, likely). The window: 3 % lost at 1 Hz,
         * 40 dB down at 17 Hz. Its gain of 1/2 is in the 4 below. */
        uint64_t m = (pwN != 0) ? (pw / pwN) : 0;
        amp = (uint32_t) ((4ull * TONE_SCALE * isqrt64(m)) / TONE_BLK);
        rawNow = amp;
        int64_t f2 = (int64_t) fWin * fWin;
        amp = (uint32_t) (((int64_t) amp * (f2 + HP_POLE_C * HP_POLE_C)) / f2);
        amp = (uint32_t) (((uint64_t) amp * isqrt64((uint64_t) (f2 + HP_POLE_1 * HP_POLE_1))) / fWin);
    }
    else rawNow = 0;
    accI = accQ = 0;
    pw = 0; pwN = 0; bN = 0;

    uint16_t r68 = 0x8000, r69 = 0x8000, r6a = 0;
    uint8_t  type = 0, idx = 0;
    uint32_t fc = 0;
    if(radio_rt950SubScan(&r68, &r69, &r6a))
    {
        if((r69 & 0x8000u) == 0)
        {
            idx = dcsOf(((uint32_t) (r69 & 0x0FFFu) << 12) | (r6a & 0x0FFFu));
            if(idx != 0) type = 2;
        }
        if((type == 0) && ((r68 & 0x8000u) == 0))
        {
            /* 1 / 20.64888 Hz per count */
            fc = ((uint32_t) (r68 & 0x1FFFu) * 4843u) / 1000u;
            if((fc >= 6000u) && (fc <= 26000u))
            {
                uint32_t best = 0xFFFFFFFFu;
                for(uint8_t k = 0; k < CTCSS_FREQ_NUM; k++)
                {
                    uint32_t t = (uint32_t) ctcss_tone[k] * 10u;
                    uint32_t d = (t > fc) ? (t - fc) : (fc - t);
                    if(d < best) { best = d; idx = k; }
                }
                type = 1;
            }
        }
    }

    /* the next window correlates at the frequency just read */
    bool sameF = (fc != 0) && (fWin != 0) &&
                 (((fc > fWin) ? (fc - fWin) : (fWin - fc)) <= 30u);
    fWin = (type == 1) ? fc : 0;
    step = (uint32_t) (((uint64_t) fWin * 4294967296ull) / ((uint64_t) TONE_FS * 100u));
    ph   = 0;

    if(type == 0)
    {
        if(lostRun < 255) lostRun++;
        if(lostRun == 2)
        {
            curType = 0;
            curRun  = 0;
            pushed  = false;
            declog_status("en ecoute");
        }
        return;
    }
    lostRun = 0;
    if((type != curType) || (idx != curIdx))
    {
        curType = type;
        curIdx  = idx;
        curRun  = 0;
        pushed  = false;
        levSum  = 0;
        levN    = 0;
    }
    if(curRun < 255) curRun++;
    if((type == 1) && sameF && (levN < 8)) { levSum += amp; levN++; }
    uint32_t lev = (levN != 0) ? (levSum / levN) : 0;

    /* a card once it is sure: the same reading three times, with two
     * levels for a tone; then the line of the status alone follows it */
    bool sure = (curRun >= 3) && ((type == 2) || (levN >= 2));
    say(type, idx, fc, (type == 1 && sameF) ? amp : lev, false);
    if(sure && !pushed)
    {
        pushed = true;
        say(type, idx, fc, lev, true);
    }
}

static bool start(uint32_t rate)
{
    (void) rate;
    memset(&dc, 0, sizeof(dc));
    dAcc = 0; dN = 0; ph = 0; step = 0; accI = accQ = 0; wN = 0; fWin = 0;
    pw = 0; pwN = 0; bN = 0; rawNow = 0;
    curType = curIdx = curRun = 0;
    lostRun = 2;
    pushed  = false;
    levSum  = 0; levN = 0;
    declog_status("en ecoute");
    return true;
}

static void feed(const int16_t *adc, size_t n)
{
    for(size_t i = 0; i < n; i++)
    {
        dAcc += dec_sample(&dc, adc[i]);
        if(++dN < TONE_DECIM) continue;
        int32_t s = dAcc / (int32_t) TONE_DECIM;
        dAcc = 0;
        dN   = 0;
        if(step != 0)
        {
            uint8_t k = (uint8_t) (ph >> 26);
            /* Hann, 0..32768: 16384 - cos, the table read between its points */
            uint32_t wp = ((uint32_t) bN << 16) / TONE_BLK * 64u;       /* 16.16 turns x 64 */
            uint8_t  wi = (uint8_t) ((wp >> 16) & 63u);
            int32_t  wf = (int32_t) (wp & 0xFFFFu);
            int32_t  c0 = sinT[(wi + 16u) & 63u], c1 = sinT[(wi + 17u) & 63u];
            int32_t  w  = 16384 - (c0 + (((c1 - c0) * wf) >> 16));
            int64_t  sw = (int64_t) s * w;
            accI += (sw * sinT[(k + 16u) & 63u]) >> 15;
            accQ += (sw * sinT[k]) >> 15;
            ph   += step;
            if(++bN >= TONE_BLK)
            {
                int64_t bi = accI >> 14, bq = accQ >> 14;
                pw += (uint64_t) (bi * bi) + (uint64_t) (bq * bq);
                pwN++;
                accI = accQ = 0;
                bN = 0;
            }
        }
        if(++wN >= TONE_WIN)
        {
            wN = 0;
            window();
        }
    }
}

static void stop(void)
{
}

const decoder_t dec_tone = { "TONE", TONE_RATE, start, feed, stop };
