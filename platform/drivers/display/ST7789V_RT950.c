/***************************************************************************
 *   ST7789V display and backlight of the Radtel RT-950 Pro.               *
 *                                                                         *
 *   240 x 320 portrait IPS panel on an 8080 bus driven by hand: data on   *
 *   PD8..PD15, WR PD0, CS PD1, reset PD2, D/C PD3 (the stock firmware     *
 *   does the same, LCD_Init 0x08026554 of V0.27; initialisation sequence  *
 *   and orientation 0xC0 from it).                                       *
 *                                                                         *
 *   Two views. The main screen (VFO / memory) is drawn here at the panel *
 *   resolution, full screen: status bar and the three VFOs, from what    *
 *   the user interface passes to rt950_panelSet(). Every other screen    *
 *   (menus, decoders, frequency entry, pop-ups) is the 160 x 128 one of  *
 *   the RD-55, one byte per pixel, enlarged 1.5 times to 240 x 192 with  *
 *   interpolation (two pixels give three, in both directions), centred.  *
 *                                                                         *
 *   The keypad sense lines share port D (PD4..PD7, inputs with pull-up):  *
 *   the data byte goes to the upper half of ODR, its lower half (their    *
 *   pull-ups) written back as read.                                       *
 *                                                                         *
 *   SPDX-License-Identifier: GPL-3.0-or-later                             *
 ***************************************************************************/

#include <core/fb_palette.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <interfaces/display.h>
#include <interfaces/delays.h>
#include <peripherals/gpio.h>
#include <hwconfig.h>
#include "overlay_RT950.h"
#include "fonts/adafruit/gfxfont.h"
#include "fonts/adafruit/UbuntuRegular6pt7b.h"
#include "fonts/adafruit/UbuntuRegular9pt7b.h"
#include "fonts/adafruit/UbuntuRegular12pt7b.h"
#include "fonts/adafruit/UbuntuRegular16pt7b.h"
#include "fonts/adafruit/UbuntuRegular24pt7b.h"
#include "display_RT950.h"
#include "core/afspec.h"
#include "rtx/sarsat_rx.h"
#include "protocols/DECODERS/declog.h"
#include "rtx/decoders.h"
#include "protocols/DECODERS/dec_ft8.h"
#include "protocols/DECODERS/sstv_view.h"

#pragma GCC optimize("O2")

/*
 * Code of this file that does not need the fast half of the flash
 * (linker_script.ld, _hot_end): drawn only when something changes, a few
 * times a second at most.
 */
#define COLD __attribute__((section(".coldtext")))

#define PANEL_W     240
#define PANEL_H     320

#define WR_BIT      (1u << 0)
#define CS_BIT      (1u << 1)
#define RST_BIT     (1u << 2)
#define DC_BIT      (1u << 3)

/* ------------------------------------------------------------------------
 * 8080 bus
 * --------------------------------------------------------------------- */

/* The write cycle of the ST7789V is 66 ns at least, each half 15 ns: the
 * strobe is written twice in each state. */
static inline void busDelay(void)
{
    __DSB();
    __NOP(); __NOP(); __NOP(); __NOP();
    __NOP(); __NOP(); __NOP(); __NOP();
}

/* One byte, exactly as nicAI950 does it (its screen works on the radio):
 * data through the output register, WR low then high, ~70 ns each.
 *
 * Do not shorten it. Two faster timings were tried, both inside the limits
 * of the ST7789V data sheet (cycle 66 ns, each half 15 ns), both failed on
 * the radio:
 *  - data and WR low in one write, ~35 ns per state: noise (2026-12-05);
 *  - WR low ~55 ns (4 NOP), no delay after WR high (~60 ns): black screen
 *    (2026-12-06).
 * The bus of this board needs more than the data sheet says. */
static inline void busWrite(uint8_t b)
{
    GPIOD->ODR  = (GPIOD->ODR & 0x00FFu) | ((uint32_t) b << 8);
    GPIOD->BRR  = WR_BIT;
    busDelay();
    GPIOD->BSRR = WR_BIT;
    busDelay();
}

static inline void pixel(uint16_t c)
{
    busWrite(c >> 8);
    busWrite(c & 0xFF);
}

/* chip select: low while pixels are sent, toggled around each command and
 * parameter byte as the bootloader and nicAI950 do */
static bool selected = false;

static bool recording = false;          /* fills and texts deferred, see opsFlush() */
static void opsFlush(void);

static void lcdSelect(void)
{
    selected = true;
    GPIOD->BRR = CS_BIT;
    busDelay();
    recording = true;
}

static void lcdDeselect(void)
{
    opsFlush();
    recording = false;
    selected  = false;
    GPIOD->BSRR = CS_BIT;
    busDelay();
}

static void ctrlByte(uint8_t b, bool data)
{
    GPIOD->BSRR = CS_BIT;
    busDelay();
    if(data) GPIOD->BSRR = DC_BIT;
    else     GPIOD->BRR  = DC_BIT;
    GPIOD->BRR  = CS_BIT;
    busDelay();
    busWrite(b);
    GPIOD->BSRR = CS_BIT;
    busDelay();
    GPIOD->BSRR = DC_BIT;
    if(selected) { GPIOD->BRR = CS_BIT; busDelay(); }
}

static void command(uint8_t cmd) { ctrlByte(cmd, false); }
static void param(uint8_t b)     { ctrlByte(b, true); }

static void windowRaw(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    command(0x2A);
    param(x0 >> 8); param(x0 & 0xFF);
    param(x1 >> 8); param(x1 & 0xFF);
    command(0x2B);
    param(y0 >> 8); param(y0 & 0xFF);
    param(y1 >> 8); param(y1 & 0xFF);
    command(0x2C);
    GPIOD->BSRR = DC_BIT;
    GPIOD->BRR  = CS_BIT;               /* pixels follow, CS held low */
    busDelay();
}

/* ------------------------------------------------------------------------
 * Deferred drawing (2026-12-06)
 *
 * A screen update used to go to the panel as it was drawn: a zone cleared,
 * then its texts written over it. The bus being slow (40 ms for the whole
 * panel), the cleared state showed: the screens flickered at each change
 * (user). Now, between lcdSelect() and lcdDeselect(), fill() and drawText()
 * are only recorded; opsFlush() then composes them in RAM, 16 rows at a
 * time, in the order they were made, and sends each pixel once, in its
 * final colour, and only the pixels that were drawn. Whatever a screen
 * clears and draws again, the panel only sees the result. A direct pixel
 * stream (window() then pixel(): pictures, icons, the RD-55 screen) first
 * sends what was recorded before it, so the order is kept.
 * --------------------------------------------------------------------- */

#define OPS_MAX   256
#define POOL_MAX  2048
#define STRIP_H   16

typedef struct
{
    const GFXfont *f;                   /* NULL: a fill */
    uint16_t x, y, w, h;
    uint16_t fg, bg;                    /* fill: fg */
    uint16_t str;                       /* text: offset in pool[] */
    int16_t  base;
}
op_t;

static op_t     ops[OPS_MAX];
static char     pool[POOL_MAX];
static uint16_t nOps, poolN;
static uint16_t strip[STRIP_H][PANEL_W];
static uint32_t touched[STRIP_H][(PANEL_W + 31) / 32];

/* Degree sign: the fonts stop at '~'. The byte 0xB0 (Latin-1, as the decoders
 * write it and as the application reads it) is a small ring at the top of
 * the digits, in a glyph made on the spot. */
#define CH_DEG 0xB0
static const uint8_t degBm[3][4] =
{
    { 0xF7, 0x80, 0x00, 0x00 },         /* 3 x 3 */
    { 0x69, 0x96, 0x00, 0x00 },         /* 4 x 4 */
    { 0x74, 0x63, 0x17, 0x00 },         /* 5 x 5 */
};

static const GFXglyph *glyphOf(const GFXfont *f, uint8_t c, GFXglyph *tmp, const uint8_t **bm)
{
    if(c == CH_DEG)
    {
        const GFXglyph *z = &f->glyph['0' - f->first];
        uint8_t n = (z->height >= 14) ? 5 : ((z->height >= 9) ? 4 : 3);
        tmp->bitmapOffset = 0;
        tmp->width    = n;
        tmp->height   = n;
        tmp->xAdvance = (uint8_t) (n + 1);
        tmp->xOffset  = 0;
        tmp->yOffset  = z->yOffset;
        *bm = degBm[n - 3];
        return tmp;
    }
    if((c < f->first) || (c > f->last)) c = ' ';
    const GFXglyph *g = &f->glyph[c - f->first];
    *bm = f->bitmap + g->bitmapOffset;
    return g;
}

static uint8_t glyphAdv(const GFXfont *f, uint8_t c)
{
    GFXglyph t;
    const uint8_t *bm;
    return glyphOf(f, c, &t, &bm)->xAdvance;
}

static inline void put(uint16_t x, uint16_t r, uint16_t c)
{
    strip[r][x] = c;
    touched[r][x >> 5] |= 1u << (x & 31);
}

static void rasterFill(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t c,
                       uint16_t sy0, uint16_t sy1)
{
    uint16_t r0 = (y > sy0) ? y : sy0;
    uint16_t r1 = ((uint32_t) y + h < sy1) ? (uint16_t) (y + h) : sy1;
    uint16_t x1 = ((uint32_t) x + w < PANEL_W) ? (uint16_t) (x + w) : PANEL_W;
    for(uint16_t r = r0; r < r1; r++)
        for(uint16_t xx = x; xx < x1; xx++) put(xx, (uint16_t) (r - sy0), c);
}

static void rasterText(const op_t *o, uint16_t sy0, uint16_t sy1)
{
    uint16_t r0 = (o->y > sy0) ? o->y : sy0;
    uint16_t r1 = ((uint32_t) o->y + o->h < sy1) ? (uint16_t) (o->y + o->h) : sy1;
    if(r0 >= r1) return;
    const GFXfont *f = o->f;
    const char    *s = pool + o->str;
    uint16_t cx = 0;
    for(; (*s != '\0') && (cx < o->w); s++)
    {
        uint8_t c = (uint8_t) *s;
        GFXglyph gt;
        const uint8_t  *bm;
        const GFXglyph *g  = glyphOf(f, c, &gt, &bm);
        uint16_t cw = g->xAdvance;
        if(cw > o->w - cx) cw = (uint16_t) (o->w - cx);
        int16_t gy0 = (int16_t) (o->base + g->yOffset);
        for(uint16_t r = r0; r < r1; r++)
        {
            int16_t gy  = (int16_t) ((int16_t) (r - o->y) - gy0);
            bool    row = (gy >= 0) && (gy < g->height);
            for(uint16_t px = 0; px < cw; px++)
            {
                uint16_t X = (uint16_t) (o->x + cx + px);
                if(X >= PANEL_W) break;
                int16_t gx = (int16_t) (px - g->xOffset);
                bool on = false;
                if(row && (gx >= 0) && (gx < g->width))
                {
                    uint32_t bit = (uint32_t) gy * g->width + (uint32_t) gx;
                    on = (bm[bit >> 3] & (0x80 >> (bit & 7))) != 0;
                }
                put(X, (uint16_t) (r - sy0), on ? o->fg : o->bg);
            }
        }
        cx = (uint16_t) (cx + cw);
    }
    if(cx < o->w)
        rasterFill((uint16_t) (o->x + cx), o->y, (uint16_t) (o->w - cx), o->h, o->bg, sy0, sy1);
}

/* the drawn pixels of one strip row: [a, b] when they are one run */
static bool rowRun(uint16_t r, uint16_t *a, uint16_t *b)
{
    int16_t first = -1, last = -1;
    uint16_t n = 0;
    for(uint16_t k = 0; k < (PANEL_W + 31) / 32; k++)
    {
        uint32_t m = touched[r][k];
        if(m == 0) continue;
        if(first < 0) first = (int16_t) (k * 32 + __builtin_ctz(m));
        last = (int16_t) (k * 32 + 31 - __builtin_clz(m));
        n = (uint16_t) (n + __builtin_popcount(m));
    }
    if(first < 0) { *a = 1; *b = 0; return true; }      /* nothing: an empty run */
    *a = (uint16_t) first;
    *b = (uint16_t) last;
    return n == (uint16_t) (last - first + 1);
}

static void opsFlush(void)
{
    if(nOps == 0) return;
    uint16_t ymin = PANEL_H, ymax = 0;
    for(uint16_t i = 0; i < nOps; i++)
    {
        if(ops[i].y < ymin) ymin = ops[i].y;
        uint32_t e = (uint32_t) ops[i].y + ops[i].h;
        if(e > ymax) ymax = (uint16_t) ((e > PANEL_H) ? PANEL_H : e);
    }
    for(uint16_t sy0 = ymin; sy0 < ymax; sy0 = (uint16_t) (sy0 + STRIP_H))
    {
        uint16_t sy1 = (uint16_t) (((uint32_t) sy0 + STRIP_H < ymax) ? sy0 + STRIP_H : ymax);
        uint16_t nr  = (uint16_t) (sy1 - sy0);
        memset(touched, 0, sizeof(touched));
        bool any = false;
        for(uint16_t i = 0; i < nOps; i++)
        {
            const op_t *o = &ops[i];
            if((o->y >= sy1) || ((uint32_t) o->y + o->h <= sy0)) continue;
            any = true;
            if(o->f == NULL) rasterFill(o->x, o->y, o->w, o->h, o->fg, sy0, sy1);
            else             rasterText(o, sy0, sy1);
        }
        if(!any) continue;

        /* one window for the strip when every row is the same single run */
        uint16_t a0, b0, a, b;
        bool block = rowRun(0, &a0, &b0) && (a0 <= b0);
        for(uint16_t r = 1; block && (r < nr); r++)
            block = rowRun(r, &a, &b) && (a == a0) && (b == b0);
        if(block)
        {
            windowRaw(a0, sy0, b0, (uint16_t) (sy1 - 1));
            for(uint16_t r = 0; r < nr; r++)
                for(uint16_t x = a0; x <= b0; x++) pixel(strip[r][x]);
            continue;
        }
        for(uint16_t r = 0; r < nr; r++)
        {
            uint16_t x = 0;
            while(x < PANEL_W)
            {
                if(!(touched[r][x >> 5] & (1u << (x & 31)))) { x++; continue; }
                uint16_t e = x;
                while((e + 1 < PANEL_W) && (touched[r][(e + 1) >> 5] & (1u << ((e + 1) & 31)))) e++;
                windowRaw(x, (uint16_t) (sy0 + r), e, (uint16_t) (sy0 + r));
                for(uint16_t k = x; k <= e; k++) pixel(strip[r][k]);
                x = (uint16_t) (e + 1);
            }
        }
    }
    nOps  = 0;
    poolN = 0;
}

/* a direct pixel stream: what was recorded goes first */
static void window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    opsFlush();
    windowRaw(x0, y0, x1, y1);
}

static void fill(uint16_t x0, uint16_t y0, uint16_t w, uint16_t h, uint16_t c)
{
    if((w == 0) || (h == 0)) return;
    if(recording)
    {
        if(nOps >= OPS_MAX) opsFlush();
        op_t *o = &ops[nOps++];
        o->f = NULL; o->x = x0; o->y = y0; o->w = w; o->h = h; o->fg = c;
        return;
    }
    windowRaw(x0, y0, (uint16_t) (x0 + w - 1), (uint16_t) (y0 + h - 1));
    for(uint32_t n = (uint32_t) w * h; n > 0; n--) pixel(c);
}

/* ------------------------------------------------------------------------
 * Framebuffer view: the RD-55 screen x1.5, centred
 * --------------------------------------------------------------------- */

#define FB_Y0   64                              /* (320 - 192) / 2 */

static inline uint16_t rowStart(uint16_t y) { return (uint16_t) (FB_Y0 + (3u * y) / 2u); }

static inline uint16_t avg565(uint16_t a, uint16_t b)
{
    return (uint16_t) (((a & 0xF7DEu) >> 1) + ((b & 0xF7DEu) >> 1) + (a & b & 0x0821u));
}

/* two source pixels a, b give three: a, (a + b) / 2, b */
static void sendIdxLine(const uint8_t *src)
{
    for(uint16_t x = 0; x < CONFIG_SCREEN_WIDTH; x += 2)
    {
        uint16_t a = fbPalette[src[x]], b = fbPalette[src[x + 1]];
        pixel(a);
        pixel(avg565(a, b));
        pixel(b);
    }
}

/* the row between two source rows */
static void sendIdxBlend(const uint8_t *r0, const uint8_t *r1)
{
    for(uint16_t x = 0; x < CONFIG_SCREEN_WIDTH; x += 2)
    {
        uint16_t a = avg565(fbPalette[r0[x]],     fbPalette[r1[x]]);
        uint16_t b = avg565(fbPalette[r0[x + 1]], fbPalette[r1[x + 1]]);
        pixel(a);
        pixel(avg565(a, b));
        pixel(b);
    }
}

static void send565Line(const uint16_t *src, uint8_t times)
{
    for(uint8_t t = 0; t < times; t++)
        for(uint16_t x = 0; x < CONFIG_SCREEN_WIDTH; x += 2)
        {
            pixel(src[x]);
            pixel(avg565(src[x], src[x + 1]));
            pixel(src[x + 1]);
        }
}

/* Only the rows that changed since the last call go to the panel, as on the
 * RD-55. A row is compared through a 32-bit hash of its pixels. */
static uint16_t rowHash[CONFIG_SCREEN_HEIGHT];   /* 16 bits of the hash: RAM */
static bool     hashValid = false;
/* rows on the panel in full colour (display_directRow), not from the palette */
static uint8_t  directRows[(CONFIG_SCREEN_HEIGHT + 7) / 8];


static uint16_t hashOf(const uint8_t *row)
{
    const uint32_t *w = (const uint32_t *) row;
    uint32_t h = 2166136261u;
    for(uint8_t i = 0; i < CONFIG_SCREEN_WIDTH / 4; i++)
        h = (h ^ w[i]) * 16777619u;
    return (uint16_t) (h ^ (h >> 16));
}

/* Rows startRow..endRow, whole pairs (startRow even, endRow odd): each pair
 * of source rows gives three panel rows, the middle one blended */
static void sendRows(uint8_t startRow, uint8_t endRow, const uint8_t *fb)
{
    startRow &= (uint8_t) ~1u;
    endRow   |= 1u;
    window(0, rowStart(startRow), PANEL_W - 1, (uint16_t) (rowStart(endRow + 1) - 1));
    for(uint16_t y = startRow; y < endRow; y += 2)
    {
        const uint8_t *r0 = fb + y * CONFIG_SCREEN_WIDTH;
        const uint8_t *r1 = r0 + CONFIG_SCREEN_WIDTH;
        directRows[y >> 3]       &= (uint8_t) ~(1 << (y & 7));
        directRows[(y + 1) >> 3] &= (uint8_t) ~(1 << ((y + 1) & 7));
        sendIdxLine(r0);
        sendIdxBlend(r0, r1);
        sendIdxLine(r1);
    }
}

/*
 * Menus (tiles): nothing is enlarged. The status bar of the RD-55 screen
 * goes to the top of the panel and its hint line to the bottom, their left
 * part against the left edge and their right part against the right one;
 * the six tiles are drawn again at the panel resolution (drawTiles).
 */
volatile uint8_t rt950_fbMode = 0;      /* 0 enlarged, 1 tiles, 2 tiles with a
                                         * hint line that takes the whole width */
#define G_TOP    16                     /* rows of the status bar            */
#define G_BOT    114                    /* first row of the hint line        */
#define G_CW     53                     /* a tile in the framebuffer         */
#define G_CH     49
#define G_PW     80                     /* its cell on the panel             */
#define G_PH     145

/* two colours of the palette are close: the same background, graded */
static bool nearColor(uint16_t a, uint16_t b)
{
    int dr = (a >> 11) - (b >> 11), dg = ((a >> 5) & 63) - ((b >> 5) & 63), db = (a & 31) - (b & 31);
    return (dr >= -1) && (dr <= 1) && (dg >= -2) && (dg <= 2) && (db >= -1) && (db <= 1);
}

/*
 * Where a bar of the RD-55 screen (rows y0..y1) can be cut in two: the
 * middle of its widest run of columns without text, each close to the one
 * before on every row. -1 when there is none (a text over the whole width):
 * the bar then stays in one piece, against the left edge.
 */
static int16_t gridCut(const uint8_t *fb, uint8_t y0, uint8_t y1)
{
    int16_t best = -1, bestLen = 0, run = 0;
    for(int16_t x = 24; x < 150; x++)
    {
        bool smooth = true;
        for(uint8_t y = y0; (y <= y1) && smooth; y++)
        {
            const uint8_t *r = fb + y * CONFIG_SCREEN_WIDTH;
            smooth = nearColor(fbPalette[r[x]], fbPalette[r[x - 1]]);
        }
        run = smooth ? (int16_t) (run + 1) : 0;
        if(run > bestLen) { bestLen = run; best = (int16_t) (x - run / 2); }
    }
    return (bestLen >= 6) ? best : -1;
}

static int16_t cutTop = -1, cutBot = -1;

/* a row of a bar: left part against the left edge, right part against the
 * right one, the colour at the cut in between */
static void gridSplit(const uint8_t *r, int16_t cut)
{
    if(cut < 0) cut = 159;
    for(int16_t x = 0; x < cut; x++)   pixel(fbPalette[r[x]]);
    uint16_t mid = fbPalette[r[cut]];
    for(uint16_t x = 0; x < 80; x++)   pixel(mid);
    for(int16_t x = cut; x < 160; x++) pixel(fbPalette[r[x]]);
}

static void gridRow(uint8_t y, const uint8_t *fb, uint8_t mode)
{
    const uint8_t *r = fb + y * CONFIG_SCREEN_WIDTH;
    (void) mode;

    if(y < G_TOP)
    {
        window(0, y, PANEL_W - 1, y);
        gridSplit(r, cutTop);
    }
    else if(y >= G_BOT)
    {
        uint16_t py = (uint16_t) (PANEL_H - (CONFIG_SCREEN_HEIGHT - y));
        window(0, py, PANEL_W - 1, py);
        gridSplit(r, cutBot);
    }
}

/* ------------------------------------------------------------------------
 * Native view: status bar and the three VFOs, full screen, in the colours
 * of the RD-55 screen
 * --------------------------------------------------------------------- */

#define C_BG        0x0000
#define C_ROW       0x0845      /* the VFO in use: dark navy background */
#define C_TEXT      0xFFFF
#define C_LABEL     0x94B2      /* grey labels */
#define C_DIM       0x6B6D
#define C_FREQ      0xF79E      /* near white, as the RD-55 frequency */
#define C_FREQ2     0xA53F      /* lilac: the 10 Hz digits */
#define C_CYAN      0x07FF
#define C_AMBER     0xFDA0
#define C_VIOLET    0xC47F
#define C_GREEN     0x2FE6
#define C_MAGENTA   0xF81F
#define C_TX        0xF800
#define C_LINE      0x2988

#define BAR_H       24
#define VFO_Y0      26
#define VFO_ROW_H   98
#define VFO_ROW_H2  147                 /* two VFOs on the screen: 3 x 98 = 2 x 147 */

static rt950Panel_t panel;
static volatile bool panelDirty = true;

/* what is on the panel: the view, and a hash of each part as drawn */
static bool     viewNative = false;
static bool     viewDrawn  = false;
static uint32_t shownBar, shownRow[3], shownMeter;

void rt950_panelGet(rt950Panel_t *p)
{
    *p = panel;
}

void rt950_panelSet(const rt950Panel_t *p)
{
    rt950Panel_t n = *p;
    if(n.active > 2) n.active = 0;
    /* the voltage is shown in tenths: it only moves on a clear change, a
     * reading on the edge of two tenths made the bar blink */
    int32_t dv = (int32_t) n.vbat - (int32_t) panel.vbat;
    if((dv > -80) && (dv < 80)) n.vbat = panel.vbat;
    if(memcmp(&panel, &n, sizeof(n)) == 0) return;
    panel      = n;
    panelDirty = true;
}

