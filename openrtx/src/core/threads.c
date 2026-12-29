/*
 * SPDX-FileCopyrightText: Copyright 2020-2026 OpenRTX Contributors
 * 
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifdef PLATFORM_RD55
#if defined(PLATFORM_RD55)
#include "drivers/BT/bt_RD55.h"
#endif
#include "drivers/NVM/nvmem_RD55.h"
#endif
#include "hwconfig.h"
#include <pthread.h>
#include "core/ui.h"
#include "core/state.h"
#include "core/threads.h"
#include "rtx/decoders.h"
#include "core/graphics.h"
#include "interfaces/platform.h"
#include "interfaces/delays.h"
#include "interfaces/radio.h"
#include "core/event.h"
#include "rtx/rtx.h"
#include "rtx/aprstx.h"
#include <string.h>
#include "core/utils.h"
#include "core/input.h"
#include "core/backup.h"
#include "core/gps.h"
#include "core/voicePrompts.h"
#include "interfaces/cps_io.h"
#include "core/crumbs.h"

#if defined(PLATFORM_TTWRPLUS)
#include "pmu.h"
#endif

/* Freeze record screen (ui_v6.c) */
extern void v6_drawCrumbs(void);

/* Mutex for concurrent access to RTX state variable */
pthread_mutex_t rtx_mutex;

#ifndef CONFIG_NO_DMR
/**
 * \internal DMR settings in use: a codeplug DMR channel gives its colour
 * code, timeslot and contact (destination and call type); the VFO, the DMR
 * screen and a channel without contact take the DMR menu settings. The
 * contact is read from the codeplug once per contact change.
 */
static void dmrResolve(void)
{
    static uint16_t  ctIdx = 0;
    static bool      ctOk  = false;
    static contact_t ct;

    uint8_t  cc   = dmr_cfgCc(&state.settings);
    uint8_t  ts   = dmr_cfgTs(&state.settings);
    uint8_t  mode = dmr_cfgMode(&state.settings);
    /* TS split (user, 2026-11-14): one setting, DMR TS = transmission, the
     * reception on the other slot; every other mode on DMR TS both ways */
    uint8_t  rxts = (mode == DMR_MODE_SPLIT) ? (uint8_t) ((ts == 2) ? 1 : 2) : ts;
    uint32_t dst  = dmr_cfgTg(&state.settings);
    bool     priv = (state.settings.dmr_call != 0);
    uint16_t ci   = 0;

    if(!state.dmr_test && state.chan_mem && (state.channel.mode == OPMODE_DMR))
    {
        cc   = state.channel.dmr.txColorCode;
        ts   = (state.channel.dmr.dmr_timeslot == 2) ? 2 : 1;
        mode = dmr_chanMode(&state.channel);
        rxts = (mode == DMR_MODE_SPLIT) ? (uint8_t) ((ts == 2) ? 1 : 2) : ts;
        ci   = state.channel.dmr.contact_index;
    }

    if(ci != ctIdx)
    {
        ctIdx = ci;
        ctOk  = (ci != 0) && (cps_readContact(&ct, ci) == 0) && (ct.info.dmr.id != 0);
        if(ctOk) ct.name[sizeof(state.dmr_ct) - 1] = '\0';
    }

    state.dmr_ct[0] = '\0';
    if((ci != 0) && ctOk)
    {
        dst  = ct.info.dmr.id;
        priv = (ct.info.dmr.contactType == PRIVATE);
        strncpy(state.dmr_ct, ct.name, sizeof(state.dmr_ct) - 1);
        state.dmr_ct[sizeof(state.dmr_ct) - 1] = '\0';
    }

    state.dmr_cc   = cc;
    state.dmr_ts   = ts;
    state.dmr_mode = mode;
    state.dmr_rxts = rxts;
    state.dmr_dst  = dst;
    state.dmr_priv = priv;
}
#endif /* CONFIG_NO_DMR */

