/***************************************************************************
 *   Radtel RT-950 Pro pin map.                                            *
 *                                                                         *
 *   From the disassembly of the stock firmware V0.27 (2026-12-05) and the *
 *   two open firmwares of this radio: nicAI950 (receive and transmit      *
 *   tried on the radio by its author: RF paths, keypad, power) and        *
 *   Hertzz58/Radtel-RT950-Pro-Firmware (display, keypad, relays and flash *
 *   checked on the radio). Where the two disagree, nicAI950 is followed.  *
 *                                                                         *
 *   SPDX-License-Identifier: GPL-3.0-or-later                             *
 ***************************************************************************/

#ifndef PINMAP_H
#define PINMAP_H

#include <at32f403a.h>

/* Display: ST7789V, 240 x 320 portrait, 8080 bus, data PD8..PD15 */
#define LCD_WR         GPIOD, 0
#define LCD_CS         GPIOD, 1
#define LCD_RST        GPIOD, 2
#define LCD_DC         GPIOD, 3
#define LCD_DATA_PORT  GPIOD          /* PD8..PD15 */

/* Backlight: PC6 (TMR3 channel 1, full remap) and PB3 */
#define LCD_BKLIGHT    GPIOC, 6
#define LCD_BKLIGHT2   GPIOB, 3

/* Keypad: four lines PC0..PC3 driven low in turn (open drain), four sense
 * inputs PD4..PD7 with pull-up; four keys go to ground with no line */
#define KBD_LINE_PORT  GPIOC           /* PC0..PC3 */
#define KBD_SENSE_PORT GPIOD           /* PD4..PD7 */
#define ENC_A          GPIOB, 4
#define ENC_B          GPIOB, 5
#define SIDE_KEY1      GPIOE, 2        /* active low */
#define SIDE_KEY2      GPIOE, 5        /* top programmable key */
#define SIDE_KEY3      GPIOA, 12       /* bottom programmable key */

/* PTT, active low: the radio key and the accessory plug */
#define PTT_SW         GPIOE, 3
#define PTT_EXT        GPIOE, 6

/* Power: switch (low = on) and supply latch (high = keep the radio on) */
#define POWER_SW       GPIOE, 0
#define POWER_LATCH    GPIOA, 11

/* BK4829 transceivers: shared three-wire bus, one chip select each.
 * Chip A works the VHF band, chip B the UHF band and the HF segment. */
#define BK_CLK         GPIOE, 10
#define BK_DAT         GPIOE, 11
#define BK_CS_A        GPIOE, 8
#define BK_CS_B        GPIOE, 15

/* RF paths, active high, one at a time (nicAI950 select_path) */
#define RF_VHF_RX      GPIOB, 0
#define RF_VHF_TX      GPIOB, 1
#define RF_UHF_RX      GPIOE, 12
#define RF_UHF_TX      GPIOE, 7
#define RF_HF_RX       GPIOE, 13
#define RF_HF_TX       GPIOE, 14
#define RF_HF_RELAY    GPIOC, 4        /* antenna relay: high = below 70 MHz */
#define RF_APC         GPIOA, 5        /* DAC channel 2: PA power, 0 = off   */

/* Audio */
#define AUDIO_AMP_PWR  GPIOE, 4        /* speaker amplifier supply, high = on */
#define AUDIO_MUTE     GPIOE, 1        /* high = audio muted                  */
#define AUDIO_MIC_SEL  GPIOB, 8        /* low while the radio microphone is
                                        * used (no headset), high otherwise   */
#define AUDIO_DAC_SEL  GPIOC, 12       /* high: DAC 1 to the modulator        */
#define AOUT_TX_AUDIO  GPIOA, 4        /* DAC channel 1                        */
#define AIN_RX_AUDIO   GPIOA, 2        /* ADC channel 2: received audio, the
                                        * input of the stock APRS demodulator */
#define AIN_VBAT       GPIOA, 1        /* ADC channel 1: battery              */
#define AIN_VOX        GPIOA, 0        /* ADC channel 0: microphone envelope  */
#define HEADSET_DET    GPIOC, 15       /* low = accessory speaker plugged     */

/* External SPI flash (2 MB): configuration and factory calibration of the
 * stock firmware, fonts of the bootloader; SPI2 pins, bit-banged here */
#define FLASH_CS       GPIOB, 12
#define FLASH_CLK      GPIOB, 13
#define FLASH_SDI      GPIOB, 14       /* MISO */
#define FLASH_SDO      GPIOB, 15       /* MOSI */

/* Serial ports */
#define CPS_TX         GPIOC, 10       /* UART4: programming cable, console */
#define CPS_RX         GPIOC, 11
#define BT_TX          GPIOA, 9        /* USART1: Bluetooth LE module, 115200 */
#define BT_RX          GPIOA, 10
#define GPS_TX         GPIOB, 10       /* USART3: GPS receiver, 9600 */
#define GPS_RX         GPIOB, 11
#define GPS_PWR        GPIOA, 8        /* low = GPS on */

/* LEDs */
#define LED_RED        GPIOC, 13
#define LED_GREEN      GPIOC, 14

/* Lines driven by the RF board of the stock firmware, kept low */
#define RF_SCAN_EN     GPIOC, 5
#define RF_SCAN_LATCH  GPIOA, 7
#define FM_RESET       GPIOA, 6        /* SI4732 reset */

#endif /* PINMAP_H */
