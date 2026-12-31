/***************************************************************************
 *   Radtel RT-950 Pro: the three VFO panel under the RD-55 screen.        *
 *                                                                         *
 *   SPDX-License-Identifier: GPL-3.0-or-later                             *
 ***************************************************************************/

#ifndef DISPLAY_RT950_H
#define DISPLAY_RT950_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What the main screen shows of one VFO */
typedef struct
{
    uint32_t rxHz;          /* receive frequency                          */
    int32_t  txOffHz;       /* transmit - receive, 0 simplex              */
    uint8_t  mode;          /* 0 FM, 1 AM, 2 DISC, 3 decoder (YSF...)     */
    uint8_t  mr;            /* 1 on a memory channel                      */
    uint16_t chan;          /* memory channel number, from 1              */
    uint8_t  wide;          /* 1: 25 kHz, 0: 12.5 kHz                     */
    uint8_t  aprs;          /* 1: the VFO chosen for APRS (second receiver) */
    char     pwr;           /* power: 'L', 'M', 'H'                       */
    char     name[12];      /* channel name, "" in VFO                    */
    uint8_t  sweep;         /* the scan probes and the channel shown does
                             * not move: "scan en cours" in place of its
                             * name (user, 20/12/2026)                    */
    char     input[8];      /* frequency being typed ("433.9--"), else "" */
    uint8_t  heard;         /* the watch plays it (not the VFO in use)    */
    uint8_t  scan;          /* it scans the memory channels marked for it */
    uint8_t  scanAt, scanN; /* ...the channel it is on, from 1, of how many */
    char     tone[8];       /* last, the offsets of the others kept (fast
                             * flash full); sub-audio tone: "CT88.5" both ways, "T88.5"
                             * sent only, "R88.5" expected only, "D023N"
                             * DCS, "" none                               */
}
rt950Vfo_t;

typedef struct
{
    bool       popup;       /* the APRS station sheet, full screen
                             * (rt950_popSet), over the main screen       */
    bool       native;      /* the main screen: drawn by the display driver
                             * at the panel resolution; else the 160 x 128
                             * framebuffer of the user interface, enlarged */
    uint8_t    active;      /* VFO in use, 0..2                           */
    bool       two;         /* two VFOs on the screen, A and B: taller
                             * blocks, C not shown (Display -> 2 VFO)     */
    uint8_t    status;      /* 0 standby, 1 receiving, 2 transmitting     */
    bool       spectrum;    /* audio spectrum on: in the VFO in use       */
    int16_t    rssi;        /* dBm                                        */
    uint8_t    txApc;       /* transmitting: the drive of the power
                             * amplifier, 0..255 (no power detector): the
                             * S-meter shows it, the text the level      */
    uint16_t   vbat;        /* mV                                         */
    uint8_t    charge;      /* %                                          */
    bool       dual;        /* the second receiver is running             */
    int8_t     rxRow;       /* the watch plays this VFO (not the one in
                             * use): its row shows the reception (level,
                             * spectrum, the tab of the bar), -1 none     */
    uint32_t   stepHz;      /* tuning step of the VFO in use              */
    uint8_t    sql;         /* squelch level                              */
    bool       locked;      /* keypad locked                              */
    uint8_t    gps;         /* 0 off, 1 searching, 2 fix                  */
    uint8_t    sats;        /* satellites used with a fix                 */
    uint8_t    bt;          /* 0 off, 1 on, 2 the application is talking  */
    uint8_t    bcn;         /* 1: APRS beacon on the timer                */
    uint16_t   bcnSec;      /* seconds before the next beacon             */
    rt950Vfo_t vfo[3];      /* A, B, C                                    */
    /* two VFOs, a decoder kept on the VFO in use (Display -> VfoDec): its
     * name in place of the mode, the last frame where the spectrum was */
    char       decName[8];  /* "" none                                    */
    uint8_t    decN;        /* lines below, 0: nothing decoded yet        */
    uint16_t   decCount;    /* frames decoded                             */
    uint8_t    decCol[4];   /* colour hints (declog.h DL_*)               */
    char       decLine[4][26];
    /* ... or kept on the VFO that is NOT in use: only its name there */
    int8_t     decBgRow;    /* -1 none                                    */
    char       decBg[8];
}
rt950Panel_t;