static uint32_t fnv(uint32_t h, const void *d, size_t n)
{
    const uint8_t *p = (const uint8_t *) d;
    for(size_t k = 0; k < n; k++) h = (h ^ p[k]) * 16777619u;
    return h;
}

/* what a VFO block shows, the level left out: it has its own drawing */
static uint8_t meterRow(void);

/*
 * Two VFOs on the screen (Display -> 2 VFO, user 19/12/2026): A and B share
 * the room of the three blocks. Both keep the same layout, the rows gained
 * go to the spectrum, as tall on B as on A when the watch plays it (the
 * blocks looked uneven otherwise, user 19/12/2026).
 */
static uint8_t  rowsN(void) { return panel.two ? 2 : 3; }
static uint16_t rowH(void)  { return panel.two ? VFO_ROW_H2 : VFO_ROW_H; }
static uint16_t rowTop(uint8_t i) { return (uint16_t) (VFO_Y0 + i * rowH()); }
static uint16_t rowY(uint8_t i)
{
    return rowTop(i);
}
/* a decoder kept on the VFO in use: no STEP / SQL / BW line, what is under
 * it moves up by its 16 rows and the frame gets a fourth line (user,
 * 19/12/2026) */
#define VDEC_UP 16
static bool vdecRow(uint8_t i)
{
    return panel.two && (panel.decName[0] != '\0') && (i == panel.active);
}
static uint16_t rowYm(void)
{
    uint8_t r = meterRow();
    return (uint16_t) (rowY(r) - (vdecRow(r) ? VDEC_UP : 0));
}
/*
 * Two VFOs on the screen, since 29/12/2026 (user: "a smaller spectrum with
 * two VFOs, and the screen worked over, where the information sits"): the 49
 * rows a block gains went all to the spectrum, 57 rows of it. Now the name of
 * the memory channel has a line of its own, in the larger type and as wide as
 * the block (it shared the second line with the mode, the shift, the tone and
 * the level, and was cut), the meter and the spectrum come under it, and the
 * spectrum is 18 rows. A block with a decoder kept on its VFO keeps the old
 * places: its frame needs the rows.
 */
#define NAME2_Y   84                    /* the line of the name, from the top of the block */
#define NAME2_H   22
#define LOW2_OFF  31                    /* the meter and the spectrum, lower by that */
#define SPEC2_H   18
static bool nameLine(uint8_t i) { return panel.two && !vdecRow(i); }
static uint16_t lowOff(void)    { return nameLine(meterRow()) ? LOW2_OFF : 0; }

static uint32_t rowSig(uint8_t i)
{
    uint32_t h = fnv(2166136261u, &panel.vfo[i], sizeof(rt950Vfo_t));
    uint32_t x = (panel.dual ? 0x200u : 0u) | (panel.two ? 0x800u : 0u);
    if(i == meterRow()) x |= 0x400u | ((uint32_t) panel.status << 28);
    if(i == panel.active)
    {
        h = fnv(h, panel.decName, sizeof(panel.decName));
        h = fnv(h, &panel.decN, sizeof(panel.decN));
        h = fnv(h, &panel.decCount, sizeof(panel.decCount));
        h = fnv(h, panel.decCol, sizeof(panel.decCol));
        h = fnv(h, panel.decLine, sizeof(panel.decLine));
    }
    if((panel.decBgRow == (int8_t) i) && (panel.decBg[0] != '\0'))
        h = fnv(h, panel.decBg, sizeof(panel.decBg));
    if(i == panel.active)
        x |= 0x100u | ((panel.status == 2) ? 1u : 0u) | (panel.spectrum ? 2u : 0u)
           | ((uint32_t) panel.sql << 12) | (panel.stepHz << 16);
    return fnv(h, &x, sizeof(x));
}

/* the row that shows the reception: the VFO the watch plays, else the VFO
 * in use; and its background */
static uint8_t meterRow(void)
{
    return ((panel.rxRow >= 0) && (panel.rxRow < rowsN())) ? (uint8_t) panel.rxRow : panel.active;
}

static uint16_t meterBg(void)
{
    return (meterRow() == panel.active) ? C_ROW : C_BG;
}

static uint32_t barSig(void)
{
    uint32_t x = panel.status | ((uint32_t) panel.active << 4) | (panel.locked ? 0x80u : 0u)
               | ((uint32_t) (panel.rxRow & 3) << 24) | ((panel.rxRow >= 0) ? 0x40000000u : 0u)
               | ((uint32_t) panel.charge << 8) | ((uint32_t) (panel.vbat / 100) << 16);
    uint32_t y = panel.gps | ((uint32_t) panel.sats << 2) | ((uint32_t) panel.bt << 8)
               | ((uint32_t) panel.bcn << 11) | ((uint32_t) panel.bcnSec << 12);
    return fnv(fnv(2166136261u, &x, sizeof(x)), &y, sizeof(y));
}

/* lit segments of the S-meter, 0..22, on the scale of the RD-55 screen
 * (ui_main.c segsOf): S1 to S9 in half S units from -141 dBm, 3 dB a
 * segment, S9 = -93 dBm at the 17th, then S9 +10, +20, +30, +40 */
#define METER_N 22
static uint8_t meterLit(void)
{
    /* squelch closed: no level shown, neither the bar nor the dBm (user,
     * 2026-12-05) */
    if(panel.status == 0) return 0;
    /* transmitting: the drive of the power amplifier, not the level of a
     * receiver (user, 2026-12-07); the whole meter at the largest value of
     * the DAC, 255: how far the high power is from it shows (user,
     * 2026-12-08, who never had the 10 W of the high power) */
    if(panel.status == 2) return (uint8_t) (((uint32_t) panel.txApc * METER_N + 127u) / 255u);
    int32_t r = panel.rssi;
    uint8_t n = 0;
    for(uint8_t i = 0; i < METER_N; i++)
    {
        int32_t thr = (i < 18) ? (-141 + 3 * i) : (-83 + 10 * (i - 18));
        if(r >= thr) n = (uint8_t) (i + 1);
    }
    return n;
}

/*
 * Text in a box (maxW x h): each character is sent as one window, its whole
 * cell (advance wide, h high), foreground and background together, then the
 * rest of the box in the background. Nothing is cleared first: a text drawn
 * again over itself does not blink (the level in dBm did, 2026-12-05).
 * Returns the width of the text.
 */
static uint16_t drawText(uint16_t x, uint16_t y, uint16_t maxW, uint16_t h,
                         const GFXfont *f, int16_t base, const char *s,
                         uint16_t fg, uint16_t bg)
{
    if((maxW == 0) || (h == 0)) return 0;

    if(recording)
    {
        /* recorded (see opsFlush), the width worked out now for the caller */
        uint16_t w = 0, n = 0;
        for(const char *p = s; (*p != '\0') && (w < maxW); p++, n++)
        {
            uint8_t c = (uint8_t) *p;
            uint16_t cw = glyphAdv(f, c);
            w = (uint16_t) (w + ((cw > maxW - w) ? (maxW - w) : cw));
        }
        if((nOps >= OPS_MAX) || (poolN + n + 1u > POOL_MAX)) opsFlush();
        op_t *o = &ops[nOps++];
        o->f = f; o->x = x; o->y = y; o->w = maxW; o->h = h;
        o->fg = fg; o->bg = bg; o->base = base; o->str = poolN;
        memcpy(pool + poolN, s, n);
        pool[poolN + n] = '\0';
        poolN = (uint16_t) (poolN + n + 1u);
        return w;
    }

    uint16_t cx = 0;
    for(; (*s != '\0') && (cx < maxW); s++)
    {
        uint8_t c = (uint8_t) *s;
        GFXglyph gt;
        const uint8_t  *bm;
        const GFXglyph *g  = glyphOf(f, c, &gt, &bm);

        uint16_t cw = g->xAdvance;
        if(cw > maxW - cx) cw = (uint16_t) (maxW - cx);
        int16_t gy0 = (int16_t) (base + g->yOffset);

        windowRaw((uint16_t) (x + cx), y, (uint16_t) (x + cx + cw - 1), (uint16_t) (y + h - 1));
        for(int16_t py = 0; py < (int16_t) h; py++)
        {
            int16_t gy = (int16_t) (py - gy0);
            bool row = (gy >= 0) && (gy < g->height);
            for(int16_t px = 0; px < (int16_t) cw; px++)
            {
                int16_t gx = (int16_t) (px - g->xOffset);
                bool on = false;
                if(row && (gx >= 0) && (gx < g->width))
                {
                    uint32_t bit = (uint32_t) gy * g->width + (uint32_t) gx;
                    on = (bm[bit >> 3] & (0x80 >> (bit & 7))) != 0;
                }
                pixel(on ? fg : bg);
            }
        }
        cx = (uint16_t) (cx + cw);
    }
    if(cx < maxW) fill((uint16_t) (x + cx), y, (uint16_t) (maxW - cx), h, bg);
    return cx;
}

static uint16_t textW(const GFXfont *f, const char *s)
{
    uint16_t w = 0;
    for(; *s != '\0'; s++)
    {
        uint8_t c = (uint8_t) *s;
        w += glyphAdv(f, c);
    }
    return w;
}

/* a text against the right edge of its box, the rest of the box cleared */
static void textRight(uint16_t x0, uint16_t xr, uint16_t y, uint16_t h, const GFXfont *f,
                      int16_t base, const char *s, uint16_t fg)
{
    uint16_t w = textW(f, s), box = (uint16_t) (xr - x0);
    if(w > box) w = box;
    if(w < box) fill(x0, y, (uint16_t) (box - w), h, C_BG);
    if(w > 0) drawText((uint16_t) (xr - w), y, w, h, f, base, s, fg, C_BG);
}

/* a small label in grey followed by its value in colour; returns the next
 * x. The label is left out when both do not fit, the value is clipped. */
static uint16_t labelValue(uint16_t x, uint16_t y, const char *label, const char *value,
                           uint16_t vc, uint16_t bg)
{
    const GFXfont *fl = &UbuntuRegular6pt7b, *fv = &UbuntuRegular9pt7b;
    const uint16_t xMax = PANEL_W - 4;
    uint16_t wl = textW(fl, label), wv = textW(fv, value);
    if(x >= xMax) return x;
    if((uint32_t) x + wl + 3 + wv <= xMax)
    {
        drawText(x, (uint16_t) (y + 4), wl, 12, fl, 9, label, C_LABEL, bg);
        x = (uint16_t) (x + wl + 3);
    }
    if((uint32_t) x + wv > xMax) wv = (uint16_t) (xMax - x);
    drawText(x, y, wv, 16, fv, 13, value, vc, bg);
    return (uint16_t) (x + wv + 8);
}

/* a parallelogram leaning to the right: w wide, h rows, top shifted by lean */
static void slant(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t lean, uint16_t c)
{
    for(uint16_t r = 0; r < h; r++)
        fill((uint16_t) (x + (lean * (h - 1 - r)) / (h - 1)), (uint16_t) (y + r), w, 1, c);
}

/* a small one-bit picture, the most significant bit of a row at its left */
COLD static void glyph(uint16_t x, uint16_t y, uint8_t w, uint8_t h,
                       const uint16_t *rows, uint16_t fg)
{
    for(uint8_t r = 0; r < h; r++)
        for(uint8_t c = 0; c < w; c++)
            if(rows[r] & (1u << (w - 1 - c)))
                fill((uint16_t) (x + c), (uint16_t) (y + r), 1, 1, fg);
}

/*
 * Left of the status bar, in the place the "VFO A" tab used to take (the
 * letter is on the plate of every VFO block anyway, user 2026-12-16): the
 * GPS, the Bluetooth link and the countdown to the next APRS beacon.
 */
COLD static void drawBarLeft(void)
{
    /* map pin, 11 x 14 */
    static const uint16_t pin[14] =
    {
        0x0F8, 0x1FC, 0x306, 0x272, 0x2DA, 0x2DA, 0x272,
        0x306, 0x1FC, 0x0F8, 0x070, 0x070, 0x020, 0x020
    };
    /* Bluetooth rune, 9 x 15 */
    static const uint16_t bt[15] =
    {
        0x010, 0x018, 0x014, 0x012, 0x091, 0x052, 0x034,
        0x018, 0x034, 0x052, 0x091, 0x012, 0x014, 0x018,
        0x010
    };
    /* up arrow: the beacon about to be transmitted, 7 x 7 */
    static const uint16_t up[7] = { 0x008, 0x01C, 0x03E, 0x008, 0x008, 0x008, 0x008 };
    char s[12];

    if(panel.gps != 0)
    {
        glyph(3, 5, 11, 14, pin, (panel.gps == 2) ? C_GREEN : C_DIM);
        if(panel.gps == 2)
        {
            snprintf(s, sizeof(s), "%u", (unsigned) panel.sats);
            drawText(16, 6, 14, 14, &UbuntuRegular6pt7b, 11, s, C_GREEN, C_BG);
        }
    }
    if(panel.bt != 0)
        glyph(32, 4, 9, 15, bt, (panel.bt == 2) ? C_CYAN : C_DIM);

    /* beacon: minutes and seconds before the next frame, magenta in the
     * last ten seconds */
    if(panel.bcn != 0)
    {
        uint16_t c = (panel.bcnSec <= 10) ? C_MAGENTA : C_AMBER;
        snprintf(s, sizeof(s), "%u:%02u", (unsigned) (panel.bcnSec / 60),
                 (unsigned) (panel.bcnSec % 60));
        glyph(45, 8, 7, 7, up, c);
        drawText(54, 6, 34, 14, &UbuntuRegular6pt7b, 11, s, c, C_BG);
    }
}

/* status bar: GPS, Bluetooth and beacon, RX / TX / STBY, battery gauge */
COLD static void drawBar(void)
{
    static const char *const st[] = { "STBY", "RX", "TX" };
    static const uint16_t    sc[] = { C_DIM, C_GREEN, C_TX };
    uint8_t k = (panel.status < 3) ? panel.status : 0;
    char s[24];

    fill(0, 0, PANEL_W, BAR_H, C_BG);

    /* GPS, Bluetooth, beacon countdown */
    drawBarLeft();

    /* state, with its lamp; LOCK in its place while the keypad is locked
     * (the lamp keeps the state) */
    fill(92, 9, 6, 6, sc[k]);
    drawText(101, 4, 44, 16, &UbuntuRegular9pt7b, 13, panel.locked ? "LOCK" : st[k],
             panel.locked ? C_AMBER : sc[k], C_BG);

    /* battery: voltage, then a gauge of five cells */
    snprintf(s, sizeof(s), "%u.%uV", (unsigned) (panel.vbat / 1000),
             (unsigned) ((panel.vbat % 1000) / 100));
    drawText(146, 4, 44, 16, &UbuntuRegular9pt7b, 13, s, C_TEXT, C_BG);
    uint16_t gc = (panel.charge < 15) ? C_TX : C_GREEN;
    fill(194, 6, 40, 1, C_LABEL); fill(194, 17, 40, 1, C_LABEL);
    fill(194, 6, 1, 12, C_LABEL); fill(233, 6, 1, 12, C_LABEL);
    fill(234, 9, 3, 6, C_LABEL);
    uint8_t cells = (uint8_t) ((panel.charge + 10) / 20);
    for(uint8_t i = 0; i < 5; i++)
        fill((uint16_t) (196 + i * 7 + (i ? 1 : 0)), 8, 6, 8, (i < cells) ? gc : C_LINE);

    /* double rule: cyan, then a short magenta accent */
    fill(0, BAR_H, PANEL_W, 1, C_CYAN);
    fill(0, BAR_H + 1, 84, 1, C_MAGENTA);
}

/*
 * Block of a VFO, 97 rows and a separator:
 *   rows  4..41  letter plate and frequency: MHz.kHz in 24 pt, the last two
 *                digits (10 Hz) in 12 pt
 *   rows 46..61  VFO in use: STEP, SQL, BW; others: mode, bandwidth, shift
 *   rows 62..77  VFO in use: mode, shift, power, memory; others: memory;
 *                on the right "APRS" for the VFO of the second receiver
 *   rows 79..85  VFO in use: S-meter, 22 slanted segments
 *   rows 87..94  VFO in use: audio spectrum when it is on
 *   rows 95..96  its fixed scale, a mark every 500 Hz
 */
#define METER_X   16
#define METER_Y   79
#define METER_H   7
#define SPEC_X    18
#define SPEC_Y    87                    /* from the top of the block */
#define SPEC_H    8                     /* then 2 rows of frequency scale */
#define SPEC_P    4                     /* bar pitch: 3 lit, 1 gap */

static uint16_t meterColor(uint8_t i)
{
    if(i < 6)  return C_CYAN;
    if(i < 11) return C_GREEN;
    if(i < 16) return 0xFFE0;
    if(i < 19) return 0xFD20;
    return C_TX;
}

/* S-meter of the VFO in use; from..to: only the segments that changed */
static void drawMeter(uint8_t lit, uint8_t from, uint8_t to)
{
    uint16_t y = (uint16_t) (rowYm() + METER_Y + lowOff());
    for(uint8_t i = from; i < to; i++)
    {
        uint16_t c = meterColor(i);
        if(i >= lit) c = (uint16_t) ((c >> 2) & 0x39E7);      /* unlit: dim */
        /* the slanted segment sits on the block colour: its slot is wiped
         * first only where the lean leaves gaps, which are constant */
        slant((uint16_t) (METER_X + i * 9), y, 6, METER_H, 3, c);
    }
}

/* level of the VFO in use in dBm, right of its second line */
static int16_t   shownDbm = 0x7FFF;
static long long dbmAt    = 0;
static bool      dbmOn    = false;
static uint8_t   dbmApc   = 0;              /* the drive when last drawn */

/* the name of the row with the meter runs into the place of the level */
static bool nameWide = false;

static void drawDbm(void)
{
    uint16_t y = (uint16_t) (rowYm() + 62);
    uint16_t bg = meterBg();
    char t[12];
    dbmOn    = (panel.status != 0);
    dbmApc   = panel.txApc;
    shownDbm = panel.rssi;
    dbmAt    = getTick();
    {
        /* the S point at the end of the meter (user, 30/12/2026), on its
         * scale: S9 = -93 dBm, 6 dB a point; over S9 the decibels alone,
         * "+10" to "+60", S9 +60 dB = -33 dBm (21 pixels are left right of the segments) */
        char sp[6] = "";
        if(panel.status == 1)
        {
            int r = (int) panel.rssi, sl = 0, over = 0;
            if(r >= -93)       { sl = 9; over = ((r + 93) / 10) * 10; if(over > 60) over = 60; }
            else if(r >= -141) sl = (r + 147) / 6;
            if(over >= 10) snprintf(sp, sizeof(sp), "+%d", over);
            else           snprintf(sp, sizeof(sp), "S%d", sl);
        }
        /* 21 wide, not 22: column 239 is the right side of the frame of the
         * VFO in use, which the box wiped (user photo, 31/12/2026) */
        drawText(218, (uint16_t) (rowYm() + METER_Y + lowOff() - 1), 21, 9,
                 &UbuntuRegular6pt7b, 8, sp, C_GREEN, bg);
    }
    if(!dbmOn)
    {
        /* at rest the place is the name's when it needs it: the row was
         * just drawn, wiping here cut the name (user photo, 22/12/2026) */
        if(!nameWide) fill(154, y, 82, 16, bg);
        return;
    }
    if(panel.status == 2)
    {
        /* transmitting: the power level (the meter shows the drive) */
        if(panel.txApc == 0) snprintf(t, sizeof(t), "PWR --");
        else                 snprintf(t, sizeof(t), "PWR %c", panel.vfo[panel.active].pwr);
    }
    else snprintf(t, sizeof(t), "%d dBm", (int) panel.rssi);
    /* against the right edge of a fixed box ("-127 dBm" is 80 pixels wide:
     * in a 70 pixel box the m was cut), the rest of the box in background */
    uint16_t w = textW(&UbuntuRegular9pt7b, t);
    if(w > 82) w = 82;
    fill(154, y, (uint16_t) (82 - w), 16, bg);
    drawText((uint16_t) (236 - w), y, w, 16, &UbuntuRegular9pt7b, 13, t,
             (panel.status == 2) ? C_TX : C_GREEN, bg);
    shownDbm = panel.rssi;
    dbmAt    = getTick();
}

static void drawSpectrum(void)
{
    uint8_t  bars[AFSPEC_BARS], peaks[AFSPEC_BARS];
    uint16_t hz;
    bool     live = afspec_get(bars, peaks, &hz);
    bool     clip = live && afspec_clipping();     /* the capture saturates */
    uint16_t y0   = (uint16_t) (rowYm() + SPEC_Y + lowOff());
    /* two VFOs: a block has 49 rows more, all for the spectrum */
    /* ... but for a decoder kept on the VFO in use: the small spectrum, the
     * frame under it */
    bool small = !panel.two || ((panel.decName[0] != '\0') && (meterRow() == panel.active));
    const uint16_t H = small ? SPEC_H : SPEC2_H;
    uint16_t bg   = meterBg();

    window(SPEC_X, y0, (uint16_t) (SPEC_X + AFSPEC_BARS * SPEC_P - 1),
           (uint16_t) (y0 + H - 1));
    for(uint16_t r = 0; r < H; r++)
    {
        uint16_t lvl = (uint16_t) (H - r);
        uint16_t q   = (uint16_t) ((lvl * SPEC_H + H - 1) / H);     /* on the scale of 8 rows */
        for(uint8_t b = 0; b < AFSPEC_BARS; b++)
        {
            uint16_t h  = live ? (uint16_t) ((bars[b]  * H + 127) / 255) : 0;
            uint16_t pk = live ? (uint16_t) ((peaks[b] * H + 127) / 255) : 0;
            uint16_t c  = bg;
            /* saturating: red on the bars at 3/4 of the height or more, the
             * weaker ones keep their colours (user, 2026-12-12) */
            bool     hot = clip && ((h * 4) >= (H * 3));
            /* top rows yellow, not magenta: on this screen magenta passed
             * for the red of saturation (user, 2026-12-12) */
            if(lvl <= h)                 c = hot ? C_TX : ((q > 5) ? 0xFFE0 : ((q > 3) ? C_CYAN : 0x041F));
            else if((lvl == pk) && pk)   c = C_TEXT;
            else if(lvl == 1)            c = C_LINE;
            pixel(c); pixel(c); pixel(c);
            pixel(bg);
        }
    }

    /*
     * Fixed scale of the spectrum, right under it: a mark every 500 Hz, a
     * taller cyan one every kHz (a bar is 77.3 Hz and 4 pixels). It was a rule under the frequency before, where nothing
     * told it belonged to the spectrum (user, 19/12/2026).
     */
    uint16_t ys = (uint16_t) (y0 + H);
    uint16_t sw = (uint16_t) (AFSPEC_BARS * SPEC_P);
    uint32_t bh = (live && hz) ? hz : 77u;             /* width of a bar, Hz */
    fill(SPEC_X, ys, sw, 2, bg);
    for(uint32_t f = 0; ; f += 500)
    {
        uint32_t x = SPEC_X + (f * SPEC_P + bh / 2u) / bh;
        if(x >= (uint32_t) (SPEC_X + sw - 1)) break;
        if(f % 1000u) fill((uint16_t) x, ys, 1, 1, C_LINE);
        else          fill((uint16_t) x, ys, 2, 2, C_CYAN);
    }
}

/* frame with cut corners (top left, bottom right), 1 pixel thick */
static void cutFrame(uint16_t y, uint16_t h, uint16_t c)
{
    const uint16_t k = 8, w = PANEL_W;
    fill(k, y, (uint16_t) (w - k), 1, c);                           /* top    */
    fill(0, (uint16_t) (y + h - 1), (uint16_t) (w - k), 1, c);      /* bottom */
    fill(0, (uint16_t) (y + k), 1, (uint16_t) (h - k), c);          /* left   */
    fill((uint16_t) (w - 1), y, 1, (uint16_t) (h - k), c);          /* right  */
    for(uint16_t i = 0; i < k; i++)
    {
        fill((uint16_t) (k - i), (uint16_t) (y + i), 1, 1, c);
        fill((uint16_t) (w - 1 - i), (uint16_t) (y + h - k + i), 1, 1, c);
    }
}