/**
 * \internal Thread managing user input and UI
 */
void *ui_threadFunc(void *arg)
{
    (void) arg;

    kbd_msg_t   kbd_msg;
    rtxStatus_t rtx_cfg = { 0 };
    bool        sync_rtx = true;
    long long   time     = 0;

    // Load initial state and update the UI
    ui_saveState();
    ui_updateGUI();

    // Keep the splash screen 1.5 s before rendering the new UI screen
    sleepFor(1u, 500u);
    #ifdef PLATFORM_RT950
    {
        extern void rt950_splashEnd(void);
        rt950_splashEnd();
    }
    #endif

    #ifdef PLATFORM_RT950
    {
        // memory channels back before the first screen, not after it
        extern void ui_restoreMem(bool *sync_rtx);
        pthread_mutex_lock(&state_mutex);
        ui_restoreMem(&sync_rtx);
        ui_saveState();
        pthread_mutex_unlock(&state_mutex);
        ui_updateGUI();
    }
    #endif

    if(crumbs_wdtReset())
    {
        v6_drawCrumbs();
        gfx_render();
        long long until = getTick() + 20000;
        kbd_msg_t k;
        while((getTick() < until) && !(input_scanKeyboard(&k) && k.keys))
            sleepFor(0u, 50u);
        ui_updateGUI();
    }
    gfx_render();

    while(state.devStatus != SHUTDOWN)
    {
        time = getTick();

        crumb(CR_UI, 1);
        if(input_scanKeyboard(&kbd_msg))
        {
            ui_pushEvent(EVENT_KBD, kbd_msg.value);
        }

        crumb(CR_UI, 2);
        pthread_mutex_lock(&state_mutex);   // Lock r/w access to radio state
        crumb(CR_UI, 3);
        ui_updateFSM(&sync_rtx);            // Update UI FSM
        ui_saveState();                     // Save local state copy
        pthread_mutex_unlock(&state_mutex); // Unlock r/w access to radio state

        crumb(CR_UI, 4);
        vp_tick();                           // continue playing voice prompts in progress if any.

        // If synchronization needed take mutex and update RTX configuration
        if(sync_rtx)
        {
            crumb(CR_UI, 5);
            pthread_mutex_lock(&state_mutex);
#ifndef CONFIG_NO_DMR
            dmrResolve();
#endif
            pthread_mutex_unlock(&state_mutex);

            crumb(CR_UI, 6);
            /* RT-950, a decoder kept on a VFO while ANOTHER VFO is in use
             * (user, 20/12/2026): the receiver stays in decoder mode on the
             * VFO of the decoder, the VFO in use is watched with the others.
             * The PTT ends it (ui.c vfoDecSync). */
#ifdef PLATFORM_RT950
            bool   bgd = state.vfo_dec_bg && (state.channel.mode == OPMODE_FM);
            const channel_t *ech = bgd ? rt950_vfoChAbs(&state, rt950_rxVfo(&state)) : &state.channel;
#else
            bool   bgd = false;
            const channel_t *ech = &state.channel;
#endif
            uint8_t eMode = bgd ? (uint8_t) OPMODE_DECODER : (uint8_t) state.channel.mode;
            freq_t  eRx   = ech->rx_frequency;
            uint8_t eBw   = ech->bandwidth;
            (void) eBw;
            pthread_mutex_lock(&rtx_mutex);
#ifndef CONFIG_NO_DMR
            rtx_cfg.opMode      = state.dmr_test ? OPMODE_DMR : eMode;
#else
            rtx_cfg.opMode      = eMode;
#endif
            rtx_cfg.bandwidth   = eBw;
            rtx_cfg.rxFrequency = eRx;
            rtx_cfg.txFrequency = state.channel.tx_frequency;
            rtx_cfg.txPower     = state.channel.power;
            rtx_cfg.sqlLevel    = state.monitor ? 0 : state.settings.sqlLevel;
#ifdef PLATFORM_RT950
            rtx_cfg.sarsatGain  = rt950_decGain(&state.settings,
                                      (eMode == OPMODE_DECODER) &&
                                      dec_rawTap(state.decoder));
#else
            rtx_cfg.sarsatGain  = state.settings.sarsat_gain;
#endif
            rtx_cfg.decoder     = state.decoder;
            rtx_cfg.afMute      = state.dec_mute ? 1 : 0;
#ifdef PLATFORM_RT950
            rtx_cfg.decVfo      = ((state.vfo_dec_on || bgd) && (eMode == OPMODE_DECODER)) ? 1 : 0;
#endif
            rtx_cfg.ismScan     = state.ism_scan && (eMode == OPMODE_DECODER) &&
                                  (state.decoder == DEC_ISM);
            // Background APRS like the UV-K5 v6: FM reception on 144-148 MHz
#ifdef PLATFORM_RD55
            // RD-55: only on the frequency of the APRS channel (memory 200),
            // in VFO or on a memory channel
            rtx_cfg.aprsListen  = (state.settings.aprs_fm_off == 0) &&
                                  (eMode == OPMODE_FM) &&
                                  cps_rd55_isAprsFreq(eRx);
#ifdef PLATFORM_RT950
            // RT-950: the VFO chosen for APRS (Modes -> AprsVFO). In use: the
            // decoder runs on it. Not in use: it is watched, with the third
            // VFO, beside the VFO in use, each on the receiver of its band,
            // taking turns where they share one (radio_RT950.c, the watch);
            // the decoder runs while no VFO is heard.
            {
                extern bool radio_rt950Watch(freq_t aprs, freq_t y1, freq_t y2, freq_t mainHz,
                                             const uint16_t yTone[2], const uint8_t yDcs[2],
                                             const uint8_t yAm[2]);
                extern bool sat_aprsWanted(void);
                bool   act = false;
                bool   fm  = (eMode == OPMODE_FM);
                /* a satellite followed: no watch, the receiver stays on it */
                bool   sat = state.sat_on;
                /* a decoder kept on the VFO in use: the APRS VFO is still
                 * watched, its frames go to the APRS decoder beside (rtx,
                 * decAprs) */
                bool   vdec = (rtx_cfg.decVfo != 0);
                freq_t sec = ((fm || vdec) && !sat) ? rt950_aprsVfoFreqRx(&state, &act) : 0;
                rtx_cfg.decAprs = (vdec && (sec != 0) && (state.settings.aprs_fm_off == 0)) ? 1 : 0;
                freq_t   y[2]  = { 0, 0 };
                /* each watched VFO keeps its own tone squelch */
                uint16_t yt[2] = { 0, 0 };
                uint8_t  yd[2] = { 0, 0 };
                uint8_t  ya[2] = { 0, 0 };  /* in AM: watched with its modulation */
                uint8_t a = state.settings.aprs_vfo;
                /* two VFOs on the screen: C is not watched for voice; when it
                 * is the APRS VFO the second receiver stays on it, hidden
                 * (user, 19/12/2026) */
                bool two = (state.settings.vfo2 != 0);
                /* a decoder kept on the VFO in use (Display -> VfoDec): the
                 * other VFO is still watched, the decoder reads under the squelch */
                if((fm || vdec) && !sat && (state.settings.dw_off == 0))
                {
                    /* the VFOs that are neither in use nor the APRS one
                     * (all the others when no VFO is on APRS); none with
                     * Channels -> DualW off, the APRS VFO still watched */
                    /* (sel: the VFO the receiver is on -- the one of the
                     * decoder while another VFO is in use, that one is then
                     * watched as any other) */
                    uint8_t sel = rt950_rxVfo(&state);
                    uint8_t n = 0;
                    for(uint8_t i = 0; i < 3; i++)
                    {
                        if((i == sel) || (i == (uint8_t) (a - 1))) continue;
                        if(two && (i == 2)) continue;
                        /* its memory channel when it was left in MR, else its
                         * VFO frequency (state.h rt950_vfoCh) */
                        const channel_t *c = rt950_vfoChAbs(&state, i);
                        if(c->mode == OPMODE_FM)
                        {
                            yt[n] = c->fm.rxToneEn ? ctcss_tone[c->fm.rxTone] : 0;
                            yd[n] = c->fm.rxDcs;
                            ya[n] = c->am ? 1 : 0;
                            if(ya[n]) { yt[n] = 0; yd[n] = 0; }    /* no tone squelch in AM */
                            y[n++] = c->rx_frequency;
                        }
                    }
                }
                bool dual = radio_rt950Watch(sec, y[0], y[1], eRx,
                                             yt, yd, ya);
                if((state.settings.aprs_fm_off == 0) && fm && (act || dual))
                    rtx_cfg.aprsListen = true;
                /* its APRS digipeater (ISS on 145.825): the decoder on it */
                if(sat)
                    rtx_cfg.aprsListen = (state.settings.aprs_fm_off == 0) && fm &&
                                         sat_aprsWanted();
            }
#endif
#else
            rtx_cfg.aprsListen  = (state.settings.aprs_fm_off == 0) &&
                                  (eMode == OPMODE_FM) &&
                                  (eRx >= 144000000) &&
                                  (eRx <= 148000000);
#endif
            // On an APRS frequency the AT1846S RX gain is at least the
            // decoders' gain (with a lowered Gain RX the packets were lost in
            // the board noise). The RX audio follows the channel W/N setting
            // (2026-11-14: no forced flat audio any more): FM voice profile on
            // WIDE / NARROW, discriminator (flat) audio on DISC W / DISC N.
            {
                static const freq_t aprsFreqs[] = { 144800000, 144390000, 145175000,
                                                    144640000, 144660000, 144575000,
                                                    145825000 };
                bool onAprs = false;
                for(size_t k = 0; k < sizeof(aprsFreqs) / sizeof(aprsFreqs[0]); k++)
                {
                    freq_t f = eRx, a = aprsFreqs[k];
                    if(((f > a) ? f - a : a - f) <= 6000) onAprs = true;
                }
#ifdef PLATFORM_RD55
                onAprs = true;      // aprsListen already means: on the APRS channel
#endif
                rtx_cfg.aprsFreq = rtx_cfg.aprsListen && onAprs;
            }
            rtx_cfg.fmDiscri    = (eMode == OPMODE_FM) && state.channel.discri;
            rtx_cfg.fmAm        = (eMode == OPMODE_FM) && state.channel.am;
            rtx_cfg.amBoost     = am_boost(&state.settings);
            // APRS beacon timer: only where the transmitter sits on an APRS
            // frequency, a beacon asked by hand goes out on any FM frequency
            {
                static const freq_t aprsTxFreqs[] = { 144800000, 144390000, 145175000,
                                                      144640000, 144660000, 144575000,
                                                      145825000 };
                bool on = false;
                for(size_t k = 0; k < sizeof(aprsTxFreqs) / sizeof(aprsTxFreqs[0]); k++)
                    if(state.channel.tx_frequency == aprsTxFreqs[k]) on = true;
#ifdef PLATFORM_RD55
                // RD-55: the frames go out on the APRS channel (memory 200)
                // whatever the VFO or the memory channel in use
                on = true;
#endif
                uint8_t bi = state.settings.aprs_beacon;
                rtx_cfg.aprsBeacon = (on && (eMode == OPMODE_FM) &&
                                      (bi < APRS_BCN_N)) ? aprsBeaconMin[bi] : 0;
#ifdef PLATFORM_RD55
                // SmartBeaconing, car and on foot
                if((eMode == OPMODE_FM) && (bi >= APRS_BCN_N) && (bi < APRS_BCN_COUNT))
                    rtx_cfg.aprsBeacon = (bi == APRS_BCN_N) ? APRS_BCN_SB_CAR : APRS_BCN_SB_FOOT;
#endif
                rtx_cfg.aprsLevel  = state.settings.aprs_lvl;
                rtx_cfg.txMcu      = 0;
            }
            // Audio spectrum of the VFO screen, squelch open or closed
            rtx_cfg.afSpectrum  = (state.settings.afspec_off == 0) &&
                                  (eMode == OPMODE_FM);
            // (a decoder kept on the VFO in use, RT-950: no spectrum, its 6 KB
            // are left to the decoders -- user, 19/12/2026)
#ifdef PLATFORM_RT950
            // the HF screen: its waterfall is this spectrum (ui_hf.c)
            {
                bool hf_isOpen(void);
                if(hf_isOpen() && (eMode == OPMODE_FM))
                    rtx_cfg.afSpectrum = true;
            }
#endif
            rtx_cfg.micGain     = state.settings.mic_gain;
#ifdef PLATFORM_RT950
            {
                /* one correction per band (UV-K5 bands): the radio driver
                 * gets the one of each of its two receivers, the frequency
                 * in use on one side of 300 MHz and, on the other side, the
                 * APRS VFO of the second receiver */
                freq_t rx  = eRx;
                freq_t sec = rt950_aprsVfoFreqRx(&state, NULL);
                freq_t fv  = (rx < 300000000u) ? rx : (((sec != 0) && (sec < 300000000u)) ? sec : 145000000u);
                freq_t fu  = (rx >= 300000000u) ? rx : ((sec >= 300000000u) ? sec : 435000000u);
                rtx_cfg.rssiCalVhf = rt950_rssiCal(&state.settings, rt950_rssiBand(fv));
                rtx_cfg.rssiCalUhf = rt950_rssiCal(&state.settings, rt950_rssiBand(fu));
            }
#else
            rtx_cfg.rssiCalVhf  = state.settings.rssi_cal_vhf;
            rtx_cfg.rssiCalUhf  = state.settings.rssi_cal_uhf;
#endif
            rtx_cfg.freqCal     = state.settings.freq_cal;
            rtx_cfg.dmrTxCal    = state.settings.dmr_txcal;
            rtx_cfg.rxAudioGain = 15 - ((state.settings.audio_atten > 15) ? 15
                                         : state.settings.audio_atten);
            // tones only on FM: elsewhere the union holds other data
            bool isFm = (eMode == OPMODE_FM);
            rtx_cfg.rxToneEn    = isFm ? state.channel.fm.rxToneEn : 0;
            rtx_cfg.rxTone      = isFm ? ctcss_tone[state.channel.fm.rxTone] : 0;
            rtx_cfg.txToneEn    = isFm ? state.channel.fm.txToneEn : 0;
            rtx_cfg.txTone      = isFm ? ctcss_tone[state.channel.fm.txTone] : 0;
            // DCS only exists for FM channels (the union holds DMR data otherwise)
            rtx_cfg.rxDcs       = (eMode == OPMODE_FM) ? state.channel.fm.rxDcs : 0;
            rtx_cfg.txDcs       = (eMode == OPMODE_FM) ? state.channel.fm.txDcs : 0;
            rtx_cfg.toneEn      = state.tone_enabled;
            rtx_cfg.tonePtt     = state.tone_key && (eMode == OPMODE_FM);
            rtx_cfg.toneHz      = (uint16_t) (1750 + state.settings.tone_trim);
            rtx_cfg.dmrDst      = state.dmr_dst;
            rtx_cfg.dmrCc       = state.dmr_cc;
            rtx_cfg.dmrTs       = state.dmr_ts;
            rtx_cfg.dmrPriv     = state.dmr_priv ? 1 : 0;
            rtx_cfg.dmrMode     = state.dmr_mode;
            rtx_cfg.dmrRxTs     = state.dmr_rxts;

            // Enable Tx if channel allows it and we are in UI main screen
            freq_t txf = state.channel.tx_frequency;
            bool   ham = ((txf >= 144000000) && (txf <= 146000000)) ||
                         ((txf >= 430000000) && (txf <= 440000000));
#ifdef PLATFORM_RT950
            // the lock lets through the CB (40 CEPT channels) and the 10 m
            // band; the rest of 26-30 MHz needs it off
            ham = ham || ((txf >= 26965000) && (txf <= 27405000)) ||
                         ((txf >= 28000000) && (txf <= 29700000));
#endif
            rtx_cfg.txDisable = state.channel.rx_only || state.txDisable || bgd ||
                                (state.settings.tx_lock && !ham);
            // APRS beacon and calibration tone: sent from the menus too,
            // where state.txDisable switches the PTT off
#ifdef PLATFORM_RD55
            // the APRS frames go out on the APRS channel (memory 200), not on
            // the frequency in use: the lock on the amateur bands is judged
            // there (with F Lock, a message asked from a VFO on 173.700 never
            // left), and a VFO in receive only does not hold them
            {
                extern uint32_t cps_rd55_aprsTxFreq(void);
                freq_t af  = cps_rd55_aprsTxFreq();
                bool   ah  = ((af >= 144000000) && (af <= 146000000)) ||
                             ((af >= 430000000) && (af <= 440000000));
                rtx_cfg.aprsTxOk = (eMode == OPMODE_FM) && !(state.settings.tx_lock && !ah);
            }
#else
            rtx_cfg.aprsTxOk  = (eMode == OPMODE_FM) && !state.channel.rx_only &&
                                !(state.settings.tx_lock && !ham);
#endif
            // digipeater and KISS TNC: where the background APRS decoder runs
            rtx_cfg.aprsDigi  = (rtx_cfg.aprsListen && rtx_cfg.aprsTxOk)
                                ? ((state.settings.aprs_cfg >> 6) & 0x03) : 0;
            rtx_cfg.aprsKiss  = state.aprs_kiss && rtx_cfg.aprsListen;

            // Copy new M17 CAN, source and destination addresses
            rtx_cfg.can = state.settings.m17_can;
            rtx_cfg.canRxEn = state.settings.m17_can_rx;
            strncpy(rtx_cfg.source_address,      state.settings.callsign, 10);
            memset(rtx_cfg.destination_address, 0, sizeof(rtx_cfg.destination_address));
            memcpy(rtx_cfg.destination_address, state.settings.m17_dest,
                   sizeof(state.settings.m17_dest) - 1);
            memcpy(rtx_cfg.pwrTrim, state.settings.pwr_trim, sizeof(rtx_cfg.pwrTrim));

            pthread_mutex_unlock(&rtx_mutex);

            crumb(CR_UI, 7);
            rtx_configure(&rtx_cfg);
            sync_rtx = false;
        }

        // Update UI and render on screen, if necessary
        crumb(CR_UI, 8);
        #ifdef RD55_TRACE
        long long trT1 = getTick();
        #endif
        bool drawn = ui_updateGUI();
        #ifdef RD55_TRACE
        long long trT2 = getTick();
        #endif
        if(drawn == true)
        {
            crumb(CR_UI, 9);
            gfx_render();
        }
        crumb(CR_UI, 10);

        #ifdef RD55_TRACE
        {
            // once a second: longest loop, FSM, drawing and rendering times (ms)
            extern void rd55_trace(char tag, const uint16_t *v, uint8_t n);
            static uint16_t trMax[4] = { 0, 0, 0, 0 };
            static uint16_t trN = 0;
            static long long trLast = 0;
            long long trT3 = getTick();
            uint16_t d[4] = { (uint16_t) (trT3 - time), (uint16_t) (trT1 - time),
                              (uint16_t) (trT2 - trT1), (uint16_t) (trT3 - trT2) };
            for(int i = 0; i < 4; i++) if(d[i] > trMax[i]) trMax[i] = d[i];
            trN++;
            if((trT3 - trLast) >= 1000)
            {
                uint16_t v[5] = { trN, trMax[0], trMax[1], trMax[2], trMax[3] };
                rd55_trace('U', v, 5);
                trLast = trT3;
                trN = 0;
                for(int i = 0; i < 4; i++) trMax[i] = 0;
            }
        }
        #endif

        // 40Hz update rate for keyboard and UI
        time += 25;
        sleepUntil(time);
    }

    ui_terminate();
    gfx_terminate();

    return NULL;
}

