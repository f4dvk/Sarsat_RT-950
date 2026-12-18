/*
 * Host test of the DTMF generator of aprs_tx.c (afsk_tone2 / dtmf_pair): the
 * pair of every key, the two tones found again in the samples with a
 * Goertzel, the twist between the groups, and the blocks joined without a
 * jump (the phases are kept).
 *
 *   make test_dtmf && ./test_dtmf
 */
#include "protocols/DECODERS/aprs_tx.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define RATE 28000
#define N    1400                       /* 50 ms */

static int fail = 0;
static void check(const char *what, bool ok)
{
    printf("  %-56s %s\n", what, ok ? "ok" : "FAIL");
    if(!ok) fail++;
}

/* level of frequency f in the n samples, Goertzel */
static double level(const int16_t *b, int n, double f)
{
    double w = 2.0 * M_PI * f / RATE, c = 2.0 * cos(w);
    double s1 = 0, s2 = 0;
    for(int i = 0; i < n; i++)
    {
        double s = b[i] + c * s1 - s2;
        s2 = s1;
        s1 = s;
    }
    return sqrt(s1 * s1 + s2 * s2 - c * s1 * s2) * 2.0 / n;
}

int main(void)
{
    static const char keys[] = "0123456789*#ABCD";
    static const uint16_t wantLo[16] =
        { 941, 697, 697, 697, 770, 770, 770, 852, 852, 852, 941, 941, 697, 770, 852, 941 };
    static const uint16_t wantHi[16] =
        { 1336, 1209, 1336, 1477, 1209, 1336, 1477, 1209, 1336, 1477, 1209, 1477,
          1633, 1633, 1633, 1633 };
    int16_t buf[2 * N];

    bool pairs = true, tones = true, twist = true, clip = true;
    for(int k = 0; keys[k]; k++)
    {
        uint16_t lo = 0, hi = 0;
        if(!dtmf_pair(keys[k], &lo, &hi) || (lo != wantLo[k]) || (hi != wantHi[k]))
        {
            printf("  key %c: %u / %u Hz, expected %u / %u\n", keys[k], lo, hi,
                   wantLo[k], wantHi[k]);
            pairs = false;
            continue;
        }

        uint32_t p1 = 0, p2 = 0;
        afsk_tone2(&p1, &p2, lo, hi, RATE, 19000, buf, N);

        double a = level(buf, N, lo), b = level(buf, N, hi);
        double off = level(buf, N, (lo == 697) ? 852 : 697);    /* a tone not sent */
        if((a < 7000) || (b < 9000) || (off > 1500))
        {
            printf("  key %c: low %.0f, high %.0f, other group %.0f\n", keys[k], a, b, off);
            tones = false;
        }
        /* high group above the low one, about 2 dB */
        double db = 20.0 * log10(b / a);
        if((db < 1.4) || (db > 2.6))
        {
            printf("  key %c: twist %.2f dB\n", keys[k], db);
            twist = false;
        }
        for(int i = 0; i < N; i++)
            if((buf[i] > 20500) || (buf[i] < -20500)) clip = false;
    }
    check("the sixteen keys give the right tone pair", pairs);
    check("both tones in the samples, nothing in the other groups", tones);
    check("high group 2 dB above the low one", twist);
    check("peak kept under the amplitude asked for", clip);
    check("not a DTMF character: refused",
          !dtmf_pair('Z', &(uint16_t){0}, &(uint16_t){0}) &&
          !dtmf_pair(' ', &(uint16_t){0}, &(uint16_t){0}));

    /* two blocks in a row: the phases keep the pair going, no jump at the
     * joint (the sample step stays that of 697 + 1209 Hz at 19000 peak) */
    uint32_t p1 = 0, p2 = 0;
    afsk_tone2(&p1, &p2, 697, 1209, RATE, 19000, buf, N);
    afsk_tone2(&p1, &p2, 697, 1209, RATE, 19000, buf + N, N);
    int maxStep = 0;
    for(int i = 1; i < 2 * N; i++)
    {
        int d = buf[i] - buf[i - 1];
        if(d < 0) d = -d;
        if(d > maxStep) maxStep = d;
    }
    int joint = buf[N] - buf[N - 1];
    if(joint < 0) joint = -joint;
    check("blocks joined without a jump", joint <= maxStep);
    check("the whole two blocks hold the tones",
          (level(buf, 2 * N, 697) > 7000) && (level(buf, 2 * N, 1209) > 9000));

    printf("%s\n", fail ? "FAIL" : "PASS");
    return fail;
}
