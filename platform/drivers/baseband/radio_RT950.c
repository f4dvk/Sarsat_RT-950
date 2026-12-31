/***************************************************************************
 *   Radio driver for the Radtel RT-950 Pro: two BK4829 transceivers.      *
 *                                                                         *
 *   The BK4829 answers to the BK4819 register set (it reads 0x4829 from   *
 *   register 0). Chip A works the VHF band (below 280 MHz), chip B the    *
 *   UHF band and the HF segment (below 70 MHz, through the antenna relay  *
 *   PC4); one RF path is enabled at a time (pinmap.h). The bus, the       *
 *   start-up register table and the paths come from nicAI950, a firmware  *
 *   that received and transmitted on this radio (radio.c, registers       *
 *   captured from the stock firmware).                                    *
 *                                                                         *
 *   Reception follows the RD-55 driver (same register set): audio filters *
 *   per decoder, raw discriminator for the FSK decoders, AM with the AM   *
 *   fix, squelch on the glitch count, look at the APRS channel. The       *
 *   received audio reaches the MCU on PA2 (adc_stream_RT950.cpp), the     *
 *   input of the stock APRS demodulator.                                  *
 *                                                                         *
 *   Transmission: see radio_enableTx (RT950_TX_ENABLE, hwconfig.h).       *
 *                                                                         *
 *   SPDX-License-Identifier: GPL-3.0-or-later                             *
 ***************************************************************************/

#include <interfaces/radio.h>
#include <interfaces/delays.h>
#include <peripherals/gpio.h>
#include <hwconfig.h>
#include <pthread.h>
#include <string.h>
#include "core/settings.h"
#include "core/dcs.h"
#include "rtx/decoders.h"
#include "protocols/DECODERS/aprs_tx.h"

#define DEC_AF_BASE 0xB230      /* register 0x48 of the decoders: Gain2 = 35 */
#define FM_AF_DAC   0x05        /* FM listening: DAC gain of 0x48 (Gain2 59), see setBandwidth */

#define CHIP_A  0               /* VHF            */
#define CHIP_B  1               /* UHF and HF     */

#define VHF_TOP 280000000u      /* chip A below   */
#define HF_TOP   70000000u      /* relay below    */

static const rtxStatus_t *config;
static enum opstatus      radioStatus = OFF;
static bool               ready       = false;
static volatile bool      hfHold      = false; /* SI4732 heard, see radio_rt950HfAudio */
static bool               chipOk[2]   = { false, false };
static uint8_t            cur         = CHIP_A;     /* chip in use */
static int8_t             pathOn      = -1;         /* 0 VHF, 1 UHF, 2 HF, -1 none */
static enum opmode        opMode      = OPMODE_FM;
/* A decoder kept on the VFO in use (Display -> VfoDec) and the main chip
 * looking at another VFO: that one is received as in FM -- speech filters,
 * FM demodulator even when the decoder is in AM (ACARS), its own CTCSS. The
 * profile is some twenty register writes, about 2 ms, at the start of the
 * look and again on the way back (user, 19/12/2026). */
static bool               lookFm      = false;
/* the main chip looks at a watched VFO whose modulation is not the one of
 * the VFO in use (29/12/2026: the watch with VFOs in AM): -1 as the VFO in
 * use, 0 FM, 1 AM -- see amRx() and mainStep */
static int8_t             lookAm      = -1;
static bool               othIsAm     = false;  /* the other chip: see othAm */
static enum opmode rxMode(void) { return lookFm ? OPMODE_FM : opMode; }
static uint16_t           gainIdle    = 0x03BE;
static uint16_t           fmReg3D     = 0;
static uint16_t           fmReg73     = 0;
static uint16_t           fmReg42     = 0;     /* values of the chip out of reset */
static uint16_t           fmReg28     = 0;
static pthread_mutex_t    busMutex    = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------------------
 * Three-wire bus, shared by both chips
 * --------------------------------------------------------------------- */

/*
 * Read alignment of each chip: the data line of the radio settles slowly,
 * nicAI950 samples it before the first falling clock edge and after each
 * one, and finds on register 0 (0x4829) which sixteen of the seventeen
 * samples hold the value.
 */
enum { ALIGN_UNKNOWN = 0, ALIGN_BEFORE, ALIGN_AFTER };
static uint8_t align[2] = { ALIGN_UNKNOWN, ALIGN_UNKNOWN };

static inline void csLow(uint8_t chip)
{
    if(chip == CHIP_A) gpio_clearPin(BK_CS_A);
    else               gpio_clearPin(BK_CS_B);
}

static inline void csHigh(uint8_t chip)
{
    if(chip == CHIP_A) gpio_setPin(BK_CS_A);
    else               gpio_setPin(BK_CS_B);
}

/* MSB first; the data changes with the clock low, the chip takes it on the
 * rising edge; the clock stays high after the last bit */
static void shiftOut(uint32_t value, uint8_t bits)
{
    for(uint32_t m = 1u << (bits - 1); m != 0; m >>= 1)
    {
        gpio_clearPin(BK_CLK);
        if(value & m) gpio_setPin(BK_DAT);
        else          gpio_clearPin(BK_DAT);
        delayUs(1);
        gpio_setPin(BK_CLK);
        delayUs(1);
    }
}

/* the Tone1 AFSK of the APRS frames (below) writes the chip from the TMR5
 * interrupt: a transfer of a thread is never cut by it, the interrupt
 * waits for its end (at most one transfer, ~55 us of a write) */
#define BUS_IRQ_OFF()  NVIC_DisableIRQ(TIM5_IRQn)
#define BUS_IRQ_ON()   NVIC_EnableIRQ(TIM5_IRQn)

/* one register write, no lock: the threads go through bkWrite() */
static void bkWriteRaw(uint8_t chip, uint8_t reg, uint16_t value)
{
    gpio_clearPin(BK_CLK);
    csLow(chip);
    shiftOut(((uint32_t) reg << 16) | value, 24);
    gpio_clearPin(BK_CLK);
    csHigh(chip);
    delayUs(1);
}

static void bkWrite(uint8_t chip, uint8_t reg, uint16_t value)
{
    if(hfHold && (reg == 0x47)) value = 0x6042;    /* AF muted: SI4732 heard */
    pthread_mutex_lock(&busMutex);
    BUS_IRQ_OFF();
    bkWriteRaw(chip, reg, value);
    BUS_IRQ_ON();
    pthread_mutex_unlock(&busMutex);
}

static uint32_t bkSamples(uint8_t chip, uint8_t reg)
{
    const unsigned half = 5;

    pthread_mutex_lock(&busMutex);
    BUS_IRQ_OFF();
    gpio_clearPin(BK_CLK);
    csLow(chip);
    delayUs(1);
    shiftOut(0x80u | reg, 8);
    gpio_setMode(BK_DAT, INPUT_PULL_UP);
    delayUs(half);
    uint32_t s = gpio_readPin(BK_DAT);
    for(uint8_t i = 0; i < 16; i++)
    {
        gpio_clearPin(BK_CLK);
        delayUs((i == 0) ? 2 * half : half);
        s = (s << 1) | gpio_readPin(BK_DAT);
        if(i != 15)
        {
            gpio_setPin(BK_CLK);
            delayUs(half);
        }
    }
    csHigh(chip);
    delayUs(half);
    gpio_setMode(BK_DAT, OUTPUT);
    BUS_IRQ_ON();
    pthread_mutex_unlock(&busMutex);

    return s;
}

static void bkFindAlign(uint8_t chip)
{
    uint32_t s = bkSamples(chip, 0x00);
    align[chip] = ALIGN_UNKNOWN;
    if((uint16_t) s == 0x4829u)       align[chip] = ALIGN_AFTER;
    else if((s >> 1) == 0x4829u)      align[chip] = ALIGN_BEFORE;
}

static uint16_t bkRead(uint8_t chip, uint8_t reg)
{
    if(align[chip] == ALIGN_UNKNOWN) return 0xFFFF;
    uint32_t s = bkSamples(chip, reg);
    return (uint16_t) ((align[chip] == ALIGN_BEFORE) ? (s >> 1) : s);
}

/* the chip in use */
static void     writeReg(uint8_t reg, uint16_t value) { bkWrite(cur, reg, value); }
static uint16_t readReg(uint8_t reg)                  { return bkRead(cur, reg); }

/* ------------------------------------------------------------------------
 * Chips and RF paths
 * --------------------------------------------------------------------- */

static void pathsOff(void)
{
    gpio_clearPin(RF_VHF_RX);
    gpio_clearPin(RF_VHF_TX);
    gpio_clearPin(RF_UHF_RX);
    gpio_clearPin(RF_UHF_TX);
    gpio_clearPin(RF_HF_RX);
    gpio_clearPin(RF_HF_TX);
    pathOn = -1;
}

static bool     relayHf      = false;
static long long relayChange = 0;

/* The relay is given 150 ms between two changes and 20 ms to settle */
static void setRelay(bool hf)
{
    if(relayHf == hf) return;
    long long el = getTick() - relayChange;
    if(el < 150) delayMs((unsigned) (150 - el));
    if(hf) gpio_setPin(RF_HF_RELAY);
    else   gpio_clearPin(RF_HF_RELAY);
    relayHf     = hf;
    relayChange = getTick();
    delayMs(20);
}

/* Below hfTop the relay sends the antenna to the HF path, received by chip B
 * (as the stock firmware, nicAI950 select_path: chip A is only for 70-280
 * MHz). hfTop can be moved from the console (bench, pseudo-register 0xF2) to
 * compare the two paths between 70 and 108 MHz. */
static uint32_t hfTop = HF_TOP;

/* Bench (console, pseudo-register 0xF3): chip and path forced for every
 * frequency, 0x01cp (c chip 0 A / 1 B, p path 0 VHF / 1 UHF / 2 HF), 0 =
 * as the frequency says. Not kept; dropped by a transmission. */
static uint16_t forceSel = 0;

/* Bench (console, pseudo-register 0xF4): receive pins of the UHF and HF
 * paths as the stock firmware V0.27 (0x0801CE68: >= 300 MHz PE13, 18-64 MHz
 * PE12, nicAI950 has them the other way round). 0 = as nicAI950. */
static bool rxSwap = false;

static void uhfRxPin(bool on)
{
    if(rxSwap) { if(on) gpio_setPin(RF_HF_RX);  else gpio_clearPin(RF_HF_RX);  }
    else       { if(on) gpio_setPin(RF_UHF_RX); else gpio_clearPin(RF_UHF_RX); }
}

static void hfRxPin(bool on)
{
    if(rxSwap) { if(on) gpio_setPin(RF_UHF_RX); else gpio_clearPin(RF_UHF_RX); }
    else       { if(on) gpio_setPin(RF_HF_RX);  else gpio_clearPin(RF_HF_RX);  }
}

static uint8_t chipFor(freq_t f)
{
    if(forceSel) return (uint8_t) ((forceSel >> 4) & 1);
    return ((f < hfTop) || (f >= VHF_TOP)) ? CHIP_B : CHIP_A;
}
static int8_t  pathFor(freq_t f)
{
    if(forceSel) return (int8_t) (((forceSel & 3) == 3) ? 2 : (forceSel & 3));
    return (f < hfTop) ? 2 : ((f < VHF_TOP) ? 0 : 1);
}

/*
 * Second receiver and watch (2026-12-06). Each band has its own chip (A:
 * VHF, B: UHF and HF): the VFO in use (X) is received by the chip of its
 * band, the "main" chip. When a VFO is chosen for APRS (Modes -> AprsVFO),
 * the APRS frequency (P) and the other VFO(s) (Y) are watched too, each by
 * the chip of its band:
 *   - a chip with one frequency stays on it;
 *   - a chip with several takes turns, 100 ms each, as the full watch of the
 *     F4HWN firmware of the UV-K5 (App/app/app.c, App/misc.c: 100 ms a
 *     toggle, 1 s after a signal, 4.2 s after a transmission); on the main
 *     chip X comes back every other slot, it has the priority;
 *   - a VFO with a signal (squelch open there) keeps its chip until 1 s
 *     after the end of the signal; a carrier on P keeps it until 300 ms
 *     after (the end of the frame).
 * The audio outputs of the two chips are summed on the MCU input and on the
 * speaker (measured 2026-12-05), so one of them is heard at a time: the VFO
 * with a signal (speaker on), else the chip on P (decoder only, speaker
 * off). The squelch of OpMode_FM sees the noise of the VFO heard
 * (radio_getNoise): of X on the main chip, of a Y held, closed during the
 * looks and on P. Each Y keeps its OWN tone squelch: its CTCSS / DCS is
 * programmed on the chip while it is looked at, and radio_rt950ToneOn()
 * tells OpMode_FM whether the VFO heard asks for one at all (before
 * 2026-12-16 the CTCSS of X was applied to every frequency: a Y without
 * CTCSS stayed mute, and X with one was heard without its tone whenever
 * another VFO was in use). The bandwidth and the mode of a Y are still
 * those of X, and the APRS frequency stays on carrier squelch.
 */
static long long scHitT = 0;         /* the scan confirmed a carrier */
#define W_VFO      1
#define W_APRS     2
#define W_SLOT     100          /* a look, ms                           */
#define W_SARGAP   3000         /* SARSAT on the VFO in use: on it between two looks */
#define W_SETTLE   60           /* from the tuning to the first reading */
#define W_HOLD     1000         /* a VFO after the end of its signal    */
#define W_AHOLD    300          /* P after the end of its carrier       */
#define W_AFTERTX  4200         /* no watch after a transmission        */

typedef struct { freq_t hz; uint8_t role; uint16_t tone; uint8_t dcs; uint8_t am; } wMem_t;

static bool amRx(void);

static volatile freq_t   wWant[3] = { 0, 0, 0 };   /* UI: P, Y, Y (0: none) */
static volatile uint16_t wWantTone[3] = { 0, 0, 0 };  /* their CTCSS, 0.1 Hz  */
static volatile uint8_t  wWantDcs[3]  = { 0, 0, 0 };  /* their DCS selection  */
static volatile uint8_t  wWantAm[3]   = { 0, 0, 0 };  /* in AM (never P)      */
static volatile uint32_t wWantSeq = 1;
static uint32_t          wSeq     = 0;             /* applied               */
static wMem_t            wMain[2], wOth[2];        /* besides X: main chip, other chip */
static uint8_t           wMainN = 0, wOthN = 0;
static int8_t            mAt = -1;                 /* main chip: -1 on X, else a member */
/* the last VFO member looked at and found quiet, with a count: the scan of
 * the memory channels on a VFO that is not in use (ui.c) moves on with it */
static volatile freq_t   lkHz  = 0;
static volatile uint32_t lkSeq = 0;
static bool              mHold = false;            /* ...held by its signal */
static uint8_t           mNext = 0;
static long long         mT = 0, mQ = -100000;     /* arrived, last busy    */
static int8_t            oAt = -1;                 /* other chip: its member, -1 asleep */
static bool              oHold = false;
static uint8_t           oNext = 0;
static long long         oT = 0, oQ = 0;
static long long         txEnd = -100000;
static int8_t            src = 0;                  /* heard: 0 X, 1 a member of the
                                                    * main chip, 2 the other chip,
                                                    * -1 nothing for the speaker */
static bool            secOn   = false; /* the other chip is receiving        */
/* the scan of the memory channels (scanStep): the main chip is away from the
 * VFO in use, on a channel whose carrier is being confirmed */
