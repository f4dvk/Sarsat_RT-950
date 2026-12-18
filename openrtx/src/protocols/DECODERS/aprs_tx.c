/*
 * aprs_tx.c — see aprs_tx.h.
 */
#include "protocols/DECODERS/aprs_tx.h"
#include <string.h>
#include <stdio.h>

/* ---------------------------------------------------------------- AX.25 -- */

bool aprstx_callOk(const char *call)
{
    int n = 0, letters = 0, digits = 0;
    for(; call[n] != '\0'; n++)
    {
        char c = call[n];
        if((c >= 'A') && (c <= 'Z')) letters++;
        else if((c >= '0') && (c <= '9')) digits++;
        else return false;
    }
    if((n < 3) || (n > 6) || (letters == 0) || (digits == 0)) return false;
    return strcmp(call, "N0CALL") != 0;
}

/* one 7-byte address field; last = end of the address list */
static void putAddr(uint8_t *o, const char *call, uint8_t ssid, bool last)
{
    int i = 0;
    for(; (i < 6) && (call[i] != '\0'); i++) o[i] = (uint8_t) (call[i] << 1);
    for(; i < 6; i++) o[i] = ' ' << 1;
    o[6] = (uint8_t) (0x60 | ((ssid & 0x0F) << 1) | (last ? 1 : 0));
}

int aprstx_buildBeacon(const aprs_beacon_t *b, uint8_t *out, int cap)
{
    if(!aprstx_callOk(b->call) || (b->ssid > 15)) return 0;
    if((b->lat_cm < -540000) || (b->lat_cm > 540000)) return 0;
    if((b->lon_cm < -1080000) || (b->lon_cm > 1080000)) return 0;

    static const char *const digis[APRS_PATH_COUNT][2] =
    {
        {NULL, NULL}, {"WIDE1", NULL}, {"WIDE1", "WIDE2"}, {"WIDE2", NULL}
    };
    uint8_t path = (b->path < APRS_PATH_COUNT) ? b->path : 0;
    int nd = (digis[path][0] != NULL) + (digis[path][1] != NULL);

    char info[80];
    int32_t la = (b->lat_cm < 0) ? -b->lat_cm : b->lat_cm;
    int32_t lo = (b->lon_cm < 0) ? -b->lon_cm : b->lon_cm;
    int n = snprintf(info, sizeof(info), "!%02d%02d.%02d%c%c%03d%02d.%02d%c%c%s",
                     (int) (la / 6000), (int) ((la / 100) % 60), (int) (la % 100),
                     (b->lat_cm < 0) ? 'S' : 'N', b->sym_table,
                     (int) (lo / 6000), (int) ((lo / 100) % 60), (int) (lo % 100),
                     (b->lon_cm < 0) ? 'W' : 'E', b->sym_code,
                     (b->comment != NULL) ? b->comment : "");
    if((n <= 0) || (n >= (int) sizeof(info))) return 0;

    int len = 7 * (2 + nd) + 2 + n;
    if(len > cap) return 0;

    uint8_t *p = out;
    putAddr(p, "APZDM1", 0, false);            p += 7;   /* experimental tocall */
    putAddr(p, b->call, b->ssid, nd == 0);     p += 7;
    for(int i = 0; i < nd; i++)
    {
        putAddr(p, digis[path][i], 1, i == nd - 1);
        p += 7;
    }
    *p++ = 0x03;                               /* UI frame                     */
    *p++ = 0xF0;                               /* no layer 3                   */
    memcpy(p, info, (size_t) n);
    return len;
}

/* the via list of each APRS_PATH_x, as in aprstx_buildBeacon() */
static const char *const uiDigis[APRS_PATH_COUNT][2] =
{
    {NULL, NULL}, {"WIDE1", NULL}, {"WIDE1", "WIDE2"}, {"WIDE2", NULL}
};

int aprstx_buildUiPath(const char *call, uint8_t ssid, const char *info,
                       uint8_t path, uint8_t *out, int cap)
{
    if(!aprstx_callOk(call) || (ssid > 15)) return 0;
    int n = (int) strlen(info);
    if(n == 0) return 0;

    if(path >= APRS_PATH_COUNT) path = APRS_PATH_W1;
    int nd  = (uiDigis[path][0] != NULL) + (uiDigis[path][1] != NULL);
    int len = 7 * (2 + nd) + 2 + n;
    if(len > cap) return 0;

    uint8_t *p = out;
    putAddr(p, "APZDM1", 0, false);            p += 7;
    putAddr(p, call, ssid, nd == 0);           p += 7;
    for(int i = 0; i < nd; i++)
    {
        putAddr(p, uiDigis[path][i], 1, i == nd - 1);
        p += 7;
    }
    *p++ = 0x03;
    *p++ = 0xF0;
    memcpy(p, info, (size_t) n);
    return len;
}