/*
 * Tiles of the menus. The user interface notes each tile it draws on its
 * 160 x 128 screen (ui_theme.c); the display driver draws them again at the
 * panel resolution: the icon with each dot doubled (24 x 24 -> 48 x 48, no
 * interpolation), the texts in a larger font.
 */
typedef struct
{
    uint8_t  used, sel;
    const uint32_t *a, *b;          /* the two layers of the icon, 24 rows  */
    uint16_t ca, cb;                /* their colours, RGB565                */
    uint16_t cl, cv;                /* label and value colours              */
    uint16_t cp, cf;                /* frame and fill of the selected tile  */
    char     label[12], value[12];
}
rt950Tile_t;

extern rt950Tile_t rt950_tiles[6];

/* The SARSAT screen, drawn full screen at the panel resolution from the
 * decoder report; what the user interface adds to it */
typedef struct
{
    uint8_t  view;          /* 0 decoded text, 1 audio level              */
    uint8_t  flash;         /* a beacon just came in                      */
    uint8_t  fin;           /* frequency entry: digits below              */
    uint8_t  ndig;
    uint8_t  dig[6];
    uint8_t  gain;          /* "Gain dec", 0..15                          */
    uint8_t  hist;          /* 0 live, n: the n-th beacon of the history  */
    uint8_t  scroll;        /* lines of the beacon scrolled away (up/down) */
    uint32_t rxHz;
    uint32_t tod;           /* reception of the beacon shown: second of the
                             * day, local; 0xFFFFFFFF = clock not set      */
    uint8_t  hasGeo;        /* bearing and distance below are set          */
    int16_t  rssi;          /* dBm, live; from here: not in the signature  */
    uint16_t brg;           /* from the radio to the beacon, degrees       */
    uint32_t dist_m;
}
rt950Sar_t;

void rt950_sarSet(const rt950Sar_t *s);
extern uint8_t rt950_sarMaxScroll;   /* set when a beacon is drawn */

/* Power-on screen at the panel resolution: shown from rt950_splashSet()
 * until rt950_splashEnd() */
void rt950_splashSet(const char *name, const char *model, const char *version);
void rt950_splashEnd(void);

/* The station sheet shown when an APRS frame comes in (the pop-up of the
 * RD-55), drawn full screen at the panel resolution */
#define RT950_POP_LINES 7
typedef struct
{
    char     call[12];      /* callsign                                   */
    char     kind[12];      /* frame type: POS, MSG...                    */
    uint16_t count;         /* times received                             */
    int16_t  rssi;          /* dBm, 0 unknown                             */
    uint8_t  hasGeo;        /* bearing and distance below are set         */
    uint16_t brg;           /* degrees                                    */
    uint32_t dist_m;
    char     digi[10];      /* repeated by the digipeater: what is left of
                             * the path ("WIDE2-1"), "" when it was not    */
    uint8_t  nlines;
    char     line[RT950_POP_LINES][26];
    uint16_t color[RT950_POP_LINES];    /* RGB565                         */
    uint8_t  left;          /* time left, 0..16                           */
    uint8_t  dec;           /* a frame of a decoder, not a station: no
                             * symbol, its name and its place in the list;
                             * 2: the same without the key hint (1750 Hz)  */
}
rt950Pop_t;

/* the sheet, to be filled in place */
rt950Pop_t *rt950_popBuf(void);

/*
 * The decoder screens (APRS, POCSAG, sondes, ISM, Marine, ACARS) and the
 * history, drawn full screen at the panel resolution. The user interface
 * fills the description at each frame (rt950_decBuf, cleared first) and sets
 * rt950_fbMode to 4. What moves all the time is in "live": it has its own
 * drawing, the screen is not drawn again for it.
 */