static bool            scAway  = false;
static uint32_t        wEpoch  = 0;     /* bumps when the watch is set again  */
static freq_t          secHz   = 0;     /* its frequency                      */
static bool            afOpen  = false; /* speaker on: squelch of OpMode_FM open */
/* The SI4732 is heard (si4732_RT950.c): its audio reaches the speaker through
 * the shared amplifier (PB8 and PE4 high, PE1 low), the BK4829s keep
 * receiving with their AF output muted, and the squelch no longer switches
 * the amplifier (FerriteFW notes; 2026-12-06) */
static uint16_t afSelect(void);
static void     applyAf(void);

void radio_rt950HfAudio(bool on)
{
    hfHold = on;
    /* the watch set again by the rtx thread (radio_getRssi): none while the
     * SI4732 is heard -- a chip retuned every 100 ms clicked in the speaker
     * through the shared amplifier (user, 2026-12-07) -- and back after */
    wWantSeq++;
    if(on)
    {
        if(ready)
        {
            bkWrite(CHIP_A, 0x47, 0x6042);
            bkWrite(CHIP_B, 0x47, 0x6042);
        }
        gpio_setPin(AUDIO_MIC_SEL);
        gpio_clearPin(AUDIO_MUTE);
        gpio_setPin(AUDIO_AMP_PWR);
    }
    else
    {
        if(ready && (radioStatus == RX)) applyAf();
        if(afOpen) gpio_setPin(AUDIO_AMP_PWR);
        else       gpio_clearPin(AUDIO_AMP_PWR);
    }
}

static freq_t calFreq(freq_t f);

/* CTCSS / DCS detection, as nicAI950 sets it up (level 0x46), on one chip:
 * the main one for the VFO heard there, the other one for its own VFO */
static uint8_t subMode = 0;         // 0 none, 1 CTCSS, 2 DCS normal, 3 DCS inverted
static uint8_t othSub  = 0;         // the same, on the other chip

static void setSubAudioOn(uint8_t chip, uint16_t tone, uint8_t dcs, uint8_t *mode)
{
    if(dcs_selValid(dcs))
    {
        bool     inv  = (dcs > DCS_CODE_COUNT);
        uint32_t word = dcs_codeWord(inv ? (uint8_t) (dcs - DCS_CODE_COUNT) : dcs);
        bkWrite(chip, 0x07, 0x4AD7);
        bkWrite(chip, 0x08, (uint16_t) (word & 0x0FFF));
        bkWrite(chip, 0x08, (uint16_t) (0x8000 | ((word >> 12) & 0x0FFF)));
        bkWrite(chip, 0x51, 0x0046);
        *mode = inv ? 3 : 2;
    }
    else if((dcs == 0) && (tone != 0))
    {
        uint32_t word = ((uint32_t) tone * 2064888u + 500000u) / 1000000u;
        bkWrite(chip, 0x07, (uint16_t) (word & 0x1FFF));
        bkWrite(chip, 0x07, 0x21CD);
        bkWrite(chip, 0x51, 0x1046);
        *mode = 1;
    }
    else
    {
        bkWrite(chip, 0x51, 0x0000);
        *mode = 0;
    }
}

static void setSubAudio(uint16_t tone, uint8_t dcs)
{
    setSubAudioOn(cur, tone, dcs, &subMode);
}

/* The tone meter (dec_tone.c) reads the sub-audio counter with no tone set:
 * the sub-audio filter of the chip follows the CTC1 word of register 0x07
 * (REG_51 bit 8 at 0: automatic bandwidth), left by the last tone squelch --
 * a 254.1 Hz tone was not read at all while 67 and 123 Hz were (user,
 * 23/12/2026). The word of 260 Hz: the filter at its widest. */
static void toneMeterSub(void) __attribute__((section(".coldtext"), noinline));

/* a frequency the watch can take: not on the HF path (the relay), on a
 * chip that answered */
static bool wOk(freq_t f)
{
    return (f != 0) && (pathFor(f) != 2) && chipOk[chipFor(f)];
}

/* UI thread: the frequencies watched beside the VFO in use: the APRS one
 * (0: none, or it is the VFO in use) and the other VFOs (0: none); true
 * when the APRS frequency is in the watch. Applied by the rtx thread
 * (radio_getRssi, radio_enableRx). */
bool radio_rt950Watch(freq_t aprs, freq_t y1, freq_t y2, freq_t mainHz,
                      const uint16_t yTone[2], const uint8_t yDcs[2], const uint8_t yAm[2])
{
    uint8_t  am[3]   = { 0, (uint8_t) ((yAm && yAm[0]) ? 1 : 0), (uint8_t) ((yAm && yAm[1]) ? 1 : 0) };
    /* the APRS frequency is listened to on carrier squelch: every frame
     * must reach the decoder */
    uint16_t tone[3] = { 0, yTone ? yTone[0] : 0, yTone ? yTone[1] : 0 };
    uint8_t  dcs[3]  = { 0, yDcs  ? yDcs[0]  : 0, yDcs  ? yDcs[1]  : 0 };
    if((wWant[0] != aprs) || (wWant[1] != y1) || (wWant[2] != y2) ||
       (wWantTone[1] != tone[1]) || (wWantTone[2] != tone[2]) ||
       (wWantDcs[1] != dcs[1]) || (wWantDcs[2] != dcs[2]) ||
       (wWantAm[1] != am[1]) || (wWantAm[2] != am[2]))
    {
        wWant[0] = aprs;
        wWant[1] = y1;
        wWant[2] = y2;
        for(uint8_t i = 0; i < 3; i++)
        {
            wWantTone[i] = tone[i];
            wWantDcs[i]  = dcs[i];
            wWantAm[i]   = am[i];
        }
        wWantSeq++;
    }
    return wOk(aprs) && wOk(mainHz) && (aprs != mainHz);
}

/* What the MCU input carries now, for a decoder kept on the VFO in use:
 * 0 the VFO in use, 1 the APRS frequency, 2 another VFO or nothing */
uint8_t radio_rt950AudioSrc(void)
{
    if(afOpen) return (src == 0) ? 0 : 2;
    int8_t ma = mAt, oa = oAt;
    if((ma >= 0) && (wMain[ma].role == W_APRS)) return 1;
    /* (before the look of the main chip: the input carries the frame of
     * the other chip then, see applyAf) */
    if((oa >= 0) && (wOth[oa].role == W_APRS) && oHold) return 1;
    if(ma >= 0) return 2;
    return 0;
}

/* the APRS frequency is watched (on either chip) */
bool radio_rt950SecondRxOn(void)
{
    for(uint8_t i = 0; i < wMainN; i++) if(wMain[i].role == W_APRS) return true;
    for(uint8_t i = 0; i < wOthN; i++)  if(wOth[i].role == W_APRS)  return true;
    return false;
}

/* the scan (ui.c): the count of quiet looks and the frequency of the last */
uint32_t radio_rt950Looked(freq_t *hz)
{
    *hz = lkHz;
    return lkSeq;
}

/* a watched VFO a chip holds by its carrier (0: none) */
freq_t radio_rt950Held(void)
{
    int8_t ma = mAt, oa = oAt;
    if((ma >= 0) && mHold && (wMain[ma].role == W_VFO)) return wMain[ma].hz;
    if((oa >= 0) && oHold && (wOth[oa].role == W_VFO))  return wOth[oa].hz;
    return 0;
}

/* the chip of the VFO in use also looks at other frequencies */
bool radio_rt950MainShared(void)
{
    return wMainN > 0;
}

/* a watch runs: more than the VFO in use is received */
bool radio_rt950WatchOn(void)
{
    return (wMainN + wOthN) > 0;
}

/* the frequency the speaker plays (0: none), for the screen */
freq_t radio_rt950Heard(void)
{
    if(!afOpen) return 0;
    int8_t  sa = src, ma = mAt, oa = oAt;
    if(sa == 0) return config->rxFrequency;
    if((sa == 1) && (ma >= 0)) return wMain[ma].hz;
    if((sa == 2) && (oa >= 0)) return wOth[oa].hz;
    return 0;
}

/* Level of the APRS frequency: the highest reading of the last ~1.5 s (48
 * calls of radio_getRssi()) while a chip is on it, the level of a frame
 * just decoded. 0 when the decoder is not listening to it. */
static int16_t secPeak    = 0;
static uint8_t secPeakAge = 0;

int16_t radio_rt950SecondRssi(void)
{
    bool onP = ((oAt >= 0) && (wOth[oAt].role == W_APRS)) || ((mAt >= 0) && (wMain[mAt].role == W_APRS));
    if(!onP || afOpen) return 0;
    return secPeak;
}

/* Receive path for the frequency, the chip that goes with it in use; the
 * other chip asleep with its audio output muted */
static void selectRx(freq_t f)
{
    uint8_t chip = chipFor(f);
    int8_t  path = pathFor(f);

    if(chip != cur)
    {
        bkWrite(cur, 0x47, 0x6042);
        bkWrite(cur, 0x30, 0x0000);
        cur = chip;
    }

    if(path != pathOn)
    {
        pathsOff();
        setRelay(path == 2);
        if(path == 0)      gpio_setPin(RF_VHF_RX);
        else if(path == 1) uhfRxPin(true);
        else               hfRxPin(true);
        pathOn = path;
    }
}

static uint8_t otherChip(void) { return (cur == CHIP_A) ? CHIP_B : CHIP_A; }

/* squelch figure of a chip, as radio_getNoise */
static uint8_t noiseOf(uint8_t chip)
{
    uint16_t g = bkRead(chip, 0x63) & 0xFF;
    return (g > 31) ? 127 : (uint8_t) (g * 4);
}

uint8_t rtx_squelchThreshold(uint8_t level);
static int wThr(void)
{
    return rtx_squelchThreshold((config->sqlLevel != 0) ? config->sqlLevel : 1);
}

/* what the speaker would play now: see src */
static int8_t pickSrc(void)
{
    if(scAway) return -1;
    if(mAt >= 0) return (mHold && (wMain[mAt].role == W_VFO)) ? 1 : -1;
    bool oVoice = (oAt >= 0) && oHold && (wOth[oAt].role == W_VFO);
    if(oVoice && !(afOpen && (src == 0))) return 2;
    return 0;
}

/*
 * Audio outputs of the two chips: the one heard on the speaker; when
 * nothing is, the chip on P for the decoder, else X (background APRS on
 * the VFO in use). Muted while a chip looks at a VFO.
 */
static void applyAf(void)
{
    if(!ready || (radioStatus == TX)) return;
    uint16_t m = 0x6042, o = 0x6042;
    int8_t   sh = pickSrc();
    if(afOpen && ((sh == 0) || (sh == 1))) m = afSelect();
    else if(afOpen && (sh == 2))           o = 0x6142;
    else if((mAt >= 0) && (wMain[mAt].role == W_APRS)) m = afSelect();
    /* (a decoder kept on the VFO in use reads X: the other chip on P only
     * while a frame is there) */
    else if((oAt >= 0) && (wOth[oAt].role == W_APRS) &&
            (oHold || !((opMode == OPMODE_DECODER) && (config->decVfo != 0)))) o = 0x6142;
    else if(mAt < 0) m = afSelect();
    writeReg(0x47, m);
    if(secOn) bkWrite(otherChip(), 0x47, o);
}

/* the main chip to another frequency of its band (same path and settings as
 * X, its own tone squelch) */
static void setFrequency(freq_t freq);
static void mainTuneSub(freq_t hz, uint16_t tone, uint8_t dcs)
{
    setFrequency(hz);
    setSubAudio((rxMode() == OPMODE_FM) ? tone : 0, (rxMode() == OPMODE_FM) ? dcs : 0);
    writeReg(0x30, 0x0000);
    writeReg(0x30, 0xBFF1);
}

/* back on the VFO in use: its own CTCSS / DCS again */
static void setBandwidth(void);
static void mainTune(freq_t hz)
{
    if(lookFm || (lookAm >= 0))
    {
        lookFm = false;             /* the profile of the decoder again */
        lookAm = -1;                /* ... or the modulation of X */
        setBandwidth();
    }
    mainTuneSub(hz, (config->rxToneEn != 0) ? (uint16_t) config->rxTone : 0, config->rxDcs);
}

static void mainHome(long long now)
{
    if(mAt >= 0) mainTune(config->rxFrequency);
    mAt   = -1;
    mHold = false;
    mT    = now;
    applyAf();
}

/* The audio of the other chip: a VFO as the main chip in FM (speech
 * filters, de-emphasis, its level); the APRS frequency flat (no 300 Hz
 * high-pass, no de-emphasis), at the level of the decoders ("Gain dec") */
static void othAm(bool am);
static void othProfile(const wMem_t *m)
{
    uint8_t other = otherChip();
    uint8_t role  = m->role;
    bool    am    = (role == W_VFO) && (m->am != 0);
    othAm(am);
    if(am) return;                  /* its filters and its level: othAm */
    if(role == W_VFO)
    {
        bkWrite(other, 0x2B, 0x0000);
        bkWrite(other, 0x48, 0xB3B0 | FM_AF_DAC);
    }
    else
    {
        bkWrite(other, 0x2B, 0x0500);
        bkWrite(other, 0x48, DEC_AF_BASE | (config->sarsatGain & 0x0F));
    }
}

/* The other chip: FM, wide filter, on hz with the profile of its role */
static void othSetup(const wMem_t *m)
{
    freq_t   hz = m->hz;
    uint8_t  other = otherChip();
    uint32_t f = calFreq(hz) / 10;
    bkWrite(other, 0x13, gainIdle);
    bkWrite(other, 0x78, 0x0000);
    bkWrite(other, 0x4F, 0x2A29);
    bkWrite(other, 0x24, 0x87FF);
    bkWrite(other, 0x31, 0x0000);
    bkWrite(other, 0x39, (uint16_t) (f >> 16));
    bkWrite(other, 0x38, (uint16_t) f);
    bkWrite(other, 0x43, 0x3028);
    bkWrite(other, 0x3D, fmReg3D);
    bkWrite(other, 0x73, fmReg73);
    othIsAm = !((m->role == W_VFO) && (m->am != 0));   /* written in full */
    othProfile(m);
    setSubAudioOn(other, m->am ? 0 : m->tone, m->am ? 0 : m->dcs, &othSub);
    bkWrite(other, 0x52, 0x0292);
    bkWrite(other, 0x37, 0x9F1F);
    bkWrite(other, 0x47, 0x6042);
    bkWrite(other, 0x30, 0x0000);
    bkWrite(other, 0x30, 0xBFF1);
    if(pathFor(hz) == 0) gpio_setPin(RF_VHF_RX);
    else                 uhfRxPin(true);
    secOn = true;
    secHz = hz;
}

static void othTune(const wMem_t *m)
{
    uint8_t  other = otherChip();
    uint32_t f = calFreq(m->hz) / 10;
    bkWrite(other, 0x47, 0x6042);
    othProfile(m);
    bkWrite(other, 0x39, (uint16_t) (f >> 16));
    bkWrite(other, 0x38, (uint16_t) f);
    setSubAudioOn(other, m->am ? 0 : m->tone, m->am ? 0 : m->dcs, &othSub);
    bkWrite(other, 0x30, 0x0000);
    bkWrite(other, 0x30, 0xBFF1);
    secHz = m->hz;
}

static void othOff(void)
{
    if(secOn)
    {
        uint8_t other = otherChip();
        bkWrite(other, 0x47, 0x6042);
        bkWrite(other, 0x30, 0x0000);
        if(pathOn != 0) gpio_clearPin(RF_VHF_RX);
        if(pathOn != 1) uhfRxPin(false);
    }
    secOn  = false;
    secHz  = 0;
    oAt    = -1;
    oHold  = false;
    othSub = 0;
}

/* The members of the watch from what the UI asked, the main chip on X, the
 * other on its first member. After the main chip is set (cur, pathOn). */
