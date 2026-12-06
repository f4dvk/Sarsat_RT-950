/***************************************************************************
 *   Copyright (C) 2026 by Sarsat RT-950 contributors                      *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 3 of the License, or     *
 *   (at your option) any later version.                                   *
 ***************************************************************************/

/*
 * SI4732 of the RT-950 Pro (see si4732_RT950.h). Command set of the Si473x
 * programming guide (Silicon Labs AN332). What the stock firmware V0.27
 * does, read from its code (2026-12-06):
 *   - I2C bit-banged on PB6 / PB7, address 0x11 (0x22 / 0x23);
 *   - entering the radio: PC4 (antenna relay) low, PA6 low 10 ms then high;
 *   - AM: POWER_UP 0x01 0x11 0x05; SSB: POWER_UP 0x01 0x31 0x05, 550 ms,
 *     the 15 832-byte patch sent 8 bytes at a time (CTS awaited before each
 *     line), SSB_MODE (0x0101) = 0x9010 | audio bandwidth, 0x3302 = 0,
 *     0x3103 = 0x7800; volume: 0x4001 = 0 (unmuted), 0x4000 = 63.
 * The SSB patch belongs to Silicon Labs: it is not in this repository nor
 * in the published firmware; tools/rt950_ssb.py copies it from the user's
 * own stock firmware to the end of his firmware image (si4732_patch()).
 */

#include "si4732_RT950.h"
#include <peripherals/gpio.h>
#include <interfaces/delays.h>
#include <string.h>
#include <pthread.h>
#include "pinmap.h"

void radio_rt950HfAudio(bool on);        /* radio_RT950.c */

#define SI_SCL      GPIOB, 6
#define SI_SDA      GPIOB, 7
#define SI_RESET    GPIOA, 6
/* AM / SSB input of the SI4732: the stock firmware sets both high for AM and
 * SSB, both low for FM (0x080106D0); after the radio, PA7 high, PC5 low */
#define SI_AMSEL_A  GPIOA, 7
#define SI_AMSEL_C  GPIOC, 5
#define SI_WR       0x22
#define SI_RD       0x23

static enum si4732_mode cur = SI4732_OFF;
static uint8_t          cur_bw = 0;

/* ------------------------------------------------------------- I2C ---- */
static inline void d5(void) { delayUs(5); }

/* waits of a millisecond or more: the thread sleeps, the others run */
static void msWait(uint32_t ms) { sleepFor(0u, ms); }

static void sdaHigh(void) { gpio_setMode(SI_SDA, INPUT_PULL_UP); }
static void sdaLow(void)  { gpio_setMode(SI_SDA, OUTPUT); gpio_clearPin(SI_SDA); }
static void sclHigh(void) { gpio_setPin(SI_SCL); }
static void sclLow(void)  { gpio_clearPin(SI_SCL); }

static void i2cStart(void)
{
    sdaHigh(); sclHigh(); d5();
    sdaLow();  d5();
    sclLow();  d5();
}

static void i2cStop(void)
{
    sdaLow();  d5();
    sclHigh(); d5();
    sdaHigh(); d5();
}

static bool i2cWrite(uint8_t b)
{
    for(uint8_t i = 0; i < 8; i++)
    {
        if(b & 0x80) sdaHigh(); else sdaLow();
        b <<= 1;
        d5(); sclHigh(); d5(); sclLow();
    }
    sdaHigh(); d5();
    sclHigh(); d5();
    bool ack = (gpio_readPin(SI_SDA) == 0);
    sclLow(); d5();
    return ack;
}

static uint8_t i2cRead(bool ack)
{
    uint8_t v = 0;
    sdaHigh();
    for(uint8_t i = 0; i < 8; i++)
    {
        d5(); sclHigh(); d5();
        v = (uint8_t) ((v << 1) | (gpio_readPin(SI_SDA) ? 1u : 0u));
        sclLow();
    }
    if(ack) sdaLow(); else sdaHigh();
    d5(); sclHigh(); d5(); sclLow();
    sdaHigh();
    return v;
}

