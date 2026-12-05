/***************************************************************************
 *   Board support for the AT32F403A of the Radtel RT-950 Pro.            *
 *   Derived from the AIR32F103 one (RD-55).                               *
 *                                                                         *
 *   SPDX-License-Identifier: GPL-3.0-or-later                             *
 ***************************************************************************/

#include <interfaces/platform.h>
#include <peripherals/gpio.h>
#include <drivers/USART1.h>
#include <interfaces/bsp.h>
#include <kernel/kernel.h>
#include <kernel/sync.h>
#include <hwconfig.h>

extern "C" void rt950_powerGuardStart(void);

namespace miosix
{

//
// Initialization
//

void IRQbspInit()
{
    SystemCoreClockUpdate();

    RCC->APB2ENR |= RCC_APB2ENR_AFIOEN | RCC_APB2ENR_IOPAEN
                 |  RCC_APB2ENR_IOPBEN | RCC_APB2ENR_IOPCEN
                 |  RCC_APB2ENR_IOPDEN | RCC_APB2ENR_IOPEEN;

    // JTAG off, SWD kept (PA13/PA14): PA15, PB3 and PB4 are regular I/O on
    // this board (PB3 backlight, PB4 encoder), as in the stock firmware.
    // TMR3 full remap: channel 1 on PC6, the backlight PWM.
    // Written both in the STM32F103 register (MAPR: TMR3 bits 11:10, SWJ
    // bits 26:24, read back as 0, so written whole) and in the Artery ones
    // the vendor library uses (REMAP4 TMR3 bits 11:8 = 3, REMAP7 SWJ bits
    // 18:16 = 010), with the same meaning.
    AFIO->MAPR   = 0x02000000;
    AFIO->REMAP7 = (AFIO->REMAP7 & ~(0x7u << 16)) | (2u << 16);

    // Supply latch first: the bootloader holds it during the hand-off and
    // the radio switches off as soon as PA11 goes low.
    gpio_setPin(POWER_LATCH);
    gpio_setMode(POWER_LATCH, OUTPUT);

    // Power guard: lets the supply go if the switch stays off (platform.c)
    rt950_powerGuardStart();

    // Configure SysTick
    SysTick->LOAD = SystemCoreClock / miosix::TICK_FREQ;

    // Serial console on the programming cable: UART4, PC10 TX, PC11 RX
    gpio_setMode(CPS_TX, ALTERNATE);
    gpio_setMode(CPS_RX, INPUT_PULL_UP);
    usart1_init(115200);
    usart1_rxStart();       // fires only once the kernel enables interrupts
    usart1_IRQwrite("Starting system...\r\n");
}

extern "C" void rd55_consoleLine(const char *line);

void bspInit2()
{
    rd55_consoleLine("RT950: K (kernel running)");
}

//
// Shutdown and reboot
//

void shutdown()
{
    reboot();
}

void reboot()
{
    disableInterrupts();
    miosix_private::IRQsystemReboot();
}

} //namespace miosix