/* The watch under a decoder kept on a VFO (user, 20/12/2026: faster). The
 * main chip no longer leaves the decoder for a look of W_SLOT at each turn:
 * a probe, the level of the watched frequency read in a few ms (as the
 * scan does), and the look only when that level stands out of its floor.
 * And no probe at all while the level of X itself is above its own floor:
 * a frame is coming in there (a 406 MHz beacon starts with 160 ms of plain
 * carrier, a probe every DW_GAP sees it before its data). */
#define DW_GAP    100           /* ms between two probes              */
#define DW_XOVER  8             /* X: 4 dB over its floor = busy      */
#define DW_NOFL   0xFFFFu
static uint16_t  dwFloor[2] = { DW_NOFL, DW_NOFL }, dwFalse[2] = { 0, 0 };
static uint16_t  dwXFloor = DW_NOFL, dwR = 0;
static bool      dwCand = false;
static long long dwT = 0, dwXLow = 0;
static int8_t dwProbe(long long now);

static void wReset(freq_t mainHz)
{
    long long now = getTick();
    wEpoch++;
    dwFloor[0] = dwFloor[1] = DW_NOFL;
    dwFalse[0] = dwFalse[1] = 0;
    dwXFloor   = DW_NOFL;
    dwCand     = false;
    /* the main chip was looking at a member: back on X first */
    if(mAt >= 0) mainTune(mainHz);
    wSeq   = wWantSeq;
    wMainN = 0;
    wOthN  = 0;
    /* also with a decoder kept on the VFO in use (Display -> VfoDec). That
     * decoder in AM (ACARS): the VFOs are watched all the same, the other
     * chip is set up in FM and the main one takes the FM profile for each
     * look (lookFm) */
    bool vdec   = (opMode == OPMODE_DECODER) && (config->decVfo != 0);
    bool amMain = amRx();
    /* the VFO in use in AM: watched all the same since 29/12/2026 (user:
     * "with 2 or 3 VFOs in AM, keep the dual watch"), each member with its
     * own modulation -- the main chip takes it for the look (lookAm), the
     * other chip is set up with it (othAm) */
    (void) amMain;
    bool ok = ((opMode == OPMODE_FM) || vdec) && !hfHold && wOk(mainHz);
    for(uint8_t i = 0; ok && (i < 3); i++)
    {
        freq_t hz = wWant[i];
        if(!wOk(hz) || (hz == mainHz)) continue;
        bool dup = false;
        for(uint8_t k = 0; k < wMainN; k++) if(wMain[k].hz == hz) dup = true;
        for(uint8_t k = 0; k < wOthN; k++)  if(wOth[k].hz == hz)  dup = true;
        if(dup) continue;
        wMem_t mb = { hz, (uint8_t) ((i == 0) ? W_APRS : W_VFO),
                      wWantTone[i], wWantDcs[i], (uint8_t) ((i == 0) ? 0 : wWantAm[i]) };
        if(chipFor(hz) == cur) { if(wMainN < 2) wMain[wMainN++] = mb; }
        else                   { if(wOthN < 2)  wOth[wOthN++]   = mb; }
    }
    mAt   = -1;
    mHold = false;
    mNext = 0;
    mT    = now;
    if(wOthN == 0) othOff();
    else
    {
        bool same = secOn && (secHz == wOth[0].hz);
        if(!same) othSetup(&wOth[0]);
        else
        {
            othProfile(&wOth[0]);
            setSubAudioOn(otherChip(), wOth[0].am ? 0 : wOth[0].tone,
                          wOth[0].am ? 0 : wOth[0].dcs, &othSub);
        }
        oAt   = 0;
        oNext = (wOthN > 1) ? 1 : 0;
        oHold = false;
        oT    = now;
        if(!same) secPeak = 0;
    }
    applyAf();
}

/* A VFO is heard: the speaker on X, or a VFO a chip holds by its signal.
 * Then the watch stands still -- no chip looks at another frequency nor
 * takes turns -- until W_HOLD after the end: there is one audio path
 * anyway, and a chip retuned beside the one heard clicked in the speaker
 * (outputs summed; user, 2026-12-08: two VFOs in VHF and one in UHF, the
 * UHF one received) */
static long long vQ = -100000;          /* a VFO heard, last time */

/* End of an APRS frame (OpMode_FM): the 4.2 s without watch are there for
 * the answer to a voice transmission, a frame has none. 300 ms are kept, the
 * time for the receiver to come back (user, 30/12/2026) */
void radio_rt950WatchSoon(void)
{
    txEnd = getTick() - (W_AFTERTX - 300);
}

static bool wVoice(long long now)
{
    if((afOpen && (src == 0)) ||
       ((mAt >= 0) && mHold && (wMain[mAt].role == W_VFO)) ||
       ((oAt >= 0) && oHold && (wOth[oAt].role == W_VFO)))
        vQ = now;
    return (now - vQ) < W_HOLD;
}

/* The main chip: on X, a look at a member every other slot */
static void mainStep(long long now)
{
    if(wMainN == 0) return;
    int thr = wThr();
    if(mAt < 0)
    {
        bool busy = (afOpen && (src == 0)) || ((now - txEnd) < W_AFTERTX);
        if(((now - mT) >= W_SETTLE) && (noiseOf(cur) <= thr - 1)) busy = true;
        if(busy) { mQ = now; return; }
        if((now - mQ) < W_HOLD) return;             /* X heard a moment ago */
        if(wVoice(now)) return;                     /* a VFO heard on the other chip */
        /* SARSAT kept on the VFO in use: a burst lasts 0.5 s every 50 s,
         * the chip leaves it for a look every 3 s only (the other chip
         * watches its own band without touching this one) */
        /* a decoder kept on the VFO in use, an APRS frame on the other
         * chip: no look meanwhile (its blocks were dropped, and the two
         * outputs are summed) */
        if((opMode == OPMODE_DECODER) && (config->decVfo != 0) && (oAt >= 0) && oHold &&
           (wOth[oAt].role == W_APRS)) return;
        bool sar = (opMode == OPMODE_DECODER) && (config->decVfo != 0) &&
                   (config->decoder == DEC_SARSAT);
        /* (the scan has just found a carrier: the VFO that scans is looked
         * at without waiting, for two seconds) */
        if(sar && (scHitT != 0) && ((now - scHitT) < 2000)) sar = false;
        dwCand = false;
        if((opMode == OPMODE_DECODER) && (config->decVfo != 0) && !amRx())
        {
            int8_t k = dwProbe(now);
            if(k < 0) return;
            mAt = k;
        }
        else
        {
        if((now - mT) < (sar ? W_SARGAP : W_SLOT)) return;
        mAt   = (int8_t) mNext;
        mNext = (uint8_t) ((mNext + 1u) % wMainN);
        }
        mHold = false;
        mT    = now;
        applyAf();
        if((opMode == OPMODE_DECODER) && (config->decVfo != 0))
        {
            lookFm = true;
            lookAm = (int8_t) (wMain[mAt].am ? 1 : 0);
            setBandwidth();
        }
        else if((wMain[mAt].am != 0) != amRx())
        {
            /* not the modulation of X: the profile of this VFO for the look */
            lookAm = (int8_t) (wMain[mAt].am ? 1 : 0);
            setBandwidth();
        }
        mainTuneSub(wMain[mAt].hz, wMain[mAt].tone, wMain[mAt].dcs);
        return;
    }
    if((now - mT) < W_SETTLE) return;
    uint8_t nz  = noiseOf(cur);
    bool    vfo = (wMain[mAt].role == W_VFO);
    if(!mHold)
    {
        if(nz <= thr - 1) { mHold = true; mQ = now; dwCand = false; applyAf(); }
        else if((now - mT) >= W_SLOT)
        {
            /* a level without a carrier to open the squelch (a spur): kept,
             * the probe wants more than that the next time */
            if(dwCand && (mAt < 2)) dwFalse[mAt] = dwR;
            dwCand = false;
            if(vfo) { lkHz = wMain[mAt].hz; lkSeq++; }
            mainHome(now);
        }
        return;
    }
    if(nz < thr + 2) mQ = now;
    if((now - mQ) >= (vfo ? W_HOLD : W_AHOLD)) mainHome(now);
}

/* The other chip: on its member, or taking turns between two */
static void othStep(long long now)
{
    if((wOthN == 0) || (oAt < 0)) return;
    if((now - oT) < W_SETTLE) return;
    int     thr = wThr();
    uint8_t nz  = noiseOf(otherChip());
    bool    vfo = (wOth[oAt].role == W_VFO);
    if(!oHold)
    {
        if(nz <= thr - 1) { oHold = true; oQ = now; applyAf(); return; }
        if(vfo && ((now - oT) >= W_SLOT)) { lkHz = wOth[oAt].hz; lkSeq++; }
        /* turns only while no VFO is heard (on X, or held by the main chip),
         * nor was a moment ago */
        if((wOthN > 1) && ((now - oT) >= W_SLOT) && !wVoice(now) && ((now - mQ) >= W_HOLD))
        {
            oAt   = (int8_t) oNext;
            oNext = (uint8_t) ((oNext + 1u) % wOthN);
            oT    = now;
            applyAf();
            othTune(&wOth[oAt]);
        }
        return;
    }
    if(nz < thr + 2) oQ = now;
    if((now - oQ) >= (vfo ? W_HOLD : W_AHOLD))
    {
        oHold = false;
        oT    = now - W_SLOT;               /* the next one at once */
        applyAf();
    }
}

/* ------------------------------------------------------------------------
 * Scan of the memory channels, in the rtx thread (user, 20/12/2026: "as the
 * F4HWN firmware of the UV-K5", app/chFrScanner.c, its fast scan). A channel
 * is not listened to until its squelch says something (60 ms at least): it
 * is PROBED -- the frequency alone, the receiver off and on, 3 ms, the RSSI
 * -- and only one whose level stands SC_MARGIN above the noise floor learnt
 * on the way is kept for those 60 ms. A carrier confirmed is handed to the
 * UI (radio_rt950ScanTake), which puts the scanning VFO on that channel; the
 * scan stops there until the UI starts it again.
 *
 * Each chip probes the channels of its band, a few at a time (SC_BURST: the
 * rtx thread also feeds the decoders, every 30 ms), and only when what it
 * receives is quiet:
 *   - the main chip leaves the VFO in use (X) after W_SLOT there with no
 *     carrier, and takes turns with the looks of the watch;
 *   - the other chip leaves its member (APRS, a VFO) the same way; with no
 *     member it is switched on for the scan alone and probes at every call.
 * Nothing is probed while a VFO is heard, after a transmission, nor on the
 * main chip under an AM decoder (ACARS) kept on a VFO.
 * --------------------------------------------------------------------- */
/* (out of the fast part of the flash: the probes wait on the chip anyway) */
#define SC_COLD __attribute__((section(".coldtext"), noinline))
#define SC_MAX     200
#define SC_BURST   6
/* X is left again SC_GAP after the chip came back to it (W_SLOT, 100 ms,
 * until 29/12/2026; user: "the fastest scan possible"): W_SETTLE and a
 * reading of its squelch still fit */
#define SC_GAP     70
#define SC_MARGIN  16           /* RSSI steps of 0.5 dB: 8 dB over the floor */
#define SC_WAIT_MS 3
#define SC_NOFLOOR 0xFFFFu

static freq_t           scHz[SC_MAX];
/* a channel kept for its squelch that had no carrier (a spur, a weak
 * signal under the squelch): its level then. It is not kept again until it
 * rises SC_OVER above that -- else it took 60 ms at every pass and the
 * screen stayed on it (user, 20/12/2026: "the scan stops at the end of the
 * list"). 0: never. */
#define SC_OVER    8            /* 4 dB */
static uint16_t         scFalse[SC_MAX];
static uint16_t         scCandR = 0;        /* level of the channel being confirmed */
static volatile uint8_t scN     = 0;
static volatile bool    scRun   = false;
static volatile bool    scNew   = false;
static volatile uint8_t scStart = 0;
static volatile int16_t scHitI  = -1;       /* for the UI, taken once        */
static volatile uint8_t scShow  = 0;        /* the last channel probed       */
static uint8_t          scCur[2] = { 0, 0 };            /* next one, per chip */
static uint16_t         scFloor[2] = { SC_NOFLOOR, SC_NOFLOOR };
static int16_t          scCand   = -1;      /* being confirmed               */
static uint8_t          scCandChip = 0;
static long long        scCandT  = 0;
static uint32_t         scCandEp = 0;
static bool             scOthMine = false;  /* the other chip is on for the scan alone */
static long long        scQ = -100000;      /* X busy, last time             */
static long long        scMainT = 0, scOthT = 0;        /* mT / oT left by a burst */

/* UI thread: the list (filled in place), started from a channel, stopped */
SC_COLD freq_t *radio_rt950ScanBuf(void)
{
    memset(scFalse, 0, sizeof(scFalse));    /* a new list */
    return scHz;
}

SC_COLD void radio_rt950ScanGo(uint8_t n, uint8_t at)
{
    scRun   = false;
    scN     = (n > SC_MAX) ? SC_MAX : n;
    scStart = (scN != 0) ? (uint8_t) (at % scN) : 0;
    scHitI  = -1;
    scShow  = scStart;
    scNew   = true;
    scRun   = (scN != 0);
}

SC_COLD void radio_rt950ScanStop(void)
{
    scRun = false;
}

/* a channel with a carrier (its place in the list), -1 when none */
SC_COLD int16_t radio_rt950ScanTake(void)
{
    int16_t h = scHitI;
    if(h >= 0) scHitI = -1;
    return h;
}

SC_COLD uint8_t radio_rt950ScanAt(void)
{
    return scShow;
}

/* the frequency of a channel of the list (the screen, at each probe) */
SC_COLD freq_t radio_rt950ScanHz(uint8_t i)
{
    return (i < scN) ? scHz[i] : 0;
}

SC_COLD static uint16_t scRssi(uint8_t chip, freq_t hz)
{
    uint32_t f = calFreq(hz) / 10;
    bkWrite(chip, 0x39, (uint16_t) (f >> 16));
    bkWrite(chip, 0x38, (uint16_t) f);
    bkWrite(chip, 0x30, 0x0000);
    bkWrite(chip, 0x30, 0xBFF1);
    /* the wait gives the processor away (it was a busy loop in this thread,
     * the one of highest priority: with a chip scanning alone, 17 ms of
     * every 30 -- the keys and the screen lagged, user, 29/12/2026: "a long
     * delay to change VFO or to open the menu during the scan") */
    sleepFor(0u, SC_WAIT_MS);
    (void) bkRead(chip, 0x67);              /* may still be the last channel */
    return (uint16_t) (bkRead(chip, 0x67) & 0x01FF);
}

/* the channel stands out of the noise; the floor follows the others */
SC_COLD static bool scProbe(uint8_t chip, freq_t hz, uint8_t i)
{
    uint16_t *fl = &scFloor[chip];
    if(*fl == SC_NOFLOOR)
    {
        /* no floor yet: two frequencies beside the channel, the lower one
         * (a list with one channel in the band has nothing else to compare
         * with) */
        uint16_t a = scRssi(chip, hz + 62500u), b = scRssi(chip, hz - 62500u);
        *fl = (a < b) ? a : b;
    }
    uint16_t r = scRssi(chip, hz);
    if((r >= (uint16_t) (*fl + SC_MARGIN)) &&
       ((scFalse[i] == 0) || (r >= (uint16_t) (scFalse[i] + SC_OVER))))
    {
        scCandR = r;
        return true;
    }
    /* (a channel known for its spur is left out of the floor) */
    if(r >= (uint16_t) (*fl + SC_MARGIN)) return false;
    if(r < *fl) *fl = r;
    else        *fl = (uint16_t) ((7u * *fl + r + 4u) >> 3);
    return false;
}