/* The CTCSS / DCS of a VFO (user, 22/12/2026), out of the fast part of the
 * flash, which is full. On the VFO in use, in VFO mode: small, after the
 * shift; returns where "VFO" starts. */
__attribute__((section(".coldtext"), noinline))
static uint16_t vfoTone(const rt950Vfo_t *v, uint16_t x, uint16_t y, uint16_t lim, uint16_t bg)
{
    if((v->tone[0] == '\0') || (x >= lim)) return x;
    uint16_t w = textW(&UbuntuRegular6pt7b, v->tone);
    if((uint16_t) (x + w) > lim) w = (uint16_t) (lim - x);
    drawText(x, y, w, 12, &UbuntuRegular6pt7b, 9, v->tone, C_AMBER, bg);
    return (uint16_t) (x + w + 6);
}

/* ...on a memory channel in use: in the place of the step, "CT 88.5",
 * "T 88.5", "R 88.5" or "DCS 023N" */
__attribute__((section(".coldtext"), noinline))
static uint16_t vfoToneLv(const rt950Vfo_t *v, uint16_t x, uint16_t y, uint16_t bg)
{
    char    lab[4];
    uint8_t n = 0;
    while((n < 2) && (v->tone[n] >= 'A') && (v->tone[n] <= 'Z')) { lab[n] = v->tone[n]; n++; }
    lab[n] = '\0';
    bool dcs = (lab[0] == 'D');
    return labelValue(x, y, dcs ? "DCS" : lab, v->tone + n, C_AMBER, bg);
}

/* ...on the other VFOs: at the end of their line */
__attribute__((section(".coldtext"), noinline))
static void vfoToneCat(char *s, size_t n, const rt950Vfo_t *v)
{
    if(v->tone[0] == '\0') return;
    size_t k = strlen(s);
    while((k > 0) && (s[k - 1] == ' ')) k--;        /* no shift: its blanks go */
    for(uint8_t i = 0; (i < 2) && (k + 1 < n); i++) s[k++] = ' ';
    for(const char *t = v->tone; (*t != '\0') && (k + 1 < n); t++) s[k++] = *t;
    s[k] = '\0';
}

/* rt950_scanQuick: the frequency and the text of the row alone, the frame,
 * the letter and the meter stay as they are (a fifth of the time) */
static bool vfoQuick = false;

static void drawVfo(uint8_t i)
{
    const rt950Vfo_t *v = &panel.vfo[i];
    bool     act = (i == panel.active);
    bool     tx  = act && (panel.status == 2);
    uint16_t bg  = act ? C_ROW : C_BG;
    uint16_t y   = rowTop(i);
    uint16_t rh  = rowH();
    uint16_t ac  = tx ? C_TX : C_CYAN;
    char     s[32];

    if(i >= rowsN()) return;
    if(vfoQuick)
    {
        /* the two lines of text cleared (not the level in dBm, right of 152
         * on the row of the meter while it receives); a decoder kept on the
         * VFO: the frequency alone */
        y = rowY(i);
        if(!vdecRow(i))
        {
            bool lv = act && (i == meterRow()) && (panel.status != 0);
            fill(16, (uint16_t) (y + 46), 220, 16, bg);
            fill(16, (uint16_t) (y + 62), (uint16_t) ((lv ? 152 : 236) - 16), 16, bg);
            if(nameLine(i)) fill(16, (uint16_t) (y + NAME2_Y), 220, NAME2_H, bg);
        }
        goto freq;
    }
    fill(0, y, PANEL_W, rh, bg);
    if(!act) fill(0, (uint16_t) (y + rh - 1), PANEL_W, 1, C_LINE);
    if(act) cutFrame(y, (uint16_t) (rh - 1), ac);
    y = rowY(i);
    if(act)
    {
        fill(0, (uint16_t) (y + 12), 3, 30, C_MAGENTA);              /* side accent */
    }
    else
    {
        fill(0, (uint16_t) (y + 12), 2, 30, C_LINE);
    }

    /* letter: a plate for the VFO in use, an outline for the others */
    s[0] = (char) ('A' + i);
    s[1] = '\0';
    if(act)
    {
        fill(6, (uint16_t) (y + 10), 22, 30, ac);
        drawText(8, (uint16_t) (y + 12), 18, 26, &UbuntuRegular16pt7b, 23, s, C_BG, ac);
    }
    else if(v->heard)
    {
        /* the watch plays this VFO: a green plate and side accent */
        fill(0, (uint16_t) (y + 12), 3, 30, C_GREEN);
        fill(6, (uint16_t) (y + 10), 22, 30, C_GREEN);
        drawText(8, (uint16_t) (y + 12), 18, 26, &UbuntuRegular16pt7b, 23, s, C_BG, C_GREEN);
    }
    else
    {
        fill(6, (uint16_t) (y + 10), 22, 1, C_DIM); fill(6, (uint16_t) (y + 39), 22, 1, C_DIM);
        fill(6, (uint16_t) (y + 10), 1, 30, C_DIM); fill(27, (uint16_t) (y + 10), 1, 30, C_DIM);
        drawText(8, (uint16_t) (y + 12), 18, 26, &UbuntuRegular16pt7b, 23, s, C_DIM, bg);
    }

    uint16_t w;
freq:
    /* frequency: 145.500 large, then 00 small; while it is typed, the
     * digits so far and dashes, in amber */
    if(v->input[0] != '\0')
    {
        w = drawText(34, (uint16_t) (y + 4), 174, 38, &UbuntuRegular24pt7b, 35, v->input,
                     C_AMBER, bg);
        drawText((uint16_t) (36 + w), (uint16_t) (y + 20), 28, 22, &UbuntuRegular12pt7b, 19, "--",
                 C_AMBER, bg);
    }
    else
    {
        uint32_t mhz = v->rxHz / 1000000u, khz = (v->rxHz % 1000000u) / 1000u;
        uint32_t sub = (v->rxHz % 1000u) / 10u;
        snprintf(s, sizeof(s), "%lu.%03lu", (unsigned long) mhz, (unsigned long) khz);
        w = drawText(34, (uint16_t) (y + 4), 174, 38, &UbuntuRegular24pt7b, 35, s,
                     act ? C_FREQ : C_LABEL, bg);
        snprintf(s, sizeof(s), "%02lu", (unsigned long) sub);
        drawText((uint16_t) (36 + w), (uint16_t) (y + 20), 28, 22, &UbuntuRegular12pt7b, 19, s,
                 act ? C_FREQ2 : C_DIM, bg);
    }

    static const char *modes[] = { "FM", "AM", "DISC", "DEC" };
    const char *m = (v->mode < 4) ? modes[v->mode] : "FM";
    bool vdec = vdecRow(i);
    if(vfoQuick && vdec) return;
    if(vdec)
    {
        m = panel.decName;
        y = (uint16_t) (y - VDEC_UP);
    }
    else if((panel.decBgRow == (int8_t) i) && (panel.decBg[0] != '\0'))
        m = panel.decBg;
    char sh[12] = "";
    if(v->txOffHz != 0)
    {
        uint32_t o = (uint32_t) ((v->txOffHz < 0) ? -v->txOffHz : v->txOffHz);
        snprintf(sh, sizeof(sh), "%c%lu.%03lu", (v->txOffHz > 0) ? '+' : '-',
                 (unsigned long) (o / 1000000u), (unsigned long) ((o % 1000000u) / 1000u));
    }
    char mem[20];
    if(v->sweep)   snprintf(mem, sizeof(mem), "scan en cours");
    else if(v->mr) snprintf(mem, sizeof(mem), "M%u %s", (unsigned) v->chan, v->name);
    else      snprintf(mem, sizeof(mem), "VFO");

    if(act)
    {
        uint16_t x = 16;
        if(!vdec)
        {
        if(panel.stepHz % 1000u)
            snprintf(s, sizeof(s), "%lu.%luK", (unsigned long) (panel.stepHz / 1000u),
                     (unsigned long) ((panel.stepHz % 1000u) / 100u));
        else
            snprintf(s, sizeof(s), "%luK", (unsigned long) (panel.stepHz / 1000u));
        /* while it scans the step means nothing: its place says the channel
         * it is on, of how many ("SCAN 3/12"). The badge in the top corner
         * ran over the digits of the frequency (user, 20/12/2026) */
        if(v->scan)
        {
            char sc[12];
            snprintf(sc, sizeof(sc), "%u/%u", (unsigned) v->scanAt, (unsigned) v->scanN);
            x = labelValue(x, (uint16_t) (y + 46), "SCAN", sc, C_AMBER, bg);
        }
        /* on a memory channel the step means nothing either: its place is
         * given to the CTCSS / DCS, so that the name below keeps its room
         * (the name was cut, user 22/12/2026) */
        else if(v->mr && (v->tone[0] != '\0'))
            x = vfoToneLv(v, x, (uint16_t) (y + 46), bg);
        else
        x = labelValue(x, (uint16_t) (y + 46), "STEP", s, C_AMBER, bg);
        snprintf(s, sizeof(s), "%u", (unsigned) panel.sql);
        x = labelValue(x, (uint16_t) (y + 46), "SQL", s, C_CYAN, bg);
        x = labelValue(x, (uint16_t) (y + 46), "BW", v->wide ? "25K" : "12.5K", C_VIOLET, bg);
        s[0] = v->pwr; s[1] = '\0';
        labelValue(x, (uint16_t) (y + 46), "PWR", s, C_AMBER, bg);
        }

        /*
         * Second line of the VFO in use: the mode and the shift, then the
         * memory channel. The level in dBm sits right of 152, so the room is
         * short: the channel name was cut after a few letters (user,
         * 19/12/2026). The mode is therefore written only when it is not the
         * plain FM the radio is in nearly all the time, and the name is given
         * everything that is left -- on a memory channel the name is what the
         * user reads first.
         */
        x = 16;
        /* the level in dBm sits right of 152, but only while the radio
         * receives or transmits: at rest the name runs to the edge (user,
         * 22/12/2026). A name that needs that room has the row drawn again
         * when the level comes or goes (drawNative). */
        bool     lvl = (i == meterRow()) && (panel.status != 0);
        uint16_t lim = lvl ? 152 : 236;
        if(i == meterRow()) nameWide = false;
        bool fm = (v->mode == 0);
        /* a decoder kept on the VFO: its name, then the channel -- the shift
         * left no room for the name (user, 20/12/2026), and nothing is
         * transmitted while it decodes */
        if(vdec)    snprintf(s, sizeof(s), "%s", m);
        else if(fm) snprintf(s, sizeof(s), "%s", sh);
        else        snprintf(s, sizeof(s), "%s %s", m, sh);
        if(s[0] != '\0')
        {
            w = textW(&UbuntuRegular9pt7b, s);
            if((uint16_t) (x + w) > lim) w = (uint16_t) (lim - x);
            drawText(x, (uint16_t) (y + 62), w, 16, &UbuntuRegular9pt7b, 13, s, C_TEXT, bg);
            x = (uint16_t) (x + w + 8);
        }
        if(!vdec && !v->mr) x = vfoTone(v, x, (uint16_t) (y + 66), lim, bg);
        if(nameLine(i))
            drawText(16, (uint16_t) (y + NAME2_Y), 220, NAME2_H, &UbuntuRegular12pt7b, 19,
                     mem, C_CYAN, bg);
        else if(x < lim)
        {
            /* still too long: the number of the channel is dropped, the name
             * matters more */
            const char *txt = mem;
            if((i == meterRow()) && ((uint16_t) (x + textW(&UbuntuRegular9pt7b, mem)) > 152))
                nameWide = true;
            if(!v->sweep && (v->mr != 0) && (v->name[0] != '\0') &&
               (textW(&UbuntuRegular9pt7b, mem) > (uint16_t) (lim - x)))
                txt = v->name;
            drawText(x, (uint16_t) (y + 62), (uint16_t) (lim - x), 16, &UbuntuRegular9pt7b, 13,
                     txt, C_CYAN, bg);
        }
    }
    else
    {
        snprintf(s, sizeof(s), "%s  %s  %s", m, v->wide ? "25K" : "12.5K", sh);
        vfoToneCat(s, sizeof(s), v);
        drawText(16, (uint16_t) (y + 46), 218, 16, &UbuntuRegular9pt7b, 13, s, C_DIM, bg);
        if(nameLine(i))
            drawText(16, (uint16_t) (y + NAME2_Y), 220, NAME2_H, &UbuntuRegular12pt7b, 19,
                     mem, C_DIM, bg);
        else
        drawText(16, (uint16_t) (y + 62), 166, 16, &UbuntuRegular9pt7b, 13, mem, C_DIM, bg);
    }

    /* the VFO of the second receiver: a magenta plate while it receives;
     * on the VFO in use (its second line ends with the level) a small mark
     * in the top right corner */
    if(v->aprs && !act)
    {
        bool on = panel.dual;
        uint16_t pc = on ? C_MAGENTA : C_LINE;
        fill(186, (uint16_t) (y + 62), 50, 15, pc);
        drawText(190, (uint16_t) (y + 63), 44, 13, &UbuntuRegular9pt7b, 11, "APRS",
                 on ? C_TEXT : C_DIM, pc);
    }
    /* the decoder kept on this VFO: its last frame, four lines under the
     * meter (no spectrum beside a decoder: the memory is theirs) */
    if(vdec)
    {
        static const uint16_t dc[10] = { C_TEXT, C_CYAN, C_GREEN, C_LABEL, C_AMBER, C_DIM,
                                         C_VIOLET, C_AMBER, C_GREEN, C_LABEL };
        if(panel.decN == 0)
            drawText(16, (uint16_t) (y + SPEC_Y + 4), 220, 16, &UbuntuRegular9pt7b, 13,
                     "en ecoute...", C_DIM, bg);
        for(uint8_t k = 0; (k < panel.decN) && (k < 4); k++)
            drawText(16, (uint16_t) (y + SPEC_Y + 4 + k * 16), 220, 16, &UbuntuRegular9pt7b, 13,
                     panel.decLine[k], dc[(panel.decCol[k] < 10) ? panel.decCol[k] : 0], bg);
    }
    if(v->aprs && act)
        drawText(208, (uint16_t) (rowTop(i) + 4), 29, 12, &UbuntuRegular6pt7b, 9, "APRS", C_MAGENTA, bg);
    /* it scans the memory channels (never the APRS VFO: the same places) */
    if(v->scan)
    {
        /* with the channel it is on, of how many: "SCAN 3/12" */
        char sc[16];
        snprintf(sc, sizeof(sc), "SCAN %u/%u", (unsigned) v->scanAt, (unsigned) v->scanN);
        uint16_t sw = textW(&UbuntuRegular6pt7b, sc);
        if(sw > 70) sw = 70;
        if(!act)
        {
            fill((uint16_t) (232 - sw), (uint16_t) (y + 62), (uint16_t) (sw + 6), 15, C_AMBER);
            drawText((uint16_t) (235 - sw), (uint16_t) (y + 65), sw, 12, &UbuntuRegular6pt7b, 9,
                     sc, C_BG, C_AMBER);
        }
    }

    /* the reception: on the VFO in use, or on the one the watch plays */
    if((i != meterRow()) || vfoQuick) return;

    drawDbm();

    drawMeter(meterLit(), 0, METER_N);
    shownMeter = meterLit();
    if(panel.spectrum && !tx) drawSpectrum();
}

/* ------------------------------------------------------------------------
 * APRS station sheet, full screen
 * --------------------------------------------------------------------- */

static rt950Pop_t pop;
static uint32_t   shownPop;
static uint8_t    shownLeft;

/* The sheet is filled in place by the user interface: no second copy (RAM
 * is as short as on the RD-55: 1 KB more and the heap overflowed at boot,
 * 2026-12-05) */
rt950Pop_t *rt950_popBuf(void)
{
    return &pop;
}

#define POP_HDR_Y   27
#define POP_HDR_H   58
#define C_NAVY      0x000C

/* sine of 0..90 degrees every 5 degrees, x1024 */
static const uint16_t sin5[19] = { 0, 89, 178, 265, 350, 433, 512, 587, 658, 724,
                                   784, 839, 887, 928, 962, 989, 1008, 1020, 1024 };

static int32_t isin(int32_t deg)            /* x1024 */
{
    deg %= 360;
    if(deg < 0) deg += 360;
    int32_t sgn = 1;
    if(deg >= 180) { deg -= 180; sgn = -1; }
    if(deg > 90) deg = 180 - deg;
    int32_t i = deg / 5, r = deg % 5;
    int32_t v = sin5[i] + ((i < 18) ? ((sin5[i + 1] - sin5[i]) * r) / 5 : 0);
    return sgn * v;
}

static void dot(int16_t x, int16_t y, uint16_t t, uint16_t c)
{
    if((x < 0) || (y < 0) || (x + t > PANEL_W) || (y + t > PANEL_H)) return;
    fill((uint16_t) x, (uint16_t) y, t, t, c);
}

/* a line, t pixels thick */
static void line(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t t, uint16_t c)
{
    int16_t dx = (x1 > x0) ? (x1 - x0) : (x0 - x1), sx = (x0 < x1) ? 1 : -1;
    int16_t dy = (y1 > y0) ? (y0 - y1) : (y1 - y0), sy = (y0 < y1) ? 1 : -1;
    int16_t err = (int16_t) (dx + dy);
    while(1)
    {
        dot((int16_t) (x0 - t / 2), (int16_t) (y0 - t / 2), t, c);
        if((x0 == x1) && (y0 == y1)) break;
        int16_t e2 = (int16_t) (2 * err);
        if(e2 >= dy) { err = (int16_t) (err + dy); x0 = (int16_t) (x0 + sx); }
        if(e2 <= dx) { err = (int16_t) (err + dx); y0 = (int16_t) (y0 + sy); }
    }
}

/*
 * Compass: where the station is from here. A ring with a mark every 30
 * degrees, longer on the four points, N in amber on top, and a needle from
 * the centre towards the bearing with an arrow head.
 */
COLD static void drawCompass(int16_t cx, int16_t cy, int16_t r, uint16_t brg)
{
    for(int32_t a = 0; a < 360; a += 3)
        dot((int16_t) (cx + (r * isin(a)) / 1024), (int16_t) (cy - (r * isin(a + 90)) / 1024), 1, C_LABEL);
    for(int32_t a = 0; a < 360; a += 30)
    {
        int16_t in = (a % 90) ? (int16_t) (r - 4) : (int16_t) (r - 8);
        line((int16_t) (cx + (in * isin(a)) / 1024), (int16_t) (cy - (in * isin(a + 90)) / 1024),
             (int16_t) (cx + (r * isin(a)) / 1024),  (int16_t) (cy - (r * isin(a + 90)) / 1024),
             1, (a == 0) ? C_AMBER : C_CYAN);
    }
    drawText((uint16_t) (cx - 4), (uint16_t) (cy - r - 13), 9, 12, &UbuntuRegular6pt7b, 10, "N",
             C_AMBER, C_BG);

    /* needle and its head */
    int16_t n  = (int16_t) (r - 7);
    int16_t tx = (int16_t) (cx + (n * isin(brg)) / 1024), ty = (int16_t) (cy - (n * isin(brg + 90)) / 1024);
    line(cx, cy, tx, ty, 3, C_MAGENTA);
    for(int32_t d = -150; d <= 150; d += 300)
    {
        int16_t hx = (int16_t) (tx + (9 * isin(brg + d)) / 1024);
        int16_t hy = (int16_t) (ty - (9 * isin(brg + d + 90)) / 1024);
        line(tx, ty, hx, hy, 3, C_MAGENTA);
    }
    dot((int16_t) (cx - 2), (int16_t) (cy - 2), 5, C_TEXT);
}

/* bearing and distance from here, and the compass: rows 226 to 295 */
/* drawn once: slow part of the flash, the fast one is full (2026-12-13) */
__attribute__((section(".restext"), noinline))
static void drawGeoPart(uint16_t brg, uint32_t dist_m, uint8_t what)
{
    /* what: 1 the bearing and the compass, 2 the distance, 4 the rest and
     * nothing cleared first (the body was just painted) -- a frame of a
     * sonde repaints what moved only (user, 2027-01-02) */
    char s[24];
    if(what & 4)
    {
        fill(8, 226, 140, 1, C_LINE);
        drawText(8, 240, 30, 12, &UbuntuRegular6pt7b, 9, "CAP", C_LABEL, C_BG);
        if(dist_m != 0xFFFFFFFFu)       /* a bearing alone: the report wizard */
            drawText(8, 270, 30, 12, &UbuntuRegular6pt7b, 9, "DIST", C_LABEL, C_BG);
    }
    if(what & 1)
    {
        snprintf(s, sizeof(s), "%03u\xB0", (unsigned) brg);
        drawText(40, 234, 60, 24, &UbuntuRegular12pt7b, 18, s, C_MAGENTA, C_BG);
        if(!(what & 4)) fill(160, 229, 76, 67, C_BG);
        drawCompass(196, 262, 32, brg);
    }
    if(!(what & 2)) return;
    if(dist_m == 0xFFFFFFFFu)
        s[0] = '\0';
    else if(dist_m >= 100000u)
        snprintf(s, sizeof(s), "%lu km", (unsigned long) (dist_m / 1000u));
    else if(dist_m >= 1000u)
        snprintf(s, sizeof(s), "%lu.%lu km", (unsigned long) (dist_m / 1000u),
                 (unsigned long) ((dist_m % 1000u) / 100u));
    else
        snprintf(s, sizeof(s), "%lu m", (unsigned long) dist_m);
    drawText(40, 264, 110, 24, &UbuntuRegular12pt7b, 18, s, C_CYAN, C_BG);
}

static void drawGeo(uint16_t brg, uint32_t dist_m)
{
    drawGeoPart(brg, dist_m, 7);
}

/*
 * Text at the left of a box, in the largest of the fonts that holds it whole
 * (16, 12, 9 then 6 points, from "first"): a long callsign or a long line of
 * the station sheet was cut at the edge of its box (user, 2026-12-05).
 */
COLD static void fitText(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t first,
                         const char *t, uint16_t fg, uint16_t bg)
{
    static const GFXfont *const f[4] = { &UbuntuRegular16pt7b, &UbuntuRegular12pt7b,
                                         &UbuntuRegular9pt7b, &UbuntuRegular6pt7b };
    static const uint8_t asc[4] = { 23, 17, 13, 9 };
    uint8_t i = first;
    while((i < 3) && (textW(f[i], t) > w)) i++;
    drawText(x, y, w, h, f[i], (int16_t) ((h + asc[i]) / 2), t, fg, bg);
}

/* countdown: slanted segments emptying, magenta to cyan */
COLD static void popCountdown(uint8_t from, uint8_t to)
{
    for(uint8_t i = from; i < to; i++)
    {
        uint16_t c = (i < 8) ? C_MAGENTA : C_CYAN;
        if(i >= pop.left) c = C_LINE;
        slant((uint16_t) (8 + i * 9), 304, 6, 8, 3, c);
    }
}

/* fb: the RD-55 screen with its own pop-up, from which the symbol of the
 * station is taken (rows 28..49, columns 7..28), each pixel doubled */
