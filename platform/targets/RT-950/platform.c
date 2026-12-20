/***************************************************************************
 *   Radtel RT-950 Pro platform support.                                   *
 *                                                                         *
 *   SPDX-License-Identifier: GPL-3.0-or-later                             *
 ***************************************************************************/

#include <interfaces/audio.h>
#include <interfaces/platform.h>
#include <interfaces/nvmem.h>
#include <peripherals/gpio.h>
#include <hwconfig.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include "drivers/NVM/nvmem_RD55.h"

void rd55_consoleLine(const char *line);

/* one line on the console, at start-up (RT950_BOOTLOG) */
void rt950_log(const char *fmt, ...)
{
    #ifdef RT950_BOOTLOG
    char line[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    rd55_consoleLine(line);
    #else
    (void) fmt;
    #endif
}

/* waits for bits of a register, gives up after `n` polls: no peripheral may
 * hang the start-up (the screen stays black otherwise) */
static bool waitSet(volatile uint32_t *r, uint32_t bits, uint32_t n)
{
    while(n-- > 0) if(*r & bits) return true;
    return false;
}

static bool waitClear(volatile uint32_t *r, uint32_t bits, uint32_t n)
{
    while(n-- > 0) if((*r & bits) == 0) return true;
    return false;
}

static pthread_mutex_t adcMutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * Bands of the user interface (frequency entry and steps): BK4829 chip A
 * below 280 MHz (air band in AM from 108 MHz, 2 m), chip B above (70 cm, and
 * the ISM bands for the decoders).
 */
static hwInfo_t hwInfo =
{
    .vhf_maxFreq = 280,
    .vhf_minFreq = 18,
    .vhf_band    = 1,
    .uhf_maxFreq = 660,
    .uhf_minFreq = 280,
    .uhf_band    = 1,
    .hw_version  = 0,
    .flags       = 0,
    .name        = "RT-950"
};

/* One conversion of the given ADC1 channel, 12 bit, started by the software
 * trigger; 0 if it does not complete */
static uint16_t adcRead(uint8_t channel)
{
    pthread_mutex_lock(&adcMutex);
    ADC1->SQR3 = channel;
    ADC1->SR   = 0;
    ADC1->CR2  = ADC_CR2_ADON | ADC_CR2_SWTRIG | ADC_CR2_SWSTART;
    uint16_t value = 0;
    if(waitSet(&ADC1->SR, 2u, 200000u)) value = ADC1->DR & 0xFFF;
    pthread_mutex_unlock(&adcMutex);

    return value;
}

/*
 * Power. The bootloader, then this firmware, hold the supply on with PA11
 * (POWER_LATCH); the power switch (PE0, low = on) is only read: the radio
 * stays on until the software lets PA11 go. The normal way is OpenRTX's
 * (platform_pwrButtonStatus, settings saved, platform_terminate). This guard
 * is the safety net, independent of the rest of the firmware: TIM7 at 20 Hz,
 * started by the BSP before the kernel, lets the supply go when the switch
 * has been off for 3 s, whatever the firmware is doing (a hang at start-up
 * left the radio on with the switch off: battery out, 2026-12-05).
 */
#define GUARD_HZ        20u
#define GUARD_OFF_TICKS (3u * GUARD_HZ)

static volatile uint8_t guardOff = 0;

void TIM7_IRQHandler(void) __asm__("_Z15TIM7_IRQHandlerv");

void __attribute__((used)) TIM7_IRQHandler(void)
{
    TIM7->SR = 0;
    if((GPIOE->IDR & 1u) == 0)          /* PE0 low: switch on */
    {
        guardOff = 0;
        return;
    }
    if(guardOff < GUARD_OFF_TICKS)
    {
        guardOff++;
        return;
    }
    /* switch off for 3 s: amplifier, PA power, then the supply */
    GPIOE->BRR   = 1u << 4;             /* speaker amplifier off */
    DAC->DHR12R2 = 0;                   /* PA power: none */
    GPIOA->BRR   = 1u << 11;            /* supply latch released */
}

/* Called by IRQbspInit(), interrupts still off: runs from the start of the
 * kernel on */
void rt950_powerGuardStart(void)
{
    gpio_setMode(POWER_SW, INPUT_PULL_UP);
    RCC->APB1ENR |= RCC_APB1ENR_TIM7EN;
    __DSB();
    TIM7->CR1  = 0;
    TIM7->PSC  = (uint16_t) (SystemCoreClock / 100000u - 1u);   /* 100 kHz */
    TIM7->ARR  = (uint16_t) (100000u / GUARD_HZ - 1u);
    TIM7->CNT  = 0;
    TIM7->EGR  = 1;
    TIM7->SR   = 0;
    TIM7->DIER = 1;
    NVIC_SetPriority(TIM7_IRQn, 2);
    NVIC_ClearPendingIRQ(TIM7_IRQn);
    NVIC_EnableIRQ(TIM7_IRQn);
    TIM7->CR1  = 1;
}

static void out(GPIO_TypeDef *p, uint8_t pin, bool high)
{
    if(high) gpio_setPin(p, pin);
    else     gpio_clearPin(p, pin);
    gpio_setMode(p, pin, OUTPUT);
}

/*
 * RAM size of the AT32F403A: 96 KB by default, 224 KB when bit 0 of the
 * option byte EOPB0 (user system data, 0x1FFFF810) is 0. The user system
 * data are a block of option bytes erased as a whole; each byte is stored
 * with its complement, written by the hardware. Procedure of the Artery
 * library (flash_user_system_data_erase / _program): unlock, erase, write
 * the access protection byte back (0xA5 = no protection: left erased, the
 * flash would be read-protected), then the other bytes.
 *
 * rt950_ramReport(): what the chip holds, on the console.
 * rt950_ramSet224(): switches to 224 KB and restarts; refuses when the
 * access protection is on. Every byte that held a valid value is written
 * back as it was.
 */
#define FLS(o)      (*(volatile uint32_t *) (0x40022000u + (o)))
#define FLS_UNLOCK  FLS(0x04)
#define FLS_USDUNL  FLS(0x08)
#define FLS_STS     FLS(0x0C)
#define FLS_CTRL    FLS(0x10)
#define FLS_USD     FLS(0x1C)
#define USDW(i)     (*(volatile uint16_t *) (0x1FFFF800u + 2u * (i)))
#define USD_EOPB0   8                   /* word index of EOPB0 */

static bool usdValid(uint16_t w) { return (uint8_t) (w >> 8) == (uint8_t) ~(uint8_t) w; }

bool rt950_ram224(void)
{
    uint16_t e = USDW(USD_EOPB0);
    return usdValid(e) && ((e & 1u) == 0);
}

void rt950_ramReport(void)
{
    rt950_log("RT950 USD: %04X %04X %04X %04X  %04X %04X %04X %04X", USDW(0), USDW(1),
              USDW(2), USDW(3), USDW(4), USDW(5), USDW(6), USDW(7));
    rt950_log("RT950 USD: %04X %04X %04X %04X  %04X %04X %04X %04X", USDW(8), USDW(9),
              USDW(10), USDW(11), USDW(12), USDW(13), USDW(14), USDW(15));
    rt950_log("RT950 USD: reg %08lX (FAP %s), RAM %s", (unsigned long) FLS_USD,
              (FLS_USD & 2u) ? "ON" : "off", rt950_ram224() ? "224 KB" : "96 KB");
}

static bool flsWait(void)
{
    for(uint32_t t = 0; t < 40000000u; t++)
        if((FLS_STS & 1u) == 0) return (FLS_STS & 0x14u) == 0;     /* no PRGMERR / EPPERR */
    return false;
}

static bool usdProgram(uint8_t index, uint8_t value)
{
    FLS_CTRL |= (1u << 4);                          /* USDPRGM */
    USDW(index) = value;
    bool ok = flsWait();
    FLS_CTRL &= ~(1u << 4);
    return ok;
}

void rt950_ramSet224(void)
{
    if(rt950_ram224()) return;

    /*
     * Access protection (FAP). On the user's radio it is ON: Radtel locked
     * the chip (FAP word 0xFFFF, 2026-12-05). In that state the user system
     * data may be erased and written again, the protection staying on, but
     * the FAP byte must NEVER be written: writing 0xA5 lifts the protection
     * by erasing the whole flash, bootloader included. The Artery library
     * does the same (flash_user_system_data_erase leaves FAP alone when the
     * protection is on). FAP is only written back when it was off.
     */
    bool fapOn = (FLS_USD & 2u) != 0;

    /* the bytes to write back: every valid one except FAP (index 0, written
     * as 0xA5) and EOPB0 */
    uint8_t  val[16];
    uint16_t keep = 0;
    for(uint8_t i = 1; i < 16; i++)
    {
        uint16_t w = USDW(i);
        if((i != USD_EOPB0) && usdValid(w) && (w != 0x00FFu))
        {
            val[i] = (uint8_t) w;
            keep  |= (uint16_t) (1u << i);
        }
    }

    __disable_irq();
    FLS_UNLOCK = 0x45670123u; FLS_UNLOCK = 0xCDEF89ABu;
    FLS_USDUNL = 0x45670123u; FLS_USDUNL = 0xCDEF89ABu;
    for(uint32_t t = 0; (t < 1000000u) && !(FLS_CTRL & (1u << 9)); t++) ;
    bool ok = (FLS_CTRL & (1u << 9)) != 0;
    if(ok)
    {
        FLS_CTRL |= (1u << 5);                      /* USDERS */
        FLS_CTRL |= (1u << 6);                      /* ERSTR  */
        ok = flsWait();
        FLS_CTRL &= ~(1u << 5);
        /* access protection: off again first of all if it was off; never
         * touched if it was on (see above) */
        if(!fapOn) ok = usdProgram(0, 0xA5) && ok;
        for(uint8_t i = 1; i < 16; i++)
            if(keep & (1u << i)) ok = usdProgram(i, val[i]) && ok;
        ok = usdProgram(USD_EOPB0, 0xFE) && ok;
    }
    __enable_irq();

    rt950_log("RT950 USD: written, %s; restarting", ok ? "ok" : "ERROR");
    for(volatile uint32_t i = 0; i < 2000000u; i++) ;
    while((UART4->SR & (1u << 6)) == 0) ;
    NVIC_SystemReset();                             /* the option bytes load at reset */
}

/*
 * First start on a radio still in its 96 KB mode (a new one). The image no
 * longer fits in 96 KB (.data and .bss go past 0x20018000, the decoders run
 * from the RAM): nothing of the C runtime may be used there. Called first of
 * all by Reset_Handler, on the main stack at the bottom of the RAM, with the
 * internal oscillator the chip starts on: it uses its own stack only, writes
 * EOPB0 as rt950_ramSet224() does (same rule for the access protection) and
 * restarts. If the write does not hold, it stops there rather than trying
 * again at every start: the radio is then put back in UPDATE mode (two lower
 * side keys at power-on) to be given another firmware.
 */
void rt950_ramEarly(void)
{
    if(rt950_ram224()) return;

    bool     fapOn = (FLS_USD & 2u) != 0;
    uint8_t  val[16];
    uint16_t keep = 0;
    for(uint8_t i = 1; i < 16; i++)
    {
        uint16_t w = USDW(i);
        if((i != USD_EOPB0) && usdValid(w) && (w != 0x00FFu))
        {
            val[i] = (uint8_t) w;
            keep  |= (uint16_t) (1u << i);
        }
    }

    __disable_irq();
    FLS_UNLOCK = 0x45670123u; FLS_UNLOCK = 0xCDEF89ABu;
    FLS_USDUNL = 0x45670123u; FLS_USDUNL = 0xCDEF89ABu;
    for(uint32_t t = 0; (t < 1000000u) && !(FLS_CTRL & (1u << 9)); t++) ;
    bool ok = (FLS_CTRL & (1u << 9)) != 0;
    if(ok)
    {
        FLS_CTRL |= (1u << 5);                      /* USDERS */
        FLS_CTRL |= (1u << 6);                      /* ERSTR  */
        ok = flsWait();
        FLS_CTRL &= ~(1u << 5);
        if(!fapOn) ok = usdProgram(0, 0xA5) && ok;
        for(uint8_t i = 1; i < 16; i++)
            if(keep & (1u << i)) ok = usdProgram(i, val[i]) && ok;
        ok = usdProgram(USD_EOPB0, 0xFE) && ok;
    }
    if(!ok) while(1) ;
    for(volatile uint32_t i = 0; i < 200000u; i++) ;
    NVIC_SystemReset();                             /* the option bytes load at reset */
    while(1) ;
}

void platform_init()
{
    rd55_consoleLine("RT950: P0");
    rt950_ramReport();
    #ifdef RT950_RAM_224K_SET
    rt950_ramSet224();
    #endif
    /*
     * Idle levels of the outputs, as nicAI950 sets them (board.c gpio_setup,
     * a firmware that received and transmitted on this radio): every RF path
     * off, PA power at zero, speaker amplifier off and muted, chip selects
     * inactive, the SI4732 held in reset, the GPS off.
     */
    out(RF_VHF_RX, false);
    out(RF_VHF_TX, false);
    out(RF_UHF_RX, false);
    out(RF_UHF_TX, false);
    out(RF_HF_RX,  false);
    out(RF_HF_TX,  false);
    out(RF_HF_RELAY, false);
    out(RF_SCAN_EN, false);
    out(RF_SCAN_LATCH, true);
    out(FM_RESET, false);
    out(GPIOB, 6, true);                /* SI4732 bus clock, idle high */
    out(GPIOB, 9, false);
    out(GPIOA, 15, true);
    out(GPS_PWR, true);
    out(AUDIO_AMP_PWR, false);
    out(AUDIO_MUTE, true);
    out(AUDIO_MIC_SEL, true);
    out(AUDIO_DAC_SEL, false);
    out(FLASH_CS, true);
    out(LED_RED, false);
    out(LED_GREEN, false);

    gpio_setMode(PTT_SW,    INPUT_PULL_UP);
    gpio_setMode(PTT_EXT,   INPUT_PULL_UP);
    gpio_setMode(POWER_SW,  INPUT_PULL_UP);
    gpio_setMode(HEADSET_DET, INPUT_PULL_UP);
    gpio_setMode(GPIOB, 7,  INPUT_PULL_UP);
    gpio_setMode(GPIOB, 14, INPUT_PULL_UP);

    rd55_consoleLine("RT950: P1 (outputs set)");
    gpio_setMode(AIN_VOX, ANALOG);
    gpio_setMode(AIN_VBAT, ANALOG);
    gpio_setMode(AIN_RX_AUDIO, ANALOG);
    gpio_setMode(AOUT_TX_AUDIO, ANALOG);
    gpio_setMode(RF_APC, ANALOG);

    /* DAC: channel 2 drives the PA power, held at zero from now on;
     * channel 1 (MCU audio) at its rest level */
    RCC->APB1ENR |= RCC_APB1ENR_DACEN;
    __DSB();
    DAC->DHR12R2 = 0;
    DAC->DHR12R1 = 512;
    DAC->CR     |= (1u << 16) | 1u;

    rd55_consoleLine("RT950: P2 (DAC)");
    /* ADC1: single conversions on demand (battery), software trigger */
    RCC->APB2ENR |= RCC_APB2ENR_ADC1EN;
    __DSB();
    ADC1->SMPR1 = 0x00FFFFFF;           /* longest sampling time */
    ADC1->SMPR2 = 0x3FFFFFFF;
    ADC1->CR2   = ADC_CR2_ADON | ADC_CR2_SWTRIG;
    for(volatile int i = 0; i < 40000; i++) ;
    ADC1->CR2   = ADC_CR2_ADON | ADC_CR2_SWTRIG | ADC_CR2_RSTCAL;
    bool cal = waitClear(&ADC1->CR2, ADC_CR2_RSTCAL, 1000000u);
    ADC1->CR2   = ADC_CR2_ADON | ADC_CR2_SWTRIG | ADC_CR2_CAL;
    cal = waitClear(&ADC1->CR2, ADC_CR2_CAL, 1000000u) && cal;
    rt950_log("RT950: platform, clock %lu Hz, ADC1 cal %s",
              (unsigned long) SystemCoreClock, cal ? "ok" : "TIMEOUT");

    nvm_init();
    rt950_log("RT950: storage %s", rd55_nvmReady() ? "ok" : "off (read only)");
    {
        /* bring-up: the factory power calibration, 12 blocks of 16 bytes at
         * 0xF000 of the external flash (read only), and what follows */
        uint8_t b[16];
        for(uint32_t a = 0xF000; a < 0xF100; a += 16)
            if(rd55_flashRead(a, b, sizeof(b)) == 0)
                rt950_log("RT950 cal %04lX: %02X %02X %02X %02X %02X %02X %02X %02X  %02X %02X %02X %02X %02X %02X %02X %02X",
                          (unsigned long) a, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                          b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    }
    audio_init();                       /* received audio input stream */
    rt950_log("RT950: audio in, battery %u mV", (unsigned) platform_getVbat());
}

/* bring-up: one reading of an ADC1 channel */
uint16_t rt950_adc(uint8_t channel)
{
    return adcRead(channel);
}

void platform_terminate()
{
    audio_terminate();
    gpio_clearPin(AUDIO_AMP_PWR);
    gpio_setPin(AUDIO_MUTE);
    DAC->DHR12R2 = 0;

    /* Supply latch released: the radio goes off */
    gpio_clearPin(POWER_LATCH);
}

uint16_t platform_getVbat()
{
    /* Divider of nicAI950: full scale = 12 V */
    uint32_t mv = (adcRead(ADC_VBAT_CH) * 12000u + 2047u) / 4095u;
    return (uint16_t) mv;
}

uint8_t platform_getMicLevel()
{
    return 0;
}

uint8_t platform_getVolumeLevel()
{
    /* The volume knob acts on the audio directly, nothing to read. */
    return 255;
}

int8_t platform_getChSelector()
{
    return 0;
}

bool platform_getPttStatus()
{
    #ifdef RT950_TX_ENABLE
    return (gpio_readPin(PTT_SW) == 0) || (gpio_readPin(PTT_EXT) == 0);
    #else
    /* Receive only for now: the PTT does nothing */
    return false;
    #endif
}

/*
 * Power switch, low while the radio is on (nicAI950 board_power_on). Read
 * twenty times in a row high before the radio shuts down: the state thread
 * polls it every 20 ms or so, a glitch must not switch the radio off.
 */
bool platform_pwrButtonStatus()
{
    static uint8_t offCount = 0;

    if(gpio_readPin(POWER_SW) == 0)
    {
        offCount = 0;
        return true;
    }

    if(offCount < 20) offCount++;
    return offCount < 20;
}

void platform_ledOn(led_t led)
{
    if(led == RED)   gpio_setPin(LED_RED);
    if(led == GREEN) gpio_setPin(LED_GREEN);
}

void platform_ledOff(led_t led)
{
    if(led == RED)   gpio_clearPin(LED_RED);
    if(led == GREEN) gpio_clearPin(LED_GREEN);
}

void platform_beepStart(uint16_t freq)
{
    (void) freq;
}

void platform_beepStop()
{

}

const hwInfo_t *platform_getHwInfo()
{
    return &hwInfo;
}

const struct gpsDevice *rt950gps_init(void);

const struct gpsDevice *platform_initGps()
{
    return rt950gps_init();
}

/*
 * One line on the console (programming cable, UART4), polled without masking
 * the interrupts (the audio sampling goes on). Used by the ISM FSK field
 * capture and the traces.
 */
void rd55_consoleLine(const char *line)
{
    for(const char *p = line; *p != '\0'; p++)
    {
        while((UART4->SR & (1 << 7)) == 0) ;
        UART4->DR = (uint8_t) *p;
    }
    const char crlf[2] = {'\r', '\n'};
    for(uint8_t i = 0; i < 2; i++)
    {
        while((UART4->SR & (1 << 7)) == 0) ;
        UART4->DR = (uint8_t) crlf[i];
    }
}

#ifdef RD55_TRACE
/*
 * Debug trace on the console: a letter and hexadecimal values.
 */
void rd55_trace(char tag, const uint16_t *v, uint8_t n)
{
    static const char hex[] = "0123456789abcdef";
    char line[48];
    uint8_t k = 0;

    line[k++] = tag;
    for(uint8_t i = 0; (i < n) && (k < 44); i++)
    {
        line[k++] = ' ';
        line[k++] = hex[(v[i] >> 12) & 15];
        line[k++] = hex[(v[i] >> 8) & 15];
        line[k++] = hex[(v[i] >> 4) & 15];
        line[k++] = hex[v[i] & 15];
    }
    line[k++] = '\r';
    line[k++] = '\n';

    for(uint8_t i = 0; i < k; i++)
    {
        while((UART4->SR & (1 << 7)) == 0) ;
        UART4->DR = line[i];
    }
}

uint16_t rd55_adc1(uint8_t channel)
{
    return adcRead(channel);
}
#endif


/*
 * Code overlays (overlay_RT950.h, linker_script.ld): one shared RAM area,
 * the group in use copied there from the flash. Who may take it is decided
 * under ovMtx: a running decoder (rtx thread) or the satellites screen (user
 * interface thread) hold it.
 */
#include "overlay_RT950.h"
#include "rtx/decoders.h"
#include <string.h>
#include <interfaces/delays.h>

#define OV_SPAN(n) extern uint8_t __load_start_##n[], __load_stop_##n[];
OV_SPAN(ov_hf) OV_SPAN(ov_sstv) OV_SPAN(ov_pocsag)
OV_SPAN(ov_sonde) OV_SPAN(ov_ism) OV_SPAN(ov_marine) OV_SPAN(ov_acars)
extern uint8_t _ov_vma[];

static const struct { const uint8_t *from, *to; } ovSpan[RT950_OV_COUNT] =
{
    [RT950_OV_HF]     = { __load_start_ov_hf,     __load_stop_ov_hf     },
    [RT950_OV_SSTV]   = { __load_start_ov_sstv,   __load_stop_ov_sstv   },
    [RT950_OV_POCSAG] = { __load_start_ov_pocsag, __load_stop_ov_pocsag },
    [RT950_OV_SONDE]  = { __load_start_ov_sonde,  __load_stop_ov_sonde  },
    [RT950_OV_ISM]    = { __load_start_ov_ism,    __load_stop_ov_ism    },
    [RT950_OV_MARINE] = { __load_start_ov_marine, __load_stop_ov_marine },
    [RT950_OV_ACARS]  = { __load_start_ov_acars,  __load_stop_ov_acars  },
};

static pthread_mutex_t  ovMtx   = PTHREAD_MUTEX_INITIALIZER;
static volatile uint8_t ovNow   = RT950_OV_NONE;
static volatile bool    ovDec   = false;    /* a decoder of the area runs  */
static volatile bool    ovSat   = false;    /* the satellites hold it      */

uint8_t rt950_ovOfDecoder(uint8_t kind)
{
    switch(kind)
    {
        case DEC_SSTV:   return RT950_OV_SSTV;
        case DEC_POCSAG: return RT950_OV_POCSAG;
        case DEC_SONDE:  return RT950_OV_SONDE;
        /* the satellite telemetry uses the bit recovery of the sondes
         * (sonde_demod_*), which lives in their group: without it in the
         * RAM the radio restarted (user, 2026-12-20) */
        case DEC_SATTLM: return RT950_OV_SONDE;
        case DEC_ISM:    return RT950_OV_ISM;
        case DEC_MARINE: return RT950_OV_MARINE;
        case DEC_ACARS:  return RT950_OV_ACARS;
        case DEC_FT8:
        case DEC_FT4:
        case DEC_CW:
        case DEC_RTTY:
        case DEC_HFAPRS: return RT950_OV_HF;
        default:         return RT950_OV_NONE;  /* SARSAT, APRS: in the flash */
    }
}

/* under ovMtx */
static void ovCopy(uint8_t id)
{
    if(ovNow == id) return;
    ovNow = RT950_OV_NONE;
    memcpy(_ov_vma, ovSpan[id].from, (size_t) (ovSpan[id].to - ovSpan[id].from));
    __DSB();
    __ISB();
    ovNow = id;
}

bool rt950_ovDecoderBegin(uint8_t id)
{
    if((id == RT950_OV_NONE) || (id >= RT950_OV_COUNT)) return true;
    pthread_mutex_lock(&ovMtx);
    bool ok = !ovSat;
    if(ok)
    {
        ovCopy(id);
        ovDec = true;
    }
    pthread_mutex_unlock(&ovMtx);
    return ok;
}

void rt950_ovDecoderEnd(void)
{
    ovDec = false;
}

/*
 * The satellites screen does not take the area any more: its code (SGP4, sky
 * plot) runs from the flash since 19/12/2026, so that a decoder may run while
 * a satellite is tracked -- what the Doppler correction needs. The area is
 * sized by the ISM group, so nothing was lost: only 14 KB of flash spent, and
 * the pass search is a little slower.
 */
bool rt950_ovSatTry(void)
{
    return true;
}

void rt950_ovSatRelease(void)
{
}

bool rt950_ovIs(uint8_t id)
{
    return ovNow == id;
}

uint32_t rt950_ovCheck(uint8_t *id, uint32_t *bytes)
{
    uint8_t g = ovNow;
    *id    = g;
    *bytes = 0;
    if((g == RT950_OV_NONE) || (g >= RT950_OV_COUNT)) return 0;
    uint32_t n = (uint32_t) (ovSpan[g].to - ovSpan[g].from);
    *bytes = n;
    uint32_t bad = 0;
    const uint32_t *r = (const uint32_t *) _ov_vma, *f = (const uint32_t *) ovSpan[g].from;
    for(uint32_t i = 0; i < n / 4u; i++) if(r[i] != f[i]) bad++;
    return bad;
}