/* the watch under a decoder: see above mainStep. -1: nothing to look at,
 * else the member whose level stands out (the chip is on it) */
/* X is at its floor: nothing is coming in on the decoder, the chip may
 * leave it for a few ms (the probes of the watch and those of the scan) */
SC_COLD static bool dwXQuiet(long long now)
{
    uint16_t x = (uint16_t) (bkRead(cur, 0x67) & 0x01FF);
    if(dwXFloor == DW_NOFL) { dwXFloor = x; dwXLow = now; }
    if(x >= (uint16_t) (dwXFloor + DW_XOVER))
    {
        /* above for 3 s: no frame lasts that long without the squelch
         * (handled before), the floor was learnt too low */
        if((now - dwXLow) > 3000) { dwXFloor = x; dwXLow = now; }
        return false;
    }
    dwXLow   = now;
    dwXFloor = (x < dwXFloor) ? (uint16_t) ((3u * dwXFloor + x + 2u) >> 2)
                              : (uint16_t) ((7u * dwXFloor + x + 4u) >> 3);
    return true;
}

SC_COLD static int8_t dwProbe(long long now)
{
    if(!dwXQuiet(now)) { dwT = now; return -1; }
    if(((now - dwT) < DW_GAP) || ((now - mT) < W_SETTLE)) return -1;
    dwT = now;

    uint8_t k = (uint8_t) (mNext % wMainN);
    mNext = (uint8_t) ((k + 1u) % wMainN);
    if(k >= 2) return -1;
    freq_t hz = wMain[k].hz;
    bkWrite(cur, 0x47, 0x6042);
    if(dwFloor[k] == DW_NOFL)
    {
        uint16_t a = scRssi(cur, hz + 62500u), b = scRssi(cur, hz - 62500u);
        dwFloor[k] = (a < b) ? a : b;
    }
    uint16_t r = scRssi(cur, hz);
    bool over = (r >= (uint16_t) (dwFloor[k] + SC_MARGIN));
    if(over && ((dwFalse[k] == 0) || (r >= (uint16_t) (dwFalse[k] + SC_OVER))))
    {
        dwR    = r;
        dwCand = true;
        return (int8_t) k;
    }
    if(!over)
        dwFloor[k] = (r < dwFloor[k]) ? r : (uint16_t) ((7u * dwFloor[k] + r + 4u) >> 3);
    mainTune(config->rxFrequency);
    mT = now;
    applyAf();
    return -1;
}

/* a channel this chip can probe now */
SC_COLD static bool scMine(uint8_t chip, freq_t hz)
{
    if(!wOk(hz) || (chipFor(hz) != chip)) return false;
    if(chip == cur)
    {
        if(pathFor(hz) != pathOn) return false;
        if(hz == config->rxFrequency) return false;     /* X: its own squelch */
        for(uint8_t k = 0; k < wMainN; k++) if(wMain[k].hz == hz) return false;
    }
    else
        for(uint8_t k = 0; k < wOthN; k++) if(wOth[k].hz == hz) return false;
    return true;
}

/* the chip back where the watch left it */
SC_COLD static void scBack(uint8_t chip, long long now)
{
    if(chip == cur)
    {
        mainTune(config->rxFrequency);
        mT      = now;
        scMainT = now;
        scAway  = false;
    }
    else if((wOthN > 0) && (oAt >= 0))
    {
        othTune(&wOth[oAt]);
        oT     = now;
        scOthT = now;
    }
    else secHz = 0;                 /* on for the scan alone: on no member */
    applyAf();
}

/* a burst on one chip; true when a channel is kept for its squelch */
SC_COLD static bool scBurst(uint8_t chip, long long now)
{
    uint8_t n = scN, done = 0, was = scShow, last = scShow;
    bool    cand = false;
    if(chip == cur) bkWrite(chip, 0x47, 0x6042);
    for(uint8_t tries = 0; (tries < n) && (done < SC_BURST) && !cand; tries++)
    {
        uint8_t i = scCur[chip];
        if(i >= n) i = 0;
        scCur[chip] = (uint8_t) ((i + 1u) % n);
        freq_t hz = scHz[i];
        if(!scMine(chip, hz)) continue;
        done++;
        last = i;
        if(scProbe(chip, hz, i))
        {
            cand       = true;
            scCand     = (int16_t) i;
            scCandChip = chip;
            scCandT    = now;
            scCandEp   = wEpoch;
            if(chip == cur) scAway = true;
        }
    }
    /* for the screen: the channel kept, else the last one probed -- or the
     * following one when a burst covers the whole of a short list and ends
     * on the same channel every time */
    /* The main chip probes far less often than a chip that scans alone (3
     * bursts a second against 30 when X shares it with a look of the watch):
     * what it probed stays 200 ms on the screen, else its channels were never
     * seen there (user, 29/12/2026: A in AM, B scanning AM and FM channels,
     * "the AM frequencies are not scanned" -- they were, 3 bursts a second) */
    static long long showT = -100000;
    if((done != 0) && (cand || (chip == cur) || ((now - showT) >= 200)))
    {
        scShow = (cand || (last != was)) ? last : (uint8_t) ((was + 1u) % n);
        if(chip == cur) showT = now;
    }
    if(!cand && (done != 0)) scBack(chip, now);
    else if(!cand && (chip == cur)) applyAf();
    return cand;
}

/* bit 0: the main chip is the scan's for now, bit 1: the other chip */
SC_COLD static uint8_t scanStep(long long now)
{
    uint8_t other = otherChip();
    if(!secOn) scOthMine = false;
    if(!scRun || (scN == 0))
    {
        if(scCand >= 0) { scCand = -1; scBack(scCandChip, now); }
        if(scOthMine)
        {
            if(wOthN == 0) othOff();
            scOthMine = false;
        }
        return 0;
    }
    if(scNew)
    {
        scNew = false;
        if(scCand >= 0) { scCand = -1; scBack(scCandChip, now); }
        scCur[0] = scCur[1] = scStart;
        scFloor[0] = scFloor[1] = SC_NOFLOOR;
    }

    /* a channel kept: its squelch after W_SETTLE */
    if(scCand >= 0)
    {
        bool stale = (scCandEp != wEpoch) || (scCandT < txEnd);
        if(!stale && ((now - scCandT) < W_SETTLE))
            return (scCandChip == cur) ? 1 : 2;
        bool hit = !stale && (noiseOf(scCandChip) <= wThr() - 1);
        int16_t i = scCand;
        scCand = -1;
        scBack(scCandChip, now);
        if(hit)
        {
            scHitI = i;
            scRun  = false;
            scHitT = now;
        }
        else if(!stale && (i < SC_MAX)) scFalse[i] = scCandR;
        return 0;
    }

    if(((now - txEnd) < W_AFTERTX) || wVoice(now)) return 0;
    /* the main chip: X in plain FM, there for W_SLOT and quiet, and a look
     * of the watch since the last burst when there is one to do */
    bool has = false;
    for(uint8_t k = 0; (k < scN) && !has; k++) has = scMine(cur, scHz[k]);
    /* ... or under a decoder kept on a VFO (user, 20/12/2026): the decoder
     * comes first, a burst of probes (17 ms) only while nothing comes in on
     * its frequency (dwXQuiet: a beacon starts with 160 ms of carrier) */
    bool vdec = (opMode == OPMODE_DECODER) && (config->decVfo != 0);
    /* X in AM (an air-band channel the scan stopped on) is left for the
     * probes as in FM -- they only move the frequency and read the RSSI, and
     * only while its squelch is closed. Without that the scan went on with
     * the other chip alone after a stop on an AM channel (user, 29/12/2026:
     * "it only resumes on the UHF channels"). Not under ACARS kept on a VFO. */
    if(has && ((opMode == OPMODE_FM) || (vdec && !amRx())) && (mAt < 0) &&
       ((now - mT) >= SC_GAP) && ((wMainN == 0) || (mT != scMainT)) &&
       (!vdec || dwXQuiet(now)))
    {
        if(noiseOf(cur) <= wThr() - 1) scQ = now;
        else if((now - scQ) >= W_HOLD)
        {
            if(scBurst(cur, now)) return 1;
            if(mT == now) return 0;         /* it probed: enough for this call */
        }
    }

    /* the other chip: its member quiet for W_SLOT (and a turn since the last
     * burst when it has two), or on for the scan alone */
    has = false;
    for(uint8_t k = 0; (k < scN) && !has; k++) has = scMine(other, scHz[k]);
    if(!has || !chipOk[other]) return 0;
    if(wOthN == 0)
    {
        if(!secOn)
        {
            freq_t hz = 0;
            for(uint8_t k = 0; (k < scN) && (hz == 0); k++)
                if(scMine(other, scHz[k])) hz = scHz[k];
            wMem_t m = { hz, W_VFO, 0, 0 };
            othSetup(&m);
            secHz     = 0;
            scOthMine = true;
        }
        if(scBurst(other, now)) return 2;
    }
    else if((oAt >= 0) && !oHold && ((now - oT) >= W_SLOT) &&
            ((wOthN < 2) || (oT != scOthT)))
    {
        if(scBurst(other, now)) return 2;
    }
    return 0;
}

/* ------------------------------------------------------------------------
 * Frequency
 * --------------------------------------------------------------------- */

/* Reference crystal error, in 0.1 ppm, applied to every frequency. */
static freq_t calFreq(freq_t f)
{
    int64_t d = ((int64_t) f * config->freqCal) / 10000000;
    return (freq_t) ((int64_t) f + d);
}

static void setFrequency(freq_t freq)
{
    uint32_t f = calFreq(freq) / 10;        // register unit: 10 Hz
    writeReg(0x39, f >> 16);
    writeReg(0x38, f & 0xFFFF);
}

/* ------------------------------------------------------------------------
 * Start-up
 * --------------------------------------------------------------------- */

/* Register table of the stock firmware, as captured by nicAI950 (repeated
 * writes and their order kept) */
static const uint16_t startup[][2] =
{
    {0x00, 0x8000}, {0x00, 0x0000}, {0x37, 0x9D1F}, {0x13, 0x03DF},
    {0x12, 0x03DB}, {0x11, 0x033A}, {0x10, 0x0318}, {0x14, 0x0210},
    {0x49, 0x2AB2}, {0x7B, 0x73DC}, {0x1C, 0x07C0}, {0x1D, 0xE555},
    {0x1E, 0x4C58}, {0x1F, 0x865A}, {0x3E, 0x94C6}, {0x3F, 0x07FE},
    {0x25, 0xC1BA}, {0x3A, 0x9A7C}, {0x19, 0x1041}, {0x28, 0x0B40},
    {0x29, 0xAA00}, {0x2A, 0x6600}, {0x2C, 0x0022}, {0x2F, 0x9890},
    {0x53, 0x2028}, {0x7E, 0x303E}, {0x46, 0x6050}, {0x4A, 0x5430},
    {0x48, 0xB3BF}, {0x49, 0x2AB2}, {0x4A, 0x5430}, {0x4D, 0xA004},
    {0x4E, 0x3815}, {0x4F, 0x3F3B}, {0x77, 0xCCEF}, {0x7E, 0x303E},
    {0x40, 0x34D2}, {0x7D, 0xE912}, {0x48, 0xB3FF}, {0x09, 0x006F},
    {0x09, 0x106B}, {0x09, 0x2067}, {0x09, 0x3062}, {0x09, 0x4050},
    {0x09, 0x5047}, {0x09, 0x603A}, {0x09, 0x702C}, {0x09, 0x8041},
    {0x09, 0x9037}, {0x09, 0xA025}, {0x09, 0xB017}, {0x09, 0xC0E4},
    {0x09, 0xD0CB}, {0x09, 0xE0B5}, {0x09, 0xF09F}, {0x74, 0xDF22},
    {0x44, 0x91C1}, {0x45, 0x3040}, {0x75, 0xE61C}, {0x54, 0x91C1},
    {0x55, 0x3040}, {0x47, 0x6042}, {0x48, 0xB2BF}, {0x30, 0x0000}
};

/*
 * Bring-up measurement (2026-12-05): does the audio of each BK4829 reach the
 * MCU input PA2, alone and together? Each chip receives noise on its band
 * with the squelch open; the level on PA2 (ADC1 channel 2) is read with the
 * AF output of the chips on or muted.
 */
uint16_t rt950_adc(uint8_t channel);

static void audTune(uint8_t chip, uint32_t hz)
{
    uint32_t f = hz / 10;
    bkWrite(chip, 0x37, 0x9F1F);
    bkWrite(chip, 0x39, (uint16_t) (f >> 16));
    bkWrite(chip, 0x38, (uint16_t) f);
    bkWrite(chip, 0x43, 0x3028);
    bkWrite(chip, 0x2B, 0x0000);
    bkWrite(chip, 0x48, 0xB3BA);
    bkWrite(chip, 0x30, 0x0000);
    bkWrite(chip, 0x30, 0xBFF1);
}

static void audMeasure(const char *what)
{
    delayMs(150);
    uint32_t sum = 0, n = 1500;
    uint16_t mn = 4095, mx = 0;
    for(uint32_t i = 0; i < n; i++)
    {
        uint16_t v = rt950_adc(2);
        sum += v;
        if(v < mn) mn = v;
        if(v > mx) mx = v;
    }
    rt950_log("RT950 audio: %-22s mean %4lu  min %4u  max %4u  p-p %4u",
              what, (unsigned long) (sum / n), mn, mx, (unsigned) (mx - mn));
}

static void audioPathTest(void)
{
    gpio_setPin(RF_VHF_RX);
    gpio_setPin(RF_UHF_RX);
    audTune(CHIP_A, 144800000u);
    audTune(CHIP_B, 433500000u);

    for(uint8_t mute = 0; mute < 2; mute++)
    {
        if(mute) gpio_setPin(AUDIO_MUTE); else gpio_clearPin(AUDIO_MUTE);
        rt950_log("RT950 audio: PE1 (mute) = %u", mute);
        bkWrite(CHIP_A, 0x47, 0x6042); bkWrite(CHIP_B, 0x47, 0x6042);
        audMeasure("A muted, B muted");
        bkWrite(CHIP_A, 0x47, 0x6142);
        audMeasure("A on,    B muted");
        bkWrite(CHIP_A, 0x47, 0x6042); bkWrite(CHIP_B, 0x47, 0x6142);
        audMeasure("A muted, B on");
        bkWrite(CHIP_A, 0x47, 0x6142);
        audMeasure("A on,    B on");
    }

    for(uint8_t chip = CHIP_A; chip <= CHIP_B; chip++)
    {
        bkWrite(chip, 0x47, 0x6042);
        bkWrite(chip, 0x30, 0x0000);
    }
    gpio_clearPin(RF_VHF_RX);
    gpio_clearPin(RF_UHF_RX);
    gpio_setPin(AUDIO_MUTE);
}