/* --------------------------------------------------------- commands ---- */
/* status byte (CTS = bit 7, ERR = bit 6) and the response that follows */
static bool readStatus(uint8_t *st, uint8_t *resp, uint8_t n)
{
    i2cStart();
    if(!i2cWrite(SI_RD)) { i2cStop(); return false; }
    *st = i2cRead(n > 0);
    for(uint8_t k = 0; k < n; k++) resp[k] = i2cRead(k + 1 < n);
    i2cStop();
    return true;
}

static bool waitCts(uint8_t *resp, uint8_t n, uint16_t ms)
{
    uint8_t st = 0;
    for(uint32_t t = 0; t < (uint32_t) ms * 4u; t++)
    {
        if(readStatus(&st, resp, n) && (st & 0x80)) return (st & 0x40) == 0;
        delayUs(250);
    }
    return false;
}

static bool sendRaw(const uint8_t *c, uint8_t n)
{
    i2cStart();
    bool ok = i2cWrite(SI_WR);
    for(uint8_t i = 0; ok && (i < n); i++) ok = i2cWrite(c[i]);
    i2cStop();
    return ok;
}

static bool command(const uint8_t *c, uint8_t n, uint8_t *resp, uint8_t rn)
{
    if(!waitCts(NULL, 0, 300)) return false;
    if(!sendRaw(c, n)) return false;
    return waitCts(resp, rn, 300);
}

static bool setProp(uint16_t prop, uint16_t val)
{
    const uint8_t c[6] = { 0x12, 0x00, (uint8_t) (prop >> 8), (uint8_t) prop,
                           (uint8_t) (val >> 8), (uint8_t) val };
    return command(c, 6, NULL, 0);
}

/* tune or seek complete: GET_INT_STATUS until STCINT (ms at most), then the
 * tune status with INTACK to clear it; *khz: the frequency reached (READFREQ,
 * RESP2-3; FM in 10 kHz units, given back in kHz) */
static bool waitTune(bool fm, uint32_t ms, uint32_t *khz)
{
    for(uint32_t waited = 0; waited <= ms; waited += 5)
    {
        const uint8_t c = 0x14;
        uint8_t st = 0;
        if(!command(&c, 1, NULL, 0)) return false;
        if(readStatus(&st, NULL, 0) && (st & 0x01))
        {
            const uint8_t ack[2] = { (uint8_t) (fm ? 0x22 : 0x42), 0x01 };
            uint8_t r[7];
            if(!command(ack, 2, r, 7)) return false;
            if(khz != NULL)
            {
                uint32_t f = ((uint32_t) r[1] << 8) | r[2];
                *khz = fm ? f * 10u : f;
            }
            return true;
        }
        msWait(5);
    }
    return false;
}

/* --------------------------------------------------------------- patch -- */
extern const uint8_t _etext[], _data[], _edata[];

typedef struct
{
    uint32_t magic;             /* "SSBP" */
    uint16_t len;               /* bytes of patch, a multiple of 8 */
    uint16_t sum;               /* 16-bit sum of the patch bytes */
}
patchHdr_t;
#define PATCH_MAGIC 0x50425353u

const uint8_t *si4732_patch(uint16_t *len)
{
    uintptr_t end = (uintptr_t) _etext + (uintptr_t) (_edata - _data);
    end = (end + 3u) & ~(uintptr_t) 3u;
    const patchHdr_t *h = (const patchHdr_t *) end;
    if((end + sizeof(*h) > 0x08100000u) || (h->magic != PATCH_MAGIC)) return NULL;
    if((h->len == 0) || (h->len % 8u) || (h->len > 20000u)) return NULL;
    const uint8_t *p = (const uint8_t *) (h + 1);
    uint16_t s = 0;
    for(uint16_t i = 0; i < h->len; i++) s = (uint16_t) (s + p[i]);
    if((s != h->sum) || (p[0] != 0x15)) return NULL;
    if(len) *len = h->len;
    return p;
}

static bool loadPatch(void)
{
    uint16_t n = 0;
    const uint8_t *p = si4732_patch(&n);
    if(p == NULL) return false;
    for(uint16_t o = 0; o < n; o += 8)
    {
        if(!waitCts(NULL, 0, 100)) return false;
        if(!sendRaw(p + o, 8)) return false;
    }
    return waitCts(NULL, 0, 300);
}