COLD static void drawPopup(bool full, const uint8_t *fb)
{
    uint8_t  left = pop.left;
    pop.left = 0;
    uint32_t sig = fnv(2166136261u, &pop, sizeof(pop));
    pop.left = left;

    if(full || (sig != shownPop))
    {
        char s[40];
        shownPop = sig;
        drawBar();
        shownBar = barSig();

        /* header: navy plate, magenta frame with cut corners */
        fill(0, POP_HDR_Y, PANEL_W, POP_HDR_H, C_NAVY);
        cutFrame(POP_HDR_Y, POP_HDR_H, pop.dec ? C_AMBER : C_MAGENTA);

        /* symbol of the station, from the RD-55 screen, x2 (a frame of a
         * decoder has none: its texts start at the left) */
        const uint16_t x0 = pop.dec ? 10 : 58;
        if(!pop.dec)
        {
        uint16_t ibg = fbPalette[fb[30 * CONFIG_SCREEN_WIDTH + 4]];
        window(8, POP_HDR_Y + 7, 8 + 43, POP_HDR_Y + 7 + 43);
        for(uint16_t r = 0; r < 44; r++)
            for(uint16_t c = 0; c < 44; c++)
            {
                uint16_t v = fbPalette[fb[(28 + r / 2) * CONFIG_SCREEN_WIDTH + 7 + c / 2]];
                pixel((v == ibg) ? C_NAVY : v);
            }
        }

        /* callsign, frame type, repeats, level: the count and the level
         * first, the callsign and the type get what is left of their line */
        uint16_t xc = 234, xk = 234;
        if(pop.count > 1)
        {
            snprintf(s, sizeof(s), "x%u", (unsigned) pop.count);
            uint16_t w = textW(&UbuntuRegular12pt7b, s);
            xc = (uint16_t) (234 - w);
            drawText(xc, POP_HDR_Y + 8, w, 20, &UbuntuRegular12pt7b, 17, s, C_AMBER, C_NAVY);
            xc = (uint16_t) (xc - 6);
        }
        if(pop.rssi != 0)
        {
            snprintf(s, sizeof(s), "%d dBm", (int) pop.rssi);
            uint16_t w = textW(&UbuntuRegular9pt7b, s);
            xk = (uint16_t) (234 - w);
            drawText(xk, POP_HDR_Y + 36, w, 16, &UbuntuRegular9pt7b, 13, s, C_GREEN, C_NAVY);
            xk = (uint16_t) (xk - 6);
        }
        fitText(x0, POP_HDR_Y + 4, (uint16_t) (xc - x0), 30, 0, pop.call, C_TEXT, C_NAVY);
        uint16_t wk = (uint16_t) (xk - x0);
        if(pop.digi[0] != '\0')
        {
            /* the digipeater repeated this frame: in green, after its type,
             * with what is left of the path */
            snprintf(s, sizeof(s), "RPT %s", pop.digi);
            uint16_t w = (uint16_t) (textW(&UbuntuRegular9pt7b, s) + 8);
            if(w < wk)
            {
                wk = (uint16_t) (wk - w);
                drawText((uint16_t) (x0 + wk + 8), POP_HDR_Y + 36, (uint16_t) (w - 8), 16,
                         &UbuntuRegular9pt7b, 13, s, C_GREEN, C_NAVY);
            }
        }
        fitText(x0, POP_HDR_Y + 36, wk, 16, 2, pop.kind, pop.dec ? C_AMBER : C_MAGENTA, C_NAVY);

        /* details: six lines when the bottom shows where the station is */
        fill(0, POP_HDR_Y + POP_HDR_H, PANEL_W, (uint16_t) (PANEL_H - POP_HDR_Y - POP_HDR_H), C_BG);
        uint16_t y = POP_HDR_Y + POP_HDR_H + 8;
        uint8_t  maxl = pop.hasGeo ? 6 : RT950_POP_LINES;
        for(uint8_t i = 0; (i < pop.nlines) && (i < maxl); i++, y = (uint16_t) (y + 22))
            fitText(8, y, 228, 20, 1, pop.line[i], pop.color[i], C_BG);

        /* bearing and distance from here, and the compass */
        if(pop.hasGeo)
        {
            drawGeo(pop.brg, pop.dist_m);
        }

        fill(0, 296, PANEL_W, 1, C_LINE);
        /* (the longer "EXIT <> UP/DN" ran off the screen: user, 20/12/2026) */
        if(pop.dec == 2)
            fill(154, 302, 86, 14, C_BG);       /* the tone sheet: no key acts on it */
        else if(pop.dec)
        {
            const char *h = "EXIT <> U/D";
            uint16_t hw = textW(&UbuntuRegular6pt7b, h);
            /* the glass hides the last columns: nothing right of 230 (the
             * text set against 238 was still cut, user) */
            if(hw > 76) hw = 76;
            fill(154, 302, 86, 14, C_BG);
            drawText((uint16_t) (230 - hw), 302, hw, 14, &UbuntuRegular6pt7b, 10, h, C_LABEL, C_BG);
        }
        else
        drawText(160, 302, 78, 14, &UbuntuRegular6pt7b, 10, "MENU: LIST", C_LABEL, C_BG);
        popCountdown(0, 16);
        shownLeft = pop.left;
    }
    else if(pop.left != shownLeft)
    {
        uint8_t lo = (pop.left < shownLeft) ? pop.left : shownLeft;
        uint8_t hi = (pop.left < shownLeft) ? shownLeft : pop.left;
        popCountdown(lo, hi);
        shownLeft = pop.left;
    }
}

/* ------------------------------------------------------------------------
 * Tiles of the menus, at the panel resolution
 * --------------------------------------------------------------------- */

rt950Tile_t rt950_tiles[6];
static uint32_t shownTile[6];

/* text centred in a box, in 9 pt, or 6 pt when it is too wide */
static void textCentred(uint16_t x, uint16_t y, uint16_t w, const char *t,
                        uint16_t fg, uint16_t bg)
{
    const GFXfont *f = &UbuntuRegular9pt7b;
    int16_t base = 13;
    uint16_t tw = textW(f, t);
    if(tw > w) { f = &UbuntuRegular6pt7b; base = 11; tw = textW(f, t); }
    fill(x, y, w, 16, bg);
    if(tw > w) tw = w;
    drawText((uint16_t) (x + (w - tw) / 2), y, tw, 16, f, base, t, fg, bg);
}

static void drawTile(uint8_t i, uint16_t gridBg)
{
    const rt950Tile_t *t = &rt950_tiles[i];
    uint16_t x = (uint16_t) ((i % 3) * G_PW), y = (uint16_t) (G_TOP + (i / 3) * G_PH);

    fill(x, y, G_PW, G_PH, gridBg);
    if(!t->used) return;

    uint16_t bg = gridBg;
    if(t->sel)
    {
        /* selected: tinted plate in a frame with cut corners */
        bg = t->cf;
        fill((uint16_t) (x + 3), (uint16_t) (y + 12), G_PW - 6, 120, bg);
        fill((uint16_t) (x + 9), (uint16_t) (y + 12), G_PW - 12, 1, t->cp);
        fill((uint16_t) (x + 3), (uint16_t) (y + 131), G_PW - 12, 1, t->cp);
        fill((uint16_t) (x + 3), (uint16_t) (y + 18), 1, 114, t->cp);
        fill((uint16_t) (x + G_PW - 4), (uint16_t) (y + 12), 1, 114, t->cp);
        for(uint16_t k = 0; k < 6; k++)
        {
            fill((uint16_t) (x + 3 + 6 - k), (uint16_t) (y + 12 + k), 1, 1, t->cp);
            fill((uint16_t) (x + G_PW - 4 - k), (uint16_t) (y + 126 + k), 1, 1, t->cp);
            /* the cut corners take the colour of the grid */
            fill((uint16_t) (x + 3), (uint16_t) (y + 12 + k), (uint16_t) (6 - k), 1, gridBg);
            fill((uint16_t) (x + G_PW - 3 - k), (uint16_t) (y + 126 + k), k, 1, gridBg);
        }
    }

    /* icon: 24 x 24, each dot doubled */
    if((t->a != NULL) && (t->b != NULL))
    {
        uint16_t ix = (uint16_t) (x + (G_PW - 48) / 2), iy = (uint16_t) (y + 22);
        window(ix, iy, (uint16_t) (ix + 47), (uint16_t) (iy + 47));
        for(uint16_t r = 0; r < 48; r++)
        {
            uint32_t ra = t->a[r / 2], rb = t->b[r / 2];
            for(uint16_t c = 0; c < 48; c++)
            {
                uint32_t bit = 1u << (23 - c / 2);
                pixel((rb & bit) ? t->cb : ((ra & bit) ? t->ca : bg));
            }
        }
    }

    textCentred((uint16_t) (x + 5), (uint16_t) (y + 80), G_PW - 10, t->label, t->cl, bg);
    if(t->value[0] != '\0')
        textCentred((uint16_t) (x + 5), (uint16_t) (y + 102), G_PW - 10, t->value, t->cv, bg);
}

static void drawTiles(bool full, uint16_t gridBg)
{
    for(uint8_t i = 0; i < 6; i++)
    {
        uint32_t sig = fnv(2166136261u, &rt950_tiles[i], sizeof(rt950Tile_t));
        if(full || (sig != shownTile[i]))
        {
            drawTile(i, gridBg);
            shownTile[i] = sig;
        }
    }
}

/* ------------------------------------------------------------------------
 * SARSAT screen, full screen
 * --------------------------------------------------------------------- */

static rt950Sar_t sar;
static uint32_t   shownSar, shownLvl;
static sarsat_report_t *sarRep = NULL;

void rt950_sarSet(const rt950Sar_t *s)
{
    sar = *s;
}

static void centred(uint16_t y, uint16_t h, const GFXfont *f, int16_t base, const char *t,
                    uint16_t fg, uint16_t bg)
{
    uint16_t w = textW(f, t);
    if(w > PANEL_W - 4) w = PANEL_W - 4;
    fill(0, y, PANEL_W, h, bg);
    drawText((uint16_t) ((PANEL_W - w) / 2), y, w, h, f, base, t, fg, bg);
}

/* a horizontal meter: value of max, in a dim track */
static void meter(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint32_t v, uint32_t max,
                  uint16_t c)
{
    if(v > max) v = max;
    uint16_t len = (uint16_t) ((v * w) / max);
    fill(x, y, len, h, c);
    fill((uint16_t) (x + len), y, (uint16_t) (w - len), h, C_LINE);
}

COLD static uint16_t sarLineColor(const char *t, uint8_t idx)
{
    if(idx == 0)                        return C_AMBER;
    if(strncmp(t, "ID ", 3) == 0)       return C_TEXT;
    if(strncmp(t, "BCH", 3) == 0)       return 0xFD20;
    if(strncmp(t, "Lat", 3) == 0)       return C_GREEN;
    if(strncmp(t, "Lon", 3) == 0)       return C_GREEN;
    if(strncmp(t, "base", 4) == 0)      return C_GREEN;
    if(strncmp(t, "Position", 8) == 0)  return 0xFD20;
    if(strncmp(t, "Country", 7) == 0)   return C_CYAN;
    return C_TEXT;
}

#define SAR_BODY_Y 32
#define SAR_HINT_Y 300

COLD static void sarHint(const char *t)
{
    fill(0, SAR_HINT_Y, PANEL_W, 1, C_LINE);
    fill(0, SAR_HINT_Y + 1, PANEL_W, PANEL_H - SAR_HINT_Y - 1, C_BG);
    drawText(6, SAR_HINT_Y + 3, 230, 14, &UbuntuRegular6pt7b, 10, t, C_LABEL, C_BG);
}

/* the level received, live, on the right of the title band; the count of
 * the beacons decoded under it */
static int16_t   shownSarRssi;
static long long sarRssiAt;

COLD static void sarRssi(uint16_t fg, uint16_t bg, uint32_t nDec)
{
    char s[12];
    fill(156, 0, 84, 28, bg);
    if(sar.rssi != 0)
    {
        snprintf(s, sizeof(s), "%d dBm", (int) sar.rssi);
        uint16_t w = textW(&UbuntuRegular9pt7b, s);
        drawText((uint16_t) (236 - w), (nDec > 0) ? 0 : 6, w, 16, &UbuntuRegular9pt7b, 13, s, fg, bg);
    }
    if(nDec > 0)
    {
        snprintf(s, sizeof(s), "#%lu", (unsigned long) nDec);
        uint16_t w = textW(&UbuntuRegular6pt7b, s);
        drawText((uint16_t) (236 - w), 16, w, 12, &UbuntuRegular6pt7b, 9, s, fg, bg);
    }
    shownSarRssi = sar.rssi;
    sarRssiAt    = getTick();
}


/* bearing, distance and compass of the beacon shown; drawn again when they
 * move (the radio is carried towards the beacon), once a second at most */
static uint32_t  shownSarGeo;
static long long sarGeoAt;

COLD static void sarGeo(void)
{
    fill(0, 222, PANEL_W, SAR_HINT_Y - 222, C_BG);
    drawGeo(sar.brg, sar.dist_m);
    shownSarGeo = ((uint32_t) sar.brg << 20) ^ sar.dist_m;
    sarGeoAt    = getTick();
}

/* A beacon, live or of the history: its lines, the hour of reception on the
 * first row, the country on one line (number and name), and
 * with a position of the radio the bearing, the distance and the compass
 * under the text (user, 26/12/2026). */
uint8_t rt950_sarMaxScroll;         /* lines under the last row: the UI stops there */

COLD static void sarBeacon(const char *base, uint8_t stride, uint8_t n)
{
    char    b[40];
    uint8_t rows = sar.hasGeo ? 10 : 14, row = 0;
    /* the hour of reception: a row of its own, on top (an ID or a "1G LONG
     * TEST" line is too long to share its row); it stays while the lines
     * scroll under it */
    if(sar.tod != 0xFFFFFFFFu)
    {
        snprintf(b, sizeof(b), "Recue a %02u:%02u:%02u", (unsigned) (sar.tod / 3600u),
                 (unsigned) ((sar.tod / 60u) % 60u), (unsigned) (sar.tod % 60u));
        drawText(6, SAR_BODY_Y + 4, 226, 18, &UbuntuRegular9pt7b, 14, b, C_LABEL, C_BG);
        row = 1;
    }
    /* how many rows the beacon takes (the country: two lines in one), then
     * the scroll asked with up / down, kept within them */
    uint8_t tot = 0, vis = (uint8_t) (rows - row), top = row;
    for(uint8_t i = 0; i < n; i++, tot++)
        if((strncmp(base + (uint16_t) i * stride, "Country ", 8) == 0) && (i + 1 < n)) i++;
    rt950_sarMaxScroll = (tot > vis) ? (uint8_t) (tot - vis) : 0;
    uint8_t skip = (sar.scroll < rt950_sarMaxScroll) ? sar.scroll : rt950_sarMaxScroll;

    for(uint8_t i = 0; (i < n) && (row < rows); i++)
    {
        const char *t = base + (uint16_t) i * stride;
        uint16_t    c = sarLineColor(t, i);
        if((strncmp(t, "Country ", 8) == 0) && (i + 1 < n))
        {
            snprintf(b, sizeof(b), "%s %s", t + 8, base + (uint16_t) (i + 1) * stride);
            t = b;
            i++;
        }
        if(skip > 0) { skip--; continue; }
        drawText(6, (uint16_t) (SAR_BODY_Y + 4 + row * 18), 226, 18, &UbuntuRegular9pt7b, 14, t, c, C_BG);
        row++;
    }
    /* more lines than rows: a bar on the right says where the view is */
    if(rt950_sarMaxScroll > 0)
    {
        uint16_t y0 = (uint16_t) (SAR_BODY_Y + 4 + top * 18), h = (uint16_t) (vis * 18);
        uint16_t th = (uint16_t) ((h * vis) / tot);
        uint16_t sk = (sar.scroll < rt950_sarMaxScroll) ? sar.scroll : rt950_sarMaxScroll;
        fill(236, y0, 3, h, C_LINE);
        fill(236, (uint16_t) (y0 + ((h - th) * sk) / rt950_sarMaxScroll), 3, th, C_AMBER);
    }
    if(sar.hasGeo) sarGeo();
}

static void drawSarsat(bool full)
{
    /* the report: too large for the UI stack, and RAM is too short to keep
     * it for good; taken from the heap while this screen is shown (the audio
     * spectrum has given its buffers back in a decoder mode) */
    if(sarRep == NULL) sarRep = (sarsat_report_t *) malloc(sizeof(sarsat_report_t));
    if(sarRep == NULL) return;
    #define rep (*sarRep)
    static const char *const verdict[5] =
    {
        "OK reglage correct", "ECRETAGE: baisser gain", "polarisation ADC",
        "fort: risque ecretage", "trop faible: monter gain",
    };
    char s[48];
    sarsat_getReport(&rep);
    const sarsat_level_t *l = &rep.level;

    /* everything but the audio level, which has its own drawing */
    uint32_t sig = fnv(2166136261u, &sar, offsetof(rt950Sar_t, rssi));
    sig = fnv(sig, &rep.seq, sizeof(rep.seq));
    sig = fnv(sig, &rep.nDecoded, sizeof(rep.nDecoded));
    /* the burst counters move all the time on noise: they have their own
     * line, the screen is not drawn again for them (it was, and the redraw
     * was seen sweeping the screen, 2026-12-05) */
    uint32_t cnt = rep.nBchFail * 65537u + rep.nNoSync + (rep.noSecond ? 0x80000000u : 0u);
    static uint32_t shownCnt;
    sig ^= (uint32_t) rep.nLines | ((uint32_t) rep.active << 8) | ((uint32_t) rep.noMemory << 9);

    /* a beacon of the history, browsed with left / right */
    extern const declog_entry_t *ui_sarHist(uint8_t nth, uint8_t *total);
    uint8_t               hTot = 0;
    const declog_entry_t *he   = (!sar.fin && (sar.hist != 0)) ? ui_sarHist(sar.hist, &hTot) : NULL;

    bool listen = !sar.fin && !rep.noMemory && rep.active && (sar.view == 0) && (rep.nLines == 0)
               && (he == NULL);
    bool level  = !sar.fin && !rep.noMemory && rep.active && (sar.view == 1) && (he == NULL);

    if(full || (sig != shownSar))
    {
        shownSar = sig;
        shownLvl = 0xFFFFFFFFu;

        /* title band, amber; a plain bright band while a beacon comes in */
        uint16_t tb = sar.flash ? C_AMBER : 0x4A00, tf = sar.flash ? C_BG : 0xFE8A;
        fill(0, 0, PANEL_W, 28, tb);
        fill(0, 28, PANEL_W, 1, C_AMBER);
        if(sar.fin)
        {
            char d[6];
            for(uint8_t i = 0; i < 6; i++)
                d[i] = (i < sar.ndig) ? (char) ('0' + sar.dig[i]) : '-';
            snprintf(s, sizeof(s), "FREQ %c%c%c.%c%c%c", d[0], d[1], d[2], d[3], d[4], d[5]);
        }
        else
        {
            uint32_t khz = sar.rxHz / 1000u;
            if(khz == 406025u) snprintf(s, sizeof(s), "SARSAT 406");
            else snprintf(s, sizeof(s), "SAR %lu.%03lu", (unsigned long) (khz / 1000u),
                          (unsigned long) (khz % 1000u));
        }
        drawText(6, 3, 150, 22, &UbuntuRegular12pt7b, 18, s, tf, tb);
        sarRssi(tf, tb, rep.nDecoded);

        fill(0, 29, PANEL_W, SAR_HINT_Y - 29, C_BG);

        if(sar.fin)
        {
            centred(120, 22, &UbuntuRegular12pt7b, 17, "Frequence MHz.kHz", C_TEXT, C_BG);
            centred(150, 16, &UbuntuRegular9pt7b, 13, "400.000 - 480.000", C_LABEL, C_BG);
            sarHint("0-9   MENU: valider   EXIT");
        }
        else if(he != NULL)
        {
            sarBeacon(he->line[0], (uint8_t) sizeof(he->line[0]), he->nlines);
            char lv[12] = "";
            if(he->rssi != 0) snprintf(lv, sizeof(lv), "%d dBm   ", (int) he->rssi);
            snprintf(s, sizeof(s), "< > balise %u/%u   %sEXIT", (unsigned) sar.hist,
                     (unsigned) hTot, lv);
            sarHint(s);
        }
        else if(rep.noMemory)
        {
            centred(140, 22, &UbuntuRegular12pt7b, 17, "Memoire insuffisante", C_TX, C_BG);
            sarHint("EXIT: quitter");
        }
        else if(!rep.active)
        {
            centred(140, 22, &UbuntuRegular12pt7b, 17, "Demarrage capture...", C_AMBER, C_BG);
            sarHint("EXIT: quitter");
        }
        else if(level)
        {
            drawText(8, 40, 110, 22, &UbuntuRegular12pt7b, 17, "NIVEAU", C_CYAN, C_BG);
            drawText(130, 44, 108, 16, &UbuntuRegular9pt7b, 13, "viser le souffle", C_LABEL, C_BG);
            drawText(8, 72, 34, 16, &UbuntuRegular9pt7b, 13, "rms", C_TEXT, C_BG);
            drawText(8, 96, 34, 16, &UbuntuRegular9pt7b, 13, "pk", C_TEXT, C_BG);
            snprintf(s, sizeof(s), "Gain %u/15", (unsigned) sar.gain);
            drawText(8, 196, 120, 22, &UbuntuRegular12pt7b, 17, s, C_AMBER, C_BG);
            meter(134, 202, 98, 10, sar.gain, 15, C_AMBER);
            sarHint("5: texte   haut/bas: gain   EXIT");
        }
        else if(listen)
        {
            centred(70, 24, &UbuntuRegular12pt7b, 18, "En ecoute 406 MHz", C_TEXT, C_BG);
            snprintf(s, sizeof(s), "%lu.%03lu MHz   gain %u", (unsigned long) (sar.rxHz / 1000000u),
                     (unsigned long) ((sar.rxHz % 1000000u) / 1000u), (unsigned) sar.gain);
            centred(104, 16, &UbuntuRegular9pt7b, 13, s, C_LABEL, C_BG);
            drawText(8, 140, 34, 16, &UbuntuRegular9pt7b, 13, "rms", C_LABEL, C_BG);
            shownCnt = 0;
            sarHint("5: niveau  #: freq  <: balises  EXIT");
        }
        else
        {
            /* the decoded beacon, 18 rows apart */
            sarBeacon(rep.lines[0], (uint8_t) sizeof(rep.lines[0]), rep.nLines);
            char lv[12] = "";
            if(rep.rssi != 0) snprintf(lv, sizeof(lv), "%d dBm   ", (int) rep.rssi);
            snprintf(s, sizeof(s), "%s%s5: niveau   EXIT", rep.repeat ? "repetition   " : "", lv);
            sarHint(s);
        }
    }

    /* the beacon comes nearer or turns: its bearing and distance */
    if(sar.hasGeo && !sar.fin && (sar.view == 0) && !listen &&
       ((((uint32_t) sar.brg << 20) ^ sar.dist_m) != shownSarGeo) &&
       ((getTick() - sarGeoAt) >= 1000))
        sarGeo();

    /* the level received: 2 dB of change, twice a second at most */
    {
        int16_t dd = (int16_t) (sar.rssi - shownSarRssi);
        if(((dd >= 2) || (dd <= -2)) && ((getTick() - sarRssiAt) >= 500))
            sarRssi(sar.flash ? C_BG : 0xFE8A, sar.flash ? C_AMBER : 0x4A00, rep.nDecoded);
    }

    /* the audio level moves all the time: only its meters and numbers */
    if(listen || level)
    {
        uint32_t ls = fnv(2166136261u, l, sizeof(*l));
        if(ls == shownLvl) return;
        shownLvl = ls;
        uint16_t vc = (l->verdict == SARSAT_LVL_OK) ? C_GREEN
                    : (l->verdict == SARSAT_LVL_LOW) ? C_AMBER : C_TX;
        if(listen)
        {
            meter(46, 143, 186, 10, l->rms, 4800, (l->verdict == SARSAT_LVL_OK) ? C_GREEN : C_AMBER);
            if(cnt != shownCnt)
            {
                shownCnt = cnt;
                snprintf(s, sizeof(s), "salves %lu  sans sync %lu  BCH KO %lu",
                         (unsigned long) (rep.nNoSync + rep.nBchFail),
                         (unsigned long) rep.nNoSync, (unsigned long) rep.nBchFail);
                centred(176, 16, &UbuntuRegular9pt7b, 13, s, C_LABEL, C_BG);
                /* the bit-synchronous second decoder needs its buffer */
                centred(196, 16, &UbuntuRegular9pt7b, 13,
                        rep.noSecond ? "2e decodeur saute : memoire" : "", C_TX, C_BG);
            }
            return;
        }
        meter(46, 75, 140, 10, l->rms, 4800, vc);
        snprintf(s, sizeof(s), "%u", (unsigned) l->rms);
        drawText(190, 72, 48, 16, &UbuntuRegular9pt7b, 13, s, C_TEXT, C_BG);
        meter(46, 99, 140, 10, l->peak, 32767, 0x041F);
        snprintf(s, sizeof(s), "%u", (unsigned) l->peak);
        drawText(190, 96, 48, 16, &UbuntuRegular9pt7b, 13, s, C_TEXT, C_BG);
        snprintf(s, sizeof(s), "dc %u    clip %u%%", (unsigned) l->dc, (unsigned) l->clip_pct);
        drawText(8, 122, 230, 16, &UbuntuRegular9pt7b, 13, s, (l->clip_pct > 0) ? C_TX : C_TEXT, C_BG);
        snprintf(s, sizeof(s), "adc %u-%u   souffle %u", (unsigned) l->raw_min,
                 (unsigned) l->raw_max, (unsigned) l->noise_rms);
        drawText(8, 142, 230, 16, &UbuntuRegular9pt7b, 13, s, C_TEXT, C_BG);
        snprintf(s, sizeof(s), "fenetre %u%%", (unsigned) l->quiet_pct);
        drawText(8, 162, 230, 16, &UbuntuRegular9pt7b, 13, s, C_TEXT, C_BG);
        uint8_t v = (l->verdict < 5) ? l->verdict : 0;
        centred(236, 22, &UbuntuRegular12pt7b, 17, verdict[v], vc, C_BG);
    }
}

