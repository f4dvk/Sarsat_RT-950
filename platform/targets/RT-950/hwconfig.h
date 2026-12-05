/***************************************************************************
 *   Radtel RT-950 Pro hardware configuration.                             *
 *                                                                         *
 *   The firmware is the one of the RD-55 Pro (PLATFORM_RD55 is defined as *
 *   well: same screens, menus, decoders and storage) on the RT-950 Pro    *
 *   hardware, PLATFORM_RT950 marking the differences.                     *
 *                                                                         *
 *   SPDX-License-Identifier: GPL-3.0-or-later                             *
 ***************************************************************************/

#ifndef HWCONFIG_H
#define HWCONFIG_H

#include <at32f403a.h>
#include "pinmap.h"

#ifdef __cplusplus
extern "C" {
#endif

enum AdcChannel
{
    ADC_VOX_CH     = 0,
    ADC_VBAT_CH    = 1,
    ADC_RXAUDIO_CH = 2,
};

/*
 * Screen of the user interface: the 160 x 128 screen of the RD-55, drawn
 * 1.5 times larger in the top 240 x 192 pixels of the portrait panel; the
 * 128 rows below show the three VFOs (display_RT950.c). 96 KB of RAM as on
 * the RD-55: one byte per pixel in the framebuffer.
 */
#define CONFIG_SCREEN_WIDTH 160
#define CONFIG_SCREEN_HEIGHT 128

/* Screen pixel format */
#define CONFIG_PIX_FMT_RGB565
#define CONFIG_FB_RGB332
/* Built for the Cortex-M3 instruction set, FPU unused: integer spectrum */
#define CONFIG_AFSPEC_FIXED

/* No DMR chip: no DMR engine, no AMBE codec, no DMR menus */
#define CONFIG_NO_DMR

/* GPS receiver on USART3, see platform/drivers/GPS/gps_RT950.c */
#define CONFIG_GPS
#define CONFIG_NMEA_RBUF_SIZE 128

/* Battery: 2 cells Li-ion (7.4 V pack) */
#define CONFIG_BAT_LIION
#define CONFIG_BAT_NCELLS 2

/* Screen has adjustable brightness */
#define CONFIG_SCREEN_BRIGHTNESS

/*
 * Transmission, on at the user's request (2026-12-05). The sequence is the
 * one of nicAI950; the three power levels are provisional and low, to be
 * measured (radio_RT950.c).
 */
#define RT950_TX_ENABLE

/* RAM: switch the chip to its 224 KB mode at start-up when it is in the
 * 96 KB one (platform.c rt950_ramSet224), with the user's agreement
 * (2026-12-05) */
#define RT950_RAM_224K_SET

/* Start-up steps written on the console (programming cable, 115200), for
 * the bring-up of the radio: platform_init, storage, battery, display,
 * transceivers. */
#define RT950_BOOTLOG
void rt950_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#ifdef __cplusplus
}
#endif

#endif /* HWCONFIG_H */
