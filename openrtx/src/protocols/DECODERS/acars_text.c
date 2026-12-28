/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * acars_text.c -- what an ACARS block says, in words: the name of its label,
 * the airline of the flight, and the common layouts of its text (beacon of a
 * ground station, link report, out / off / on / in, position report of the
 * flight computer, ADS-C) with the distance and bearing of a position.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "protocols/DECODERS/declog.h"
#include "protocols/DECODERS/aprs_parse.h"

/* ------------------------------------------------------------------------
 * Plain words (user's request, 2026-12-28: "more of the message in clear,
 * there are often only figures; distance and bearing when a block holds a
 * position"). Tables in flash, nothing kept in RAM.
 *
 * The labels are those of ARINC 620; the layouts read below (squitter,
 * media advisory, OOOI, the "POS" report of the on-board computer, ADS-C)
 * are the common ones, each checked on its shape before a word is shown:
 * a text that does not fit is left as received.
 * --------------------------------------------------------------------- */

const char *acars_labelName(const char *l)
{
    static const struct { char l[3]; const char *n; } t[] =
    {
        {"SQ", "station beacon"},  {"Q0", "link test"},      {"_d", "no text"},
        {"_j", "no text"},         {"SA", "link report"},    {":;", "frequency change"},
        {"H1", "on-board computer"}, {"H2", "weather report"}, {"HX", "undelivered"},
        {"5Z", "airline message"}, {"5U", "weather request"}, {"5D", "ATIS request"},
        {"5R", "position"},        {"57", "position"},       {"5Y", "new arrival time"},
        {"51", "time request"},    {"52", "time"},           {"54", "voice call"},
        {"7A", "engine data"},     {"7B", "engine data"},    {"80", "position"},
        {"Q1", "departure/arrival"}, {"Q2", "arrival time"}, {"Q3", "clock update"},
        {"Q4", "voice busy"},      {"Q5", "uplink refused"}, {"Q6", "voice to data"},
        {"Q7", "delay"},           {"QX", "intercept"},
        {"QA", "left the gate"},   {"QB", "took off"},       {"QC", "landed"},
        {"QD", "at the gate"},     {"QE", "left the gate"},  {"QF", "took off"},
        {"QG", "out, came back"},  {"QH", "left the gate"},  {"QK", "landed"},
        {"QL", "arrived"},         {"QM", "arrived"},        {"QN", "diversion"},
        {"QP", "left the gate"},   {"QQ", "took off"},       {"QR", "landed"},
        {"QS", "at the gate"},     {"QT", "out, came back"},
        {"A1", "ocean clearance"}, {"A3", "dep. clearance"}, {"A4", "clearance ack"},
        {"A5", "position request"}, {"A6", "ADS-C request"}, {"A7", "text from ATC"},
        {"A8", "departure slot"},  {"A9", "ATIS"},           {"A0", "ATIS notice"},
        {"AA", "ATC message"},     {"AB", "airport weather"},
        {"B1", "ocean clr request"}, {"B2", "ocean clr readback"}, {"B3", "dep. clr request"},
        {"B4", "clearance ack"},   {"B5", "position"},       {"B6", "ADS-C position"},
        {"B7", "text to ATC"},     {"B8", "slot request"},   {"B9", "ATIS request"},
        {"B0", "ATIS notice"},     {"BA", "ATC message"},    {"BB", "weather request"},
        {"C0", "to the printer"},  {"C1", "to the printer"}, {"C2", "to the printer"},
        {"C3", "to the printer"},  {"RA", "command"},        {"RB", "command reply"},
    };
    for(size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if((t[i].l[0] == l[0]) && (t[i].l[1] == l[1])) return t[i].n;
    return NULL;
}

/* the airline of a flight number, by its two IATA characters */
const char *acars_airlineName(const char *f)
{
    static const struct { char c[3]; const char *n; } t[] =
    {
        {"AF", "Air France"},   {"A5", "HOP!"},          {"TO", "Transavia"},    {"HV", "Transavia"},
        {"U2", "easyJet"},      {"EC", "easyJet"},       {"DS", "easyJet"},      {"FR", "Ryanair"},
        {"LH", "Lufthansa"},    {"BA", "British Airways"}, {"KL", "KLM"},        {"IB", "Iberia"},
        {"VY", "Vueling"},      {"LX", "Swiss"},         {"OS", "Austrian"},     {"SN", "Brussels Airl."},
        {"AZ", "ITA Airways"},  {"TP", "TAP Portugal"},  {"EI", "Aer Lingus"},   {"SK", "SAS"},
        {"AY", "Finnair"},      {"LO", "LOT"},           {"TK", "Turkish"},      {"EK", "Emirates"},
        {"QR", "Qatar Airways"}, {"EY", "Etihad"},       {"DL", "Delta"},        {"AA", "American"},
        {"UA", "United"},       {"AC", "Air Canada"},    {"W6", "Wizz Air"},     {"EW", "Eurowings"},
        {"DY", "Norwegian"},    {"D8", "Norwegian"},     {"LG", "Luxair"},       {"V7", "Volotea"},
        {"XK", "Air Corsica"},  {"SS", "Corsair"},       {"BF", "French bee"},   {"TX", "Air Caraibes"},
        {"AT", "Royal Air Maroc"}, {"AH", "Air Algerie"}, {"TU", "Tunisair"},    {"SV", "Saudia"},
        {"CX", "Cathay Pacific"}, {"SQ", "Singapore"},   {"QF", "Qantas"},       {"FX", "FedEx"},
        {"5X", "UPS"},          {"QY", "DHL"},           {"CV", "Cargolux"},     {"UX", "Air Europa"},
        {"A3", "Aegean"},       {"RO", "Tarom"},         {"JU", "Air Serbia"},   {"FI", "Icelandair"},
        {"LS", "Jet2"},         {"BY", "TUI"},           {"X3", "TUIfly"},       {"DE", "Condor"},
        {"ET", "Ethiopian"},    {"MS", "Egyptair"},      {"ME", "MEA"},          {"LY", "El Al"},
        {"CA", "Air China"},    {"MU", "China Eastern"}, {"CZ", "China Southern"}, {"JL", "Japan Airlines"},
        {"NH", "ANA"},          {"KE", "Korean Air"},    {"AI", "Air India"},    {"3V", "ASL Belgium"},
        {"5O", "ASL France"},
    };
    for(size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if((t[i].c[0] == f[0]) && (t[i].c[1] == f[1])) return t[i].n;
    return NULL;
}

static bool isDig(char c)   { return (c >= '0') && (c <= '9'); }
static bool isUp(char c)    { return (c >= 'A') && (c <= 'Z'); }

/* n digits at s as a number, -1 when one of them is not a digit */
static int32_t numN(const char *s, int n)
{
    int32_t v = 0;
    for(int i = 0; i < n; i++)
    {
        if(!isDig(s[i])) return -1;
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

/* the position line, and the distance and bearing from the radio */
static void addPos(declog_entry_t *e, int32_t lat_e5, int32_t lon_e5)
{
    char la[16], lo[16];
    declog_fmtDeg(la, sizeof(la), lat_e5);
    declog_fmtDeg(lo, sizeof(lo), lon_e5);
    declog_add(e, DL_POS, "%s %s", la, lo);

    int32_t  hla, hlo;
    uint32_t dm;
    uint16_t brg;
    if(declog_herePos(&hla, &hlo) && aprs_geo(hla, hlo, lat_e5, lon_e5, &dm, &brg))
    {
        e->hasGeo = 1;
        e->dist_m = dm;
        e->brg    = brg;
    }
}

/*
 * One half of a position, s after its N / S / E / W: degrees and minutes
 * glued (DDMM, DDMMd, DDMMdd, with or without a dot before the decimals of
 * the minutes) or decimal degrees ("49.123"). degDig: digits of the degrees
 * when the number has no dot (0: 2 for a latitude). Returns the characters
 * read, 0 when this is not a coordinate; *minDec: decimals of the minutes
 * read without a dot, the longitude that follows has the same.
 */
static int coordHalf(const char *s, bool lon, int8_t *minDec, int32_t *e5)
{
    int i = 0;
    while((s[i] == ' ') && (i < 2)) i++;
    int nd = 0;
    while(isDig(s[i + nd]) && (nd < 8)) nd++;
    if(nd == 0) return 0;
    int32_t ip = numN(&s[i], nd);
    int j = i + nd, nf = 0;
    int32_t fp = 0, fs = 1;
    if((s[j] == '.') && isDig(s[j + 1]))
    {
        j++;
        while(isDig(s[j]))
        {
            if(nf < 4) { fp = fp * 10 + (s[j] - '0'); fs *= 10; nf++; }
            j++;
        }
    }
    int dd = lon ? 3 : 2;
    int32_t deg, min_e4;                   /* minutes in 1e-4 */
    if((nf > 0) && (nd <= dd))             /* decimal degrees */
    {
        deg    = ip;
        min_e4 = (int32_t) (((int64_t) fp * 600000) / fs);
        *minDec = -1;
    }
    else if(nf > 0)                        /* DDMM.d */
    {
        if((nd != dd + 2) && !(lon && (nd == dd + 1))) return 0;
        deg    = ip / 100;
        min_e4 = (ip % 100) * 10000 + (fp * 10000) / fs;
        *minDec = -1;
    }
    else                                   /* DDMM, DDMMd, DDMMdd */
    {
        int k;
        if(!lon)
        {
            k = nd - 4;
            if((k < 0) || (k > 2)) return 0;
            *minDec = (int8_t) k;
        }
        else
        {
            /* same decimals as the latitude; two or three digits of degrees */
            k = (*minDec >= 0) ? *minDec : nd - 5;
            if((k < 0) || (k > 2) || ((nd - 2 - k) < 2) || ((nd - 2 - k) > 3)) return 0;
        }
        int32_t p = (k == 0) ? 1 : (k == 1) ? 10 : 100;
        deg    = ip / (100 * p);
        min_e4 = (ip % (100 * p)) * (10000 / p);
    }
    if((min_e4 >= 600000) || (deg > (lon ? 180 : 90))) return 0;
    *e5 = deg * 100000 + (int32_t) (((int64_t) min_e4 * 10) / 60);
    return j;
}

/* the first position written in the text: N or S and its number, then E or
 * W and its number, a space, a comma or a slash between the two at most.
 * Returns the text after it, NULL when there is none. */
static const char *findPos(const char *t, int32_t *lat, int32_t *lon)
{
    for(const char *p = t; *p != '\0'; p++)
    {
        if((*p != 'N') && (*p != 'S')) continue;
        int8_t md = 0;
        int n = coordHalf(p + 1, false, &md, lat);
        if(n == 0) continue;
        const char *q = p + 1 + n;
        for(int k = 0; (k < 2) && ((*q == ' ') || (*q == ',') || (*q == '/')); k++) q++;
        if((*q != 'E') && (*q != 'W')) continue;
        int m = coordHalf(q + 1, true, &md, lon);
        if(m == 0) continue;
        if(*p == 'S') *lat = -*lat;
        if(*q == 'W') *lon = -*lon;
        return q + 1 + m;
    }
    return NULL;
}

/* the field after a comma: its length (up to the next comma or the end) */
static int field(const char **p)
{
    if(**p != ',') return -1;
    (*p)++;
    int n = 0;
    while(((*p)[n] != '\0') && ((*p)[n] != ',')) n++;
    return n;
}

/*
 * What follows the position in the report of the flight computer ("POS"):
 * ,waypoint,time over it,flight level,next waypoint,time there,the one
 * after,temperature,wind -- as in POSN38338W076584,COLIN,182020,350,CCV,
 * 183124,SBY,M48,29834. Shown as far as the fields have that shape.
 */
static void posFields(declog_entry_t *e, const char *p)
{
    const char *w = p;  int nw = field(&w);
    if((nw < 2) || (nw > 7)) return;
    const char *tm = w + nw;  int nt = field(&tm);
    if(((nt != 6) && (nt != 4)) || (numN(tm, 4) < 0)) return;
    const char *fl = tm + nt;  int nf = field(&fl);
    if((nf < 2) || (nf > 3) || (numN(fl, nf) < 0)) return;
    declog_add(e, DL_ALT, "FL%.*s  %.*s %.2s:%.2s", nf, fl, nw, w, tm, tm + 2);

    const char *nx = fl + nf;  int nn = field(&nx);
    if((nn < 2) || (nn > 7)) return;
    const char *et = nx + nn;  int ne = field(&et);
    if(((ne != 6) && (ne != 4)) || (numN(et, 4) < 0)) return;
    declog_add(e, DL_MOVE, "next %.*s %.2s:%.2s", nn, nx, et, et + 2);

    const char *n2 = et + ne;  int n2n = field(&n2);
    if(n2n < 0) return;
    const char *tp = n2 + n2n;  int ntp = field(&tp);
    if((ntp < 2) || (ntp > 3) || ((tp[0] != 'M') && (tp[0] != 'P')) || (numN(tp + 1, ntp - 1) < 0)) return;
    const char *wd = tp + ntp;  int nwd = field(&wd);
    if((nwd < 5) || (nwd > 6) || (numN(wd, nwd) < 0)) return;
    declog_add(e, DL_METEO, "%s%ldC wind %.3s/%ldkt", (tp[0] == 'M') ? "-" : "+",
               (long) numN(tp + 1, ntp - 1), wd, (long) numN(wd + 3, nwd - 3));
}

/* beacon of a ground station: 02XS CDG LFPG 04901N 00232E V136975 /... --
 * network, the airport by its two codes, where the station is, and the
 * frequency of its VDL mode 2 */
static bool explainSquitter(declog_entry_t *e, const char *t)
{
    if((strlen(t) < 23) || (t[0] != '0') || (t[1] != '2') || (t[2] != 'X')) return false;
    for(int i = 4; i < 11; i++) if(!isUp(t[i])) return false;
    int32_t la = numN(&t[11], 5), lo = numN(&t[17], 5);
    if((la < 0) || (lo < 0) || ((la % 100) >= 60) || ((lo % 100) >= 60)) return false;
    if(((t[16] != 'N') && (t[16] != 'S')) || ((t[22] != 'E') && (t[22] != 'W'))) return false;
    int32_t lat = (la / 100) * 100000 + ((la % 100) * 100000) / 60;
    int32_t lon = (lo / 100) * 100000 + ((lo % 100) * 100000) / 60;
    declog_add(e, DL_INFO, "%.3s %.4s  %s", &t[4], &t[7],
               (t[3] == 'S') ? "SITA" : (t[3] == 'A') ? "ARINC" : "");
    addPos(e, (t[16] == 'S') ? -lat : lat, (t[22] == 'W') ? -lon : lon);
    if((t[23] == 'V') && (numN(&t[24], 6) > 0))
        declog_add(e, DL_DIM, "VDL2 %.3s.%.3s MHz", &t[24], &t[27]);
    return true;
}

static const char *mediaName(char c)
{
    switch(c)
    {
        case 'V': return "VHF";
        case '2': return "VDL2";
        case 'S': return "SAT";
        case 'H': return "HF";
        case 'I': return "Iridium";
        case 'X': return "Inmarsat";
        default:  return NULL;
    }
}

/* link report of the aircraft: 0 E V 123456 VS -- a link came up (E) or
 * was lost (L), which one, when, and those it has now */
static bool explainMedia(declog_entry_t *e, const char *t)
{
    if((strlen(t) < 9) || (t[0] != '0') || ((t[1] != 'E') && (t[1] != 'L'))) return false;
    const char *m = mediaName(t[2]);
    if((m == NULL) || (numN(&t[3], 6) < 0)) return false;
    declog_add(e, DL_INFO, "%s link %s %.2s:%.2s", m, (t[1] == 'E') ? "up" : "lost", &t[3], &t[5]);
    char l[DECLOG_CHARS];
    int k = snprintf(l, sizeof(l), "now:");
    for(const char *p = &t[9]; (*p != '\0') && (*p != '/') && (k < (int) sizeof(l) - 9); p++)
    {
        const char *n = mediaName(*p);
        if(n != NULL) k += snprintf(&l[k], sizeof(l) - (size_t) k, " %s", n);
    }
    if(k > 4) declog_add(e, DL_DIM, "%s", l);
    return true;
}

/* out / off / on / in: the airport, the time, and the other airport when
 * the block ends on one (LFPG1234...KJFK) */
static bool explainOooi(declog_entry_t *e, const char *t, const char *what)
{
    for(int i = 0; i < 4; i++) if(!isUp(t[i])) return false;
    int32_t hm = numN(&t[4], 4);
    if((hm < 0) || ((hm / 100) > 23) || ((hm % 100) > 59)) return false;
    declog_add(e, DL_INFO, "%s %.4s %.2s:%.2s", what, t, &t[4], &t[6]);
    size_t n = strlen(t);
    if(n >= 12)
    {
        const char *d = &t[n - 4];
        if(isUp(d[0]) && isUp(d[1]) && isUp(d[2]) && isUp(d[3]) && !isUp(d[-1]) &&
           (strncmp(d, t, 4) != 0))
            declog_add(e, DL_INFO, "to %.4s", d);
    }
    return true;
}

static int hexv(char c)
{
    if(isDig(c)) return c - '0';
    if((c >= 'A') && (c <= 'F')) return c - 'A' + 10;
    return -1;
}

/* ADS-C, the position the aircraft reports by contract to the control
 * centre: ".ADS" and the registration (7, dots ahead of a short one), then the report in hexadecimal.
 * A basic report (tag 7, 9, 10, 18, 19 or 20) starts with the latitude and
 * the longitude on 21 bits each (180 degrees / 2^20 a step) and the altitude
 * on 16 (4 ft a step). */
static bool explainAdsc(declog_entry_t *e, const char *t)
{
    const char *p = strstr(t, ".ADS");
    if((p == NULL) || (strlen(p) < 4 + 7 + 22)) return false;
    p += 11;
    uint8_t b[9];
    for(int i = 0; i < 9; i++)
    {
        int h = hexv(p[2 * i]), l = hexv(p[2 * i + 1]);
        if((h < 0) || (l < 0)) return false;
        b[i] = (uint8_t) ((h << 4) | l);
    }
    if((b[0] != 7) && (b[0] != 9) && (b[0] != 10) && (b[0] != 18) && (b[0] != 19) && (b[0] != 20))
        return false;
    int32_t la = ((int32_t) b[1] << 13) | ((int32_t) b[2] << 5) | (b[3] >> 3);
    int32_t lo = ((int32_t) (b[3] & 7) << 18) | ((int32_t) b[4] << 10) | ((int32_t) b[5] << 2) | (b[6] >> 6);
    int32_t al = ((int32_t) (b[6] & 0x3F) << 10) | ((int32_t) b[7] << 2) | (b[8] >> 6);
    if(la & 0x100000) la -= 0x200000;
    if(lo & 0x100000) lo -= 0x200000;
    if(al & 0x8000)   al -= 0x10000;
    int32_t lat = (int32_t) (((int64_t) la * 18000000) / 1048576);
    int32_t lon = (int32_t) (((int64_t) lo * 18000000) / 1048576);
    if((lat > 9000000) || (lat < -9000000)) return false;
    addPos(e, lat, lon);
    if((al > -500) && (al < 15000)) declog_add(e, DL_ALT, "alt %ld ft", (long) al * 4);
    return true;
}

/* the unit of the aircraft that wrote a message of the on-board computer:
 * "#" and two characters ahead of the text */
static const char *unitName(const char *t)
{
    if((t[0] == '-') && (t[1] == ' ')) t += 2;
    if((t[0] != '#') || (t[1] == '\0') || (t[2] == '\0')) return NULL;
    if(t[1] == 'M')                         return "flight computer (FMS)";
    if((t[1] == 'D') && (t[2] == 'F'))      return "flight data";
    if((t[1] == 'C') && (t[2] == 'F'))      return "maintenance";
    if((t[1] == 'E') && (t[2] == 'C'))      return "engine monitor";
    if((t[1] == 'E') && (t[2] == 'I'))      return "engine monitor";
    if((t[1] == 'H') && (t[2] == 'D'))      return "HF radio";
    if((t[1] == 'S') && (t[2] == 'D'))      return "satcom";
    return NULL;
}

/* what the text says, in words, ahead of the text itself; true when the
 * words say all of it and the text need not be shown as well */
bool acars_explain(declog_entry_t *e, const char *label, const char *text)
{
    if(text[0] == '\0') return false;
    if((label[0] == 'S') && (label[1] == 'Q') && explainSquitter(e, text)) return true;
    if((label[0] == 'S') && (label[1] == 'A') && explainMedia(e, text))    return true;
    if((label[0] == 'Q') && (label[1] >= 'A') && (label[1] <= 'T'))
    {
        const char *w = acars_labelName(label);
        if((w != NULL) && explainOooi(e, text, w)) return false;
    }
    /* frequency to go to: six digits */
    if((((label[0] == ':') && (label[1] == ';')) || ((label[0] == '5') && (label[1] == '4'))) &&
       (numN(text, 6) >= 108000) && (numN(text, 6) < 137000))
    {
        declog_add(e, DL_INFO, "go to %.3s.%.3s MHz", text, text + 3);
        return true;
    }
    if((label[0] == 'H') && (label[1] == '1'))
    {
        const char *u = unitName(text);
        if(u != NULL) declog_add(e, DL_DIM, "%s", u);
    }
    if(explainAdsc(e, text)) return true;       /* the rest is hexadecimal */

    int32_t lat, lon;
    const char *after = findPos(text, &lat, &lon);
    if(after != NULL)
    {
        addPos(e, lat, lon);
        posFields(e, after);
    }
    return false;
}