#undef rep

/* ------------------------------------------------------------------------
 * Decoder screens and history, full screen
 * --------------------------------------------------------------------- */

static rt950Dec_t dec;
static uint32_t   shownDec, shownDecStat, shownDecHint, shownDecLive;
static int16_t    shownDecRssi;
static long long  decRssiAt;
static uint8_t    shownDecCar, shownSweep;

rt950Dec_t *rt950_decBuf(void)
{
    return &dec;
}

#define DEC_HDR_Y   30
#define DEC_HINT_Y  300
#define DEC_BOT     297                 /* first row under the body */
#define C_BAND      0x116C              /* title band of a card: dark navy */
#define C_BANDW     0x80C3              /* the same for an alert: dark red */
#define C_SHADE     0x10C8              /* every other line of a card      */

static const GFXfont *const decFont = &UbuntuRegular9pt7b;
#define DEC_LH      18                  /* a line of text: box and baseline */
#define DEC_LB      14

/* a piece of text at *px, clipped at xEnd; moves *px */
static void seg(uint16_t *px, uint16_t xEnd, uint16_t y, const char *t, uint16_t c, uint16_t bg)
{
    if(*px >= xEnd) return;
    uint16_t w = textW(decFont, t);
    if(w > xEnd - *px) w = (uint16_t) (xEnd - *px);
    drawText(*px, y, w, DEC_LH, decFont, DEC_LB, t, c, bg);
    *px = (uint16_t) (*px + w);
}

/*
 * A line of a card, as on the RD-55 (ui_decoder.c drawLine): the words
 * without a digit are labels, in grey, the values keep the colour of their
 * category; a label and its value alone make a table row, the value at the
 * right edge; a position gets "lat" and "lon".
 */
static void decLine(uint16_t x, uint16_t y, uint16_t w, const char *text, uint16_t c,
                    uint8_t fmt, uint16_t bg)
{
    typedef struct { const char *s; uint8_t n, gap; bool value; } tok_t;
    tok_t tk[10];
    uint8_t nt = 0;
    char buf[28];

    if(fmt != 0)
    {
        const char *p = text;
        while((*p != '\0') && (nt < 10))
        {
            tok_t *t = &tk[nt];
            t->s = p; t->n = 0; t->gap = 0; t->value = false;
            while((*p != '\0') && (*p != ' '))
            {
                if((*p >= '0') && (*p <= '9')) t->value = true;
                p++; t->n++;
            }
            while(*p == ' ') { p++; t->gap++; }
            if(t->n > 0) nt++;
        }
        if(*p != '\0') fmt = 0;                     /* too many words */
    }
    if((fmt == 0) || (nt == 0))
    {
        drawText(x, y, w, DEC_LH, decFont, DEC_LB, text, c, bg);
        return;
    }

    #define TOK(k) do { uint8_t n_ = tk[k].n; if(n_ > sizeof(buf) - 1) n_ = sizeof(buf) - 1; \
                        memcpy(buf, tk[k].s, n_); buf[n_] = '\0'; } while(0)

    bool isPos = (fmt == 2) && (nt == 2) && tk[0].value && tk[1].value;
    if(!isPos && (nt == 2) && !tk[0].value && tk[1].value)
    {
        TOK(1);
        uint16_t wv = textW(decFont, buf);
        if(wv > w) wv = w;
        drawText((uint16_t) (x + w - wv), y, wv, DEC_LH, decFont, DEC_LB, buf, c, bg);
        TOK(0);
        drawText(x, y, (uint16_t) (w - wv), DEC_LH, decFont, DEC_LB, buf, C_LABEL, bg);
        return;
    }

    /* the colons after the labels only when the line still fits */
    uint16_t wSp = textW(decFont, " "), wCol = textW(decFont, ":");
    uint16_t need = 0;
    for(uint8_t k = 0; k < nt; k++)
    {
        TOK(k);
        need = (uint16_t) (need + textW(decFont, buf) + wSp * tk[k].gap);
        if(isPos) need = (uint16_t) (need + textW(decFont, "lat") + wCol + wSp);
        else if(!tk[k].value && (k + 1 < nt) && tk[k + 1].value) need = (uint16_t) (need + wCol);
    }
    bool colons = (need <= w);
    if(isPos && !colons) isPos = false;

    uint16_t px = x, xEnd = (uint16_t) (x + w);
    for(uint8_t k = 0; k < nt; k++)
    {
        if(isPos)
        {
            seg(&px, xEnd, y, (k == 0) ? "lat" : "lon", C_LABEL, bg);
            seg(&px, xEnd, y, ": ", C_LABEL, bg);
        }
        TOK(k);
        seg(&px, xEnd, y, buf, tk[k].value ? c : C_LABEL, bg);
        if(colons && !isPos && !tk[k].value && (k + 1 < nt) && tk[k + 1].value)
            seg(&px, xEnd, y, ":", C_LABEL, bg);
        for(uint8_t g = 0; g < tk[k].gap; g++) seg(&px, xEnd, y, " ", c, bg);
    }
    if(px < xEnd) fill(px, y, (uint16_t) (xEnd - px), DEC_LH, bg);
    #undef TOK
}

/* text centred between x0 and x1, in the largest of two fonts that fits */
COLD __attribute__((noinline)) static void decTitle(uint16_t x0, uint16_t x1, uint16_t y, uint16_t h, const char *t,
                     uint16_t fg, uint16_t bg)
{
    const GFXfont *f = &UbuntuRegular12pt7b;
    int16_t base = (int16_t) (h / 2 + 7);
    uint16_t w = textW(f, t);
    if(w > x1 - x0) { f = decFont; base = (int16_t) (h / 2 + 5); w = textW(f, t); }
    if(w > x1 - x0) w = (uint16_t) (x1 - x0);
    drawText((uint16_t) (x0 + (x1 - x0 - w) / 2), y, w, h, f, base, t, fg, bg);
}

/*
 * The card of a frame from y0: title band, symbol of an APRS station (from
 * the RD-55 screen, each dot doubled), the lines every "pitch" rows. Returns
 * its height.
 */
static uint16_t decCard(uint16_t y0, uint16_t maxH, uint16_t pitch, bool shade, const uint8_t *fb)
{
    uint8_t  nl   = dec.nlines;
    uint16_t band = shade ? 30 : 26;
    uint16_t h    = (uint16_t) (band + 4 + ((nl > 1) ? (nl - 1) * pitch : 0) + 2);
    if(dec.icon && (h < 52)) h = 52;
    if(shade) h = maxH;
    while((h > maxH) && (nl > 1)) { nl--; h = (uint16_t) (h - pitch); }

    fill(2, y0, PANEL_W - 4, h, C_ROW);
    uint16_t fc = dec.flash ? C_AMBER : C_LINE;
    fill(2, y0, PANEL_W - 4, 1, fc);
    fill(2, (uint16_t) (y0 + h - 1), PANEL_W - 4, 1, fc);
    fill(2, y0, 1, h, fc);
    fill(PANEL_W - 3, y0, 1, h, fc);

    uint16_t tx = dec.icon ? 52 : 3;
    uint16_t bc = dec.warn ? C_BANDW : C_BAND;
    fill(tx, (uint16_t) (y0 + 1), (uint16_t) (PANEL_W - 3 - tx), band, bc);
    if(dec.icon)
    {
        uint16_t ibg = fbPalette[fb[(dec.iconY + 2) * CONFIG_SCREEN_WIDTH + dec.iconX - 2]];
        window(6, (uint16_t) (y0 + 4), 6 + 43, (uint16_t) (y0 + 4 + 43));
        for(uint16_t r = 0; r < 44; r++)
            for(uint16_t c = 0; c < 44; c++)
            {
                uint16_t v = fbPalette[fb[(dec.iconY + r / 2) * CONFIG_SCREEN_WIDTH + dec.iconX + c / 2]];
                pixel((v == ibg) ? C_ROW : v);
            }
    }
    uint16_t xr = PANEL_W - 6;
    if(dec.count > 1)
    {
        char c[8];
        snprintf(c, sizeof(c), "x%u", (unsigned) dec.count);
        uint16_t w = textW(decFont, c);
        xr = (uint16_t) (xr - w);
        drawText(xr, (uint16_t) (y0 + 1 + (band - DEC_LH) / 2), w, DEC_LH, decFont, DEC_LB, c,
                 C_AMBER, bc);
        xr = (uint16_t) (xr - 4);
    }
    if(nl > 0) decTitle((uint16_t) (tx + 3), xr, (uint16_t) (y0 + 1), band, dec.line[0], C_TEXT, bc);

    for(uint8_t i = 1; i < nl; i++)
    {
        uint16_t ly = (uint16_t) (y0 + band + 4 + (i - 1) * pitch);
        uint16_t lx = (dec.icon && (ly < y0 + 50)) ? 54 : 8;
        uint16_t bg = C_ROW;
        if(shade && ((i & 1) == 0))
        {
            bg = C_SHADE;
            fill(4, ly, PANEL_W - 8, pitch, bg);
        }
        decLine(lx, (uint16_t) (ly + (pitch - DEC_LH) / 2), (uint16_t) (PANEL_W - 8 - lx),
                dec.line[i], dec.color[i], dec.fmt[i], bg);
    }
    return h;
}

static void decRssi(void)
{
    char s[12];
    /* no level to show (a picture looked at again from the history): blank,
     * not "0 dBm" over the end of the status (user, 19/12/2026) */
    if(dec.live.rssi == 0) s[0] = '\0';
    else snprintf(s, sizeof(s), "%d dBm", (int) dec.live.rssi);
    uint16_t w = textW(decFont, s);
    if(w > 82) w = 82;
    fill(152, DEC_HDR_Y + 4, (uint16_t) (82 - w), DEC_LH, C_BG);
    drawText((uint16_t) (234 - w), DEC_HDR_Y + 4, w, DEC_LH, decFont, DEC_LB, s,
             dec.live.carrier ? C_GREEN : C_TEXT, C_BG);
    shownDecRssi = dec.live.rssi;
    decRssiAt    = getTick();
}

static void decCarrier(void)
{
    fill(222, DEC_HDR_Y + 28, 12, 12, dec.live.carrier ? C_GREEN : C_LINE);
    if(!dec.live.carrier) fill(224, DEC_HDR_Y + 30, 8, 8, C_BG);
    shownDecCar = dec.live.carrier;
}

/*
 * The list of the channels (view 5): the card of the channel under the
 * cursor in rows 31 to 141, with the compass toward its station when the
 * GPS has a fix, then six channels. In the slow part of the flash: drawn
 * once per key, and the fast part is full.
 */
__attribute__((section(".restext"), noinline))
static void drawChList(bool part)
{
    /* part: the list was already there, only what the texts do not paint
     * themselves is cleared. Painting the whole body black, then the card,
     * then the texts made each step of the cursor slow (user, 2026-12-13) */
    bool hasPlace = (dec.line[3][0] != '\0');
    if(!part)
    {
        fill(2, 31, PANEL_W - 4, 111, C_ROW);
        fill(2, 31, PANEL_W - 4, 1, dec.accent);
        fill(2, 141, PANEL_W - 4, 1, C_LINE);
        fill(2, 31, 1, 111, C_LINE);
        fill(PANEL_W - 3, 31, 1, 111, C_LINE);
    }
    else if(hasPlace) fill(154, 63, 4, 78, C_ROW);  /* end of a wide line of the channel before */
    else
    {
        fill(154, 63, 82, 78, C_ROW);       /* where the compass was */
        fill(8, 110, 146, 31, C_ROW);       /* and the locator       */
    }

    fitText(8, 33, 226, 30, 0, dec.line[0], dec.warn ? C_TX : C_TEXT, C_ROW);
    bool     place = (dec.line[3][0] != '\0');
    uint16_t wl    = place ? 146 : 226;
    fitText(8, 64, wl, 26, 1, dec.line[1], C_AMBER, C_ROW);
    drawText(8, 92, wl, DEC_LH, decFont, DEC_LB, dec.line[2], dec.warn ? C_TX : C_LABEL, C_ROW);
    if(place)
    {
        drawText(8, 114, 146, 24, &UbuntuRegular12pt7b, 18, dec.line[3], C_CYAN, C_ROW);
        fill(158, 63, 78, 78, C_BG);
        if(dec.hasGeo) drawCompass(197, 99, 22, dec.brg);
        uint16_t w = textW(decFont, dec.line[4]);
        if(w > 76) w = 76;
        drawText((uint16_t) (197 - w / 2), dec.hasGeo ? 123 : 93, w, 17, decFont, 13, dec.line[4],
                 dec.hasGeo ? C_TEXT : C_DIM, C_BG);
    }

    uint16_t y = 146;
    for(uint8_t i = 0; (i < dec.nrows) && (y + 25 <= DEC_BOT + 1); i++, y = (uint16_t) (y + 25))
    {
        bool     sel = (i == dec.selRow);
        uint16_t bg  = sel ? (uint16_t) ((dec.accent >> 2) & 0x39E7) : C_BG;
        char     name[26];
        const char *fq = "";
        snprintf(name, sizeof(name), "%s", dec.row[i]);
        char *tab = strchr(name, '\t');
        if(tab != NULL) { *tab = '\0'; fq = tab + 1; }
        if(sel || part) fill(2, y, PANEL_W - 4, 24, bg);
        if(sel) fill(2, y, 3, 24, dec.accent);
        /* its number in amber: a channel of the scan list */
        drawText(9, (uint16_t) (y + 6), 24, 13, &UbuntuRegular6pt7b, 10, dec.tag[i],
                 dec.tagColor[i] ? dec.tagColor[i] : C_DIM, bg);
        drawText(36, (uint16_t) (y + 3), 118, DEC_LH, decFont, DEC_LB, name,
                 sel ? C_TEXT : C_LABEL, bg);
        uint16_t w = textW(decFont, fq);
        if(w > 78) w = 78;
        drawText((uint16_t) (234 - w), (uint16_t) (y + 3), w, DEC_LH, decFont, DEC_LB, fq,
                 sel ? C_AMBER : C_DIM, bg);
    }
    if(part && (y < DEC_BOT)) fill(2, y, PANEL_W - 4, (uint16_t) (DEC_BOT - y), C_BG);
}

/*
 * The GPS screen (view 6): the card with the fix, the position, speed,
 * altitude and satellites, then the compass with the course when there is
 * a fix and the level of twelve satellites, those of the fix in amber.
 * row[0][k]: level 0-99 plus one, row[1][k]: number of the satellite plus
 * one, row[2][k]: 2 when it is part of the fix. Slow part of the flash:
 * drawn once a second at most.
 */
__attribute__((section(".restext"), noinline))
static void drawGps(void)
{
    decCard(31, 150, 22, false, NULL);
    if(dec.hasGeo) drawCompass(40, 240, 30, dec.brg);

    const uint16_t x0 = 88, yb = 270, hmax = 100;
    fill((uint16_t) (x0 - 2), (uint16_t) (yb + 1), 148, 1, C_LINE);
    for(uint8_t k = 0; k < 12; k++)
    {
        uint8_t lv = (uint8_t) dec.row[0][k], id = (uint8_t) dec.row[1][k];
        if((lv == 0) || (id == 0)) continue;
        uint16_t c = (dec.row[2][k] == 2) ? C_AMBER : C_LABEL;
        uint16_t h = (uint16_t) (1u + ((lv - 1u) * (hmax - 1u)) / 99u);
        uint16_t x = (uint16_t) (x0 + k * 12u);
        char t[4];
        if(h > hmax) h = hmax;
        fill(x, (uint16_t) (yb - h), 9, h, c);
        snprintf(t, sizeof(t), "%u", (unsigned) (id - 1u));
        drawText((uint16_t) (x - 1), (uint16_t) (yb + 6), 12, 12, &UbuntuRegular6pt7b, 9, t, c, C_BG);
    }
}

/* title band in the colour of the mode */
COLD static void decBand(void)
{
    uint16_t tb = dec.flash ? dec.accent : (uint16_t) ((dec.accent >> 2) & 0x39E7);
    fill(0, 0, PANEL_W, 28, tb);
    fill(0, 28, PANEL_W, 1, dec.accent);
    drawText(6, 3, 228, 22, &UbuntuRegular12pt7b, 18, dec.title, dec.flash ? C_BG : C_TEXT, tb);
}

/* what the card alone (view 2) shows, to repaint what changed only: the
 * shape (all that places the parts), then each line, the count, the flash,
 * the bearing and the distance */
static uint32_t cardShape = 0, cardLine[RT950_DEC_LINES], cardDist = 0;
static uint16_t cardCount = 0, cardBrg = 0, cardPitch = 20;
static uint8_t  cardFlash = 0;

COLD static uint32_t decShape(void)
{
    uint32_t h = fnv(2166136261u, &dec.header, 1);
    h = fnv(h, &dec.accent, sizeof(dec.accent));
    h = fnv(h, dec.title, sizeof(dec.title));
    h = fnv(h, dec.freq, sizeof(dec.freq));
    h = fnv(h, &dec.nlines, 1);
    h = fnv(h, &dec.warn, 1);
    h = fnv(h, &dec.icon, 1);
    h = fnv(h, &dec.hasGeo, 1);
    h = fnv(h, dec.color, sizeof(dec.color));
    h = fnv(h, dec.fmt, sizeof(dec.fmt));
    return h | 1u;
}

/* record: the card was just painted whole, note it; else paint the parts
 * that differ from the note. Same places as decCard(shade) and drawGeo */
COLD static void decCardPart(uint16_t y0, uint16_t pitch, bool record)
{
    const uint16_t band = 30;
    uint16_t h  = (uint16_t) ((dec.hasGeo ? 220 : DEC_BOT) - y0);
    uint8_t  nl = dec.nlines;
    if(nl > RT950_DEC_LINES) nl = RT950_DEC_LINES;

    if(!record && (dec.flash != cardFlash))
    {
        uint16_t fc = dec.flash ? C_AMBER : C_LINE;
        decBand();
        fill(2, y0, PANEL_W - 4, 1, fc);
        fill(2, (uint16_t) (y0 + h - 1), PANEL_W - 4, 1, fc);
        fill(2, y0, 1, h, fc);
        fill(PANEL_W - 3, y0, 1, h, fc);
    }
    cardFlash = dec.flash;

    for(uint8_t i = 0; i < nl; i++)
    {
        uint32_t lh = fnv(2166136261u, dec.line[i], strlen(dec.line[i]));
        bool     ch = (lh != cardLine[i]) || ((i == 0) && (dec.count != cardCount));
        cardLine[i] = lh;
        if(record || !ch) continue;
        if(i == 0)
        {
            uint16_t tx = dec.icon ? 52 : 3;
            uint16_t bc = dec.warn ? C_BANDW : C_BAND;
            uint16_t xr = PANEL_W - 6;
            fill(tx, (uint16_t) (y0 + 1), (uint16_t) (PANEL_W - 3 - tx), band, bc);
            if(dec.count > 1)
            {
                char c[8];
                snprintf(c, sizeof(c), "x%u", (unsigned) dec.count);
                uint16_t w = textW(decFont, c);
                xr = (uint16_t) (xr - w);
                drawText(xr, (uint16_t) (y0 + 1 + (band - DEC_LH) / 2), w, DEC_LH, decFont, DEC_LB, c,
                         C_AMBER, bc);
                xr = (uint16_t) (xr - 4);
            }
            decTitle((uint16_t) (tx + 3), xr, (uint16_t) (y0 + 1), band, dec.line[0], C_TEXT, bc);
            continue;
        }
        uint16_t ly = (uint16_t) (y0 + band + 4 + (i - 1) * pitch);
        uint16_t lx = (dec.icon && (ly < y0 + 50)) ? 54 : 8;
        uint16_t bg = ((i & 1) == 0) ? C_SHADE : C_ROW;
        fill((uint16_t) (lx - 4), ly, (uint16_t) (PANEL_W - lx), pitch, bg);
        decLine(lx, (uint16_t) (ly + (pitch - DEC_LH) / 2), (uint16_t) (PANEL_W - 8 - lx),
                dec.line[i], dec.color[i], dec.fmt[i], bg);
    }
    cardCount = dec.count;

    if(dec.hasGeo && !record)
    {
        uint8_t what = (uint8_t) (((dec.brg != cardBrg) ? 1 : 0) | ((dec.dist_m != cardDist) ? 2 : 0));
        if(what) drawGeoPart(dec.brg, dec.dist_m, what);
    }
    cardBrg  = dec.brg;
    cardDist = dec.dist_m;
    if(record) { cardShape = decShape(); cardPitch = pitch; }
}