/* ---------------------------------------------------------------- API ---- */
uint8_t si4732_probe(void)
{
    const uint8_t c = 0x10;                     /* GET_REV */
    uint8_t r[8];
    if(!command(&c, 1, r, 8)) return 0;
    return r[0];
}

static void ioInit(void)
{
    gpio_setMode(SI_SCL, OUTPUT);
    sclHigh();
    sdaHigh();
    gpio_setMode(SI_RESET, OUTPUT);
}

bool si4732_start(enum si4732_mode mode)
{
    if(mode == SI4732_OFF) { si4732_stop(); return true; }
    bool ssb = (mode == SI4732_LSB) || (mode == SI4732_USB);
    if(mode == cur) return true;
    /* LSB <-> USB: the same patch and settings, the sideband goes with the
     * next AM_TUNE_FREQ */
    if(ssb && ((cur == SI4732_LSB) || (cur == SI4732_USB))) { cur = mode; return true; }
    if(ssb && (si4732_patch(NULL) == NULL)) return false;

    ioInit();
    gpio_clearPin(RF_HF_RELAY);                 /* antenna to the SI4732 */
    if(mode == SI4732_FM) { gpio_clearPin(SI_AMSEL_A); gpio_clearPin(SI_AMSEL_C); }
    else                  { gpio_setPin(SI_AMSEL_A);   gpio_setPin(SI_AMSEL_C); }
    gpio_clearPin(SI_RESET);
    msWait(10);
    gpio_setPin(SI_RESET);
    msWait(10);

    uint8_t arg1 = (mode == SI4732_FM) ? 0x10 : (ssb ? 0x31 : 0x11);
    const uint8_t pu[3] = { 0x01, arg1, 0x05 };     /* analog audio out */
    if(!command(pu, 3, NULL, 0)) { cur = SI4732_OFF; return false; }
    msWait(ssb ? 550 : 500);

    if(ssb && !loadPatch()) { si4732_stop(); return false; }

    cur = mode;
    bool ok = true;
    if(mode == SI4732_FM)
        ok = setProp(0x1100, 1);                /* 50 us de-emphasis */
    else if(ssb)
    {
        ok = setProp(0x0101, (uint16_t) (0x9010u | (cur_bw & 0x0Fu))) &&
             setProp(0x3302, 0) && setProp(0x3103, 0x7800);
    }
    else
        ok = setProp(0x3102, cur_bw);           /* AM channel filter */
    ok = ok && setProp(0x4001, 0) && setProp(0x4000, 63);
    radio_rt950HfAudio(true);
    return ok;
}

void si4732_stop(void)
{
    if(cur != SI4732_OFF)
    {
        const uint8_t c = 0x11;                 /* POWER_DOWN */
        (void) command(&c, 1, NULL, 0);
    }
    cur = SI4732_OFF;
    radio_rt950HfAudio(false);
    gpio_clearPin(SI_RESET);
    gpio_clearPin(SI_AMSEL_A);
    gpio_clearPin(SI_AMSEL_C);
}

enum si4732_mode si4732_current(void)
{
    return cur;
}

bool si4732_tune(uint32_t khz)
{
    if(cur == SI4732_FM)
    {
        uint16_t f = (uint16_t) (khz / 10u);    /* 10 kHz units */
        const uint8_t c[5] = { 0x20, 0x00, (uint8_t) (f >> 8), (uint8_t) f, 0x00 };
        return command(c, 5, NULL, 0) && waitTune(true, 1000, NULL);
    }
    if(cur == SI4732_OFF) return false;
    uint8_t a1 = (cur == SI4732_USB) ? 0x80 : ((cur == SI4732_LSB) ? 0x40 : 0x00);
    /* ANTCAP 1, as the stock firmware: the automatic search of the varactor
     * is for a ferrite loopstick, and here the AM input comes from the
     * whip through the LNA path (PA7 / PC5 high) */
    const uint8_t c[6] = { 0x40, a1, (uint8_t) (khz >> 8), (uint8_t) khz, 0x00, 0x01 };
    return command(c, 6, NULL, 0) && waitTune(false, 1000, NULL);
}