/**
 * \internal Thread managing the device and update the global state variable.
 */
void *main_thread(void *arg)
{
    (void) arg;

    long long time = 0;

    #if defined(CONFIG_GPS)
    const struct gpsDevice *gps = platform_initGps();
    if(gps != NULL)
        state.gpsDetected = true;
    #endif

    crumbs_start();
    while(state.devStatus != SHUTDOWN)
    {
        time = getTick();
        crumbs_feed();

        #if defined(PLATFORM_TTWRPLUS)
        pmu_handleIRQ();
        #endif

        // Check if power off is requested
        crumb(CR_DEV, 1);
        pthread_mutex_lock(&state_mutex);
        crumb(CR_DEV, 2);
        if(platform_pwrButtonStatus() == false)
            state.devStatus = SHUTDOWN;
        pthread_mutex_unlock(&state_mutex);

        // Run GPS task
        #if defined(CONFIG_GPS)
        gps_task(gps);
        #endif

        #if defined(PLATFORM_RD55)
        // Bluetooth link: picture transfer
        rd55bt_task();
        #endif

        // Run state update task
        crumb(CR_DEV, 3);
        state_task();
        crumb(CR_DEV, 4);

        // Run this loop once every 5ms
        time += 5;
        sleepUntil(time);
    }

    return NULL;
}