int aprstx_buildUi(const char *call, uint8_t ssid, const char *info,
                   uint8_t wide2, uint8_t *out, int cap)
{
    if(!aprstx_callOk(call) || (ssid > 15) || (wide2 > 7)) return 0;
    int n = (int) strlen(info);
    if(n == 0) return 0;

    int nd  = 1 + (wide2 != 0);                /* WIDE1-1[, WIDE2-w]         */
    int len = 7 * (2 + nd) + 2 + n;
    if(len > cap) return 0;

    uint8_t *p = out;
    putAddr(p, "APZDM1", 0, false);            p += 7;
    putAddr(p, call, ssid, false);             p += 7;
    putAddr(p, "WIDE1", 1, wide2 == 0);        p += 7;
    if(wide2 != 0)
    {
        putAddr(p, "WIDE2", wide2, true);
        p += 7;
    }
    *p++ = 0x03;
    *p++ = 0xF0;
    memcpy(p, info, (size_t) n);
    return len;
}

/* ----------------------------------------------------------------- AFSK -- */

static const int16_t sine64[64] =
{
    0, 3212, 6393, 9512, 12539, 15446, 18204, 20787, 23170, 25329, 27245,
    28898, 30273, 31356, 32137, 32609, 32767, 32609, 32137, 31356, 30273,
    28898, 27245, 25329, 23170, 20787, 18204, 15446, 12539, 9512, 6393, 3212,
    0, -3212, -6393, -9512, -12539, -15446, -18204, -20787, -23170, -25329,
    -27245, -28898, -30273, -31356, -32137, -32609, -32767, -32609, -32137,
    -31356, -30273, -28898, -27245, -25329, -23170, -20787, -18204, -15446,
    -12539, -9512, -6393, -3212
};

static uint16_t fcsStep(uint16_t fcs, uint8_t byte)
{
    fcs ^= byte;
    for(int i = 0; i < 8; i++)
        fcs = (fcs & 1) ? (uint16_t) ((fcs >> 1) ^ 0x8408) : (uint16_t) (fcs >> 1);
    return fcs;
}

void afsk_begin(afsk_tx_t *t, const uint8_t *frame, int len, uint32_t rate,
                int16_t amp, bool preemph, uint16_t preMs)
{
    memset(t, 0, sizeof(*t));
    t->frame    = frame;
    t->len      = len;
    t->rate     = rate;
    t->ampSpace = amp;
    t->ampMark  = preemph ? (int16_t) (((int32_t) amp * 9) / 16) : amp;
    t->incMark  = (uint32_t) ((((uint64_t) 1200) << 32) / rate);
    t->incSpace = (uint32_t) ((((uint64_t) 2200) << 32) / rate);
    t->preFlags = (uint16_t) ((preMs * 3u + 19u) / 20u);      /* 6.67 ms each */
    if(t->preFlags < 2) t->preFlags = 2;
    t->tailFlags = 3;
    t->fcs      = 0xFFFF;
    for(int i = 0; i < len; i++) t->fcs = fcsStep(t->fcs, frame[i]);
    t->fcs ^= 0xFFFF;
    t->bitAcc   = rate;                 /* a first bit at the first sample    */
}

/* next byte of the current stage, false when the frame is over */
static bool nextByte(afsk_tx_t *t)
{
    for(;;)
    {
        switch(t->stage)
        {
            case 0:
                if(t->pos < t->preFlags) { t->cur = 0x7E; t->pos++; return true; }
                break;
            case 1:
                if(t->pos < t->len) { t->cur = t->frame[t->pos++]; return true; }
                break;
            case 2:
                if(t->pos < 2)
                {
                    t->cur = (uint8_t) ((t->pos == 0) ? (t->fcs & 0xFF) : (t->fcs >> 8));
                    t->pos++;
                    return true;
                }
                break;
            case 3:
                if(t->pos < t->tailFlags) { t->cur = 0x7E; t->pos++; return true; }
                break;
            default:
                return false;
        }
        t->stage++;
        t->pos = 0;
    }
}

/* next line bit (after stuffing), false when the frame is over */
static bool nextBit(afsk_tx_t *t, uint8_t *bit)
{
    if(t->stuffed)
    {
        t->stuffed = false;
        t->ones    = 0;
        *bit = 0;
        return true;
    }
    if(t->bitPos == 0)
    {
        if(!nextByte(t)) return false;
    }
    uint8_t b = (uint8_t) ((t->cur >> t->bitPos) & 1);     /* LSB first */
    t->bitPos = (uint8_t) ((t->bitPos + 1) & 7);

    bool data = (t->stage == 1) || (t->stage == 2);        /* flags are not stuffed */
    if(data && b)
    {
        if(++t->ones == 5) t->stuffed = true;
    }
    else
        t->ones = 0;
    *bit = b;
    return true;
}