static void drawDecoder(bool full, const uint8_t *fb)
{
    char s[48];
    uint32_t sig = fnv(2166136261u, &dec, offsetof(rt950Dec_t, status));
    uint16_t top = dec.header ? 78 : 31;            /* first row of the body */

    static uint8_t shownView = 0xFF;
    if(!full && (sig != shownDec) && (dec.view == 5) && (shownView == 5))
    {
        /* the cursor of the channel list moved: the title band and the
         * frame stay, the card and the rows are painted over */
        shownDec = sig;
        drawChList(true);
    }
    if(!full && (sig != shownDec) && (dec.view == 2) && (shownView == 2) &&
       (decShape() == cardShape))
    {
        /* the same card with new values (a sonde, each second): the lines
         * that changed, the compass when the bearing moved -- painting the
         * whole body twice per frame made it blink (user, 2027-01-02) */
        shownDec = sig;
        decCardPart(top, cardPitch, false);
    }
    if(full || (sig != shownDec))
    {
        shownDec     = sig;
        shownView    = dec.view;
        shownDecStat = shownDecHint = shownDecLive = 0xFFFFFFFFu;
        shownSweep   = 0xFF;

        decBand();
        fill(0, 29, PANEL_W, DEC_HINT_Y - 29, C_BG);

        if(dec.header)
        {
            uint16_t w = textW(&UbuntuRegular16pt7b, dec.freq);
            if(w > 144) w = 144;
            drawText(6, DEC_HDR_Y, w, 28, &UbuntuRegular16pt7b, 24, dec.freq, C_AMBER, C_BG);
            if(w + 6 + 4 + 24 <= 150)
                drawText((uint16_t) (6 + w + 4), DEC_HDR_Y + 13, 24, 12, &UbuntuRegular6pt7b, 9,
                         "MHz", C_LABEL, C_BG);
            fill(0, 76, PANEL_W, 1, C_LINE);
            decRssi();
            decCarrier();
        }

        if(dec.view == 0)
        {
            uint16_t w = textW(&UbuntuRegular12pt7b, dec.msg);
            if(w > 232) w = 232;
            drawText((uint16_t) ((PANEL_W - w) / 2), 128, w, 24, &UbuntuRegular12pt7b, 18, dec.msg,
                     dec.msgColor, C_BG);
            if(dec.sweep)
                drawText(24, 196, 62, DEC_LH, decFont, DEC_LB, "entree", C_LABEL, C_BG);
        }
        else if(dec.view == 1)
        {
            uint16_t y = (uint16_t) (top + decCard(top, (uint16_t) (DEC_BOT - top), 20, false, fb) + 4);
            for(uint8_t i = 0; (i < dec.nrows) && (y + 20 <= DEC_BOT); i++, y = (uint16_t) (y + 20))
                drawText(8, y, 224, DEC_LH, decFont, DEC_LB, dec.row[i], C_DIM, C_BG);
        }
        else if(dec.view == 2)
        {
            uint16_t bot   = dec.hasGeo ? 220 : DEC_BOT;
            uint16_t avail = (uint16_t) (bot - top - 38);
            uint16_t pitch = (dec.nlines > 1) ? (uint16_t) (avail / (dec.nlines - 1)) : 20;
            if(pitch > 28) pitch = 28;
            if(pitch < 20) pitch = 20;
            decCard(top, (uint16_t) (bot - top), pitch, true, fb);
            if(dec.hasGeo) drawGeo(dec.brg, dec.dist_m);
            decCardPart(top, pitch, true);
        }
        else if(dec.view == 5) drawChList(false);
        else if(dec.view == 6) drawGps();
        else if(dec.view == 3)
        {
            drawText(8, top + 6,  40, DEC_LH, decFont, DEC_LB, "rms",  C_LABEL, C_BG);
            drawText(8, top + 32, 40, DEC_LH, decFont, DEC_LB, "peak", C_LABEL, C_BG);
            snprintf(s, sizeof(s), "Gain %u/15", (unsigned) dec.gain);
            drawText(8, top + 112, 120, 22, &UbuntuRegular12pt7b, 17, s, C_AMBER, C_BG);
            meter(134, (uint16_t) (top + 118), 98, 10, dec.gain, 15, C_AMBER);
        }
        else
        {
            /* the history: mode, then the title of the frame */
            uint16_t y = (uint16_t) (top + 4);
            for(uint8_t i = 0; (i < dec.nrows) && (y + 26 <= DEC_BOT); i++, y = (uint16_t) (y + 26))
            {
                bool     sel = (i == dec.selRow);
                uint16_t bg  = sel ? (uint16_t) ((dec.accent >> 2) & 0x39E7) : C_BG;
                if(sel)
                {
                    fill(2, y, PANEL_W - 4, 24, bg);
                    fill(2, y, 3, 24, dec.accent);
                }
                drawText(9, (uint16_t) (y + 6), 46, 13, &UbuntuRegular6pt7b, 10, dec.tag[i],
                         dec.tagColor[i], bg);
                drawText(58, (uint16_t) (y + 3), 178, DEC_LH, decFont, DEC_LB, dec.row[i],
                         sel ? C_TEXT : C_LABEL, bg);
            }
        }
        fill(0, DEC_HINT_Y, PANEL_W, 1, C_LINE);
    }

    /* status of the decoder */
    if(dec.header)
    {
        uint32_t st = fnv(2166136261u, dec.status, sizeof(dec.status));
        if(st != shownDecStat)
        {
            shownDecStat = st;
            drawText(6, DEC_HDR_Y + 26, 210, DEC_LH, decFont, DEC_LB, dec.status, C_LABEL, C_BG);
        }
        int16_t dd = (int16_t) (dec.live.rssi - shownDecRssi);
        if(((dd >= 2) || (dd <= -2)) && ((getTick() - decRssiAt) >= 500)) decRssi();
        if(dec.live.carrier != shownDecCar) { decCarrier(); decRssi(); }
    }

    /* hint line: what it says of the age of the frame moves on its own */
    uint32_t hs = fnv(fnv(2166136261u, dec.hintL, sizeof(dec.hintL)), dec.hintR, sizeof(dec.hintR));
    if(hs != shownDecHint)
    {
        shownDecHint = hs;
        uint16_t wr = textW(&UbuntuRegular6pt7b, dec.hintR);
        if(wr > 110) wr = 110;
        drawText(6, DEC_HINT_Y + 3, (uint16_t) (228 - wr - 6), 14, &UbuntuRegular6pt7b, 10,
                 dec.hintL, C_LABEL, C_BG);
        fill((uint16_t) (228 - wr), DEC_HINT_Y + 3, 6, 14, C_BG);
        drawText((uint16_t) (234 - wr), DEC_HINT_Y + 3, wr, 14, &UbuntuRegular6pt7b, 10,
                 dec.hintR, dec.accent, C_BG);
    }

    /* listening: the marker going to and fro, the input level */
    if((dec.view == 0) && dec.sweep)
    {
        uint8_t t = (uint8_t) ((getTick() / 120) % 40);
        if(t != shownSweep)
        {
            shownSweep = t;
            uint16_t x = (uint16_t) (30 + (156u * (t < 20 ? t : 40 - t)) / 20u);
            fill(30, 168, 180, 3, C_BG);
            fill(30, 169, 180, 1, C_LINE);
            fill(x, 168, 24, 3, dec.accent);
        }
        uint32_t ls = dec.live.rms;
        if(ls != shownDecLive)
        {
            shownDecLive = ls;
            meter(90, 200, 120, 10, dec.live.rms, 400, dec.accent);
        }
    }

    /* audio level: the meters and the numbers */
    if(dec.view == 3)
    {
        uint32_t ls = fnv(2166136261u, &dec.live, sizeof(dec.live));
        if(ls == shownDecLive) return;
        shownDecLive = ls;
        meter(52, (uint16_t) (top + 10), 134, 10, dec.live.rms, 600, dec.accent);
        snprintf(s, sizeof(s), "%u", (unsigned) dec.live.rms);
        drawText(190, top + 6, 48, DEC_LH, decFont, DEC_LB, s, C_TEXT, C_BG);
        meter(52, (uint16_t) (top + 36), 134, 10, dec.live.peak, ADC_TAP_SWING, 0x041F);
        snprintf(s, sizeof(s), "%u", (unsigned) dec.live.peak);
        drawText(190, top + 32, 48, DEC_LH, decFont, DEC_LB, s, C_TEXT, C_BG);
        snprintf(s, sizeof(s), "dc %u    clip %u%%", (unsigned) dec.live.dc, (unsigned) dec.live.clip);
        drawText(8, top + 62, 228, DEC_LH, decFont, DEC_LB, s, dec.live.clip ? C_TX : C_TEXT, C_BG);

        const char *v; uint16_t c;
        int off = (int) dec.live.dc - ADC_TAP_REST;
        if(dec.live.clip > 0)                { v = "ECRETAGE: baisser gain";   c = C_TX;    }
        else if((off > ADC_TAP_TOL) || (off < -ADC_TAP_TOL)) { v = "polarisation ADC"; c = C_TX; }
        else if(dec.live.rms < 40)           { v = "trop faible: monter gain"; c = C_AMBER; }
        else                                 { v = "niveau OK";                c = C_GREEN; }
        centred((uint16_t) (top + 150), 22, &UbuntuRegular12pt7b, 17, v, c, C_BG);
    }
}

/*
 * The SSTV picture: 160 x 128 enlarged to the width of the panel (240 x 192,
 * it cannot be larger), with what the decoder says above and below it, from
 * the same description as the decoder screens (rt950_fbMode 5): title and
 * frequency, status and level, progress of the picture, hint line.
 */
static uint32_t shownBands;

static void drawFbBands(bool full)
{
    uint32_t sig = fnv(2166136261u, &dec, offsetof(rt950Dec_t, live));
    if(full || (sig != shownBands))
    {
        shownBands = sig;
        uint16_t tb = (uint16_t) ((dec.accent >> 2) & 0x39E7);
        fill(0, 0, PANEL_W, 28, tb);
        fill(0, 28, PANEL_W, 1, dec.accent);
        drawText(6, 3, 110, 22, &UbuntuRegular12pt7b, 18, dec.title, C_TEXT, tb);
        uint16_t w = textW(&UbuntuRegular12pt7b, dec.freq);
        if(w > 116) w = 116;
        drawText((uint16_t) (234 - w), 3, w, 22, &UbuntuRegular12pt7b, 18, dec.freq, C_AMBER, tb);
        fill(0, 29, PANEL_W, FB_Y0 - 29, C_BG);
        drawText(6, 38, 144, DEC_LH, decFont, DEC_LB, dec.status, C_LABEL, C_BG);
        decRssi();

        fill(0, FB_Y0 + 192, PANEL_W, PANEL_H - FB_Y0 - 192, C_BG);
        if(dec.sweep) meter(20, 274, 200, 8, dec.gain, 100, dec.accent);
        fill(0, DEC_HINT_Y, PANEL_W, 1, C_LINE);
        uint16_t wr = textW(&UbuntuRegular6pt7b, dec.hintR);
        if(wr > 110) wr = 110;
        drawText(6, DEC_HINT_Y + 3, (uint16_t) (228 - wr - 6), 14, &UbuntuRegular6pt7b, 10,
                 dec.hintL, C_LABEL, C_BG);
        drawText((uint16_t) (234 - wr), DEC_HINT_Y + 3, wr, 14, &UbuntuRegular6pt7b, 10,
                 dec.hintR, dec.accent, C_BG);
    }
    else
    {
        int16_t dd = (int16_t) (dec.live.rssi - shownDecRssi);
        if(((dd >= 2) || (dd <= -2)) && ((getTick() - decRssiAt) >= 500)) decRssi();
    }
}

/* ------------------------------------------------------------------------
 * Power-on screen, full screen
 * --------------------------------------------------------------------- */

static bool splashOn = false;
static char splName[12], splModel[12], splVer[24];

COLD void rt950_splashSet(const char *name, const char *model, const char *version)
{
    snprintf(splName, sizeof(splName), "%s", name);
    snprintf(splModel, sizeof(splModel), "%s", model);
    snprintf(splVer, sizeof(splVer), "%s", version);
    splashOn = true;
}

COLD void rt950_splashEnd(void)
{
    splashOn = false;
}

/* drawn once: slow part of the flash, the fast one is full (2026-12-13) */
__attribute__((section(".restext"), noinline))
static void drawSplash(void)
{
    static const char *const modes[6] = { "406", "APRS", "POCSAG", "SONDE", "SSTV", "ISM" };
    static const uint16_t    mc[6]    = { C_AMBER, C_MAGENTA, 0xFFE0, C_GREEN, C_CYAN, C_VIOLET };

    fill(0, 0, PANEL_W, PANEL_H, C_BG);

    /* HUD: corner brackets, rules with a magenta accent */
    fill(6, 6, 30, 1, C_CYAN);    fill(6, 6, 1, 30, C_CYAN);
    fill(204, 6, 30, 1, C_CYAN);  fill(233, 6, 1, 30, C_CYAN);
    fill(6, 313, 30, 1, C_CYAN);  fill(6, 284, 1, 30, C_CYAN);
    fill(204, 313, 30, 1, C_CYAN); fill(233, 284, 1, 30, C_CYAN);
    fill(20, 84, 200, 1, C_LINE);
    for(uint16_t t = 0; t <= 200; t += 10)
        fill((uint16_t) (20 + t), (uint16_t) (84 - ((t % 50) ? 2 : 5)), 1, (uint16_t) ((t % 50) ? 2 : 5),
             (t % 50) ? C_LINE : C_CYAN);

    /* name, then the model on a slanted amber plate */
    centred(104, 44, &UbuntuRegular24pt7b, 36, splName, C_TEXT, C_BG);
    fill(40, 152, 160, 2, C_CYAN);
    fill(40, 155, 60, 1, C_MAGENTA);
    uint16_t mw = textW(&UbuntuRegular16pt7b, splModel);
    uint16_t mx = (uint16_t) ((PANEL_W - mw) / 2);
    drawText(mx, 170, mw, 30, &UbuntuRegular16pt7b, 25, splModel, C_AMBER, C_BG);

    /* the modes, each in its colour, on two rows of three */
    for(uint8_t i = 0; i < 6; i++)
    {
        uint16_t w = textW(&UbuntuRegular9pt7b, modes[i]);
        uint16_t cx = (uint16_t) (40 + (i % 3) * 80);
        drawText((uint16_t) (cx - w / 2), (uint16_t) (222 + (i / 3) * 22), w, 16,
                 &UbuntuRegular9pt7b, 13, modes[i], mc[i], C_BG);
    }

    fill(20, 276, 200, 1, C_LINE);
    centred(288, 14, &UbuntuRegular6pt7b, 10, splVer, C_LABEL, C_BG);
}

/* ------------------------------------------------------------------------
 * HF receiver (SI4732), rt950_fbMode 6 (2026-12-06)
 *
 *   rows   0..28   title band: mode, band and filter chips; "SI4732"
 *   rows  32..69   frequency, 24 pt, the 10 Hz digits in 12 pt
 *   rows  74..89   S-meter (18 slanted segments) and S reading
 *   rows  92..107  level in dBm, SNR
 *   rows 110..125  step and volume
 *   rows 128..141  status
 *   no decoder:
 *   rows 144..183  audio spectrum, 0..4 kHz (core/afspec.h)
 *   rows 184..195  its scale
 *   rows 196..289  waterfall, newest row on top
 *   FT8 (dec_ft8.h):
 *   rows 144..155  scale, 200..2950 Hz
 *   rows 156..211  the waterfall of the decoder, a row per symbol
 *   rows 214..289  the last five messages
 *   SSTV (sstv_view.h): rows 110..301 the picture, 160 x 128 enlarged 1.5
 *   times (two pixels give three, the middle one blended), its mode and
 *   progress right of the title; row 304 one hint line
 *   rows 292..319  two hint lines
 * --------------------------------------------------------------------- */

#define HF_SP_Y   144
#define HF_SP_H   40
#define HF_SC_Y   184
#define HF_WF_Y   196
#define HF_WF_H   94
#define HF_HINT_Y 292
#define HF_M_N    18
#define F8_SC_Y   144
#define F8_WF_Y   156
#define F8_WF_H   56
#define F8_MSG_Y  214

static rt950Hf_t hf;
/* the waterfall of the largest view: FT8 / CW / RTTY or the audio spectrum */
#define HF_WF_BYTES (((FT8_UI_BINS * F8_WF_H) > (AFSPEC_BARS * HF_WF_H)) ? \
                     (FT8_UI_BINS * F8_WF_H) : (AFSPEC_BARS * HF_WF_H))
static uint32_t  shownHf, shownHfTop, shownHfStatus, shownHfScale, shownHfLine[5];
static uint8_t   shownHfLive[4];
static uint8_t  *wf = NULL;                         /* waterfall rows, a ring */
static uint8_t   wfW, wfH, wfDec = 0xFF;
static uint8_t   wfHead, wfCount;
static long long wfAt, wfTry;
static uint32_t  wfSeq;
static uint16_t  wfLut[64];

void rt950_hfSet(const rt950Hf_t *h)
{
    hf = *h;
}