#define RT950_DEC_LINES 8
#define RT950_DEC_ROWS  10
typedef struct
{
    uint8_t  view;          /* 0 message, 1 card and older entries, 2 card
                             * alone, 3 audio level, 4 list of the history,
                             * 5 list of the channels: line 0 name, 1
                             * frequency, 2 shift and tone, 3 locator, 4
                             * distance; rows "name<TAB>frequency",
                             * 6 GPS: the card, the compass (hasGeo, brg)
                             * and the satellites in row[0..2]            */
    uint8_t  flash;         /* a frame just came in                        */
    uint8_t  header;        /* frequency, level and status under the title */
    uint8_t  sweep;         /* view 0: listening, marker and input level   */
    uint16_t accent;        /* colour of the mode, RGB565                  */
    uint16_t msgColor;
    char     title[12];
    char     freq[16];
    char     msg[24];       /* view 0                                      */
    /* the card */
    uint8_t  nlines;
    uint8_t  warn;          /* alert title                                 */
    uint8_t  icon;          /* APRS symbol: 22 x 22 of the framebuffer...  */
    uint8_t  iconX, iconY;  /* ...from this corner                         */
    uint8_t  hasGeo;
    uint16_t count;
    uint16_t brg;
    uint32_t dist_m;
    uint16_t color[RT950_DEC_LINES];
    uint8_t  fmt[RT950_DEC_LINES];      /* 0 as it is, 1 labels in grey,
                                         * 2 the same, a position (lat, lon) */
    char     line[RT950_DEC_LINES][26];
    /* the rows under the card, or the history */
    uint8_t  nrows;
    uint8_t  selRow;        /* 0xFF: none                                  */
    uint16_t tagColor[RT950_DEC_ROWS];
    char     tag[RT950_DEC_ROWS][8];
    char     row[RT950_DEC_ROWS][26];
    uint8_t  gain;          /* view 3: "Gain dec"                          */
    /* drawn on their own */
    char     status[32];
    char     hintL[40], hintR[16];
    struct
    {
        int16_t  rssi;      /* dBm                                         */
        uint8_t  carrier;
        uint8_t  clip;      /* %                                           */
        uint16_t rms, peak, dc;
    }
    live;
}
rt950Dec_t;

rt950Dec_t *rt950_decBuf(void);

/*
 * The HF receiver (SI4732) screen, drawn full screen at the panel resolution
 * (rt950_fbMode 6): mode, band and filter, the frequency, S-meter and level,
 * then the audio spectrum and its waterfall (core/afspec.h), the hint lines.
 * Filled by the user interface (ui_hf.c) at each frame.
 */
typedef struct
{
    /* the frame: the whole screen is drawn again when one of these changes */
    uint16_t accent;        /* colour of the mode, RGB565                  */
    char     mode[6];       /* "USB"                                       */
    char     band[6];       /* "20m"                                       */
    char     filt[8];       /* "3k"                                        */
    char     freq[12];      /* "14.074", or the digits being typed         */
    char     sub[4];        /* "00": 10 Hz digits, after the frequency     */
    char     unit[4];       /* "MHz", "kHz"                                */
    uint8_t  input;         /* the frequency is being typed                */
    char     step[10];      /* "100 Hz"                                    */
    char     vol[4];        /* "63"                                        */
    char     hint1[44], hint2[44];
    uint8_t  dec;           /* decoder: 0 none (audio spectrum), 1 FT8,
                             * 2 SSTV (the picture of protocols/DECODERS/
                             * sstv_view.h drawn by the driver), 3 CW,
                             * 4 RTTY (text, as FT8), 5 FT4 (as FT8),
                             * 6 APRS on HF (text)                         */
    /* each drawn on its own when it changes: the FT8 clock of the status
     * line moves every second, the SSTV progress at each percent -- drawing
     * the whole screen for them froze the waterfall (2026-12-07) */
    char     top[12];       /* right of the title band                     */
    uint16_t statusColor;
    char     status[40];
    uint16_t markA, markB;  /* CW / RTTY: tones on the scale, Hz, 0 none   */
    uint8_t  nlines;        /* FT8: the last messages, newest first        */
    uint16_t lineColor[5];
    char     line[5][34];
    /* what moves: drawn on its own */
    uint8_t  on;            /* receiving: meter and waterfall run          */
    uint8_t  rssi, snr;     /* dBuV, dB                                    */
    uint8_t  valid;         /* the receiver calls it a station             */
    /* a window of choices over the screen (mode, filter, decoder): nothing
     * else is drawn while it is open, everything again when it closes     */
    uint8_t  popN;          /* its lines, 0: no window                     */
    uint8_t  popSel;        /* the line of the cursor                      */
    uint8_t  popRows;       /* height of the window in lines, popN at least:
                             * the pages of a long list keep one size      */
    char     popTitle[10];
    char     popItem[8][10];
}
rt950Hf_t;