int afsk_nextTone(afsk_tx_t *t)
{
    uint8_t bit;
    if(!nextBit(t, &bit)) { t->stage = 4; return -1; }
    if(bit == 0) t->tone = !t->tone;                       /* NRZI: 0 = change */
    return t->tone ? 1 : 0;
}

int afsk_fill(afsk_tx_t *t, int16_t *buf, int n)
{
    int i = 0;
    for(; i < n; i++)
    {
        if(t->bitAcc >= t->rate)
        {
            uint8_t bit;
            t->bitAcc -= t->rate;
            if(!nextBit(t, &bit)) { t->stage = 4; break; }
            if(bit == 0) t->tone = !t->tone;               /* NRZI: 0 = change */
        }
        t->bitAcc += 1200;

        uint32_t idx  = t->phase >> 26;
        int32_t  frac = (int32_t) ((t->phase >> 18) & 0xFF);
        int32_t  a = sine64[idx], b = sine64[(idx + 1) & 63];
        int32_t  s = a + (((b - a) * frac) >> 8);
        buf[i] = (int16_t) ((s * (t->tone ? t->ampSpace : t->ampMark)) >> 15);
        t->phase += t->tone ? t->incSpace : t->incMark;
    }
    int done = i;
    for(; i < n; i++) buf[i] = 0;
    return done;
}

void afsk_tone(uint32_t *phase, uint32_t freq, uint32_t rate, int16_t amp,
               int16_t *buf, int n)
{
    uint32_t inc = (uint32_t) ((((uint64_t) freq) << 32) / rate);
    uint32_t ph  = *phase;
    for(int i = 0; i < n; i++)
    {
        uint32_t idx  = ph >> 26;
        int32_t  frac = (int32_t) ((ph >> 18) & 0xFF);
        int32_t  a = sine64[idx], b = sine64[(idx + 1) & 63];
        int32_t  s = a + (((b - a) * frac) >> 8);
        buf[i] = (int16_t) ((s * amp) >> 15);
        ph += inc;
    }
    *phase = ph;
}

/*
 * DTMF: the two tones of a digit summed, n samples. The high group is sent
 * about 2 dB above the low one ("twist", as every telephone does), and the
 * sum is kept under the peak amplitude asked for: low at 0.46 amp, high at
 * 0.58 amp. The two phases keep the pair continuous from one block to the
 * next.
 */
void afsk_tone2(uint32_t *ph1, uint32_t *ph2, uint32_t f1, uint32_t f2,
                uint32_t rate, int16_t amp, int16_t *buf, int n)
{
    uint32_t i1 = (uint32_t) ((((uint64_t) f1) << 32) / rate);
    uint32_t i2 = (uint32_t) ((((uint64_t) f2) << 32) / rate);
    uint32_t p1 = *ph1, p2 = *ph2;
    int32_t  a1 = ((int32_t) amp * 15073) >> 15;        /* 0.46 */
    int32_t  a2 = ((int32_t) amp * 19005) >> 15;        /* 0.58 */
    for(int i = 0; i < n; i++)
    {
        uint32_t x = p1 >> 26;
        int32_t  u = sine64[x], v = sine64[(x + 1) & 63];
        int32_t  s1 = u + (((v - u) * (int32_t) ((p1 >> 18) & 0xFF)) >> 8);
        x = p2 >> 26;
        u = sine64[x]; v = sine64[(x + 1) & 63];
        int32_t  s2 = u + (((v - u) * (int32_t) ((p2 >> 18) & 0xFF)) >> 8);
        int32_t  s  = ((s1 * a1) >> 15) + ((s2 * a2) >> 15);
        if(s >  32767) s =  32767;
        if(s < -32768) s = -32768;
        buf[i] = (int16_t) s;
        p1 += i1;
        p2 += i2;
    }
    *ph1 = p1;
    *ph2 = p2;
}

/*
 * The tone pair of a DTMF digit ('0'..'9', '*', '#', 'A'..'D'): false when
 * the character is not one of them.
 */
bool dtmf_pair(char c, uint16_t *low, uint16_t *high)
{
    static const uint16_t lo[4] = { 697, 770, 852, 941 };
    static const uint16_t hi[4] = { 1209, 1336, 1477, 1633 };
    static const char     map[4][4] =
    {
        { '1', '2', '3', 'A' },
        { '4', '5', '6', 'B' },
        { '7', '8', '9', 'C' },
        { '*', '0', '#', 'D' },
    };
    for(int r = 0; r < 4; r++)
        for(int k = 0; k < 4; k++)
            if(map[r][k] == c)
            {
                *low  = lo[r];
                *high = hi[k];
                return true;
            }
    return false;
}
