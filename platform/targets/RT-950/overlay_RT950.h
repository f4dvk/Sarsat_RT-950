/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * RT-950 code overlays (linker_script.ld, OVERLAY): code that never runs
 * together shares one RAM area, where it runs without wait states; each
 * group is copied there from the flash when it starts.
 *
 *  - a decoder (OpMode_Decoder, rtx thread): its group is loaded when it
 *    starts, and may not be replaced while it runs;
 *  - the satellites screen (ui_sat.c, user interface thread): SGP4 and the
 *    sky plot. The screen puts the radio in FM; it waits, without blocking,
 *    for the decoder of the area to stop, and no decoder of the area starts
 *    while it is open.
 */
#ifndef OVERLAY_RT950_H
#define OVERLAY_RT950_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum
{
    RT950_OV_NONE = 0,
    RT950_OV_SAT,       /* Modes -> Satellites: SGP4 (satorbit.c), sky plot  */
    RT950_OV_HF,        /* HF screen decoders: FT8, CW, RTTY, their spectrum */
    RT950_OV_SSTV,
    RT950_OV_POCSAG,    /* POCSAG, FLEX                                      */
    RT950_OV_SONDE,
    RT950_OV_ISM,       /* with the rtl_433 devices that ran from the RAM    */
    RT950_OV_MARINE,    /* AIS, DSC                                          */
    RT950_OV_ACARS,
    RT950_OV_COUNT
};

/* The group of a decoder (enum decoderKind); RT950_OV_NONE: in the flash. */
uint8_t rt950_ovOfDecoder(uint8_t kind);

/* rtx thread, before a decoder starts: its group in the area. False while
 * the satellites screen holds it (the decoder is tried again later). */
bool rt950_ovDecoderBegin(uint8_t id);

/* rtx thread, once the decoder has stopped: the area may be taken. */
void rt950_ovDecoderEnd(void);

/* User interface, satellites screen: true once their code is in the area.
 * The first call holds it (no decoder of the area starts any more); until
 * the decoder that runs there has stopped, false, and the screen waits. */
bool rt950_ovSatTry(void);

/* User interface: the satellites screen is not shown, the area is free. */
void rt950_ovSatRelease(void);

/* The group in the area now. */
bool rt950_ovIs(uint8_t id);

/* Bench (console C0): the area against the flash copy of its group;
 * returns the words that differ. */
uint32_t rt950_ovCheck(uint8_t *id, uint32_t *bytes);

#ifdef __cplusplus
}
#endif

#endif