void rt950_hfSet(const rt950Hf_t *h);

/*
 * The satellites (ui_sat.c), drawn full screen at the panel resolution
 * (rt950_fbMode 7). View 0: the list of the next passes. View 1: one
 * satellite: its pass on a sky plot (north up, the horizon on the edge,
 * zenith in the centre) with the satellite on it and the points where it
 * was heard, the level of the receiver in a column on the right, then the
 * lines of text (position, receive and transmit frequencies with their
 * Doppler).
 */
#define RT950_SAT_ROWS  11
#define RT950_SAT_PTS   40
#define RT950_SAT_LINES 4
#define RT950_SAT_SEGS  22      /* the scale of the S-meter of the VFO screen */
#define RT950_SAT_HEARD 64
typedef struct
{
    uint8_t  view;          /* 0 list, 1 one satellite                     */
    uint16_t accent;        /* RGB565                                      */
    char     title[18];
    char     clock[10];     /* "14:32:05"                                  */
    char     status[40];
    uint16_t statusColor;
    char     hint1[44], hint2[44];
    /* the list */
    uint8_t  nrows;
    uint8_t  sel;           /* selected row, 0xFF none                     */
    char     rowName[RT950_SAT_ROWS][12];
    char     rowWhen[RT950_SAT_ROWS][10];
    char     rowInfo[RT950_SAT_ROWS][10];
    uint16_t rowColor[RT950_SAT_ROWS];  /* of rowWhen                      */
    /* one satellite */
    uint8_t  npts;          /* its pass, from rise to set                  */
    int16_t  ptAz[RT950_SAT_PTS];       /* degrees                         */
    int8_t   ptEl[RT950_SAT_PTS];
    uint8_t  up;            /* in view: drawn at az, el                    */
    int16_t  az;
    int8_t   el;
    char     line[RT950_SAT_LINES][30];
    uint16_t lineColor[RT950_SAT_LINES];
    uint8_t  lineBig;       /* bit i: line i in 12 pt (frequencies)        */
    /* the receiver, a column right of the plot: segments from the bottom,
     * the peak of the last seconds over them, the S reading above, the
     * level in dBm under it */
    uint8_t  rx;            /* 0 not on the satellite, 1 squelch closed
                             * (the noise, in grey), 2 open, 3 transmitting */
    uint8_t  lit;           /* segments lit, 0..RT950_SAT_SEGS; when
                             * transmitting, the drive of the amplifier    */
    uint8_t  peak;          /* the peak held: its segment + 1, 0 none      */
    char     sRead[8];      /* "S9+20", "TX"                               */
    char     dbm[10];       /* "-97 dBm", "PWR H"                          */
    /* where the satellite was heard (squelch open) on this pass: on the
     * plot, in the colour of its level on the column */
    uint8_t  nheard;
    int16_t  hAz[RT950_SAT_HEARD];
    int8_t   hEl[RT950_SAT_HEARD];
    uint8_t  hLv[RT950_SAT_HEARD];      /* segments, 1..RT950_SAT_SEGS     */
}
rt950SatScr_t;

void rt950_satScrSet(const rt950SatScr_t *s);
const rt950SatScr_t *rt950_satScrPeek(void);

/* Called by the user interface with its copy of the state (ui_saveState);
 * drawn at the next display_render(). */
void rt950_panelSet(const rt950Panel_t *p);

/* The last one set, for the copy of the screen sent to the phone */
void rt950_panelGet(rt950Panel_t *p);

#ifdef __cplusplus
}
#endif

#endif /* DISPLAY_RT950_H */