/**
 * \internal Thread for RTX management.
 */
void *rtx_threadFunc(void *arg)
{
    (void) arg;

    rtx_init(&rtx_mutex);

    while(state.devStatus == RUNNING)
    {
        rtx_task();
    }

    rtx_terminate();

    return NULL;
}

/**
 * \internal This function creates all the system tasks and mutexes.
 */
void create_threads()
{
    // Create RTX state mutex
    pthread_mutex_init(&rtx_mutex, NULL);

    // Create rtx radio thread
    pthread_attr_t rtx_attr;
    pthread_attr_init(&rtx_attr);

    #ifndef __ZEPHYR__
    pthread_attr_setstacksize(&rtx_attr, RTX_THREAD_STKSIZE);
    #else
    void *rtx_thread_stack = malloc(RTX_THREAD_STKSIZE * sizeof(uint8_t));
    pthread_attr_setstack(&rtx_attr, rtx_thread_stack, RTX_THREAD_STKSIZE);
    #endif

    #ifdef _MIOSIX
    // Max priority for RTX thread when running with miosix rtos
    struct sched_param param;
    param.sched_priority = THREAD_PRIO_HIGH;
    pthread_attr_setschedparam(&rtx_attr, &param);
    #endif

    pthread_t rtx_thread;
    pthread_create(&rtx_thread, &rtx_attr, rtx_threadFunc, NULL);

    // Create UI thread
    pthread_attr_t ui_attr;
    pthread_attr_init(&ui_attr);

    #ifndef __ZEPHYR__
    pthread_attr_setstacksize(&ui_attr, UI_THREAD_STKSIZE);
    #else
    void *ui_thread_stack = malloc(UI_THREAD_STKSIZE * sizeof(uint8_t));
    pthread_attr_setstack(&ui_attr, ui_thread_stack, UI_THREAD_STKSIZE);
    #endif

    pthread_t ui_thread;
    pthread_create(&ui_thread, &ui_attr, ui_threadFunc, NULL);
}
