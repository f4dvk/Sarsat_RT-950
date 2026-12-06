/***************************************************************************
 *   Keypad, side keys and tuning knob of the Radtel RT-950 Pro.           *
 *                                                                         *
 *   Matrix of nicAI950 (board.c matrix_key, tried on the radio): four     *
 *   lines PC0..PC3 pulled low one at a time (open drain), four sense      *
 *   inputs PD7..PD4 with pull-up. The keys 1, 4, 7 and * go to ground     *
 *   without a line: they are read with every line released, and taken    *
 *   out of the line readings.                                             *
 *                                                                         *
 *             PD7     PD6     PD5     PD4                                  *
 *     PC0     MENU    ABC     EXIT    V/M                                  *
 *     PC1     3       6       9       #                                    *
 *     PC2     2       5       8       0                                    *
 *     PC3     UP      DOWN    LEFT    RIGHT                                *
 *     ground  1       4       7       *                                    *
 *                                                                         *
 *   Keys as on the RD-55: MENU = ENTER, EXIT = ESC, V/M = F1 (VFO/MR),    *
 *   ABC = F2 (VFO A/B/C), side keys = MONI, F4 and F3. The knob (PB4/PB5,  *
 *   quadrature, four steps a notch) gives one UP or DOWN press a notch.   *
 *                                                                         *
 *   SPDX-License-Identifier: GPL-3.0-or-later                             *
 ***************************************************************************/

#include <interfaces/keyboard.h>
#include <interfaces/delays.h>
#include <peripherals/gpio.h>
#include <hwconfig.h>
#include <pthread.h>

#define LINE_MASK  0x000Fu          /* PC0..PC3 */
#define SENSE_MASK 0x00F0u          /* PD4..PD7 */

/* keys[line][sense], sense 0 = PD7 ... 3 = PD4; line 4 = to ground */
static const keyboard_t keyMap[5][4] =
{
    { KEY_ENTER, KEY_F2,   KEY_ESC,  KEY_F1    },
    { KEY_3,     KEY_6,    KEY_9,    KEY_HASH  },
    { KEY_2,     KEY_5,    KEY_8,    KEY_0     },
    { KEY_UP,    KEY_DOWN, KEY_LEFT, KEY_RIGHT },
    { KEY_1,     KEY_4,    KEY_7,    KEY_STAR  },
};

/* sense bits pulled low, as 4 bits: bit 0 = PD7 ... bit 3 = PD4 */
static uint8_t readSense(void)
{
    uint32_t low = (~GPIOD->IDR) & SENSE_MASK;
    uint8_t  s   = 0;
    for(uint8_t i = 0; i < 4; i++)
        if(low & (1u << (7 - i))) s |= (uint8_t) (1u << i);
    return s;
}

static keyboard_t scanKeys(void)
{
    keyboard_t keys = 0;

    /* every line released: the keys to ground */
    GPIOC->BSRR = LINE_MASK;
    delayUs(25);
    uint8_t ground = readSense();
    for(uint8_t i = 0; i < 4; i++)
        if(ground & (1u << i)) keys |= keyMap[4][i];

    for(uint8_t line = 0; line < 4; line++)
    {
        GPIOC->BRR = (1u << line);
        delayUs(25);
        uint8_t s = readSense() & (uint8_t) ~ground;
        GPIOC->BSRR = (1u << line);

        /* A released line (open drain) only climbs back through a pressed
         * key and the pull-up of its sense input: slowly. Read too early,
         * the key was seen again on the next line (MENU read as MENU + 3:
         * every tile opened the third menu, 2026-12-05). The line is driven
         * high for a moment, then let go, before the next one goes low. */
        gpio_setMode(KBD_LINE_PORT, line, OUTPUT);
        delayUs(5);
        gpio_setMode(KBD_LINE_PORT, line, OPEN_DRAIN);
        for(uint8_t i = 0; i < 4; i++)
            if(s & (1u << i)) keys |= keyMap[line][i];
    }

    if(gpio_readPin(SIDE_KEY1) == 0) keys |= KEY_MONI;
    if(gpio_readPin(SIDE_KEY2) == 0) keys |= KEY_F4;
    if(gpio_readPin(SIDE_KEY3) == 0) keys |= KEY_F3;

    return keys;
}

