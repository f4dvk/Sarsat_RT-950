/*
 * SPDX-FileCopyrightText: Copyright 2020-2026 OpenRTX Contributors
 * 
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "interfaces/platform.h"
#include "core/gps.h"
#include <minmea.h>
#include <stdio.h>
#include "core/state.h"
#include "protocols/DECODERS/declog.h"
#include <string.h>
#include <stdbool.h>

#define KNOTS2KMH(x) ((((int) x) * 1852) / 1000)

static bool gpsEnabled = false;

/* UTC seconds since 1970 of an RMC date (two-digit year) and time; 0 when
 * the date is not plausible. Days from the civil date (H. Hinnant). */
static uint32_t rmcToUtc(const struct minmea_sentence_rmc *f)
{
    int y = 2000 + f->date.year, m = f->date.month, d = f->date.day;
    if((f->date.year < 24) || (f->date.year > 99) || (m < 1) || (m > 12) ||
       (d < 1) || (d > 31) || (f->time.hours < 0) || (f->time.hours > 23) ||
       (f->time.minutes < 0) || (f->time.minutes > 59) ||
       (f->time.seconds < 0) || (f->time.seconds > 60))
        return 0;
    y -= (m <= 2) ? 1 : 0;
    int era = y / 400;
    int yoe = y - era * 400;
    int doy = (153 * (m + ((m > 2) ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int32_t days = era * 146097 + doe - 719468;
    return (uint32_t) days * 86400u + (uint32_t) (f->time.hours * 3600 +
           f->time.minutes * 60 + f->time.seconds);
}

#ifdef CONFIG_RTC
static bool rtcSyncDone = false;
static void syncRtc(datetime_t timestamp)
{
    if(state.settings.gpsSetTime == false) {
        rtcSyncDone = false;
        return;
    }

    if(rtcSyncDone)
        return;

    platform_setTime(timestamp);
    rtcSyncDone = true;
}
#endif


#ifdef PLATFORM_RT950
/*
 * The module follows several constellations and sends one GSV series and one
 * GSA for each. Each series used to write the same twelve slots: the bars of
 * the GPS screen swapped every second and the count went 12/6, 12/11 (user,
 * 2026-12-20). The series of one second are now gathered, the twelve
 * strongest kept, and given to the screen at the next GGA. active_sats is
 * here one bit per slot of the table, not per satellite number: the numbers
 * of two constellations overlap. The k-th GSA goes with the k-th series.
 */
#define GSV_SYS 4
static gpssat_t gsvSat[12];
static uint8_t  gsvSys[12];
static uint8_t  gsvN, gsvCur, gsvGsaN, gsvSeen;
static uint16_t gsvTotal;
static char     gsvTalker[2];
static uint64_t gsvAct[GSV_SYS];

static void gsvAdd(const struct minmea_sentence_gsv *f, const char *sentence)
{
    if(f->msg_nr == 1)
    {
        bool same = gsvSeen && (sentence[1] == gsvTalker[0]) && (sentence[2] == gsvTalker[1]);
        if(gsvSeen && !same && (gsvCur < GSV_SYS - 1)) gsvCur++;
        if(!same) gsvTotal = (uint16_t) (gsvTotal + ((f->total_sats > 0) ? f->total_sats : 0));
        gsvTalker[0] = sentence[1];
        gsvTalker[1] = sentence[2];
        gsvSeen = 1;
    }
    if(!gsvSeen) return;
    for(int i = 0; i < 4; i++)
    {
        int nr = f->sats[i].nr, snr = f->sats[i].snr;
        if((nr <= 0) || (nr > 254)) continue;
        if(snr < 0) snr = 0;
        if(snr > 99) snr = 99;
        int slot = -1, weak = 0;
        for(int k = 0; k < gsvN; k++)
        {
            if((gsvSat[k].id == nr) && (gsvSys[k] == gsvCur)) { slot = k; break; }
            if(gsvSat[k].snr < gsvSat[weak].snr) weak = k;
        }
        if(slot >= 0) { if(snr <= gsvSat[slot].snr) continue; }
        else if(gsvN < 12) slot = gsvN++;
        else if(snr > gsvSat[weak].snr) slot = weak;
        else continue;
        gsvSat[slot].id        = (uint8_t) nr;
        gsvSat[slot].elevation = (uint8_t) f->sats[i].elevation;
        gsvSat[slot].azimuth   = (uint16_t) f->sats[i].azimuth;
        gsvSat[slot].snr       = (uint8_t) snr;
        gsvSys[slot]           = gsvCur;
    }
}

static void gsvPublish(gps_t *g)
{
    if(gsvSeen)
    {
        /* by constellation then by number: a bar keeps its place */
        for(int a = 1; a < gsvN; a++)
            for(int b = a; b > 0; b--)
            {
                uint16_t kb = (uint16_t) ((gsvSys[b] << 8) | gsvSat[b].id);
                uint16_t ka = (uint16_t) ((gsvSys[b - 1] << 8) | gsvSat[b - 1].id);
                if(ka <= kb) break;
                gpssat_t t = gsvSat[b]; gsvSat[b] = gsvSat[b - 1]; gsvSat[b - 1] = t;
                uint8_t  u = gsvSys[b]; gsvSys[b] = gsvSys[b - 1]; gsvSys[b - 1] = u;
            }
        memset(g->satellites, 0, sizeof(g->satellites));
        g->active_sats = 0;
        for(int k = 0; k < gsvN; k++)
        {
            g->satellites[k] = gsvSat[k];
            uint8_t sy = gsvSys[k];
            if((gsvGsaN > 0) && (sy >= gsvGsaN)) sy = (uint8_t) (gsvGsaN - 1);
            if((gsvSat[k].id < 64) && ((gsvAct[sy] >> gsvSat[k].id) & 1u))
                g->active_sats |= 1u << k;
        }
        g->satellites_in_view = (gsvTotal > 255) ? 255 : (uint8_t) gsvTotal;
    }
    gsvN = gsvCur = gsvGsaN = gsvSeen = 0;
    gsvTotal = 0;
    memset(gsvAct, 0, sizeof(gsvAct));
}
#endif

void gps_task(const struct gpsDevice *dev)
{
    char sentence[2*MINMEA_MAX_LENGTH];
    int ret;

    // No GPS, return
    if(dev == NULL)
        return;

    // Handle GPS turn on/off
    if(state.settings.gps_enabled != gpsEnabled)
    {
        gpsEnabled = state.settings.gps_enabled;

        if(gpsEnabled)
            gps_enable(dev);
        else
            gps_disable(dev);
    }

    // GPS disabled, nothing to do
    if(gpsEnabled == false)
        return;

    // Acquire a new NMEA sentence from GPS
    ret = gps_getSentence(dev, sentence, sizeof(sentence));
    if(ret <= 0)
        return;

    // Parse the sentence. Work on a local state copy to minimize the time
    // spent with the state mutex locked
    gps_t gps_data;
    pthread_mutex_lock(&state_mutex);
    gps_data = state.gps_data;
    pthread_mutex_unlock(&state_mutex);

    int32_t sId = minmea_sentence_id(sentence, false);
    switch(sId)
    {
        case MINMEA_SENTENCE_RMC:
        {
            struct minmea_sentence_rmc frame;
            if (minmea_parse_rmc(&frame, sentence))
            {
                gps_data.timestamp.hour = frame.time.hours;
                gps_data.timestamp.minute = frame.time.minutes;
                gps_data.timestamp.second = frame.time.seconds;
                gps_data.timestamp.day = 0;
                gps_data.timestamp.date = frame.date.day;
                gps_data.timestamp.month = frame.date.month;
                gps_data.timestamp.year = frame.date.year;
                gps_data.speed = KNOTS2KMH(minmea_toint(&frame.speed));
                // course over ground, also given by VTG when the module sends it
                gps_data.tmg_true = minmea_toint(&frame.course);
                #ifdef CONFIG_RTC
                if(frame.valid)
                    syncRtc(gps_data.timestamp);
                #endif
                #ifdef PLATFORM_RT950
                // FT8 slots (dec_ft8.h): the time of the module, also before
                // a fix once it has seen a satellite (a year set)
                if((frame.valid || (frame.date.year >= 24)) && (frame.time.hours >= 0))
                {
                    extern void ft8_clockGps(uint32_t sod);
                    ft8_clockGps((uint32_t) (frame.time.hours * 3600 + frame.time.minutes * 60 +
                                             frame.time.seconds));
                }
                #endif
                // time of the decoded frames (declog.h), no RTC needed
                if(frame.valid)
                {
                    uint32_t utc = rmcToUtc(&frame);
                    if(utc != 0) declog_setUtc(utc);
                }
            }
        }
        break;

        case MINMEA_SENTENCE_GGA:
        {
            struct minmea_sentence_gga frame;
            if (minmea_parse_gga(&frame, sentence))
            {
                #ifdef PLATFORM_RT950
                gsvPublish(&gps_data);
                #endif
                gps_data.latitude = minmea_tofixedpoint(&frame.latitude);
                gps_data.longitude = minmea_tofixedpoint(&frame.longitude);
                gps_data.fix_quality = frame.fix_quality;
                gps_data.satellites_tracked = frame.satellites_tracked;
                gps_data.altitude = minmea_toint(&frame.altitude);
            }
        }
        break;

        case MINMEA_SENTENCE_GSA:
        {
            struct minmea_sentence_gsa frame;
            #ifdef PLATFORM_RT950
            if (minmea_parse_gsa(&frame, sentence))
            {
                gps_data.hdop = minmea_toscaledint(&frame.hdop, 100);
                gps_data.fix_type = frame.fix_type;
                uint8_t k = (gsvGsaN < GSV_SYS) ? gsvGsaN : (GSV_SYS - 1);
                for (int i = 0; i < 12; i++)
                    if ((frame.sats[i] > 0) && (frame.sats[i] < 64))
                        gsvAct[k] |= 1ull << frame.sats[i];
                if (gsvGsaN < GSV_SYS) gsvGsaN++;
            }
            break;
            #endif
            gps_data.active_sats = 0;
            if (minmea_parse_gsa(&frame, sentence))
            {
                gps_data.hdop = minmea_toscaledint(&frame.hdop, 100);
                gps_data.fix_type = frame.fix_type;
                for (int i = 0; i < 12; i++)
                {
                    if (frame.sats[i] != 0 && frame.sats[i] < 31)
                    {
                        gps_data.active_sats |= 1 << (frame.sats[i] - 1);
                    }
                }
            }
        }
        break;

        case MINMEA_SENTENCE_GSV:
        {
            // Parse only sentences 1 - 3, maximum 12 satellites
            struct minmea_sentence_gsv frame;
            #ifdef PLATFORM_RT950
            if (minmea_parse_gsv(&frame, sentence)) gsvAdd(&frame, sentence);
            break;
            #endif
            if (minmea_parse_gsv(&frame, sentence) && (frame.msg_nr < 3))
            {
                // When the first sentence arrives, clear all the old data
                if (frame.msg_nr == 1)
                {
                    memset(&gps_data.satellites[0], 0x00, 12 * sizeof(gpssat_t));
                }

                gps_data.satellites_in_view = frame.total_sats;
                for (int i = 0; i < 4; i++)
                {
                    int index = 4 * (frame.msg_nr - 1) + i;
                    gps_data.satellites[index].id = frame.sats[i].nr;
                    gps_data.satellites[index].elevation = frame.sats[i].elevation;
                    gps_data.satellites[index].azimuth = frame.sats[i].azimuth;
                    gps_data.satellites[index].snr = frame.sats[i].snr;
                }
            }
        }
        break;

        case MINMEA_SENTENCE_VTG:
        {
            struct minmea_sentence_vtg frame;
            if (minmea_parse_vtg(&frame, sentence))
            {
                gps_data.speed = minmea_toint(&frame.speed_kph);
                gps_data.tmg_mag = minmea_toint(&frame.magnetic_track_degrees);
                gps_data.tmg_true = minmea_toint(&frame.true_track_degrees);
            }
        }
        break;

        // Ignore this message as we take data from RMC
        case MINMEA_SENTENCE_GLL: break;

        // These messages are never sent by the Jumpstar JS-M710 Module
        case MINMEA_SENTENCE_GST: break;
        case MINMEA_SENTENCE_ZDA: break;

        // Error handling
        case MINMEA_INVALID: break;
        case MINMEA_UNKNOWN: break;
    }

    // Update GPS data inside radio state
    pthread_mutex_lock(&state_mutex);
    state.gps_data = gps_data;
    pthread_mutex_unlock(&state_mutex);
}