bool si4732_seek(bool up, uint32_t loKhz, uint32_t hiKhz, uint16_t stepKhz, uint32_t *khz)
{
    if((cur != SI4732_AM) && (cur != SI4732_FM)) return false;
    bool fm = (cur == SI4732_FM);
    /* FM: band limits and spacing in 10 kHz units; AM in kHz */
    uint16_t div  = fm ? 10u : 1u;
    uint16_t base = fm ? 0x1400 : 0x3400;
    if(!setProp(base, (uint16_t) (loKhz / div)) || !setProp((uint16_t) (base + 1), (uint16_t) (hiKhz / div)) ||
       !setProp((uint16_t) (base + 2), (uint16_t) (stepKhz / div))) return false;
    uint8_t a1 = (uint8_t) ((up ? 0x08 : 0x00) | 0x04);        /* SEEKUP, WRAP */
    bool ok;
    if(fm)
    {
        const uint8_t c[2] = { 0x21, a1 };
        ok = command(c, 2, NULL, 0);
    }
    else
    {
        const uint8_t c[6] = { 0x41, a1, 0x00, 0x00, 0x00, 0x01 };
        ok = command(c, 6, NULL, 0);
    }
    return ok && waitTune(fm, 30000, khz);
}

bool si4732_setBfo(int16_t hz)
{
    if((cur != SI4732_LSB) && (cur != SI4732_USB)) return false;
    return setProp(0x0100, (uint16_t) hz);
}

bool si4732_setVolume(uint8_t vol)
{
    if(cur == SI4732_OFF) return false;
    return setProp(0x4000, (vol > 63) ? 63 : vol);
}

bool si4732_setBandwidth(uint8_t bw)
{
    cur_bw = bw;
    if((cur == SI4732_LSB) || (cur == SI4732_USB))
        return setProp(0x0101, (uint16_t) (0x9010u | (bw & 0x0Fu)));
    if(cur == SI4732_AM)
        return setProp(0x3102, bw);
    return true;
}

static int8_t  lastOff   = 0;
static uint8_t lastValid = 0;

bool si4732_rsq(uint8_t *rssi, uint8_t *snr)
{
    if(cur == SI4732_OFF) return false;
    const uint8_t c[2] = { (uint8_t) ((cur == SI4732_FM) ? 0x23 : 0x43), 0x00 };
    /* FM_RSQ_STATUS / AM_RSQ_STATUS (AN332), the status byte read apart:
     * r[0] = RESP1; RSSI RESP4, SNR RESP5, FREQOFF RESP7 (FM only, signed
     * kHz), VALID bit 0 of RESP2 */
    uint8_t r[7] = { 0 };
    if(!command(c, 2, r, 7)) return false;
    if(rssi) *rssi = r[3];
    if(snr)  *snr  = r[4];
    lastOff   = (cur == SI4732_FM) ? (int8_t) r[6] : 0;
    lastValid = (uint8_t) (r[1] & 0x01u);
    return true;
}

int8_t si4732_freqOffset(bool *valid)
{
    if(valid) *valid = (lastValid != 0);
    return lastOff;
}

/* ------------------------------------------------------------ service ---- */
/*
 * The SI4732 has one owner, this thread: the user interface and the bench
 * console ask for a state (si4732_request), the thread applies what changed
 * and reads the signal quality every 200 ms. Powering up takes 0.5 s, the
 * SSB patch about 1.5 s more: nobody waits for it.
 */
static pthread_mutex_t svcMx   = PTHREAD_MUTEX_INITIALIZER;
static si4732_req_t    want;
static uint32_t        wantSeq = 0;
static si4732_stat_t   stat;
static bool            svcUp   = false;

