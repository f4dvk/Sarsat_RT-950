/***************************************************************************
 *   Copyright (C) 2026 by Sarsat RT-950 contributors                      *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 3 of the License, or     *
 *   (at your option) any later version.                                   *
 ***************************************************************************/

/*
 * SI4732 broadcast receiver of the Radtel RT-950 Pro (AM / SW / FM, and SSB
 * with the patch of the user's own stock firmware, see tools/rt950_ssb.py).
 * Bit-banged I2C on PB6 (SCL) / PB7 (SDA), address 0x11, reset on PA6; the
 * antenna relay (PC4) low while it receives. Calls from one thread only.
 */
#ifndef SI4732_RT950_H
#define SI4732_RT950_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum si4732_mode
{
    SI4732_OFF = 0,
    SI4732_FM,          /* 64..108 MHz broadcast, 10 kHz units  */
    SI4732_AM,          /* 150 kHz..30 MHz, 1 kHz units          */
    SI4732_LSB,         /* SSB, needs the patch                  */
    SI4732_USB
};

/*
 * Service (si4732_RT950.c): the chip has one owner, a thread of its own. The
 * user interface and the bench ask for a state; the thread applies what
 * changed and reads the signal quality every 200 ms.
 */
typedef struct
{
    uint8_t  on;            /* 0: off, relay and audio back to the transceivers */
    uint8_t  mode;          /* enum si4732_mode                                */
    uint8_t  vol;           /* 0..63                                           */
    uint8_t  bw;            /* filter, the value of the chip (si4732_setBandwidth) */
    uint32_t khz;           /* tuned frequency, kHz (FM: kHz too)              */
    int16_t  bfo;           /* SSB: BFO, Hz                                    */
    uint8_t  seekSeq;       /* changed: seek from khz...                       */
    uint8_t  seekUp;        /* ...up or down,                                  */
    uint16_t seekStep;      /* by this spacing (kHz),                          */
    uint32_t seekLo, seekHi;/* inside these limits (kHz), wrapping             */
}
si4732_req_t;

enum { SI4732_ST_OFF = 0, SI4732_ST_BUSY, SI4732_ST_ON, SI4732_ST_SEEK, SI4732_ST_ERR };
enum { SI4732_E_NONE = 0, SI4732_E_NOCHIP, SI4732_E_NOPATCH };

typedef struct
{
    uint8_t  state;         /* SI4732_ST_...                                   */
    uint8_t  mode;          /* the mode it runs (or is starting)               */
    uint8_t  err;           /* SI4732_E_... when state is SI4732_ST_ERR        */
    uint8_t  rssi, snr;     /* dBuV, dB                                        */
    int8_t   off;           /* FM: frequency offset, kHz                       */
    uint8_t  valid;         /* the chip calls it a station                     */
    uint8_t  seekDone;      /* seekSeq of the last seek done...                */
    uint32_t seekKhz;       /* ...and where it stopped                         */
    uint32_t done;          /* sequence of the last request applied            */
    uint32_t rsqSeq;        /* counts the readings                             */
}
si4732_stat_t;

/* a copy is kept; returns the sequence number of the request in force */
uint32_t si4732_request(const si4732_req_t *r);
void     si4732_getRequest(si4732_req_t *r);
void     si4732_getStatus(si4732_stat_t *st);

/* Below: the chip itself, for the service thread only. */

/* reset, power up in that mode (the patch loaded for LSB / USB); false when
 * the chip does not answer, or SSB without a patch */
bool si4732_start(enum si4732_mode mode);

/* power down, relay back to the transceivers */
void si4732_stop(void);

enum si4732_mode si4732_current(void);

/* frequency in kHz (FM: kHz too, rounded to 10 kHz); SSB: BFO offset in Hz
 * for the fine tuning below the 1 kHz step */
bool si4732_tune(uint32_t khz);

/* AM / FM: seek the next station up or down inside lo..hi (kHz, wrapping),
 * by stepKhz; *khz: where it stopped */
bool si4732_seek(bool up, uint32_t loKhz, uint32_t hiKhz, uint16_t stepKhz, uint32_t *khz);
bool si4732_setBfo(int16_t hz);

/* volume 0..63 */
bool si4732_setVolume(uint8_t vol);

/* received level (dBuV) and SNR (dB) of the current tuning */
bool si4732_rsq(uint8_t *rssi, uint8_t *snr);

/* FM: frequency offset of the signal (kHz, signed) and the valid flag of
 * the last si4732_rsq(); 0 in AM / SSB */
int8_t si4732_freqOffset(bool *valid);

/* AM / SSB channel filter: AM 0 = 6 kHz, 1 = 4, 2 = 3, 3 = 2, 4 = 1 kHz;
 * SSB 0 = 1.2 kHz, 1 = 2.2, 2 = 3, 3 = 4 kHz */
bool si4732_setBandwidth(uint8_t bw);

/* the SSB patch appended to the firmware image (tools/rt950_ssb.py), or
 * NULL: SSB unavailable */
const uint8_t *si4732_patch(uint16_t *len);

/* chip revision (GET_REV: part number low byte, 0x20 for the Si4732-A10),
 * 0 when it does not answer */
uint8_t si4732_probe(void);

#ifdef __cplusplus
}
#endif

#endif /* SI4732_RT950_H */