void radio_init(const rtxStatus_t *rtxState)
{
    config = rtxState;

    /* bus idle: both chips deselected, clock low, data driven */
    gpio_setPin(BK_CS_A);
    gpio_setMode(BK_CS_A, OUTPUT);
    gpio_setPin(BK_CS_B);
    gpio_setMode(BK_CS_B, OUTPUT);
    gpio_clearPin(BK_CLK);
    gpio_setMode(BK_CLK, OUTPUT);
    gpio_setPin(BK_DAT);
    gpio_setMode(BK_DAT, OUTPUT);

    pathsOff();
    gpio_clearPin(RF_HF_RELAY);
    relayHf     = false;
    relayChange = getTick();

    for(uint8_t chip = CHIP_A; chip <= CHIP_B; chip++)
    {
        for(size_t i = 0; i < sizeof(startup) / sizeof(startup[0]); i++)
            bkWrite(chip, (uint8_t) startup[i][0], startup[i][1]);
        bkFindAlign(chip);
        chipOk[chip] = (align[chip] != ALIGN_UNKNOWN);

        /* audio output muted, its gain raised for the ADC of the decoders
         * as on the RD-55 */
        bkWrite(chip, 0x48, 0xB3BA);
        bkWrite(chip, 0x47, 0x6042);
    }

    cur         = CHIP_A;
    radioStatus = OFF;
    ready       = chipOk[CHIP_A] || chipOk[CHIP_B];

    /*
     * Front-end gain (register 0x13) and the FM values of 0x3D and 0x73,
     * kept to come back from the ISM scan at 868 MHz and from AM.
     */
    uint8_t ref = chipOk[CHIP_A] ? CHIP_A : CHIP_B;
    if(ready)
    {
        gainIdle = bkRead(ref, 0x13);
        fmReg3D  = bkRead(ref, 0x3D);
        fmReg73  = bkRead(ref, 0x73);
    }

    /* received audio path open to the MCU (PE1 low), speaker off */
    gpio_clearPin(AUDIO_AMP_PWR);
    gpio_setPin(AUDIO_MUTE);

    /* audioPathTest(): result of 2026-12-05 -- the AF outputs of BOTH chips
     * reach PA2, summed (3100 counts p-p of noise each, 6 muted); PE1 has no
     * effect on that path. */
    (void) audioPathTest;

    rt950_log("RT950: BK4829 A %s (align %u), B %s (align %u), gain 0x%04X",
              chipOk[CHIP_A] ? "ok" : "NO ANSWER", (unsigned) align[CHIP_A],
              chipOk[CHIP_B] ? "ok" : "NO ANSWER", (unsigned) align[CHIP_B],
              (unsigned) gainIdle);
}

void radio_terminate()
{
    radio_disableRtx();
    radio_disableAfOutput();
    for(uint8_t chip = CHIP_A; chip <= CHIP_B; chip++)
        bkWrite(chip, 0x30, 0x0000);
    ready = false;
}

/* ------------------------------------------------------------------------
 * AM fix (same algorithm as the RD-55 and the C62, see radio_RD55.c)
 * --------------------------------------------------------------------- */

static const struct { uint16_t reg; int8_t dB; } amFixGain[] = {
    {0x03BE,  -7},                                  /* original setting */
    {0x0000, -93}, {0x0008, -91}, {0x0010, -88}, {0x0001, -87},
    {0x0009, -85}, {0x0011, -82}, {0x0002, -81}, {0x000A, -79},
    {0x0012, -76}, {0x0003, -75}, {0x000B, -73}, {0x0013, -70},
    {0x0004, -69}, {0x000C, -67}, {0x000D, -64}, {0x001C, -61},
    {0x001D, -58}, {0x001E, -55}, {0x001F, -52}, {0x003E, -50},
    {0x003F, -47}, {0x005E, -45}, {0x005F, -42}, {0x007E, -40},
    {0x007F, -37}, {0x009F, -34}, {0x00BF, -32}, {0x00DF, -30},
    {0x00FF, -28}, {0x01DF, -26}, {0x01FF, -24}, {0x02BF, -23},
    {0x02DF, -21}, {0x02FF, -19}, {0x035E, -17}, {0x035F, -14},
    {0x037E, -12}, {0x037F,  -9}, {0x038F,  -6}, {0x03BF,  -4},
    {0x03DF,  -2}, {0x03FF,   0},
};
#define AMFIX_N ((uint8_t)(sizeof(amFixGain) / sizeof(amFixGain[0])))
#define AMFIX_DESIRED_RSSI ((int16_t)((-89 + 160) * 2))
#define AMFIX_HOLD_MS 300

static uint8_t   amFixIdx      = 0;
static int16_t   amFixPrevRssi = 0;
static long long amFixHoldEnd  = 0;

static void amFixReset(void)
{
    if(amFixIdx != 0) writeReg(0x13, gainIdle);
    amFixIdx      = 0;
    amFixPrevRssi = 0;
    amFixHoldEnd  = 0;
}

/*
 * Gain change of the AM fix in dB, against the idle setting really used:
 * gainIdle, read from the chip (0x03DF on the RT-950: -2 dB in the table),
 * not the first entry of the table (0x03BE, -7 dB: the setting of the UV-K5
 * the table comes from). Taken from the first entry, the AM level read 5 dB
 * low on the RT-950 (user, 2026-12-11: 434.2 MHz in ACARS 5 dB under 401).
 */
static int16_t amFixGainDiff(void)
{
    if(amFixIdx == 0) return 0;
    int8_t idle = amFixGain[0].dB;
    for(unsigned int i = 1; i < (sizeof(amFixGain) / sizeof(amFixGain[0])); i++)
        if(amFixGain[i].reg == gainIdle) { idle = amFixGain[i].dB; break; }
    return (int16_t)(idle - amFixGain[amFixIdx].dB);
}

static void amFixStep(void)
{
    int16_t raw  = (int16_t)(readReg(0x67) & 0x01FF);
    int16_t rssi = (amFixPrevRssi > 0) ? (int16_t)((amFixPrevRssi + raw) / 2)
                                       : raw;
    amFixPrevRssi = raw;

    long long now = getTick();
    int16_t diff_dB = (int16_t)((rssi - AMFIX_DESIRED_RSSI) / 2);

    /*
     * Entry 0 is the gain at rest, out of the order of the table: the next
     * one is the LOWEST gain (-93 dB). Stepping from 0 sent the receiver
     * there, deaf, then crept back up over more than a second after each
     * retune (found on the HA2, 2026-12-31: the audio level kept sweeping on
     * an AM channel with the dual watch). The steps start from the entry
     * that holds the gain at rest instead.
     */
    if(amFixIdx == 0)
    {
        if(diff_dB <= 0) return;      /* nothing to take off: left as it is */
        uint8_t at = 0;
        for(uint8_t i = 1; i < AMFIX_N; i++)
        {
            if(amFixGain[i].reg == gainIdle) { at = i; break; }
            if((at == 0) && (amFixGain[i].dB >= amFixGain[0].dB)) at = i;
        }
        amFixIdx = at;
    }

    if(diff_dB > 0)
    {
        unsigned int index = amFixIdx;
        if(diff_dB >= 10)
        {
            int16_t desired = (int16_t)(amFixGain[index].dB - diff_dB + 8);
            while(index > 1)
                if(amFixGain[--index].dB <= desired) break;
        }
        else if(index > 1) index--;
        if(index < 1) index = 1;
        if(amFixIdx != index)
        {
            amFixIdx     = (uint8_t) index;
            amFixHoldEnd = now + AMFIX_HOLD_MS;
        }
    }

    if(diff_dB >= -6) amFixHoldEnd = now + AMFIX_HOLD_MS;

    if(now >= amFixHoldEnd)
    {
        unsigned int index = amFixIdx + 1u;
        if(index > (AMFIX_N - 1u)) index = AMFIX_N - 1u;
        amFixIdx = (uint8_t) index;
    }

    writeReg(0x13, (amFixIdx == 0) ? gainIdle : amFixGain[amFixIdx].reg);
}

/* ------------------------------------------------------------------------
 * Receive configuration (as the RD-55, radio_RD55.c)
 * --------------------------------------------------------------------- */

static bool decoderRawDiscri(void)
{
    return (rxMode() == OPMODE_DECODER) &&
           ((config->decoder == DEC_ISM) || (config->decoder == DEC_SONDE) ||
            (config->decoder == DEC_MARINE) || (config->decoder == DEC_POCSAG) ||
            (config->decoder == DEC_TONE));
}

static bool amRx(void)
{
    if(lookAm >= 0) return (lookAm != 0);
    return ((rxMode() == OPMODE_FM) && (config->fmAm != 0)) ||
           ((rxMode() == OPMODE_DECODER) && (config->decoder == DEC_ACARS));
}

static bool ismRx(void);

static bool pocsagRx(void)
{
    return (rxMode() == OPMODE_DECODER) && (config->decoder == DEC_POCSAG);
}

static uint16_t afSelect(void)
{
    /* AM of a VFO: AF 1, as the f4hwn firmware on the BK4829 ("AM no longer
     * needs special AF setting", the demodulator is switched by 0x31 bit 0);
     * AF 7 only for ACARS, as its ACARS application does. AF 7 was used for
     * both until 2026-12-06: squeaks now and then in the AM audio (user). */
    if(ismRx()) return 0x6742;                  /* AM detector, see ismRx() */
    /* POCSAG: AF 1, the normal FM output, as the HTMod firmware of this radio
     * (with 0x2B = 0x0700 and the FM RF filter, setBandwidth): at about
     * -91 dBm 6 frames of 9 against 2 with the raw discriminator, AF 9 and
     * the widest filter (bench, 2026-12-06) */
    if(pocsagRx()) return 0x6142;
    if(decoderRawDiscri()) return 0x6942;
    if((rxMode() == OPMODE_DECODER) && (config->decoder == DEC_ACARS)) return 0x6742;
    return 0x6142;
}

/*
 * AM (the AM of a VFO, ACARS), as the f4hwn v6 firmware does it on the same
 * chip (UV-K1, radio.c RADIO_SetModulation, itself the stock UV-K1 code):
 * on the BK4829 the AM demodulator has its own enable, bit 0 of register
 * 0x31, with 0x42 = 0x6F5C and 0x2A = 0x7434; AF output 7; the AGC of the
 * chip stays on; AFC off. The first version took the BK4819 recipe of the
 * RD-55 (AF 7 alone, IF 0x49A8, AGC frozen and stepped by software): the
 * demodulator was never enabled (2026-12-05).
 * IF filter: 0x3628 wide (25 kHz, and ACARS whose 2400 Hz tone needs it),
 * 0x345C the 8.33 kHz preset.
 */
#define AM_IF_WIDE   0x3628
#define AM_IF_NARROW 0x345C
#define AM_REG3D     0x2AAB
#define AM_REG42     0x6F5C
#define AM_REG2A     0x7434
#define FM_REG2A     0x6600             /* stock start-up table */
#define AM_REG2F     0x9990
#define FM_REG2F     0x9890             /* stock start-up table */
#define AM_REG54     0x9009
#define FM_REG54     0x91C1             /* stock start-up table */
#define AM_REG55     0x31A9
#define FM_REG55     0x3040             /* stock start-up table */
#define RT950_AM_FIX 0                  /* software AM gain steps: off */

/*
 * ISM decoder: AM detector output with the front-end gain fixed at its top
 * step, as the temp433 application of the UV-K1 does on the same chip: the
 * decoder reads the envelope of the on-off keyed bursts (dec_ism.c,
 * amSample). With the FM hiss and the AGC of the chip, strong frames gave
 * nothing: the gain dropped on the first pulse and the hiss did not come
 * back in the gaps; a gain chosen by software from the level of register
 * 0x67 did not work either, that reading jumps during a frame (2026-12-06).
 */
static bool ismRx(void)
{
    return (rxMode() == OPMODE_DECODER) && (config->decoder == DEC_ISM);
}

/* the other chip in AM for a watched VFO, or back in FM: what setBandwidth
 * does on the main one (wide IF filter, the "STOCK" AM profile) */
static void othAm(bool am)
{
    uint8_t other = otherChip();
    if(am == othIsAm) return;
    othIsAm = am;
    bkWrite(other, 0x43, am ? AM_IF_WIDE : 0x3028);
    bkWrite(other, 0x3D, am ? AM_REG3D : fmReg3D);
    bkWrite(other, 0x31, am ? 0x0001 : 0x0000);
    if(fmReg42 != 0) bkWrite(other, 0x42, am ? AM_REG42 : fmReg42);
    bkWrite(other, 0x2A, am ? AM_REG2A : FM_REG2A);
    bkWrite(other, 0x2F, am ? AM_REG2F : FM_REG2F);
    bkWrite(other, 0x54, am ? AM_REG54 : FM_REG54);
    bkWrite(other, 0x55, am ? AM_REG55 : FM_REG55);
    if(fmReg28 != 0) bkWrite(other, 0x28, am ? (uint16_t) (fmReg28 & ~(1u << 8)) : fmReg28);
    bkWrite(other, 0x73, am ? (uint16_t) (fmReg73 | (1u << 4)) : fmReg73);
    if(am)
    {
        uint16_t g = (uint16_t) (0x02 + config->amBoost);
        if(g > 15) g = 15;
        bkWrite(other, 0x2B, 0x0500);
        bkWrite(other, 0x48, (uint16_t) (0xB3B0 | g));
    }
}