static void *svcMain(void *arg)
{
    (void) arg;
    si4732_req_t a;                             /* what is applied */
    memset(&a, 0, sizeof(a));
    uint32_t  errSeq = 0;
    bool      err    = false;
    long long rsqAt  = 0;

    for(;;)
    {
        si4732_req_t w;
        uint32_t     seq;
        pthread_mutex_lock(&svcMx);
        w   = want;
        seq = wantSeq;
        pthread_mutex_unlock(&svcMx);

        /* a start that failed is not tried again until the request changes */
        if(err && (seq == errSeq)) { msWait(50); continue; }
        err = false;

        if(!w.on)
        {
            if(cur != SI4732_OFF) si4732_stop();
            pthread_mutex_lock(&svcMx);
            stat.state = SI4732_ST_OFF;
            stat.mode  = SI4732_OFF;
            stat.done  = seq;
            pthread_mutex_unlock(&svcMx);
            a.on = 0;
            msWait(40);
            continue;
        }

        bool force = false;
        if(cur != (enum si4732_mode) w.mode)
        {
            bool ssb = (w.mode == SI4732_LSB) || (w.mode == SI4732_USB);
            bool cold = !(ssb && ((cur == SI4732_LSB) || (cur == SI4732_USB)));
            pthread_mutex_lock(&svcMx);
            if(cold) stat.state = SI4732_ST_BUSY;
            stat.mode = w.mode;
            pthread_mutex_unlock(&svcMx);
            cur_bw = w.bw;
            if(!si4732_start((enum si4732_mode) w.mode))
            {
                pthread_mutex_lock(&svcMx);
                stat.state = SI4732_ST_ERR;
                stat.err   = (ssb && (si4732_patch(NULL) == NULL)) ? SI4732_E_NOPATCH : SI4732_E_NOCHIP;
                pthread_mutex_unlock(&svcMx);
                err    = true;
                errSeq = seq;
                continue;
            }
            force = cold;
            if(!cold) a.khz = 0xFFFFFFFFu;          /* the new sideband: tune again */
        }

        bool changed = force;
        if(force || (w.bw != a.bw))   { (void) si4732_setBandwidth(w.bw); changed = true; }
        if(force || (w.khz != a.khz)) { (void) si4732_tune(w.khz);        changed = true; }
        if(force || (w.bfo != a.bfo)) { (void) si4732_setBfo(w.bfo);      changed = true; }
        if(force || (w.vol != a.vol)) { (void) si4732_setVolume(w.vol);   changed = true; }
        if(w.seekSeq != a.seekSeq)
        {
            uint32_t k = w.khz;
            pthread_mutex_lock(&svcMx);
            stat.state = SI4732_ST_SEEK;
            pthread_mutex_unlock(&svcMx);
            bool ok = si4732_seek(w.seekUp != 0, w.seekLo, w.seekHi, w.seekStep, &k);
            if(!ok) k = w.khz;
            w.khz = k;
            pthread_mutex_lock(&svcMx);
            stat.seekKhz  = k;
            stat.seekDone = w.seekSeq;
            if(want.seekSeq == w.seekSeq) want.khz = k;     /* not tuned back */
            pthread_mutex_unlock(&svcMx);
            changed = true;
        }
        a = w;

        long long now = getTick();
        uint8_t rssi = 0, snr = 0;
        bool    rd   = false;
        if(changed || ((now - rsqAt) >= 200))
        {
            rd    = si4732_rsq(&rssi, &snr);
            rsqAt = now;
        }
        pthread_mutex_lock(&svcMx);
        stat.state = SI4732_ST_ON;
        stat.mode  = (uint8_t) cur;
        stat.err   = 0;
        stat.done  = seq;
        if(rd)
        {
            stat.rssi  = rssi;
            stat.snr   = snr;
            stat.off   = lastOff;
            stat.valid = lastValid;
            stat.rsqSeq++;
        }
        pthread_mutex_unlock(&svcMx);
        msWait(20);
    }
    return NULL;
}

uint32_t si4732_request(const si4732_req_t *r)
{
    pthread_mutex_lock(&svcMx);
    if(memcmp(&want, r, sizeof(want)) != 0)
    {
        want = *r;
        wantSeq++;
    }
    uint32_t seq = wantSeq;
    if(!svcUp && r->on)
    {
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 2048);
        pthread_t th;
        svcUp = (pthread_create(&th, &at, svcMain, NULL) == 0);
    }
    pthread_mutex_unlock(&svcMx);
    return seq;
}

void si4732_getRequest(si4732_req_t *r)
{
    pthread_mutex_lock(&svcMx);
    *r = want;
    pthread_mutex_unlock(&svcMx);
}

void si4732_getStatus(si4732_stat_t *st)
{
    pthread_mutex_lock(&svcMx);
    *st = stat;
    pthread_mutex_unlock(&svcMx);
}