/* level 0..255 -> colour: black, navy, blue, cyan, yellow, red, white */
static uint16_t wfColor(uint8_t v)
{
    if(wfLut[63] == 0)
    {
        static const uint8_t st[7][3] = { {0, 0, 0}, {0, 0, 80}, {0, 60, 255}, {0, 255, 255},
                                          {255, 255, 0}, {255, 30, 0}, {255, 255, 255} };
        for(uint8_t i = 0; i < 64; i++)
        {
            uint16_t pos = (uint16_t) (i * 6u * 16u / 63u);            /* 0..96 */
            uint8_t  k   = (uint8_t) (pos >> 4), f = (uint8_t) (pos & 15);
            if(k >= 6) { k = 5; f = 16; }
            uint16_t c[3];
            for(uint8_t j = 0; j < 3; j++)
                c[j] = (uint16_t) ((st[k][j] * (16 - f) + st[k + 1][j] * f) / 16);
            wfLut[i] = (uint16_t) (((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3));
        }
        if(wfLut[63] == 0) wfLut[63] = 1;
    }
    return wfLut[v >> 2];
}

/* levels to the colours of the waterfall: the median (the noise inside the
 * filter) goes to blue, 10 dB above it to cyan / yellow, what is outside
 * the filter to black. The first version took the ten weakest levels as
 * the floor, outside the SSB filter: the whole passband was white
 * (2026-12-06). gain: units of a level per dB, times two. */
static void wfRow(const uint8_t *in, uint8_t *row, uint8_t n, uint8_t gain)
{
    uint16_t cnt[64];
    memset(cnt, 0, sizeof(cnt));
    for(uint8_t b = 0; b < n; b++) cnt[in[b] >> 2]++;
    uint16_t acc = 0, med = 0;
    for(uint8_t k = 0; k < 64; k++)
    {
        acc = (uint16_t) (acc + cnt[k]);
        if(acc * 2u >= n) { med = (uint16_t) (k * 4u + 2u); break; }
    }
    for(uint8_t b = 0; b < n; b++)
    {
        int16_t v = (int16_t) (((in[b] - (int16_t) med) * gain) / 2 + 80);
        row[b] = (uint8_t) ((v < 0) ? 0 : ((v > 255) ? 255 : v));
    }
}

/* the waterfall from wfY, wfH rows; the newest on top */
static void hfWfDraw(uint16_t y0)
{
    window(0, y0, PANEL_W - 1, (uint16_t) (y0 + wfH - 1));
    for(uint16_t r = 0; r < wfH; r++)
    {
        if((wf == NULL) || (r >= wfCount))
        {
            for(uint16_t x = 0; x < PANEL_W; x++) pixel(C_BG);
            continue;
        }
        const uint8_t *row = wf + (uint16_t) (((wfHead + wfH - r) % wfH) * wfW);
        for(uint16_t x = 0; x < PANEL_W; x++)
            pixel(wfColor(row[(x * wfW) / PANEL_W]));
    }
}

/* the audio spectrum */
static void hfSpectrum(const uint8_t *bars, bool live)
{
    window(0, HF_SP_Y, PANEL_W - 1, HF_SP_Y + HF_SP_H - 1);
    for(uint16_t r = 0; r < HF_SP_H; r++)
    {
        uint16_t lvl = (uint16_t) (HF_SP_H - r);
        for(uint16_t x = 0; x < PANEL_W; x++)
        {
            uint8_t  b = (uint8_t) ((x * AFSPEC_BARS) / PANEL_W);
            uint16_t h = live ? (uint16_t) ((bars[b] * HF_SP_H + 127) / 255) : 0;
            uint16_t c = C_BG;
            if(lvl <= h)        c = (lvl > 28) ? C_MAGENTA : ((lvl > 14) ? C_CYAN : 0x041F);
            else if(lvl == 1)   c = C_LINE;
            pixel(c);
        }
    }
}

static void hfMeter(void)
{
    char s[16];
    uint8_t r = hf.on ? hf.rssi : 0;
    /* the slanted segments leave gaps: the zone is cleared first (the
     * drawing is composed before it goes out, nothing blinks) */
    fill(0, 72, 152, 20, C_BG);
    fill(0, 92, PANEL_W, 16, C_BG);
    /* HF S-meter: S9 = 34 dBuV (50 uV on 50 ohms), 6 dB per S unit; over
     * S9 by 5 dB */
    for(uint8_t i = 0; i < HF_M_N; i++)
    {
        int16_t thr = (i < 9) ? (int16_t) (34 - 6 * (8 - i)) : (int16_t) (34 + 5 * (i - 8));
        uint16_t c = (i < 6) ? C_CYAN : ((i < 9) ? C_GREEN : ((i < 13) ? 0xFFE0 : C_TX));
        if(!hf.on || ((int16_t) r < thr)) c = (uint16_t) ((c >> 2) & 0x39E7);
        slant((uint16_t) (6 + i * 8), 76, 6, 10, 3, c);
    }
    if(!hf.on) s[0] = '\0';
    else if(r >= 34) snprintf(s, sizeof(s), "S9+%u", (unsigned) (r - 34));
    else
    {
        int16_t su = (int16_t) (9 - (34 - r + 5) / 6);
        snprintf(s, sizeof(s), "S%d", (su < 0) ? 0 : su);
    }
    uint16_t w = textW(&UbuntuRegular12pt7b, s);
    if(w > 84) w = 84;
    fill(152, 72, (uint16_t) (84 - w), 20, C_BG);
    drawText((uint16_t) (236 - w), 72, w, 20, &UbuntuRegular12pt7b, 16, s,
             (r >= 34) ? 0xFFE0 : C_GREEN, C_BG);

    if(hf.on) snprintf(s, sizeof(s), "%d dBm", (int) r - 107);
    else      s[0] = '\0';
    drawText(6, 92, 100, 16, &UbuntuRegular9pt7b, 13, s, C_GREEN, C_BG);
    if(hf.on) snprintf(s, sizeof(s), "SNR %u dB", (unsigned) hf.snr);
    else      s[0] = '\0';
    drawText(110, 92, 90, 16, &UbuntuRegular9pt7b, 13, s, C_TEXT, C_BG);
    fill(222, 94, 12, 12, (hf.on && hf.valid) ? C_GREEN : C_LINE);
    if(!(hf.on && hf.valid)) fill(224, 96, 8, 8, C_BG);
}

static void hfChip(uint16_t x, uint16_t w, const char *t, uint16_t bg, uint16_t fg)
{
    fill(x, 4, w, 20, bg);
    uint16_t tw = textW(&UbuntuRegular9pt7b, t);
    if(tw > w - 4) tw = (uint16_t) (w - 4);
    drawText((uint16_t) (x + (w - tw) / 2), 6, tw, 16, &UbuntuRegular9pt7b, 13, t, fg, bg);
}

/* a scale: ticks each `step` Hz from lo to hi across the panel, labels on
 * the multiples of `lab` */
static void hfScale(uint16_t y, uint16_t lo, uint16_t hi, uint16_t step, uint16_t lab)
{
    fill(0, y, PANEL_W, 12, C_BG);
    for(uint16_t f = (uint16_t) (((lo + step - 1) / step) * step); f <= hi; f = (uint16_t) (f + step))
    {
        uint16_t x = (uint16_t) (((uint32_t) (f - lo) * PANEL_W) / (hi - lo));
        if(x >= PANEL_W) break;
        bool big = ((f % lab) == 0);
        fill(x, y, 1, big ? 5 : 3, C_LABEL);
        if(big && (f > lo) && (x + 22 < PANEL_W))
        {
            char t[6];
            if(f % 1000) snprintf(t, sizeof(t), "%u.%uk", (unsigned) (f / 1000), (unsigned) ((f % 1000) / 100));
            else         snprintf(t, sizeof(t), "%uk", (unsigned) (f / 1000));
            drawText((uint16_t) (x + 2), (uint16_t) (y + 1), 22, 11, &UbuntuRegular6pt7b, 9, t, C_LABEL, C_BG);
        }
    }
}

/* SSTV: view rows [from, to) of the picture, by pairs (three panel rows) */
#define SV_Y 110
static int16_t  svShown  = 0;
static uint32_t svImages = 0xFFFFFFFFu;

static void svLine(const uint16_t *a, const uint16_t *b)
{
    for(uint16_t x = 0; x < SSTV_VIEW_W; x += 2)
    {
        uint16_t p0 = b ? avg565(a[x], b[x]) : a[x];
        uint16_t p1 = b ? avg565(a[x + 1], b[x + 1]) : a[x + 1];
        pixel(p0);
        pixel(avg565(p0, p1));
        pixel(p1);
    }
}

static void hfSstvRows(int16_t from, int16_t to)
{
    const sstv_view_t *v = sstv_getView();
    from &= ~1;
    if(to > SSTV_VIEW_H) to = SSTV_VIEW_H;
    if(from >= to) return;
    uint16_t y0 = (uint16_t) (SV_Y + (3 * from) / 2), y1 = (uint16_t) (SV_Y + (3 * ((to + 1) & ~1)) / 2);
    if(v->pix == NULL)
    {
        fill(0, y0, PANEL_W, (uint16_t) (y1 - y0), C_BG);
        return;
    }
    window(0, y0, PANEL_W - 1, (uint16_t) (y1 - 1));
    for(int16_t r = from; r < to; r += 2)
    {
        const uint16_t *a = (const uint16_t *) v->pix + (uint32_t) r * SSTV_VIEW_W;
        const uint16_t *b = a + SSTV_VIEW_W;
        svLine(a, NULL);
        svLine(a, b);
        svLine(b, NULL);
    }
}

/* the window of choices: title band, a line each, the number of the line
 * before its name, the cursor in amber */
#define HP_X   40
#define HP_W   160
#define HP_ROW 22
static void hfPopup(bool fresh)
{
    /* a window smaller than the one shown: what stays of that one around
     * it is cleared (user photo, 31/12/2026: two windows one over the other) */
    static uint8_t shownRows = 0;
    uint8_t  n    = (hf.popN > 8) ? 8 : hf.popN;
    uint8_t  rows = (hf.popRows > 8) ? 8 : ((hf.popRows > n) ? hf.popRows : n);
    if(fresh) shownRows = 0;
    if(rows < shownRows)
    {
        uint16_t oh = (uint16_t) (26 + shownRows * HP_ROW + 4);
        fill(HP_X - 2, (uint16_t) ((PANEL_H - oh) / 2 - 2), HP_W + 4, (uint16_t) (oh + 4), C_BG);
    }
    shownRows = rows;
    uint16_t hh = (uint16_t) (26 + rows * HP_ROW + 4);
    uint16_t y0 = (uint16_t) ((PANEL_H - hh) / 2);
    fill(HP_X - 2, (uint16_t) (y0 - 2), HP_W + 4, (uint16_t) (hh + 4), hf.accent);
    fill(HP_X, y0, HP_W, hh, C_BG);
    fill(HP_X, y0, HP_W, 24, C_ROW);
    drawText(HP_X + 8, (uint16_t) (y0 + 4), HP_W - 16, 16, &UbuntuRegular9pt7b, 13, hf.popTitle, C_TEXT, C_ROW);
    for(uint8_t i = 0; i < n; i++)
    {
        char t[14];
        bool sel = (i == hf.popSel);
        uint16_t y  = (uint16_t) (y0 + 26 + i * HP_ROW);
        uint16_t bg = sel ? C_AMBER : C_BG;
        snprintf(t, sizeof(t), "%u  %s", (unsigned) (i + 1), hf.popItem[i]);
        fill(HP_X + 4, y, HP_W - 8, HP_ROW - 2, bg);
        drawText(HP_X + 12, (uint16_t) (y + 2), HP_W - 24, 16, &UbuntuRegular9pt7b, 13, t, sel ? C_BG : C_TEXT, bg);
    }
}

static void drawHf(bool full)
{
    /* the window of choices over the rest, which waits; drawn again in
     * full when it closes */
    static uint32_t shownPop = 0;
    if(hf.popN != 0)
    {
        uint32_t ps = fnv(2166136261u, &hf.popN, sizeof(hf) - offsetof(rt950Hf_t, popN)) | 1u;
        if(full || (ps != shownPop))
        {
            hfPopup(full || (shownPop == 0));
            shownPop = ps;
        }
        return;
    }
    if(shownPop != 0)
    {
        shownPop = 0;
        full     = true;
    }

    /* the waterfall of the view: rows of 51 bars (audio spectrum) or of
     * FT8_UI_BINS (FT8), its memory taken again when the view changes */
    /* one block for every view, the size of the largest, taken once while
     * the screen is open and given back when it is left: freed and taken
     * again at each change of view, it no longer fitted in the heap the FM
     * spectrum had just cut up -- no waterfall in FT8 (2026-12-07: 12.7 kB
     * free in pieces, 6.7 kB wanted) */
    if((wf == NULL) && ((hf.dec != wfDec) || ((getTick() - wfTry) >= 1000)))
    {
        wfTry = getTick();
        wf    = malloc(HF_WF_BYTES);
        #ifdef RT950_BOOTLOG
        if(wf == NULL) rt950_log("RT950 hf: no memory for the waterfall");
        #endif
    }
    if(hf.dec != wfDec)
    {
        wfDec   = hf.dec;
        bool text = (hf.dec == 1) || (hf.dec >= 3);
        wfW     = text ? FT8_UI_BINS : AFSPEC_BARS;
        wfH     = text ? F8_WF_H : HF_WF_H;
        wfHead  = 0;
        wfCount = 0;
        full    = true;
    }

    /* the frame; the status line, the title text, the scale and the
     * message lines each on their own (see rt950Hf_t) */
    uint32_t sig   = fnv(2166136261u, &hf, offsetof(rt950Hf_t, top));
    bool     frame = full || (sig != shownHf);
    if(frame)
    {
        shownHf = sig;
        memset(shownHfLive, 0xFF, sizeof(shownHfLive));
        uint16_t dim = (uint16_t) ((hf.accent >> 2) & 0x39E7);

        /* everything above the spectrum is cleared: what the screen before
         * left between the zones showed through (user photo, 2026-12-06) */
        fill(0, 0, PANEL_W, (hf.dec == 2) ? SV_Y : HF_SP_Y, C_BG);

        /* title band: chips */
        hfChip(4, 52, hf.mode, hf.accent, C_BG);
        hfChip(60, 48, hf.band, dim, C_TEXT);
        hfChip(112, 52, hf.filt, C_ROW, C_TEXT);
        fill(0, 28, PANEL_W, 1, hf.accent);

        /* frequency */
        uint16_t fc = hf.input ? C_AMBER : C_FREQ;
        uint16_t w  = drawText(6, 32, 190, 38, &UbuntuRegular24pt7b, 35, hf.freq, fc, C_BG);
        if(hf.sub[0] != '\0')
            drawText((uint16_t) (8 + w), 48, 30, 22, &UbuntuRegular12pt7b, 19, hf.sub, C_FREQ2, C_BG);
        drawText(206, 52, 30, 12, &UbuntuRegular6pt7b, 9, hf.unit, C_LABEL, C_BG);

        if(hf.dec == 2)
        {
            /* SSTV: the picture from row SV_Y, one hint line under it */
            fill(0, SV_Y + 192, PANEL_W, PANEL_H - SV_Y - 192, C_BG);
            drawText(6, SV_Y + 194, 228, 14, &UbuntuRegular6pt7b, 10, hf.hint2, C_LABEL, C_BG);
            svShown  = 0;
            svImages = 0xFFFFFFFFu;
        }
        else
        {
            /* step, volume */
            uint16_t x = labelValue(6, 110, "PAS", hf.step, C_AMBER, C_BG);
            (void) labelValue(x, 110, "VOL", hf.vol, C_AMBER, C_BG);
        }

        if(hf.dec == 2) { }
        else if((hf.dec == 1) || (hf.dec >= 3))
            fill(0, F8_WF_Y + F8_WF_H, PANEL_W, HF_HINT_Y - 1 - F8_WF_Y - F8_WF_H, C_BG);
        else
        {
            hfScale(HF_SC_Y, 0, 3960, 500, 1000);
            fill(0, HF_WF_Y + HF_WF_H, PANEL_W, HF_HINT_Y - 1 - HF_WF_Y - HF_WF_H, C_BG);
        }

        /* hints */
        if(hf.dec != 2)
        {
            fill(0, HF_HINT_Y - 1, PANEL_W, 1, C_LINE);
            drawText(6, HF_HINT_Y + 1, 228, 13, &UbuntuRegular6pt7b, 10, hf.hint1, C_LABEL, C_BG);
            drawText(6, HF_HINT_Y + 15, 228, 13, &UbuntuRegular6pt7b, 10, hf.hint2, C_LABEL, C_BG);
        }
    }

    /* right of the title band (the SSTV progress) */
    sig = fnv(2166136261u, hf.top, sizeof(hf.top));
    if(frame || (sig != shownHfTop))
    {
        shownHfTop = sig;
        textRight(172, 236, 9, 12, &UbuntuRegular6pt7b, 9, hf.top, C_LABEL);
    }

    if(hf.dec != 2)
    {
        /* the status line (FT8: the clock, every second) */
        sig = fnv(fnv(2166136261u, hf.status, sizeof(hf.status)), &hf.statusColor, sizeof(hf.statusColor));
        if(frame || (sig != shownHfStatus))
        {
            shownHfStatus = sig;
            drawText(6, 128, 228, 14, &UbuntuRegular6pt7b, 10, hf.status, hf.statusColor, C_BG);
        }
    }

    if((hf.dec == 1) || (hf.dec >= 3))
    {
        /* the scale; CW / RTTY: the tones followed, on it */
        uint16_t mk[2] = { hf.markA, hf.markB };
        sig = fnv(2166136261u, mk, sizeof(mk));
        if(frame || (sig != shownHfScale))
        {
            shownHfScale = sig;
            hfScale(F8_SC_Y, FT8_LO_HZ, FT8_HI_HZ, 250, 500);
            for(uint8_t i = 0; i < 2; i++)
                if((mk[i] > FT8_LO_HZ) && (mk[i] < FT8_HI_HZ))
                {
                    uint16_t xm = (uint16_t) (((uint32_t) (mk[i] - FT8_LO_HZ) * PANEL_W) / (FT8_HI_HZ - FT8_LO_HZ));
                    fill((uint16_t) ((xm > 0) ? xm - 1 : 0), F8_SC_Y, 3, 12, (i == 0) ? C_AMBER : C_MAGENTA);
                }
        }
        /* the message lines, each one that changed */
        for(uint8_t i = 0; i < 5; i++)
        {
            bool     have = (i < hf.nlines);
            uint16_t col  = have ? hf.lineColor[i] : 0;
            sig = fnv(2166136261u, &col, sizeof(col));
            if(have) sig = fnv(sig, hf.line[i], strnlen(hf.line[i], sizeof(hf.line[i])));
            if(!frame && (sig == shownHfLine[i])) continue;
            shownHfLine[i] = sig;
            uint16_t y = (uint16_t) (F8_MSG_Y + i * 15);
            if(have) drawText(4, y, 232, 15, &UbuntuRegular9pt7b, 12, hf.line[i], col, C_BG);
            else     fill(4, y, 232, 15, C_BG);
        }
    }

    /* meter and level */
    uint8_t live[4] = { hf.on, hf.rssi, hf.snr, hf.valid };
    if(memcmp(live, shownHfLive, sizeof(live)) != 0)
    {
        memcpy(shownHfLive, live, sizeof(live));
        hfMeter();
    }

    long long now = getTick();
    if(hf.dec == 2)
    {
        /* SSTV: the rows received since the last frame; all of them for a
         * new picture or a new view */
        const sstv_view_t *v = sstv_getView();
        int16_t cur = SSTV_VIEW_H;
        if(v->inProgress && (v->srcHeight != 0))
            cur = (int16_t) (((uint32_t) (v->srcLine + 1) * SSTV_VIEW_H) / v->srcHeight);
        if(cur > SSTV_VIEW_H) cur = SSTV_VIEW_H;
        if(full || (v->images != svImages) || (cur < svShown))
        {
            hfSstvRows(0, SSTV_VIEW_H);
            svImages = v->images;
            svShown  = cur;
        }
        else if(cur > svShown)
        {
            hfSstvRows((int16_t) (svShown - 2), cur);
            svShown = cur;
        }
        return;
    }
    if((hf.dec == 1) || (hf.dec >= 3))
    {
        /* FT8: a row of the decoder for each symbol; CW / RTTY: their
         * spectrum, ~100 ms a row */
        uint8_t  in[FT8_UI_BINS];
        uint32_t seq = ft8_uiRow(in);
        bool     add = (seq != 0) && (seq != wfSeq) && (wf != NULL);
        if(add)
        {
            wfSeq  = seq;
            wfHead = (uint8_t) ((wfHead + 1) % wfH);
            wfRow(in, wf + (uint16_t) (wfHead * wfW), wfW, 9);
            if(wfCount < wfH) wfCount++;
        }
        if(full || add) hfWfDraw(F8_WF_Y);
        return;
    }

    /* spectrum and waterfall: a new row every 120 ms */
    if(full || ((now - wfAt) >= 120))
    {
        uint8_t  bars[AFSPEC_BARS], peaks[AFSPEC_BARS];
        uint16_t hz;
        bool     ok = hf.on && afspec_get(bars, peaks, &hz);
        if(ok && (wf != NULL) && ((now - wfAt) >= 120))
        {
            wfHead = (uint8_t) ((wfHead + 1) % wfH);
            wfRow(bars, wf + (uint16_t) (wfHead * wfW), wfW, 4);
            if(wfCount < wfH) wfCount++;
        }
        wfAt = now;
        hfSpectrum(bars, ok);
        hfWfDraw(HF_WF_Y);
    }
}

/* ------------------------------------------------------------------------
 * Satellites, rt950_fbMode 7 (2026-12-07)
 *
 *   rows   0..28   title band: title, clock
 *   rows  31..44   status
 *   list:  rows 50..280, eleven rows of 21: name, next pass, its height
 *   one satellite:
 *   rows  45..57   N
 *   rows  58..198  the sky plot, 70 pixels of radius: the horizon on the
 *                  edge, rings at 30 and 60 degrees, the pass (green at its
 *                  rise, red at its set), the points where the satellite was
 *                  heard in the colour of their level, the satellite in amber
 *   columns 182..238, right of the plot: the level of the receiver, the S
 *                  reading (rows 45..60), 22 segments from the bottom (rows
 *                  62..193, the colours of the S-meter of the VFO screen,
 *                  grey while the squelch is closed, the peak in white), the
 *                  level in dBm (rows 196..211)
 *   rows 213..291  the lines of text (frequencies in 12 pt)
 *   rows 292..319  two hint lines
 *
 * The plot goes out row by row, each pixel once in its final colour: it is
 * drawn again whenever the satellite moves by a pixel, without a blink.
 * --------------------------------------------------------------------- */

#define SAT_CX      120
#define SAT_CY      128
#define SAT_R       70
#define SAT_S       (2 * SAT_R + 1)
#define SAT_LIST_Y  50
#define SAT_ROW_H   21
#define SAT_LINE_Y  213
#define SAT_HINT_Y  292
#define SAT_COL_X   182                     /* the level: its texts         */
#define SAT_COL_R   238                     /*   right-aligned here         */
#define SAT_BAR_X   218                     /*   its segments               */
#define SAT_BAR_W   16
#define SAT_BAR_Y   62
#define SAT_SEG_P   6                       /*   4 rows lit, 2 apart        */
#define SAT_SEG_H   4
#define C_SKY       0x0841
#define C_NOISE     0x8410                  /* level under the squelch      */

static rt950SatScr_t satScr;
static uint32_t      shownSat, shownSatTitle, shownSatLines, shownSatPlot, shownSatPts;
static uint32_t      shownSatBar, shownSatRead;
static uint8_t       shownSatView = 0xFF;
/* the satellite screen runs from the RAM overlay of the satellites
 * (overlay_RT950.h), loaded while it is open; not in the fast flash */
/* the satellite screen runs from the flash since 19/12/2026 (the decoders
 * keep the whole RAM area: a decoder may run under a satellite followed).
 * Its own section, placed in the slow half of the flash by the linker
 * script: it is drawn once a second, and the fast half is full. */
#define OV_SAT __attribute__((noinline, section(".sattext")))

static uint8_t      *satMask = NULL;        /* the pass, a bit a pixel of the plot */
static int16_t       satHx[RT950_SAT_HEARD], satHy[RT950_SAT_HEARD];

/* the description as it is on the panel, for its copy in the application */
const rt950SatScr_t *rt950_satScrPeek(void)
{
    return &satScr;
}

void rt950_satScrSet(const rt950SatScr_t *s)
{
    satScr = *s;
}

/* a point of the sky in the square of the plot, 0..SAT_S-1 */
OV_SAT static void satXY(int16_t az, int8_t el, int16_t *x, int16_t *y)
{
    int32_t e = (el < 0) ? 0 : ((el > 90) ? 90 : el);
    int32_t r = (SAT_R * (90 - e)) / 90;
    *x = (int16_t) (SAT_R + (r * isin(az)) / 1024);
    *y = (int16_t) (SAT_R - (r * isin(az + 90)) / 1024);
}

OV_SAT static void satMaskSet(int16_t x, int16_t y)
{
    for(int16_t k = 0; k < 2; k++)
    {
        int16_t xx = (int16_t) (x + k);
        if((xx < 0) || (y < 0) || (xx >= SAT_S) || (y >= SAT_S)) continue;
        uint32_t b = (uint32_t) y * SAT_S + (uint32_t) xx;
        satMask[b >> 3] |= (uint8_t) (1u << (b & 7));
    }
}

/* the pass into the mask: a line from point to point */
OV_SAT static void satMaskBuild(void)
{
    memset(satMask, 0, (SAT_S * SAT_S + 7) / 8);
    int16_t px = 0, py = 0;
    for(uint8_t i = 0; i < satScr.npts; i++)
    {
        int16_t x, y;
        satXY(satScr.ptAz[i], satScr.ptEl[i], &x, &y);
        if(i == 0) { satMaskSet(x, y); px = x; py = y; continue; }
        int16_t dx = (int16_t) ((x > px) ? (x - px) : (px - x)), sx = (px < x) ? 1 : -1;
        int16_t dy = (int16_t) ((y > py) ? (py - y) : (y - py)), sy = (py < y) ? 1 : -1;
        int16_t err = (int16_t) (dx + dy);
        while(1)
        {
            satMaskSet(px, py);
            if((px == x) && (py == y)) break;
            int16_t e2 = (int16_t) (2 * err);
            if(e2 >= dy) { err = (int16_t) (err + dy); px = (int16_t) (px + sx); }
            if(e2 <= dx) { err = (int16_t) (err + dx); py = (int16_t) (py + sy); }
        }
    }
}

OV_SAT static void satPlot(void)
{
    const int32_t R = SAT_R, r30 = (2 * SAT_R) / 3, r60 = SAT_R / 3;
    int16_t mx = -100, my = -100, ax = -100, ay = -100, lx = -100, ly = -100;
    if(satScr.up) satXY(satScr.az, satScr.el, &mx, &my);
    if(satScr.npts >= 2)
    {
        satXY(satScr.ptAz[0], satScr.ptEl[0], &ax, &ay);
        satXY(satScr.ptAz[satScr.npts - 1], satScr.ptEl[satScr.npts - 1], &lx, &ly);
    }
    uint8_t nh = (satScr.nheard <= RT950_SAT_HEARD) ? satScr.nheard : RT950_SAT_HEARD;
    for(uint8_t i = 0; i < nh; i++) satXY(satScr.hAz[i], satScr.hEl[i], &satHx[i], &satHy[i]);
    window(SAT_CX - SAT_R, SAT_CY - SAT_R, SAT_CX + SAT_R, SAT_CY + SAT_R);
    for(int32_t y = 0; y < SAT_S; y++)
    {
        int32_t dy = y - R;
        /* the points heard near this row: a dot of 3 x 3 in the colour of
         * its level, the stronger over the weaker, ringed in black */
        uint8_t near[RT950_SAT_HEARD], nn = 0;
        for(uint8_t i = 0; i < nh; i++)
            if((satHy[i] >= y - 2) && (satHy[i] <= y + 2)) near[nn++] = i;
        for(int32_t x = 0; x < SAT_S; x++)
        {
            int32_t  dx = x - R;
            int32_t  d2 = dx * dx + dy * dy;
            uint16_t c  = C_BG;
            if(d2 <= R * R + R)
            {
                int32_t a = d2 - r30 * r30, b = d2 - r60 * r60;
                if(d2 >= R * R - R)                             c = C_LABEL;
                else if(((a <= r30) && (a >= -r30)) || ((b <= r60) && (b >= -r60))) c = C_LINE;
                else if((dx == 0) || (dy == 0))                 c = C_LINE;
                else                                            c = C_SKY;
                uint32_t bit = (uint32_t) y * SAT_S + (uint32_t) x;
                if((satMask != NULL) && (satMask[bit >> 3] & (1u << (bit & 7)))) c = C_CYAN;
                uint8_t lv = 0;
                bool    ring = false;
                for(uint8_t k = 0; k < nn; k++)
                {
                    uint8_t i  = near[k];
                    int32_t hx = x - satHx[i], hy = y - satHy[i];
                    int32_t d  = hx * hx + hy * hy;
                    if((d <= 2) && (satScr.hLv[i] > lv)) lv = satScr.hLv[i];
                    else if(d <= 5)                      ring = true;
                }
                if(lv != 0)  c = meterColor((uint8_t) (((lv > RT950_SAT_SEGS) ? RT950_SAT_SEGS : lv) - 1));
                else if(ring) c = C_BG;
                int32_t ea = (x - ax) * (x - ax) + (y - ay) * (y - ay);
                int32_t el = (x - lx) * (x - lx) + (y - ly) * (y - ly);
                if(ea <= 5) c = C_GREEN;
                if(el <= 5) c = C_TX;
                int32_t em = (x - mx) * (x - mx) + (y - my) * (y - my);
                if(em <= 30) c = (em >= 17) ? C_BG : C_AMBER;
            }
            pixel(c);
        }
    }
}

/* the level of the receiver, right of the plot */
OV_SAT static void satLevel(bool full)
{
    if(full)
    {
        /* the scale: S1, S5, S9 and +20 dB left of the segments */
        static const uint8_t     seg[] = { 0, 8, 16, 19 };
        static const char *const lab[] = { "1", "5", "9", "+20" };
        for(uint8_t i = 0; i < 4; i++)
        {
            uint16_t y = (uint16_t) (SAT_BAR_Y + (RT950_SAT_SEGS - 1 - seg[i]) * SAT_SEG_P + SAT_SEG_H / 2 - 6);
            textRight(192, SAT_BAR_X - 2, y, 12, &UbuntuRegular6pt7b, 9, lab[i], C_LABEL);
        }
        shownSatBar  = 0;
        shownSatRead = 0;
    }
    uint32_t sig = fnv(2166136261u, &satScr.rx, 1);
    sig = fnv(sig, &satScr.lit, 1);
    sig = fnv(sig, &satScr.peak, 1);
    if(full || (sig != shownSatBar))
    {
        shownSatBar = sig;
        for(uint8_t i = 0; i < RT950_SAT_SEGS; i++)
        {
            uint16_t c  = meterColor(i);
            bool     on = (i < satScr.lit);
            if(on && (satScr.rx == 1)) c = C_NOISE;
            else if(!on && (satScr.peak != 0) && (i == satScr.peak - 1)) c = C_TEXT;
            else if(!on) c = (uint16_t) ((c >> 2) & 0x39E7);
            fill(SAT_BAR_X, (uint16_t) (SAT_BAR_Y + (RT950_SAT_SEGS - 1 - i) * SAT_SEG_P),
                 SAT_BAR_W, SAT_SEG_H, c);
        }
    }
    sig = fnv(2166136261u, satScr.sRead, sizeof(satScr.sRead));
    sig = fnv(sig, satScr.dbm, sizeof(satScr.dbm));
    sig = fnv(sig, &satScr.rx, 1);
    if(full || (sig != shownSatRead))
    {
        shownSatRead = sig;
        uint16_t c = (satScr.rx == 3) ? C_TX : ((satScr.rx == 2) ? C_GREEN : C_LABEL);
        textRight(192, SAT_COL_R, 45, 16, &UbuntuRegular9pt7b, 13, satScr.sRead, c);
        textRight(SAT_COL_X, SAT_COL_R, 199, 13, &UbuntuRegular6pt7b, 10, satScr.dbm, c);
    }
}

OV_SAT static void drawSat(bool full)
{
    bool track = (satScr.view == 1);
    if(track && (satMask == NULL))
    {
        satMask = malloc((SAT_S * SAT_S + 7) / 8);
        shownSatPts = 0;
        full = true;
    }
    else if(!track && (satMask != NULL))
    {
        free(satMask);
        satMask = NULL;
    }

    /* title band and clock */
    uint32_t sig = fnv(fnv(2166136261u, satScr.title, sizeof(satScr.title)),
                       satScr.clock, sizeof(satScr.clock));
    sig = fnv(sig, &satScr.accent, sizeof(satScr.accent));
    if(full || (sig != shownSatTitle))
    {
        shownSatTitle = sig;
        uint16_t tb = (uint16_t) ((satScr.accent >> 2) & 0x39E7);
        fill(0, 0, PANEL_W, 28, tb);
        fill(0, 28, PANEL_W, 1, satScr.accent);
        uint16_t w = textW(&UbuntuRegular12pt7b, satScr.clock);
        if(w > 96) w = 96;
        drawText(6, 3, (uint16_t) (228 - w - 6), 22, &UbuntuRegular12pt7b, 18, satScr.title, C_TEXT, tb);
        drawText((uint16_t) (234 - w), 3, w, 22, &UbuntuRegular12pt7b, 18, satScr.clock, C_AMBER, tb);
    }

    /* status, list or labels, hints */
    sig = fnv(2166136261u, satScr.status, sizeof(satScr.status));
    sig = fnv(sig, &satScr.statusColor, sizeof(satScr.statusColor));
    sig = fnv(sig, satScr.hint1, sizeof(satScr.hint1));
    sig = fnv(sig, satScr.hint2, sizeof(satScr.hint2));
    sig = fnv(sig, &satScr.view, 1);
    if(!track)
    {
        sig = fnv(sig, &satScr.nrows, 1);
        sig = fnv(sig, &satScr.sel, 1);
        sig = fnv(sig, satScr.rowName, sizeof(satScr.rowName));
        sig = fnv(sig, satScr.rowWhen, sizeof(satScr.rowWhen));
        sig = fnv(sig, satScr.rowInfo, sizeof(satScr.rowInfo));
        sig = fnv(sig, satScr.rowColor, sizeof(satScr.rowColor));
    }
    if(full || (sig != shownSat) || (satScr.view != shownSatView))
    {
        bool viewChanged = full || (satScr.view != shownSatView);
        shownSat     = sig;
        shownSatView = satScr.view;
        fill(0, 29, PANEL_W, 16, C_BG);
        drawText(6, 31, 228, 14, &UbuntuRegular6pt7b, 10, satScr.status, satScr.statusColor, C_BG);
        if(!track)
        {
            fill(0, 45, PANEL_W, SAT_LIST_Y - 45, C_BG);
            for(uint8_t i = 0; i < RT950_SAT_ROWS; i++)
            {
                uint16_t y = (uint16_t) (SAT_LIST_Y + i * SAT_ROW_H);
                if(i >= satScr.nrows) { fill(0, y, PANEL_W, SAT_ROW_H, C_BG); continue; }
                bool     sel = (i == satScr.sel);
                uint16_t bg  = sel ? C_ROW : C_BG;
                fill(0, y, PANEL_W, SAT_ROW_H, bg);
                if(sel) fill(0, y, 3, SAT_ROW_H, satScr.accent);
                drawText(8, (uint16_t) (y + 2), 98, 17, &UbuntuRegular9pt7b, 13,
                         satScr.rowName[i], C_TEXT, bg);
                fill(106, (uint16_t) (y + 2), 8, 17, bg);
                drawText(114, (uint16_t) (y + 2), 64, 17, &UbuntuRegular9pt7b, 13,
                         satScr.rowWhen[i], satScr.rowColor[i], bg);
                drawText(180, (uint16_t) (y + 2), 56, 17, &UbuntuRegular9pt7b, 13,
                         satScr.rowInfo[i], C_LABEL, bg);
            }
            fill(0, SAT_LIST_Y + RT950_SAT_ROWS * SAT_ROW_H, PANEL_W,
                 SAT_HINT_Y - 1 - (SAT_LIST_Y + RT950_SAT_ROWS * SAT_ROW_H), C_BG);
        }
        else if(viewChanged)
        {
            /* around the plot: the cardinal points */
            fill(0, 45, PANEL_W, SAT_CY - SAT_R - 45, C_BG);
            fill(0, SAT_CY - SAT_R, SAT_CX - SAT_R, SAT_S, C_BG);
            fill(SAT_CX + SAT_R + 1, SAT_CY - SAT_R, PANEL_W - (SAT_CX + SAT_R + 1), SAT_S, C_BG);
            fill(0, SAT_CY + SAT_R + 1, PANEL_W, SAT_LINE_Y - (SAT_CY + SAT_R + 1), C_BG);
            drawText(SAT_CX - 4, SAT_CY - SAT_R - 13, 10, 12, &UbuntuRegular6pt7b, 10, "N", C_AMBER, C_BG);
            drawText(SAT_CX - 3, SAT_CY + SAT_R + 2, 10, 12, &UbuntuRegular6pt7b, 10, "S", C_LABEL, C_BG);
            drawText(SAT_CX + SAT_R + 4, SAT_CY - 6, 10, 12, &UbuntuRegular6pt7b, 10, "E", C_LABEL, C_BG);
            drawText(SAT_CX - SAT_R - 13, SAT_CY - 6, 12, 12, &UbuntuRegular6pt7b, 10, "O", C_LABEL, C_BG);
            shownSatLines = 0;
            shownSatPlot  = 0;
            shownSatBar   = 0;                  /* the column, and its scale */
        }
        fill(0, SAT_HINT_Y - 1, PANEL_W, 1, C_LINE);
        fill(0, SAT_HINT_Y, PANEL_W, PANEL_H - SAT_HINT_Y, C_BG);
        drawText(6, SAT_HINT_Y + 1, 228, 13, &UbuntuRegular6pt7b, 10, satScr.hint1, C_LABEL, C_BG);
        drawText(6, SAT_HINT_Y + 15, 228, 13, &UbuntuRegular6pt7b, 10, satScr.hint2, C_LABEL, C_BG);
    }
    if(!track) return;

    /* the plot: again when the pass or the satellite moved by a pixel */
    uint32_t ps = fnv(2166136261u, &satScr.npts, 1);
    ps = fnv(ps, satScr.ptAz, sizeof(satScr.ptAz));
    ps = fnv(ps, satScr.ptEl, sizeof(satScr.ptEl));
    if((satMask != NULL) && (ps != shownSatPts))
    {
        shownSatPts = ps;
        satMaskBuild();
        shownSatPlot = 0;
    }
    int16_t mx = -1, my = -1;
    if(satScr.up) satXY(satScr.az, satScr.el, &mx, &my);
    uint32_t pp = fnv(ps, &mx, sizeof(mx));
    pp = fnv(pp, &my, sizeof(my));
    pp = fnv(pp, &satScr.nheard, 1);
    pp = fnv(pp, satScr.hAz, sizeof(satScr.hAz));
    pp = fnv(pp, satScr.hEl, sizeof(satScr.hEl));
    pp = fnv(pp, satScr.hLv, sizeof(satScr.hLv));
    if(full || (pp != shownSatPlot))
    {
        shownSatPlot = pp;
        satPlot();
    }
    satLevel(full || (shownSatBar == 0));

    /* the lines */
    sig = fnv(2166136261u, satScr.line, sizeof(satScr.line));
    sig = fnv(sig, satScr.lineColor, sizeof(satScr.lineColor));
    sig = fnv(sig, &satScr.lineBig, 1);
    if(full || (sig != shownSatLines))
    {
        shownSatLines = sig;
        fill(0, SAT_LINE_Y, PANEL_W, SAT_HINT_Y - 1 - SAT_LINE_Y, C_BG);
        uint16_t y = SAT_LINE_Y;
        for(uint8_t i = 0; i < RT950_SAT_LINES; i++)
        {
            bool big = (satScr.lineBig >> i) & 1;
            uint16_t h = big ? 22 : 17;
            drawText(6, y, 228, h, big ? &UbuntuRegular12pt7b : &UbuntuRegular9pt7b,
                     big ? 17 : 13, satScr.line[i], satScr.lineColor[i], C_BG);
            y = (uint16_t) (y + h);
        }
        if(y < SAT_HINT_Y - 1) fill(0, y, PANEL_W, (uint16_t) (SAT_HINT_Y - 1 - y), C_BG);
    }
}

/* the view on the glass (display_renderRows), 0: the three VFOs */
static uint8_t curKind = 0xFF;
/* a row whose frequency was drawn alone: the whole of it at the next frame */
static bool quickRow[3] = { false, false, false };

/*
 * The scan probes: the frequency of the channel it is on, alone, on the row
 * of the scanning VFO (user, 29/12/2026: "can each frequency be seen going
 * by?"). The whole row takes 65 ms to send and its frame 50 to prepare, and
 * the keyboard is read between two frames only: three a second while the
 * scan runs (ui.c), the rest of the row follows then. UI thread, between two
 * frames.
 */
__attribute__((section(".coldtext"), noinline))
void rt950_scanQuick(uint8_t i, const rt950Vfo_t *nv, uint8_t at, uint8_t n)
{
    if(!viewDrawn || (curKind != 0) || recording || (i >= rowsN())) return;
    if(panel.popup || !panel.native || (panel.vfo[i].input[0] != '\0')) return;
    /* the row takes the channel probed -- its frequency, its name and number,
     * its mode, its tone -- with the count of the scan (user, 29/12/2026: "the
     * counter, the name and the mode do not follow the frequency"); what is
     * not of the channel is kept */
    rt950Vfo_t *v = &panel.vfo[i];
    uint8_t aprs = v->aprs, heard = v->heard;
    *v = *nv;
    v->aprs   = aprs;
    v->heard  = heard;
    v->scan   = 1;
    v->scanAt = at;
    v->scanN  = n;
    lcdSelect();
    vfoQuick = true;            /* the frequency and the two lines of text */
    drawVfo(i);
    vfoQuick = false;
    lcdDeselect();
    quickRow[i] = true;         /* the whole row at the next frame */
}

static void drawNative(bool full)
{
    uint32_t sig = barSig();
    if(full || (sig != shownBar))
    {
        drawBar();
        shownBar = sig;
    }
    for(uint8_t i = 0; i < rowsN(); i++)
    {
        sig = rowSig(i);
        if(full || (sig != shownRow[i]) || quickRow[i])
        {
            drawVfo(i);
            shownRow[i] = sig;
            quickRow[i] = false;
        }
        else if(i == meterRow())
        {
            /* only what moves: the segments of the meter that changed, and
             * the spectrum */
            uint8_t lit = meterLit();
            if(lit != shownMeter)
            {
                uint8_t lo = (lit < shownMeter) ? lit : (uint8_t) shownMeter;
                uint8_t hi = (lit < shownMeter) ? (uint8_t) shownMeter : lit;
                drawMeter(lit, lo, hi);
                shownMeter = lit;
            }
            /* twice a second at most, and for 2 dB or more: the reading
             * moves at every frame, drawing it each time slowed the screen */
            int16_t dd = (int16_t) (panel.rssi - shownDbm);
            if((panel.status != 0) != dbmOn) { if(nameWide) drawVfo(i); else drawDbm(); }
            else if(panel.status == 2) { if(panel.txApc != dbmApc) drawDbm(); }
            else if(dbmOn && ((dd >= 2) || (dd <= -2)) && ((getTick() - dbmAt) >= 500)) drawDbm();
            if(panel.spectrum && (panel.status != 2)) drawSpectrum();
        }
    }
    panelDirty = false;
}

/* ------------------------------------------------------------------------
 * Display interface
 * --------------------------------------------------------------------- */

COLD void display_init()            /* once: out of the fast flash, which is full */
{
    static const uint8_t initSeq[] =
    {
        0xB2, 5, 0x05, 0x05, 0x00, 0x33, 0x33,
        0xB7, 1, 0x35,
        0xC0, 1, 0x2C,
        0xC2, 1, 0x01,
        0xC3, 1, 0x0F,
        0xC4, 1, 0x20,
        0xC6, 1, 0x11,
        0xD0, 2, 0xA4, 0xA1,
        0xE8, 1, 0x03,
        0xE9, 3, 0x09, 0x09, 0x08,
        0xBB, 1, 0x3F,
        0xE0, 14, 0xD0, 0x05, 0x09, 0x09, 0x08, 0x14, 0x28, 0x33, 0x3F, 0x07,
                  0x13, 0x14, 0x28, 0x30,
        0xE1, 14, 0xD0, 0x05, 0x09, 0x09, 0x08, 0x03, 0x24, 0x32, 0x32, 0x3B,
                  0x14, 0x13, 0x28, 0x2F,
        0x36, 1, 0xC0,                      /* portrait, as the stock firmware */
        0x3A, 1, 0x05,                      /* RGB565 */
        0
    };

    /* control lines idle high, data bus outputs */
    GPIOD->BSRR = WR_BIT | CS_BIT | RST_BIT | DC_BIT;
    gpio_setMode(LCD_WR,  OUTPUT);
    gpio_setMode(LCD_CS,  OUTPUT);
    gpio_setMode(LCD_RST, OUTPUT);
    gpio_setMode(LCD_DC,  OUTPUT);
    for(uint8_t i = 8; i < 16; i++) gpio_setMode(LCD_DATA_PORT, i, OUTPUT);

    /* Backlight: PC6 and PB3 as plain outputs, as the stock firmware drives
     * them (0x08017C40 of V0.27: both set for on). A first version used the
     * TMR3 PWM remapped on PC6: the screen stayed dark (2026-12-05). Off
     * until the first setBacklightLevel(). */
    gpio_clearPin(LCD_BKLIGHT);
    gpio_setMode(LCD_BKLIGHT, OUTPUT);
    gpio_clearPin(LCD_BKLIGHT2);
    gpio_setMode(LCD_BKLIGHT2, OUTPUT);

    GPIOD->BSRR = RST_BIT;
    delayMs(20);
    GPIOD->BRR  = RST_BIT;
    delayMs(20);
    GPIOD->BSRR = RST_BIT;
    delayMs(120);

    lcdSelect();
    command(0x11);                          /* sleep out */
    delayMs(120);
    for(const uint8_t *p = initSeq; *p != 0; )
    {
        command(*p++);
        for(uint8_t n = *p++; n > 0; n--) param(*p++);
    }
    command(0x21);                          /* inversion on (IPS panel) */
    fill(0, 0, PANEL_W, PANEL_H, C_BG);
    opsFlush();
    command(0x29);                          /* display on */
    delayMs(20);

    lcdDeselect();
    rt950_log("RT950: display init");
}

COLD void display_terminate()
{
    display_setBacklightLevel(0);
    lcdSelect();
    command(0x28);                          /* display off */
    command(0x10);                          /* sleep in */
    lcdDeselect();
}

void display_renderRows(uint8_t startRow, uint8_t endRow, void *fb)
{
    if(endRow >= CONFIG_SCREEN_HEIGHT) endRow = CONFIG_SCREEN_HEIGHT - 1;
    if(startRow > endRow) return;

    const uint8_t *pix = (const uint8_t *) fb;
    static uint8_t shownKind = 0xFF, shownMode = 0;
    uint8_t mode = rt950_fbMode;
    uint8_t kind = panel.popup ? 3 : (panel.native ? 0 : ((mode == 3) ? 4 : ((mode == 4) ? 6 :
                   ((mode == 5) ? 7 : ((mode == 6) ? 8 : ((mode == 7) ? 9 :
                   ((mode != 0) ? 2 : 1)))))));
    if(splashOn) kind = 5;

    lcdSelect();
    curKind = kind;

    /* a change of view: the whole panel is drawn again */
    bool full = !viewDrawn || (kind != shownKind);
    if(full)
    {
        /* Only what the new view does not paint itself is cleared: clearing
         * the whole panel first, then drawing, was seen as two sweeps down
         * the screen (user, 2026-12-05). The native views fill their own
         * background; the tiles still need the whole panel. */
        if(kind == 2)
            fill(0, 0, PANEL_W, PANEL_H, fbPalette[pix[100 * CONFIG_SCREEN_WIDTH + 159]]);
        else if(kind == 7) { /* the bands are drawn below */ }
        else if(kind == 1)
        {
            fill(0, 0, PANEL_W, FB_Y0, C_BG);
            fill(0, FB_Y0 + 192, PANEL_W, PANEL_H - FB_Y0 - 192, C_BG);
        }
        else if(kind == 0) fill(0, BAR_H, PANEL_W, VFO_Y0 - BAR_H, C_BG);
        else if(kind == 3) fill(0, BAR_H, PANEL_W, POP_HDR_Y - BAR_H, C_BG);
        else if(kind == 6) fill(0, DEC_HINT_Y + 1, PANEL_W, PANEL_H - DEC_HINT_Y - 1, C_BG);
        shownKind  = kind;
        viewNative = (kind == 0) || ((kind >= 3) && (kind != 7));
        viewDrawn  = true;
        hashValid  = false;
    }

    if((kind != 4) && (sarRep != NULL))
    {
        free(sarRep);                       /* the SARSAT screen was left */
        sarRep = NULL;
    }
    if((kind != 8) && (wf != NULL))
    {
        free(wf);                           /* the HF screen was left */
        wf    = NULL;
        wfDec = 0xFF;
    }
    if(kind == 8)
    {
        drawHf(full);
        lcdDeselect();
        return;
    }
    if((kind != 9) && (satMask != NULL))
    {
        free(satMask);                      /* the satellite screen was left */
        satMask = NULL;
    }
    if(kind == 9)
    {
        /* its code is in the flash: drawn whatever runs in the RAM area */
        drawSat(full);
        lcdDeselect();
        return;
    }
    if(kind == 0)
    {
        drawNative(full);
        lcdDeselect();
        return;
    }
    if(kind == 3)
    {
        drawPopup(full, pix);
        lcdDeselect();
        return;
    }
    if(kind == 4)
    {
        drawSarsat(full);
        lcdDeselect();
        return;
    }
    if(kind == 6)
    {
        drawDecoder(full, pix);
        lcdDeselect();
        return;
    }
    if(kind == 5)
    {
        if(full) drawSplash();
        lcdDeselect();
        return;
    }

    if(kind == 7) drawFbBands(full);

    /* after a change of view every row goes out, whatever was asked */
    if(!hashValid) { startRow = 0; endRow = CONFIG_SCREEN_HEIGHT - 1; }

    if(kind == 2)
    {
        /* where the two bars are cut; a cut that moved: the bar goes out again */
        int16_t ct = gridCut(pix, 0, G_TOP - 1), cb = gridCut(pix, G_BOT, CONFIG_SCREEN_HEIGHT - 1);
        bool top = (ct != cutTop), hint = (cb != cutBot);
        cutTop = ct; cutBot = cb;
        shownMode = mode;
        for(uint16_t y = startRow; y <= endRow; y++)
        {
            uint16_t h = hashOf(pix + y * CONFIG_SCREEN_WIDTH);
            bool changed = (!hashValid) || (h != rowHash[y]) || (hint && (y >= G_BOT)) ||
                           (top && (y < G_TOP));
            rowHash[y] = h;
            if(changed && ((y < G_TOP) || (y >= G_BOT))) gridRow((uint8_t) y, pix, mode);
        }
        drawTiles(!hashValid, fbPalette[pix[100 * CONFIG_SCREEN_WIDTH + 159]]);
    }
    else
    {
        int16_t first = -1;
        for(uint16_t y = startRow; y <= endRow; y++)
        {
            uint16_t h = hashOf(pix + y * CONFIG_SCREEN_WIDTH);

            bool changed = (!hashValid) || (h != rowHash[y]);
            rowHash[y] = h;

            if(changed && (first < 0)) first = (int16_t) y;
            /* a range ends on an unchanged row that starts a new pair */
            if(!changed && (first >= 0) && ((y & 1) == 0))
            {
                sendRows((uint8_t) first, (uint8_t) (y - 1), pix);
                first = -1;
            }
        }
        if(first >= 0) sendRows((uint8_t) first, endRow, pix);
    }

    if((startRow == 0) && (endRow == CONFIG_SCREEN_HEIGHT - 1)) hashValid = true;

    lcdDeselect();
}

/*
 * Full colour rows (the SSTV picture). The framebuffer row holds the nearest
 * palette indexes: its hash is kept as for a rendered row, so that the next
 * render leaves the row alone until something else draws on it.
 */
bool display_directWanted(uint8_t row, const void *fb, bool ifChanged)
{
    if(row >= CONFIG_SCREEN_HEIGHT) return false;
    if(viewNative || ((rt950_fbMode != 0) && (rt950_fbMode != 5))) return false;
    if(!ifChanged || !hashValid) return true;
    if((directRows[row >> 3] & (1 << (row & 7))) == 0) return true;
    return hashOf((const uint8_t *) fb + row * CONFIG_SCREEN_WIDTH) != rowHash[row];
}

void display_directRow(uint8_t row, const uint16_t *pix, const void *fb)
{
    if((row >= CONFIG_SCREEN_HEIGHT) || viewNative || ((rt950_fbMode != 0) && (rt950_fbMode != 5))) return;

    lcdSelect();
    window(0, rowStart(row), PANEL_W - 1, (uint16_t) (rowStart(row + 1) - 1));
    send565Line(pix, (uint8_t) (rowStart(row + 1) - rowStart(row)));
    lcdDeselect();

    rowHash[row] = hashOf((const uint8_t *) fb + row * CONFIG_SCREEN_WIDTH);
    directRows[row >> 3] |= (uint8_t) (1 << (row & 7));
}

/* the same in the points of the panel: the n lines of 240 points that the
 * row takes there (the last one again if the row takes more) */
void display_directNative(uint8_t row, const uint16_t *pix, uint8_t n, const void *fb)
{
    if((row >= CONFIG_SCREEN_HEIGHT) || (n == 0) || viewNative ||
       ((rt950_fbMode != 0) && (rt950_fbMode != 5))) return;

    uint8_t rows = (uint8_t) (rowStart(row + 1) - rowStart(row));
    lcdSelect();
    window(0, rowStart(row), PANEL_W - 1, (uint16_t) (rowStart(row + 1) - 1));
    for(uint8_t t = 0; t < rows; t++)
    {
        const uint16_t *l = pix + (uint16_t) (((t < n) ? t : (n - 1)) * PANEL_W);
        for(uint16_t x = 0; x < PANEL_W; x++) pixel(l[x]);
    }
    lcdDeselect();

    rowHash[row] = hashOf((const uint8_t *) fb + row * CONFIG_SCREEN_WIDTH);
    directRows[row >> 3] |= (uint8_t) (1 << (row & 7));
}

void display_render(void *fb)
{
    display_renderRows(0, CONFIG_SCREEN_HEIGHT - 1, fb);
}

void display_setContrast(uint8_t contrast)
{
    (void) contrast;
}

void display_setBacklightLevel(uint8_t level)
{
    if(level > 100) level = 100;

    if(level == 0) { gpio_clearPin(LCD_BKLIGHT); gpio_clearPin(LCD_BKLIGHT2); }
    else           { gpio_setPin(LCD_BKLIGHT);   gpio_setPin(LCD_BKLIGHT2);   }
}