static void setBandwidth()
{
    bool narrow = (rxMode() == OPMODE_FM) && (config->bandwidth == BW_12_5);
    bool am = amRx();
    /* Raw discriminator (sondes, ISM, Marine, POCSAG): the values proven on
     * the BK4829 of the UV-K1 (Sarsat UV-K1 RP2040, f4hwn-v6 sonde.c and
     * BK4819_EnterBypass): AF 9 (the only tap past the speech filter), wide
     * IF 0x7E2C, 0x3D = 0x2AAB, AFC off. */
    bool raw = decoderRawDiscri();
    bool sar = (rxMode() == OPMODE_DECODER) && (config->decoder == DEC_SARSAT);
    if(am)       writeReg(0x43, narrow ? AM_IF_NARROW : AM_IF_WIDE);
    else if(ismRx()) writeReg(0x43, 0x7E28);    /* widest RF filters, as temp433 */
    else if(pocsagRx()) writeReg(0x43, 0x3028); /* FM filter, as HTMod */
    /* SARSAT: as the UV-K1 firmware that decodes better on weak beacons
     * (user, 20/12/2026; f4hwn-v6 sarsat.c: BK4819_SetFilterBandwidth(WIDE,
     * true) = 0x3628). Bits 11:9 are the RF filter the chip takes on a WEAK
     * signal: 000 with 0x3028, its narrowest, exactly when the beacon is
     * weak; 011 here, the same as on a strong one */
    else if(sar) writeReg(0x43, 0x3628);
    else if(raw) writeReg(0x43, 0x7E2C);
    else         writeReg(0x43, narrow ? 0x4048 : 0x3028);
    writeReg(0x3D, (raw || am) ? AM_REG3D : fmReg3D);
    {
        if(fmReg42 == 0) fmReg42 = readReg(0x42);
        if(fmReg28 == 0) fmReg28 = readReg(0x28);
        uint16_t r31 = readReg(0x31);
        writeReg(0x31, am ? (uint16_t) (r31 | 1u) : (uint16_t) (r31 & ~1u));
        writeReg(0x42, am ? AM_REG42 : fmReg42);
        writeReg(0x2A, am ? AM_REG2A : FM_REG2A);
        /* The rest of the AM profile of the f4hwn firmware (radio.c,
         * AUDIO_ApplyAMProfile "STOCK", 2026-12-06): 0x2F, the two RX audio
         * filter coefficients, and no RX noise gate (0x28 bit 8, set by the
         * start-up table of this radio: it chops an AM audio whose level
         * follows the signal). */
        writeReg(0x2F, am ? AM_REG2F : FM_REG2F);
        /* SARSAT: the two coefficients of the UV-K1 firmware on its SARSAT
         * screen (its "FLAT" profile, 0x9009 / 0x3200), not the start-up
         * table of this radio */
        writeReg(0x54, am ? AM_REG54 : (sar ? 0x9009 : FM_REG54));
        writeReg(0x55, am ? AM_REG55 : (sar ? 0x3200 : FM_REG55));
        writeReg(0x28, am ? (uint16_t) (fmReg28 & ~(1u << 8)) : fmReg28);
    }
    /* AFC off (bit 4) in AM and in every decoder mode: the decoders want
     * the signal where it is, not pulled by the chip (user, 2026-12-05) */
    bool dec = (rxMode() == OPMODE_DECODER);
    writeReg(0x73, (am || dec) ? (uint16_t) (fmReg73 | (1u << 4)) : fmReg73);

    /* RX audio filters, register 0x2B (bit 10: 300 Hz high-pass off, bit 9:
     * 3 kHz low-pass off, bit 8: de-emphasis off). As the v6 firmware of the
     * UV-K1 (same chip), which decodes on air: SARSAT and the sondes with
     * the three off (0x0700). SARSAT stays on AF 1 (FM), whose speech filter
     * still cuts near 3 kHz -- the 12 kHz capture needs no other anti-alias
     * filter. (A first try without the low-pass decoded worse, but the
     * decoder then ran from the slow part of the flash, 2026-12-05.) */
    uint16_t r2b = 0x0000;
    if(rxMode() == OPMODE_DECODER)
        r2b = ((config->decoder == DEC_ISM) || (config->decoder == DEC_SONDE) ||
               (config->decoder == DEC_MARINE) || (config->decoder == DEC_SARSAT) ||
               (config->decoder == DEC_POCSAG) || (config->decoder == DEC_TONE)) ? 0x0700 :
              (config->decoder == DEC_ACARS) ? 0x0300 : 0x0500;
    else if((rxMode() == OPMODE_FM) && (config->fmDiscri != 0))
        r2b = 0x0500;
    else if(am)
        r2b = 0x0500;               /* f4hwn "STOCK" AM profile (was 0x0100) */
    writeReg(0x2B, r2b);

    /* AGC, register 0x7E: frozen when the software AM fix sets the gain,
     * and in the ISM decoder (AM envelope, see ismRx) */
    bool ism = ismRx();
    uint16_t r7e = readReg(0x7E);
    r7e = (uint16_t)((r7e & ~(1u << 15) & ~(7u << 12)) |
                     ((((am && RT950_AM_FIX) || ism) ? 1u : 0u) << 15) | (3u << 12));
    writeReg(0x7E, r7e);
    if(!am) amFixReset();

    /*
     * Level of the audio output, also the ADC tap of the decoders: register
     * 0x48, Gain2 in bits 9:4 (0.5 dB per step) and the DAC gain in bits 3:0
     * (2 dB per step, the "Gain dec" setting). On this radio the input of
     * the MCU is far more sensitive than on the RD-55: with the RD-55 value
     * of Gain2 (59) the right setting was 1 of 15, with nothing left under
     * it (user, 2026-12-05). Gain2 is 12 dB lower in the decoders (35): the
     * same level is now setting 7, in the middle of the range. FM listening
     * keeps the RD-55 value: it is also what the speaker gets.
     */
    /* FM listening: 6 instead of the 10 of the RD-55 (8 dB less). At 10 the
     * open-squelch noise clipped on the MCU input (0..3100 counts around a
     * rest level of 1208, 2026-12-05), which spoiled the audio spectrum and
     * the APRS decoding on the VFO in use; the speaker is 8 dB quieter, the
     * volume knob makes up for it (asked by the user). */
    /* 6 still clipped: measured on the console on both chips, squelch closed
     * or open, 0..3100 counts on noise (2026-12-05); a noise of +-220 counts
     * at Gain2 35 / gain 2 gives +-2200 here at 6 for a rest level of 1208.
     * At 2 (8 dB less again): about +-880. */
    /* Measured 2026-12-12 (LibreSDR, 1 kHz tone, console A0): at Gain2 59
     * the level on PA2 grows linearly with the DAC gain (2 -> 4 = x2, not
     * 2 dB per step), about +-145 counts per kHz of deviation at 2, around
     * a rest level of 1208; the output stops at 0 and at ~3100 counts. At 5
     * a +-3 kHz deviation gives 138..2280 (no clipping), +-5 kHz clips on
     * the low side from 4 (at 3: 137..2277). FM listening at 5: 8 dB more
     * on the speaker than the 2 used up to now (user: as much gain as the
     * input takes). AM and the decoders keep their own levels. */
    uint16_t g = (rxMode() == OPMODE_DECODER) ? (config->sarsatGain & 0x0F)
                                            : (am ? 0x02 : FM_AF_DAC);
    if(am)
    {
        g = (uint16_t) (g + config->amBoost);
        if(g > 15) g = 15;
    }
    if(decoderRawDiscri())
    {
        /* Raw tap: the setting moves Gain2 by 0.5 dB steps around the level
         * that suits (former setting 1 = Gain2 35, DAC gain 1 = step 4 here;
         * former 2 = step 8), the DAC gain stays at 1 (2026-12-06) */
        /* the tone meter measures a level: its gain is fixed (step 4) */
        if(config->decoder == DEC_TONE) g = 4;
        writeReg(0x48, (uint16_t) (0xB000u | ((31u + (g & 0x0Fu)) << 4) | 1u));
    }
    else
        writeReg(0x48, ((rxMode() == OPMODE_DECODER) ? DEC_AF_BASE : 0xB3B0) | g);
}

void radio_setOpmode(const enum opmode mode)
{
    opMode = mode;
    if(ready) setBandwidth();
}

bool radio_checkRxDigitalSquelch()
{
    if(!ready || (radioStatus != RX)) return false;

    /* the watch: the chip and the tone of the VFO the speaker plays */
    uint8_t chip = cur, mode = subMode;
    if(pickSrc() == 2) { chip = otherChip(); mode = othSub; }
    if(mode == 0) return false;

    uint16_t r = bkRead(chip, 0x0C);
    if(mode == 1) return (r & 0x0C00) == 0x0400;
    if((r & 0x0C00) != 0) return false;
    return (r >> 14) == ((mode == 2) ? 1 : 2);
}

/* The sub-audio counters of the chip in use, for the tone meter
 * (dec_tone.c): 0x68 the CTCSS frequency (bit 15: none), 0x69 / 0x6A the
 * 23-bit DCS word (0x69 bit 15: none) */
static void toneMeterSub(void)
{
    if((opMode == OPMODE_DECODER) && (config->decoder == DEC_TONE))
    {
        /* as the tone scanner of the UV-K5 firmwares (BK4819_SetScanFrequency):
         * REG_51 = 0x0300, the automatic CTCSS and DCS bandwidths OFF -- the
         * CTC1 word alone did not let 254.1 Hz through (user, 23/12/2026) */
        writeReg(0x07, 0x14F9);
        writeReg(0x51, 0x0300);
    }
}

__attribute__((section(".coldtext"), noinline))
bool radio_rt950SubScan(uint16_t *ctc, uint16_t *dh, uint16_t *dl)
{
    if(!ready || (radioStatus != RX)) return false;
    *ctc = bkRead(cur, 0x68);
    *dh  = bkRead(cur, 0x69);
    *dl  = bkRead(cur, 0x6A);
    return true;
}

/*
 * True when the VFO the speaker plays asks for a tone squelch of its own:
 * the one in use (X), or the one a chip of the watch holds. OpMode_FM gates
 * the audio with it instead of the setting of X alone.
 */
bool radio_rt950ToneOn(void)
{
    bool x = (config->rxToneEn != 0) || (config->rxDcs != 0);
    if(!ready || (radioStatus != RX)) return x;
    int8_t s = pickSrc();
    if((s == 1) && (mAt >= 0)) return (wMain[mAt].tone != 0) || (wMain[mAt].dcs != 0);
    if((s == 2) && (oAt >= 0)) return (wOth[oAt].tone != 0) || (wOth[oAt].dcs != 0);
    return x;
}

/*
 * Speaker: amplifier supply PE4. The received audio keeps flowing to the MCU
 * whatever the squelch (PE1 low while receiving): the decoders read it.
 */
void radio_enableAfOutput()
{
    /* the speaker opens on what radio_getNoise() showed: src */
    afOpen = true;
    if(hfHold) return;
    if(ready && (radioStatus == RX)) applyAf();
    gpio_setPin(AUDIO_AMP_PWR);
}

void radio_disableAfOutput()
{
    afOpen = false;
    if(hfHold) return;
    gpio_clearPin(AUDIO_AMP_PWR);
    if(ready && (radioStatus == RX)) applyAf();
}

/*
 * Satellites (ui_sat.c): the Doppler correction moves the receive frequency
 * by a few hundred hertz every few seconds. While radio_rt950SatFine() is
 * on, a change of the frequency alone, on the same chip and path, only
 * retunes the chip (radio_tuneRx) instead of starting the reception again.
 */
static volatile bool satFine = false;
static freq_t        rxOnHz  = 0;               /* what startRx() set up */
static uint8_t       rxOnCfg[9];

static void rxCfgSnap(uint8_t *c)
{
    c[0] = config->bandwidth;
    c[1] = config->fmAm;
    c[2] = config->fmDiscri;
    c[3] = config->rxToneEn;
    c[4] = (uint8_t) config->rxTone;
    c[5] = (uint8_t) (config->rxTone >> 8);
    c[6] = config->rxDcs;
    c[7] = config->decoder;
    c[8] = opMode;
}

void radio_rt950SatFine(bool on)
{
    satFine = on;
}

static void startRx(freq_t freq)
{
    lookFm = false;
    lookAm = -1;
    rxOnHz = freq;
    rxCfgSnap(rxOnCfg);
    selectRx(freq);
    amFixReset();
    writeReg(0x13, (freq > 630000000) ? 0x03FF : gainIdle);
    writeReg(0x78, 0x0000);                 /* hardware RSSI gates off */
    writeReg(0x4F, 0x2A29);
    writeReg(0x24, 0x87FF);
    writeReg(0x31, 0x0000);                 /* VOX, scramble off */
    setFrequency(freq);
    setBandwidth();
    if(opMode == OPMODE_FM)
        setSubAudio((config->rxToneEn != 0) ? config->rxTone : 0, config->rxDcs);
    else
    {
        setSubAudio(0, 0);
        toneMeterSub();
    }
    writeReg(0x52, 0x0292);
    writeReg(0x37, 0x9F1F);
    writeReg(0x30, 0x0000);
    writeReg(0x30, 0xBFF1);
    wReset(freq);
    gpio_clearPin(AUDIO_MUTE);
}

void radio_enableRx()
{
    if(!ready) return;
    if(!chipOk[chipFor(config->rxFrequency)]) return;
    startRx(config->rxFrequency);
    radioStatus = RX;
}

/* ------------------------------------------------------------------------
 * Transmission (RT950_TX_ENABLE)
 *
 * Sequence and register values of nicAI950 radio_transmit(), captured from
 * the stock firmware and tried on the radio by its author: receivers off,
 * transmit path of the band, the table below, deviation, tone, frequency,
 * register 0x30 = 0xC1FE, then, last, the power on DAC channel 2 (APC).
 * The power comes down first when the transmission ends (radio_disableRtx).
 *
 * Power: the APC voltage is the 8-bit value of the factory calibration of
 * the radio, as the stock firmware uses it (V0.27 0x0801E2E0, written to
 * the 8-bit DAC register). External flash, 0xF000: three groups of four
 * 16-byte blocks -- high, medium and low power -- each group holding UHF
 * (one value per 10 MHz from 400 MHz), VHF (one per 3 MHz from 130 MHz),
 * the HF segment and 350-400 MHz. Read on the user's radio 2026-12-05:
 * about 0xDC high, 0x96 medium, 0x6F-0x80 low. Service -> PwrL / PwrM /
 * PwrH move it by 2 counts per step.
 * --------------------------------------------------------------------- */

int rd55_flashRead(uint32_t address, void *data, size_t len);

/* the APC value on the DAC now, 0 when not transmitting: the radio has no
 * power detector, the screens show this drive (ui_sat.c, the VFO meter) */
static volatile uint8_t txApcNow = 0;

uint8_t radio_rt950TxApc(void)
{
    return txApcNow;
}

/* 26-30 MHz (user, 24/12/2026): the HF output of the board, chip B through
 * the antenna relay, selected by PE14 alone -- stock V0.30, its path
 * function 0x0801E7E4, band 4 in transmission: PE7 and PB1 low, PE14 high */
#define LOWTX_LO 26000000u
#define LOWTX_HI 30000000u

/* APC value for the frequency and the level (0 low, 1 medium, 2 high); 0
 * when the calibration cannot be read: no power then */
__attribute__((section(".coldtext"), noinline)) static uint8_t txApc(freq_t freq, uint8_t level)
{
    uint32_t mhz   = freq / 1000000u;
    uint32_t group = (level >= 2) ? 0 : ((level == 1) ? 1 : 2);
    uint32_t blk, idx;
    if(freq < LOWTX_HI + 1u)
    {
        /* 18-64 MHz: rows of their own, 0xF190 high, 0xF1A0 medium, 0xF1B0
         * low, an entry every 5 MHz from 15 MHz (the stock lookup, as read
         * by the Ferrite project; the same place as on the other radio of
         * the family). Medium and low never above the row over them. */
        uint32_t i5 = (mhz >= 15) ? (mhz - 15) / 5 : 0;
        if(i5 > 11) i5 = 11;
        uint8_t top = 0xFF, v = 0;
        for(uint32_t g = 0; g <= group; g++)
        {
            if(rd55_flashRead(0xF190u + g * 16u + i5, &v, 1) != 0) return 0;
            if((v == 0xFF) || (v == 0)) return 0;       /* blank: no power */
            if(v > top) v = top;
            top = v;
        }
        return v;
    }
    if(freq < VHF_TOP) { blk = 1; idx = (mhz >= 130) ? (mhz - 130) / 3 : 0; if(idx > 15) idx = 15; }
    else               { blk = 0; idx = (mhz >= 400) ? (mhz - 400) / 10 : 0; if(idx > 12) idx = 12; }

    uint8_t v = 0;
    if(rd55_flashRead(0xF000u + (group * 4u + blk) * 16u + idx, &v, 1) != 0) return 0;
    if((v == 0xFF) || (v < 0x20)) return 0;         /* blank or absurd */
    return v;
}

/* the same with the trim of Service -> PwrL / PwrM / PwrH (2 counts a step) */
__attribute__((section(".coldtext"), noinline)) static uint8_t txApcTrim(freq_t freq, uint8_t level)
{
    int32_t apc = txApc(freq, level);
    if(apc == 0) return 0;
    /* (26-30 MHz: the calibration as it is, the trims are those of VHF and UHF) */
    if(freq > LOWTX_HI) apc += 2 * config->pwrTrim[((freq < 300000000) ? 0 : 3) + level];
    if(apc < 0)    apc = 0;
    if(apc > 0xFF) apc = 0xFF;
    return (uint8_t) apc;
}

/* 0x36 = 0x007F: PA-CTL output off, PA gains 1 and 2 at their maximum. Tried
 * 2026-12-08 with the PA-CTL output on at every bias 1..255 (Service item,
 * since removed): no change at all, 6.7 W at most in UHF with the APC at 255
 * -- the PA-CTL pin does nothing on this board, the limit is the final
 * stage. */
static const uint16_t txSetup[][2] =
{
    {0x70, 0x0000}, {0x58, 0x0000}, {0x3F, 0x0000}, {0x59, 0x0028},
    {0x24, 0x87DF}, {0x31, 0x0000}, {0x40, 0x350A}, {0x47, 0x6042},
    {0x48, 0xB2BF}, {0x37, 0x9D1F}, {0x30, 0x0000}, {0x47, 0x6142},
    {0x30, 0x0000}, {0x51, 0x0000}, {0x52, 0x0292}, {0x7D, 0xE924},
    {0x30, 0x0200}, {0x7D, 0xE93F}, {0x36, 0x007F}
};