/*
 * Knob: quadrature decoding polled every 2 ms. Notches waiting to be handed
 * over: each one becomes a press seen by one kbd_getKeys() call, the next
 * call showing it released, so that the user interface counts every notch.
 */
static volatile int8_t knobPending = 0;
static uint8_t         knobPhase   = 0;
static int8_t          knobSteps   = 0;
static bool            knobGap     = false;

static void knobPoll(void)
{
    static const int8_t trans[16] = { 0, -1,  1,  0,  1,  0,  0, -1,
                                     -1,  0,  0,  1,  0,  1, -1,  0 };
    uint8_t ph = (uint8_t) ((GPIOB->IDR >> 4) & 3u);
    knobSteps = (int8_t) (knobSteps + trans[(knobPhase << 2) | ph]);
    knobPhase = ph;

    /* two transitions a notch on this knob (the contacts rest at 00 and 11,
     * measured 2026-12-06): with 4 it took two notches to move once */
    if(knobSteps >= 2)
    {
        knobSteps = 0;
        if(knobPending < 8) knobPending++;
    }
    else if(knobSteps <= -2)
    {
        knobSteps = 0;
        if(knobPending > -8) knobPending--;
    }
}

/*
 * The matrix is scanned 100 times a second by its own thread and the keys
 * seen since the last kbd_getKeys() are kept: the UI reads the keyboard once
 * per frame, a frame can take longer than a short key press.
 */
static volatile keyboard_t keysNow    = 0;
static volatile keyboard_t keysSticky = 0;
static bool                scanRun    = false;

static void *scanThread(void *arg)
{
    (void) arg;
    uint8_t tick = 0;

    while(1)
    {
        __disable_irq();
        knobPoll();
        __enable_irq();

        if(++tick >= 5)
        {
            tick = 0;
            keyboard_t k = scanKeys();
            __disable_irq();
            keysNow     = k;
            keysSticky |= k;
            __enable_irq();
        }
        sleepFor(0u, 2u);
    }

    return NULL;
}

void kbd_init()
{
    if(scanRun) return;

    /* lines: open drain, released; sense, knob and side keys: pull-up */
    GPIOC->BSRR = LINE_MASK;
    for(uint8_t i = 0; i < 4; i++) gpio_setMode(KBD_LINE_PORT, i, OPEN_DRAIN);
    for(uint8_t i = 4; i < 8; i++) gpio_setMode(KBD_SENSE_PORT, i, INPUT_PULL_UP);
    gpio_setMode(ENC_A, INPUT_PULL_UP);
    gpio_setMode(ENC_B, INPUT_PULL_UP);
    gpio_setMode(SIDE_KEY1, INPUT_PULL_UP);
    gpio_setMode(SIDE_KEY2, INPUT_PULL_UP);
    gpio_setMode(SIDE_KEY3, INPUT_PULL_UP);
    knobPhase = (uint8_t) ((GPIOB->IDR >> 4) & 3u);

    pthread_t      thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1024);
    if(pthread_create(&thread, &attr, scanThread, NULL) == 0) scanRun = true;
}

void kbd_terminate()
{

}

/* the knob sends KEY_UP / KEY_DOWN like the arrows: 1 when the latest of
 * them came from the knob, 0 from an arrow. The menus move one row with the
 * arrows and one tile with the knob (ui_v6.c, user 2026-12-06). */
volatile uint8_t rt950_knobLast = 0;

keyboard_t kbd_getKeys()
{
    keyboard_t keys;

    if(scanRun)
    {
        __disable_irq();
        keys       = keysNow | keysSticky;
        keysSticky = 0;
        if(keys & (KEY_UP | KEY_DOWN)) rt950_knobLast = 0;

        if(knobGap)
            knobGap = false;                /* the previous notch released */
        else if(knobPending > 0)
        {
            keys |= KEY_UP;
            knobPending--;
            knobGap = true;
            rt950_knobLast = 1;
        }
        else if(knobPending < 0)
        {
            keys |= KEY_DOWN;
            knobPending++;
            knobGap = true;
            rt950_knobLast = 1;
        }
        __enable_irq();
    }
    else
    {
        keys = scanKeys();
    }

    #ifdef RT950_BOOTLOG
    /* bring-up: every change of the keys on the console */
    static keyboard_t last = 0;
    if(keys != last)
    {
        last = keys;
        rt950_log("RT950 keys %08lX", (unsigned long) keys);
    }
    #endif

    return keys;
}