#define TX_COLD __attribute__((section(".coldtext"), noinline))

/*
 * APRS AFSK made by Tone1 of the BK4829, as the UV-K5 ports of the RP2040
 * project (firmware/f4hwn-v6, App/app/aprs.c APRS_SendTones), first done on
 * the RM-08 (2026-12-17, frames decoded, 3.0 kHz measured): REG_70 = tone 1
 * on at its lowest gain, REG_71 = f x 10.32444 written only when the tone
 * changes (a run of one tone stays phase continuous), the microphone ADC off
 * (REG_30 0xC3FA); the level is the deviation, REG_40 (AFSK_DEV). The bits
 * are clocked by TMR5 at 1200 Hz: the UV-K5 busy-waits on SysTick for the
 * whole frame, which would freeze every thread here. The state of the frame
 * (afsk_tx_t, aprs_tx.c) is stepped by the interrupt alone. The DAC keeps
 * the 1750 key and SSTV.
 */
static bool bkTone = false;

/* a tone level of the factory calibration (0xF210 block: 0xF211 CTCSS,
 * 0xF212 DCS, as V0.30 0x0800AE8C uses them), def when blank */
TX_COLD static uint8_t calLevel(uint32_t a, uint8_t def)
{
    uint8_t v = 0xFF;
    if((rd55_flashRead(a, &v, 1) != 0) || (v == 0xFF)) return def;
    return (uint8_t) (v & 0x7F);
}

/* transmit link again, with or without the microphone (RM-08 V0.15
 * 0x0801F96C: 0x30 = 0, 50 us, then the new value) */
TX_COLD static void txLink(void)
{
    writeReg(0x30, 0x0000);
    delayUs(50);
    writeReg(0x30, bkTone ? 0xC3FA : 0xC1FE);
}

/* Deviation of the APRS tones, set in the firmware (user, 2026-12-17: "pas
 * besoin du niveau, cela est réglé dans le firmware"): REG_40 bits 11:0,
 * Tone1 at its lowest gain (1) -- its lowest one already gave 3.5 kHz with
 * REG_40 at 0x50A. REG_40 is not linear, the deviation goes as its cube
 * (RM-08, the user's meter: 1106 -> 2.2 kHz, 1228 -> 3.0, 1276 -> 3.3,
 * 1290 -> 3.5, 1326 -> 3.6). 1228: 3.0 kHz on the RM-08, 2.94 kHz on the
 * RT-950 (LibreSDR, 144.800 MHz) -- the deviation is made inside the chip,
 * whatever the board. */
#define AFSK_DEV 1228u

static afsk_tx_t *volatile afskTx   = NULL;
static volatile bool       afskDone = false;
static volatile int8_t     afskCur  = 0;
static volatile uint16_t   bkReqHz  = 0;    /* tone asked for the next key-up */

static uint16_t toneWord(uint32_t hz)
{
    return (uint16_t) ((hz * 1032444u + 50000u) / 100000u);
}

/*
 * A tone on the speaker, in reception: the MCU has no path to the speaker,
 * only the audio outputs of the chips reach it. Tone1 of the main chip sent
 * to its audio output (REG_47 type 3, the beep of the UV-K5 firmwares:
 * BK4819_PlayTone), the receiver of that chip off for the time of the tone.
 * Asked by the UI thread, done here in the rtx thread (beepStep), between
 * two steps of the watch, which waits.
 */
#define BEEP_GAIN 40u
static volatile uint16_t beepReq = 0;       /* Hz, 0: none */
static uint16_t          beepHz  = 0;       /* on the chip */

void radio_rt950Beep(uint16_t hz)
{
    beepReq = hz;
}

TX_COLD static bool beepStep(long long now)
{
    uint16_t rq = beepReq;
    if(rq == beepHz) return (beepHz != 0);
    if(rq != 0)
    {
        if(beepHz == 0)
        {
            mainHome(now);
            if(secOn) bkWrite(otherChip(), 0x47, 0x6042);
            writeReg(0x47, 0x6342);
            writeReg(0x70, (uint16_t) (0x8000u | (BEEP_GAIN << 8)));
            writeReg(0x30, 0x0000);
            writeReg(0x30, 0x0302);         /* AF DAC, DISC mode, TX DSP */
            gpio_setPin(AUDIO_AMP_PWR);
        }
        writeReg(0x71, toneWord(rq));
    }
    else
    {
        writeReg(0x70, 0x0000);
        writeReg(0x71, 0x0000);
        writeReg(0x30, 0x0000);
        writeReg(0x30, 0xBFF1);
        if(!afOpen) gpio_clearPin(AUDIO_AMP_PWR);
        mT = now;
        applyAf();
    }
    beepHz = rq;
    return (rq != 0);
}

/* BENCH, NOT FOR A RELEASE (user, 24/12/2026): how fast the power control
 * (DAC2 -> PA) follows -- can a voice envelope (AM) go through it? Every
 * transmission: the carrier at 60 % of its APC value, modulated +-30 % by
 * a tone, 2 s each: none, 100, 300, 1000, 3000 Hz, and again. TMR5 at
 * 12 kHz writes the DAC. No APRS frame meanwhile. */
/* #define RT950_AMBENCH */
#ifdef RT950_AMBENCH
static int8_t   abSin[64] = { 0, 12, 25, 37, 49, 60, 71, 81, 90, 98, 106, 112, 117, 122, 125, 126, 127, 126, 125, 122, 117, 112, 106, 98, 90, 81, 71, 60, 49, 37, 25, 12, 0, -12, -25, -37, -49, -60, -71, -81, -90, -98, -106, -112, -117, -122, -125, -126, -127, -126, -125, -122, -117, -112, -106, -98, -90, -81, -71, -60, -49, -37, -25, -12 };
static volatile bool abOn = false;
static uint32_t abPh = 0, abStep = 0, abN = 0;
static uint8_t  abApc = 0, abSeg = 0;
static const uint16_t abHz[5] = { 0, 100, 300, 1000, 3000 };
#endif

void TIM5_IRQHandler(void) __asm__("_Z15TIM5_IRQHandlerv");

void __attribute__((used)) TIM5_IRQHandler(void)
{
    TIM5->SR = 0;
#ifdef RT950_AMBENCH
    if(abOn)
    {
        if(++abN >= 24000u)
        {
            abN    = 0;
            abSeg  = (uint8_t) ((abSeg + 1u) % 5u);
            abStep = (uint32_t) (((uint64_t) abHz[abSeg] << 32) / 12000u);
            abPh   = 0;
        }
        int32_t m = (abStep != 0) ? abSin[abPh >> 26] : 0;
        abPh += abStep;
        DAC->DHR8R2 = (uint32_t) ((abApc * (154 + ((77 * m) >> 7))) >> 8);
        return;
    }
#endif
    afsk_tx_t *t = afskTx;
    if(t == NULL) return;
    int tone = afsk_nextTone(t);
    if(tone < 0)
    {
        TIM5->CR1  = 0;
        TIM5->DIER = 0;
        afskTx   = NULL;
        afskDone = true;
        return;
    }
    if(tone != afskCur)
    {
        afskCur = (int8_t) tone;
        bkWriteRaw(cur, 0x71, toneWord(tone ? 2200u : 1200u));
    }
}

/* the tone of the next key-up: Tone1 of the chip in place of the
 * microphone (APRS frame: its mark, then radio_rt950AfskStart; calibration:
 * 2200 Hz held); 0: the usual source */
TX_COLD void radio_rt950BkTone(uint16_t hz)
{
    bkReqHz = hz;
}

/* the frame t (afsk_begin done) clocked out on the running transmission */
TX_COLD bool radio_rt950AfskStart(afsk_tx_t *t)
{
    if(!ready || (radioStatus != TX) || !bkTone) return false;
#ifdef RT950_AMBENCH
    if(abOn) return false;
#endif
    afskDone = false;
    afskCur  = 0;                           /* txSource left the mark on */
    RCC->APB1ENR |= RCC_APB1ENR_TIM5EN;
    __DSB();
    TIM5->CR1  = 0;
    TIM5->PSC  = (uint16_t) (SystemCoreClock / 1200000u - 1u);  /* 1.2 MHz */
    TIM5->ARR  = 999u;                                          /* 1200 Hz */
    TIM5->CNT  = 0;
    TIM5->EGR  = 1;
    TIM5->SR   = 0;
    afskTx     = t;
    TIM5->DIER = 1;
    NVIC_SetPriority(TIM5_IRQn, 3);
    NVIC_ClearPendingIRQ(TIM5_IRQn);
    NVIC_EnableIRQ(TIM5_IRQn);
    TIM5->CR1  = 1;
    return true;
}

bool radio_rt950AfskDone(void)
{
    return afskDone;
}

TX_COLD void radio_rt950AfskStop(void)
{
    if(RCC->APB1ENR & RCC_APB1ENR_TIM5EN)
    {
        TIM5->CR1  = 0;
        TIM5->DIER = 0;
        TIM5->SR   = 0;
    }
    NVIC_ClearPendingIRQ(TIM5_IRQn);
    afskTx = NULL;
}

/* Audio source of the transmission: the microphone goes straight to the
 * chip (PB8 low selects the radio microphone, unless an accessory is
 * plugged); the audio of the MCU (1750 Hz, APRS, SSTV) comes from DAC
 * channel 1 with PC12 high (nicAI950 board_packet_audio) */
static void txSource(void)
{
    if((config->txMcu != 0) && (bkReqHz != 0))
    {
        /* APRS tones by Tone1 (above): lowest gain, the level is the
         * deviation (AFSK_DEV); the microphone and the DAC out of the way */
        writeReg(0x71, toneWord(bkReqHz));
        writeReg(0x70, (uint16_t) (0x8000u | (1u << 8)));
        writeReg(0x40, (uint16_t) (0x3000u | AFSK_DEV));
        gpio_clearPin(AUDIO_DAC_SEL);
        gpio_setPin(AUDIO_MIC_SEL);
        if(!bkTone)
        {
            bkTone = true;
            if(radioStatus == TX) txLink();
        }
        return;
    }
    if(bkTone)
    {
        writeReg(0x70, 0x0000);
        writeReg(0x71, 0x0000);
        writeReg(0x40, 0x350A);             /* voice deviation, both widths */
        bkTone = false;
        if(radioStatus == TX) txLink();
    }
    if(config->txMcu == 0)
    {
        /* Microphone gain, register 0x7D bits 4:0, half a dB per step. The
         * stock value is the top of the register (31): the "Mic" setting
         * (dB, 0 to -15) can only bring it down. It was not applied at all:
         * the level was found too strong (user, 2026-12-05). */
        int32_t mic = 31 + 2 * (int32_t) config->micGain;
        if(mic < 0)  mic = 0;
        if(mic > 31) mic = 31;
        writeReg(0x7D, (uint16_t) (0xE920 | mic));
        gpio_clearPin(AUDIO_DAC_SEL);
        if(gpio_readPin(HEADSET_DET) != 0) gpio_clearPin(AUDIO_MIC_SEL);
        else                               gpio_setPin(AUDIO_MIC_SEL);
    }
    else
    {
        /*
         * Audio of the MCU: it goes in through the microphone input of the
         * chip, which does not level it as the FD6818 of the RD-55 does --
         * the amplitude of the DAC sets the deviation. The RD-55 value (8)
         * gave +-58 counts for a full-scale sample: the APRS frames came out
         * much weaker than those of the C62 (user, 2026-12-05). nicAI950
         * sends its packets at +-330 counts with the stock microphone gain:
         * that is level 5 (0 dB) here, the "Level" setting moves it by 3 dB
         * a step, up to what the bottom quarter of the DAC range holds.
         * Since the APRS frames go by Tone1 (2026-12-17, their deviation
         * fixed by AFSK_DEV), the APRS level is not used on this radio: the
         * DAC (1750 key, SSTV) stays at level 5, the nicAI950 value, as the
         * 1750 key always was.
         */
        void rd55dac_setLevel(uint16_t q8);
        writeReg(0x7D, 0xE93F);
        rd55dac_setLevel(45);
        gpio_setPin(AUDIO_MIC_SEL);
        gpio_setPin(AUDIO_DAC_SEL);
    }
}

void radio_txAudioSource()
{
    if(ready && (radioStatus == TX)) txSource();
}

void radio_enableTx()
{
    #ifndef RT950_TX_ENABLE
    return;
    #else
    if(!ready || (config->txDisable == 1)) return;
    if(opMode != OPMODE_FM) return;
    if(config->fmAm != 0) return;

    /* the two bands of the power amplifier; the HF segment is left out */
    freq_t freq = config->txFrequency;
    bool low = (freq >= LOWTX_LO) && (freq <= LOWTX_HI);
    if(!(((freq >= 136000000) && (freq <= 174000000)) ||
         ((freq >= 400000000) && (freq <= 520000000)) || low)) return;
    forceSel = 0;                           /* bench forcing never in TX */
    uint8_t chip = chipFor(freq);
    if(!chipOk[chip]) return;

    /* both receivers off, no power, speaker off, every path off */
    DAC->DHR12R2 = 0;
    txApcNow     = 0;
    for(uint8_t c = CHIP_A; c <= CHIP_B; c++)
    {
        bkWrite(c, 0x47, 0x6042);
        bkWrite(c, 0x30, 0x0000);
    }
    secOn  = false;
    secHz  = 0;
    oAt    = -1;
    oHold  = false;
    mAt    = -1;
    mHold  = false;
    wSeq   = wWantSeq - 1u;                 /* the watch set again at the next reception */
    gpio_clearPin(AUDIO_AMP_PWR);
    gpio_setPin(AUDIO_MUTE);
    pathsOff();
    setRelay(low);                          /* the HF path of the antenna */

    cur = chip;
    if(low)                 gpio_setPin(RF_HF_TX);
    else if(freq < VHF_TOP) gpio_setPin(RF_VHF_TX);
    else                    gpio_setPin(RF_UHF_TX);

    for(size_t i = 0; i < sizeof(txSetup) / sizeof(txSetup[0]); i++)
        writeReg((uint8_t) txSetup[i][0], txSetup[i][1]);

    /* IF filter and deviation, as the stock V0.30 (0x0801F7C6 sets 0x43 =
     * 0x4008 narrow / 0x3028 wide, 0x080203A8 sets 0x40 bits 11:0 = 0x50A in
     * both): the 12.5 kHz mode of the chip (0x43 bits 5:4) already halves
     * the deviation -- halving 0x40 as well left a quarter, and the CTCSS
     * close to nothing in narrow (user measure, 2026-12-22) */
    bool narrow = (config->bandwidth == BW_12_5);
    writeReg(0x43, narrow ? 0x4008 : 0x3028);
    writeReg(0x40, 0x350A);

    /* CTCSS / DCS, as nicAI950 configure_tone() */
    if(dcs_selValid(config->txDcs))
    {
        bool     inv  = (config->txDcs > DCS_CODE_COUNT);
        uint32_t word = dcs_codeWord(inv ? (uint8_t) (config->txDcs - DCS_CODE_COUNT) : config->txDcs);
        writeReg(0x07, 0x4AD7);
        writeReg(0x08, (uint16_t) (word & 0x0FFF));
        writeReg(0x08, (uint16_t) (0x8000 | ((word >> 12) & 0x0FFF)));
        /* BK4829: bit 13 SET = normal code, cleared = inverted, as the stock
         * V0.27 (0x0800D3D4: 0xA000, 0x8000 for type 3 only) and the RM-08
         * V0.15; the opposite (nicAI950) went out inverted (user test 14/12:
         * RT-950 "N" only heard as "I" by the RM-08). */
        writeReg(0x51, (uint16_t) (0x8000 | calLevel(0xF212u, 0x46) | (inv ? 0 : 0x2000)));
    }
    else if((config->txToneEn != 0) && (config->txTone != 0))
    {
        uint32_t word = ((uint32_t) config->txTone * 2064888u + 500000u) / 1000000u;
        writeReg(0x07, (uint16_t) (word & 0x1FFF));
        writeReg(0x51, (uint16_t) (0x9000 | calLevel(0xF211u, 0x46)));
    }
    else writeReg(0x51, 0x0000);

    setFrequency(freq);
    bkTone = false;                         /* txSetup cleared 0x70 */
    txSource();
    writeReg(0x30, bkTone ? 0xC3FA : 0xC1FE);
    delayMs(2);

    /* power, last */
    uint8_t level = (config->txPower >= 4000) ? 2 : ((config->txPower >= 2000) ? 1 : 0);
    int32_t apc = txApcTrim(freq, level);
    DAC->DHR8R2 = (uint32_t) apc;
    txApcNow    = (uint8_t) apc;
    #ifdef RT950_BOOTLOG
    rt950_log("RT950 tx: %lu kHz level %u apc %ld | 36=%04X 51=%04X 07=%04X 40=%04X 7D=%04X 2B=%04X 30=%04X",
              (unsigned long) (freq / 1000u), level, (long) apc, readReg(0x36), readReg(0x51),
              readReg(0x07), readReg(0x40), readReg(0x7D), readReg(0x2B), readReg(0x30));
    #endif

    radioStatus = TX;
#ifdef RT950_AMBENCH
    if(!bkTone && (apc != 0))
    {
        abApc = (uint8_t) apc; abSeg = 0; abN = 0; abStep = 0; abPh = 0;
        RCC->APB1ENR |= RCC_APB1ENR_TIM5EN;
        TIM5->CR1  = 0;
        TIM5->PSC  = (uint16_t) (SystemCoreClock / 1200000u - 1u);  /* 1.2 MHz */
        TIM5->ARR  = 99u;                                           /* 12 kHz  */
        TIM5->CNT  = 0;
        TIM5->EGR  = 1;
        TIM5->SR   = 0;
        abOn       = true;
        TIM5->DIER = 1;
        NVIC_SetPriority(TIM5_IRQn, 3);
        NVIC_ClearPendingIRQ(TIM5_IRQn);
        NVIC_EnableIRQ(TIM5_IRQn);
        TIM5->CR1  = 1;
    }
#endif
    #endif
}

void radio_disableRtx()
{
    if(ready) amFixReset();
    DAC->DHR12R2 = 0;                       /* PA power: none, first */
    txApcNow     = 0;
#ifdef RT950_AMBENCH
    abOn = false;
#endif
    radio_rt950AfskStop();                  /* Tone1 AFSK: no more bits */
    gpio_setPin(AUDIO_MIC_SEL);
    gpio_clearPin(AUDIO_DAC_SEL);
    if(ready)
    {
        writeReg(0x47, 0x6042);             /* audio output muted */
        writeReg(0x30, 0x0000);
        if(radioStatus == TX)
        {
            writeReg(0x36, 0x007F);
            writeReg(0x70, 0x0000);         /* Tone1 of the APRS tones */
        }
        if(secOn)
        {
            uint8_t other = (cur == CHIP_A) ? CHIP_B : CHIP_A;
            bkWrite(other, 0x47, 0x6042);
            bkWrite(other, 0x30, 0x0000);
        }
    }
    if(radioStatus == TX) txEnd = getTick();     /* no watch for 4.2 s */
    secOn = false;
    secHz = 0;
    oAt   = -1;
    oHold = false;
    mAt   = -1;
    mHold = false;
    wSeq  = wWantSeq - 1u;
    gpio_setPin(AUDIO_MUTE);
    pathsOff();

    radioStatus = OFF;
}

void radio_updateConfiguration()
{
    if(satFine && (radioStatus == RX) && (rxOnHz != 0))
    {
        freq_t  f = config->rxFrequency;
        uint8_t c[sizeof(rxOnCfg)];
        rxCfgSnap(c);
        int32_t d = (int32_t) (f - rxOnHz);
        if((memcmp(c, rxOnCfg, sizeof(c)) == 0) && (d > -50000) && (d < 50000) &&
           (chipFor(f) == cur) && (pathFor(f) == pathOn))
        {
            if(d != 0) radio_tuneRx(f);
            rxOnHz = f;
            return;
        }
    }
    if(radioStatus == RX) radio_enableRx();
    else if(ready) setBandwidth();
}

/*
 * Level over the bands: the front end has not the same gain everywhere.
 * Measured by the user with a generator at -110 dBm: the DbmCal that was
 * needed to read -110 (2026-12-26: 27 MHz -13, 50 MHz -5, 125 MHz FM -7,
 * 135 MHz -14, 145.5 MHz -20, 155 MHz -22, 350 MHz -11, 434 MHz -6; 2026-12-11: 401 MHz reads 4 dB over 434.2 MHz). dB
 * (tenths) added to the reading, linear between the points of a table, the
 * end values beyond; one table by chip, the DbmCal of the band (Service)
 * still applies on top.
 */
typedef struct { uint16_t mhz10; int16_t db10; } rssiPt_t;
static const rssiPt_t rssiHf[]  = { { 270, -130}, { 500,  -50} };
static const rssiPt_t rssiVhf[] = { {1250,  -70}, {1350, -140}, {1455, -200}, {1550, -220} };
static const rssiPt_t rssiUhf[] = { {3500, -110}, {4010, -100}, {4342, -60} };

static int16_t rssiCorr(freq_t f)
{
    const rssiPt_t *t = rssiUhf;
    int n = (int) (sizeof(rssiUhf) / sizeof(rssiUhf[0]));
    if(f < HF_TOP)       { t = rssiHf;  n = (int) (sizeof(rssiHf)  / sizeof(rssiHf[0])); }
    else if(f < VHF_TOP) { t = rssiVhf; n = (int) (sizeof(rssiVhf) / sizeof(rssiVhf[0])); }
    int32_t   m = (int32_t) (f / 100000u);              /* MHz x 10 */
    int32_t   c = t[n - 1].db10;
    if(m <= t[0].mhz10) c = t[0].db10;
    else
        for(int i = 0; i < n - 1; i++)
            if(m <= t[i + 1].mhz10)
            {
                c = t[i].db10 + (t[i + 1].db10 - t[i].db10) *
                    (m - t[i].mhz10) / (t[i + 1].mhz10 - t[i].mhz10);
                break;
            }
    return (int16_t) ((c >= 0) ? ((c + 5) / 10) : -((5 - c) / 10));
}

rssi_t radio_getRssi()
{
    int8_t cal = (config->rxFrequency < 300000000) ? config->rssiCalVhf
                                                   : config->rssiCalUhf;
    if(!ready) return -127;
    #ifdef RT950_BOOTLOG
    /* bench: a register of the chip in use written or read from the console
     * (bt_RT950.c), done here, in the thread that owns the bus */
    {
        extern volatile uint32_t rt950_pokeReq;
        uint32_t rq = rt950_pokeReq;
        if(rq != 0)
        {
            rt950_pokeReq = 0;
            uint8_t reg = (uint8_t) (rq >> 16);
            if(reg == 0xF4)
            {
                rxSwap = ((rq & 0xFFFF) != 0);
                pathsOff();
                rt950_log("RT950 rxSwap %u (UHF RX %s, HF RX %s)", (unsigned) rxSwap,
                          rxSwap ? "PE13" : "PE12", rxSwap ? "PE12" : "PE13");
                if((radioStatus == RX) && chipOk[chipFor(config->rxFrequency)])
                    startRx(config->rxFrequency);
            }
            else if(reg == 0xF3)
            {
                uint16_t v = (uint16_t) rq;
                forceSel = (v & 0x100) ? (uint16_t) (v & 0x1FF) : 0;
                rt950_log("RT950 force %s chip %c path %u", forceSel ? "on" : "off",
                          (chipFor(config->rxFrequency) == CHIP_A) ? 'A' : 'B',
                          (unsigned) pathFor(config->rxFrequency));
                if((radioStatus == RX) && chipOk[chipFor(config->rxFrequency)])
                    startRx(config->rxFrequency);
            }
            else if(reg == 0xF2)
            {
                /* not a register: the top of the HF path, MHz (70 stock) */
                uint32_t mhz = rq & 0xFFFF;
                if((mhz >= 18) && (mhz <= 280)) hfTop = mhz * 1000000u;
                rt950_log("RT950 hfTop = %u MHz", (unsigned) (hfTop / 1000000u));
                if((radioStatus == RX) && chipOk[chipFor(config->rxFrequency)])
                    startRx(config->rxFrequency);
            }
            else if((reg == 0xF0) || (reg == 0xF1))
            {
                /* not a register: the corners of the input equaliser, Hz */
                void rt950_eqSet(uint8_t which, uint16_t hz);
                rt950_eqSet((uint8_t) (reg - 0xF0), (uint16_t) rq);
                rt950_log("RT950 eq %u = %u Hz", (unsigned) (reg - 0xF0), (unsigned) (rq & 0xFFFF));
            }
            else
            {
                if(rq & 0x01000000u) writeReg(reg, (uint16_t) rq);
                rt950_log("RT950 bk %c reg %02X = %04X", (cur == CHIP_A) ? 'A' : 'B', reg, readReg(reg));
            }
        }
    }
    #endif
    /* (A trace of the audio level, every ~3 s, was here for a while: its 600
     * conversions and its long line held the rtx thread long enough for the
     * decoders to lose a block of samples each time -- torn SSTV pictures,
     * 2026-12-05. Nothing slow may be added in this function.) */
    /* the watch: asked, changed or dropped by the UI, applied here in the
     * rtx thread, then a step of each chip (no wait: a few register
     * accesses at most) */
    if(radioStatus == RX)
    {
        long long now = getTick();
        if(wWantSeq != wSeq) wReset(config->rxFrequency);
        if(!hfHold)
        {
            /* a tone on the speaker: the watch waits */
            if(!beepStep(now))
            {
                /* the scan first: a chip on a channel it confirms is not
                 * stepped by the watch meanwhile */
                uint8_t own = scanStep(now);
                if(!(own & 1)) mainStep(now);
                if(!(own & 2)) othStep(now);
            }
        }
    }
    /* the SI4732 heard (HF screen): the BK4829 are left alone, no step of
     * the watch, no level read on the bus (user, 2026-12-07) */
    if(hfHold) return -127;
    /* the level of the APRS frequency, while a chip is on it */
    {
        int8_t onP = -1;
        if((oAt >= 0) && (wOth[oAt].role == W_APRS))       onP = (int8_t) otherChip();
        else if((mAt >= 0) && (wMain[mAt].role == W_APRS)) onP = (int8_t) cur;
        if(onP >= 0)
        {
            freq_t  ph = (onP == (int8_t) cur) ? wMain[mAt].hz : secHz;
            int8_t  c2 = (ph < 300000000) ? config->rssiCalVhf : config->rssiCalUhf;
            int32_t r2 = bkRead((uint8_t) onP, 0x67) & 0x01FF;
            int16_t v  = (int16_t) ((r2 / 2) - 160 + c2 + rssiCorr(ph));
            if((secPeak == 0) || (v >= secPeak) || (++secPeakAge >= 48))
            {
                secPeak    = v;
                secPeakAge = 0;
            }
        }
    }
    /* the level of what the speaker plays: a VFO held by the other chip */
    if((radioStatus == RX) && (pickSrc() == 2))
    {
        int8_t  c2 = (secHz < 300000000) ? config->rssiCalVhf : config->rssiCalUhf;
        int32_t r2 = bkRead(otherChip(), 0x67) & 0x01FF;
        return (rssi_t) ((r2 / 2) - 160 + c2 + rssiCorr(secHz));
    }
    if(RT950_AM_FIX && (radioStatus == RX) && amRx())
    {
        amFixStep();
        int32_t raw = readReg(0x67) & 0x01FF;
        return (rssi_t) ((raw / 2) - 160 + cal + amFixGainDiff() +
                         rssiCorr(config->rxFrequency));
    }
    /* the main chip: on the VFO in use, or on a VFO of the watch */
    /* Not just after a tuning (the step of the watch above may have done one
     * in this very call: the register then reads near zero, -160 dBm), nor
     * during a look or a probe that hears nothing: the last level of X is
     * kept. With an APRS VFO in the band of X, half of the readings were
     * taken there and the meter at rest showed -145 dBm for -117 (user,
     * 20/12/2026). */
    static rssi_t keep  = -127;
    static bool   keepOk = false;
    bool settled = ((getTick() - mT) >= 10) && !scAway && ((mAt < 0) || mHold);
    if(settled || !keepOk)
    {
        freq_t  fm  = (mAt >= 0) ? wMain[mAt].hz : config->rxFrequency;
        int32_t raw = readReg(0x67) & 0x01FF;
        keep   = (rssi_t) ((raw / 2) - 160 + cal + rssiCorr(fm));
        keepOk = settled;
    }
    return keep;
}

void radio_tuneRx(freq_t freq)
{
    if(radioStatus != RX) return;

    // Same chip and path only: the RF switching stays as it is
    if((chipFor(freq) != cur) || (pathFor(freq) != pathOn)) return;

    writeReg(0x13, (freq > 630000000) ? 0x03FF : gainIdle);
    setFrequency(freq);
    writeReg(0x30, 0x0000);
    writeReg(0x30, 0xBFF1);
}

/*
 * A look at another frequency while receiving, about 170 ms with the audio
 * muted: true when the squelch would open there (radio_RD55.c). Only on the
 * chip and path in use; elsewhere the channel is taken as free.
 */
bool radio_rd55ChannelBusy(freq_t freq, uint8_t thr)
{
    if(!ready || (radioStatus != RX)) return false;
    if((chipFor(freq) != cur) || (pathFor(freq) != pathOn)) return false;

    writeReg(0x47, 0x6042);
    setFrequency(freq);
    writeReg(0x30, 0x0000);
    writeReg(0x30, 0xBFF1);

    delayMs(110);
    uint8_t low = 0;
    for(int i = 0; i < 3; i++)
    {
        if(i > 0) delayMs(30);
        uint16_t g = readReg(0x63) & 0xFF;
        uint8_t nz = (g > 31) ? 127 : (uint8_t) (g * 4);
        if((int) nz <= (int) thr - 1) low++;
    }

    setFrequency(config->rxFrequency);
    writeReg(0x30, 0x0000);
    writeReg(0x30, 0xBFF1);
    mAt   = -1;                                 /* the watch back on X */
    mHold = false;
    mT    = getTick();
    applyAf();

    return (low == 3);
}

/*
 * Squelch figure for rtx_squelchCheck(), 0 (clean signal) to 127: the glitch
 * count (register 0x63), see radio_RD55.c.
 */
uint8_t radio_getNoise()
{
    if(!ready || hfHold) return 127;           /* HF screen: not read */
    if(radioStatus != RX) return noiseOf(cur);
    /* the watch: the noise of what the speaker would play (src); closed
     * while a chip looks around or is on the APRS frequency */
    src = pickSrc();
    if(src < 0)  return 127;
    if(src == 2) return noiseOf(otherChip());
    return noiseOf(cur);
}

enum opstatus radio_getStatus()
{
    return radioStatus;
}
