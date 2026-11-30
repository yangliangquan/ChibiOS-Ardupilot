/*
    ChibiOS - Copyright (C) 2026 ChibiOS contributors.

    Licensed under the Apache License, Version 2.0 (the "License");
    you may not use this file except in compliance with the License.
    You may obtain a copy of the License at

        http://www.apache.org/licenses/LICENSE-2.0

    Unless required by applicable law or agreed to in writing, software
    distributed under the License is distributed on an "AS IS" BASIS,
    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
    See the License for the specific language governing permissions and
    limitations under the License.
*/

/**
 * @file    hal_lld.c
 * @brief   CH32H417 HAL subsystem low level driver source.
 *
 * @addtogroup HAL
 * @{
 */

#include "hal.h"

#include "ch32h417_rcc.h"

/*===========================================================================*/
/* Driver local variables.                                                   */
/*===========================================================================*/

uint32_t ch32h417_hclk = CH32H417_HCLK;
uint32_t ch32h417_sysclk = CH32H417_SYSCLK;
uint32_t ch32h417_core1clk = CH32H417_CORE1CLK;
uint32_t ch32h417_pllclk = CH32H417_PLLCLK;
uint32_t ch32h417_timclk1 = CH32H417_TIMCLK1;
uint32_t ch32h417_adcclk = 0U;

/*===========================================================================*/
/* Driver local functions.                                                   */
/*===========================================================================*/

/**
 * @brief   Decodes the frequency of the main PLL from the hardware state.
 * @details The PLLMUL table and the half-step handling are the same as
 *          the ones used by the vendor RCC_GetClocksFreq(). The main PLL
 *          is decoded independently of the selected system PLL source
 *          because it can also be the output of the USBHS PLL.
 *
 * @return              The main PLL output frequency in Hz.
 *
 * @notapi
 */
static uint32_t ch32h417_main_pll_freq(void) {
  static const uint8_t pllmul[32] = {
    4U,  6U,  7U,  8U, 17U,  9U, 19U, 10U,
   21U, 11U, 23U, 12U, 25U, 13U, 14U, 15U,
   16U, 17U, 18U, 19U, 20U, 22U, 24U, 26U,
   28U, 30U, 32U, 34U, 36U, 38U, 40U, 59U
  };
  uint32_t mulenc = RCC->PLLCFGR & (uint32_t)RCC_PLLMUL;
  uint32_t refdiv = (((RCC->PLLCFGR & (uint32_t)RCC_PLL_SRC_DIV) >> 8) + 1U);
  uint32_t reffreq;

  if ((RCC->PLLCFGR & (uint32_t)RCC_PLLSRC) == (uint32_t)RCC_PLLSRC_HSE) {
    reffreq = CH32H417_HSECLK / refdiv;
  }
  else {
    reffreq = CH32H417_HSICLK / refdiv;
  }

  /* The x8.5 ... x12.5 factors are stored as odd values, the vendor
     code divides the product by two for those encodings only. */
  if ((mulenc == 4U) || (mulenc == 6U) || (mulenc == 8U) ||
      (mulenc == 10U) || (mulenc == 12U)) {
    return (reffreq * (uint32_t)pllmul[mulenc]) >> 1;
  }

  return reffreq * (uint32_t)pllmul[mulenc];
}

/*===========================================================================*/
/* Driver exported functions.                                                */
/*===========================================================================*/

/**
 * @brief   Clock tree initialization (counterpart of the STM32
 *          @p stm32_clock_init()), invoked from @p __early_init()
 *          before the DATA/BSS segments are initialized.
 * @details Builds the tree described by the "Clock tree configuration"
 *          macros of @p hal_lld.h. The selected system PLL (main PLL or
 *          fixed 480MHz USBHS PLL) feeds SYSCLK, the HB prescaler (HPRE)
 *          derives the V5F core clock and the FPRE prescaler derives the
 *          V3F/HCLK clock. The default configuration is HSE 25MHz -> main
 *          PLL (x16, /1) -> SYSCLK 400MHz, HPRE=DIV1, FPRE=DIV4, giving
 *          400MHz V5F and 100MHz V3F/HCLK. The 480M/120M configuration
 *          selects the USBHS PLL, HPRE=DIV2 and FPRE=DIV2, giving
 *          480MHz SYSCLK, 240MHz V5F and 120MHz V3F/HCLK; HPRE=DIV1 with
 *          FPRE=DIV4 and @p CH32H417_VDDK_BOOST gives 480MHz V5F instead.
 *          When the V3F boot stub has already set up a matching tree
 *          (the normal dual-core case) the existing configuration is
 *          kept untouched; otherwise the vendor sequence, taken from
 *          the WCH system file, rebuilds it, so each core image is also
 *          self-sufficient when started without the other one having
 *          configured anything.
 * @note    Register and rodata operations only: this runs before
 *          .data/.bss initialization, no RAM globals may be touched.
 *          The constant PLLMUL table in @p ch32h417_main_pll_freq() is
 *          only used after startup, from @p hal_lld_init().
 * @note    HSE start-up failure behavior matches the vendor code: the
 *          system remains on the reset clock (HSI), without fallback;
 *          the assertion in @p hal_lld_init() flags it on debug builds.
 *
 * @special
 */
void ch32h417_clock_init(void) {

#if !CH32H417_NO_INIT
  /* Idempotent fast path: verify the running tree against the target
     configuration field by field (no RAM access). */
  if (((RCC->CFGR0 & RCC_SWS) == (uint32_t)0x08) &&
      ((RCC->PLLCFGR & RCC_SYSPLL_SEL) == (uint32_t)CH32H417_SYSCLK_ENC) &&
      ((RCC->PLLCFGR & RCC_SYSPLL_GATE) != (uint32_t)0) &&
#if CH32H417_SYSPLL_SOURCE == CH32H417_SYSPLL_USBHS
      ((RCC->PLLCFGR2 & RCC_USBHSPLLSRC) ==
         (uint32_t)CH32H417_USBHSPLL_SOURCE_ENC) &&
      ((RCC->PLLCFGR2 & RCC_USBHSPLL_REFSEL) ==
         (uint32_t)CH32H417_USBHSPLL_REFSEL_ENC) &&
      ((RCC->CTLR & RCC_USBHS_PLLRDY) != (uint32_t)0) &&
#else
      ((RCC->PLLCFGR & RCC_PLLSRC) == (uint32_t)CH32H417_PLL_SOURCE) &&
      ((RCC->PLLCFGR & RCC_PLLMUL) == (uint32_t)CH32H417_PLL_MUL_ENC) &&
      ((RCC->PLLCFGR & RCC_PLL_SRC_DIV) == (uint32_t)CH32H417_PLL_SRC_DIV_ENC) &&
#endif
      ((RCC->CFGR0 & RCC_HPRE) == (uint32_t)CH32H417_HPRE_ENC) &&
      ((RCC->CFGR0 & RCC_FPRE) == (uint32_t)CH32H417_FPRE_ENC)) {
    /* The tree is already in place, the flash latency is the only
       remaining item that could be out of date. */
    if ((FLASH->ACTLR & (uint32_t)FLASH_ACTLR_SCK_CFG) !=
        (uint32_t)CH32H417_FLASH_LATENCY) {
      FLASH->ACTLR = (FLASH->ACTLR & ~((uint32_t)FLASH_ACTLR_SCK_CFG)) |
                     (uint32_t)CH32H417_FLASH_LATENCY;
      CH32H417_DSB();
    }
    return;
  }

  /* Vendor SystemInit() preamble: enforce the reset situation (HSI
     running as SYSCLK, PLLs released, registers back to defaults).
     The masks below are the vendor's literal values. */
  RCC->CTLR |= (uint32_t)0x00000001;
  RCC->CFGR0 &= (uint32_t)0x305C0000;
  CH32H417_DSB();
  while ((RCC->CFGR0 & (uint32_t)RCC_SWS) != (uint32_t)0x00) {
  }
  RCC->CFGR0 &= (uint32_t)0xFFBFFFFF;
  RCC->PLLCFGR &= (uint32_t)0x7FFFFFFF;
  RCC->CTLR &= (uint32_t)0x6AA6FFFF;
  RCC->CTLR &= (uint32_t)0xFFFBFFFF;
  RCC->PLLCFGR &= (uint32_t)0x0FFFC000;
  RCC->PLLCFGR |= (uint32_t)0x00000004;
  RCC->INTR = 0x00FF0000;
  RCC->CFGR2 &= 0x0C600000;
  RCC->PLLCFGR2 &= 0xFFF0E080;
  RCC->PLLCFGR2 |= 0x00080020;

#if CH32H417_VDDK_BOOST
  /* The 480MHz V5F core option requires VDDK = 1.25V. It must be
     programmed before the PLL is started, as in the vendor code. */
  {
    volatile uint32_t *cfgr0 = (volatile uint32_t *)SYS_CFGR0_BASE;
    uint32_t vddk = *cfgr0;

    vddk &= ~(0x7U << 4);
    vddk |= (0x5U << 4);
    *cfgr0 = vddk;
    CH32H417_DSB();
  }
#endif /* CH32H417_VDDK_BOOST */

#if CH32H417_USE_HSE
  /* HSE activation with the vendor bounded wait. */
  {
    uint32_t start_up_counter = 0U;
    uint32_t hse_status;

    RCC->CTLR |= (uint32_t)RCC_HSEON;
    CH32H417_DSB();
    do {
      hse_status = RCC->CTLR & RCC_HSERDY;
      start_up_counter++;
    } while ((hse_status == 0U) && (start_up_counter != HSE_STARTUP_TIMEOUT));

    if ((RCC->CTLR & RCC_HSERDY) == RESET) {
      /* HSE start-up failure: stay on the reset clock (HSI), the same
         behavior as the vendor code, the assertion in hal_lld_init()
         flags it on debug builds. */
      return;
    }
  }
#endif /* CH32H417_USE_HSE */

#if CH32H417_SYSPLL_SOURCE == CH32H417_SYSPLL_USBHS
  /* USBHS PLL configuration: 25/20/24/32MHz reference -> fixed 480MHz
     output. The source and the reference are selected before the PLL
     is enabled, exactly as the vendor SetSYSCLK_480M_*() functions do. */
  RCC->PLLCFGR2 &= (uint32_t)~RCC_USBHSPLL_REFSEL;
  RCC->PLLCFGR2 |= (uint32_t)CH32H417_USBHSPLL_REFSEL_ENC;
  RCC->PLLCFGR2 &= (uint32_t)~RCC_USBHSPLLSRC;
  RCC->PLLCFGR2 |= (uint32_t)CH32H417_USBHSPLL_SOURCE_ENC;
  CH32H417_DSB();
  while ((RCC->PLLCFGR2 & (uint32_t)RCC_USBHSPLLSRC) !=
         (uint32_t)CH32H417_USBHSPLL_SOURCE_ENC) {
  }

  RCC->CTLR |= (uint32_t)RCC_USBHS_PLLON;
  CH32H417_DSB();
  while ((RCC->CTLR & (uint32_t)RCC_USBHS_PLLRDY) !=
         (uint32_t)RCC_USBHS_PLLRDY) {
  }

  /* Select the USBHS PLL as the system PLL source. */
  RCC->PLLCFGR &= (uint32_t)~RCC_SYSPLL_GATE;
  RCC->PLLCFGR &= (uint32_t)~RCC_SYSPLL_SEL;
  RCC->PLLCFGR |= (uint32_t)CH32H417_SYSCLK_ENC;
  CH32H417_DSB();
  while ((RCC->PLLCFGR & (uint32_t)RCC_SYSPLL_SEL) !=
         (uint32_t)CH32H417_SYSCLK_ENC) {
  }
#else /* CH32H417_SYSPLL_SOURCE == CH32H417_SYSPLL_PLL */
  /* Main PLL configuration: reference clock, input divider and
     multiplication factor, all taken from the configuration macros. */
  RCC->PLLCFGR &= (uint32_t)~RCC_PLLMUL;
  RCC->PLLCFGR |= (uint32_t)CH32H417_PLL_MUL_ENC;
  RCC->PLLCFGR &= (uint32_t)~RCC_PLL_SRC_DIV;
  RCC->PLLCFGR |= (uint32_t)CH32H417_PLL_SRC_DIV_ENC;
  RCC->PLLCFGR &= (uint32_t)~RCC_PLLSRC;
  RCC->PLLCFGR |= (uint32_t)CH32H417_PLL_SOURCE;
  CH32H417_DSB();
  while ((RCC->PLLCFGR & (uint32_t)RCC_PLLSRC) !=
         (uint32_t)CH32H417_PLL_SOURCE) {
  }

  RCC->CTLR |= RCC_PLLON;
  CH32H417_DSB();
  while ((RCC->CTLR & RCC_PLLRDY) != (uint32_t)RCC_PLLRDY) {
  }

  /* Keep the main PLL selected as the system PLL source. */
  RCC->PLLCFGR &= (uint32_t)~RCC_SYSPLL_GATE;
  RCC->PLLCFGR &= (uint32_t)~RCC_SYSPLL_SEL;
  CH32H417_DSB();
  while ((RCC->PLLCFGR & (uint32_t)RCC_SYSPLL_SEL) !=
         (uint32_t)CH32H417_SYSCLK_ENC) {
  }
#endif /* CH32H417_SYSPLL_SOURCE */

  /* Core and bus prescalers. */
  RCC->CFGR0 &= (uint32_t)~RCC_HPRE;
  RCC->CFGR0 |= (uint32_t)CH32H417_HPRE_ENC;
  RCC->CFGR0 &= (uint32_t)~RCC_FPRE;
  RCC->CFGR0 |= (uint32_t)CH32H417_FPRE_ENC;

  /* Flash access, the latency is derived from the resulting HCLK. */
  FLASH->ACTLR = (FLASH->ACTLR & ~((uint32_t)FLASH_ACTLR_SCK_CFG)) |
                 (uint32_t)CH32H417_FLASH_LATENCY;
  /* The latency must be committed before the speed switch below. */
  CH32H417_DSB();

  /* Switch SYSCLK over to the selected system PLL. */
  RCC->PLLCFGR |= (uint32_t)RCC_SYSPLL_GATE;
  RCC->CFGR0 &= (uint32_t)~RCC_SW;
  RCC->CFGR0 |= (uint32_t)RCC_SW_PLL;
  CH32H417_DSB();
  while ((RCC->CFGR0 & (uint32_t)RCC_SWS) != (uint32_t)0x08) {
  }
#endif /* !CH32H417_NO_INIT */
}

/**
 * @brief   Low level HAL driver initialization.
 * @details Pulses the peripheral resets (GPIO ports and AFIO excluded:
 *          the pads are already configured by @p __early_init(), PWR
 *          and the backup domain are left alone, same exclusions as
 *          the STM32 ports) and then decodes the actual clock tree
 *          into the vendor frequency tracking variables used by the
 *          peripheral library.
 *
 * @notapi
 */
void hal_lld_init(void) {
  uint32_t hb2_keep = RCC_AFIORST | RCC_IOPARST | RCC_IOPBRST |
                      RCC_IOPCRST | RCC_IOPDRST | RCC_IOPERST |
                      RCC_IOPFRST;
  uint32_t hb1_keep = RCC_PWRRST | RCC_BKPRST
#if HAL_XIP_ENABLED 
                      | RCC_QSPI2RST | RCC_QSPI1RST
#endif
                      | 0;

  /* Assert and release the resets of everything but the preserved
     set. HBRSTR (DMA/FMC/SDMMC/USB/ETH side) is not touched: the
     header has no bit definitions for it. */
  RCC->HB2PRSTR |= ~hb2_keep;
  CH32H417_DSB();
  RCC->HB2PRSTR &= hb2_keep;
  CH32H417_DSB();
  RCC->HB1PRSTR |= ~hb1_keep;
  CH32H417_DSB();
  RCC->HB1PRSTR &= hb1_keep;
  CH32H417_DSB();
  (void)RCC->HB2PRSTR;
  (void)RCC->HB1PRSTR;

  /* Frequency tracking: decode the register state (SystemClock=SYSCLK,
     SystemCoreClock=V5F core, HCLKClock=FPRE/V3F domain). */
  SystemAndCoreClockUpdate();

  /* Update live clock variables from the hardware state so peripheral
     drivers can derive their rates from the actual tree (which may have
     been configured by a bootloader or differ due to HSE start-up). */
  ch32h417_clock_update_live();

  /* DMA subsystem initialization, after the reset pulses above so that the
     controllers are in a known state.*/
#if defined(CH32_DMA_REQUIRED)
  dmaInit();
#endif

  osalDbgAssert(SystemClock == CH32H417_SYSCLK,
                "unexpected system clock (HSE start-up failed?)");
  osalDbgAssert(SystemCoreClock == CH32H417_CORE1CLK,
                "unexpected core clock");
  osalDbgAssert(HCLKClock == CH32H417_HCLK,
                "unexpected HB bus clock");
}

/**
 * @brief   Get clocks from the vendor RCC helper.
 */
void ch32h417_clock_get_rcc_clocks(RCC_ClocksTypeDef *clocks) {

  if (clocks == NULL) {
    return;
  }

  RCC_GetClocksFreq(clocks);
}

/**
 * @brief   Update live clock variables from hardware.
 */
void ch32h417_clock_update_live(void) {
  RCC_ClocksTypeDef clocks;

  RCC_GetClocksFreq(&clocks);
  ch32h417_sysclk = clocks.SYSCLK_Frequency;
  ch32h417_hclk = clocks.HCLK_Frequency;
  ch32h417_core1clk = clocks.Core_Frequency;
  /* The PLL clock is decoded separately: with the USBHS PLL selected as
     SYSPLL it is no longer equal to SYSCLK. */
  ch32h417_pllclk = ch32h417_main_pll_freq();
  ch32h417_timclk1 = ch32h417_hclk;
  ch32h417_adcclk = clocks.ADCCLK_Frequency;
}

/**
 * @brief   Returns the current cache_strtg_ctlr value.
 *
 * @return              The CSR 0xBC2 content.
 *
 * @notapi
 */
uint32_t ch32h417_icache_get(void) {
  uint32_t strtg;

  __asm__ volatile ("csrr %0, 0xBC2" : "=r" (strtg));

  return strtg;
}

/**
 * @brief   Invalidates the whole instruction cache.
 *
 * @notapi
 */
void ch32h417_icache_invalidate(void) {

  /* opcache_ctlr: VADDR=0, address mode, opcode 00 (invalidate), the same
     maintenance operation the WCH startup performs. */
  __asm__ volatile ("csrw 0xBD0, %0" : :
                    "r" ((uint32_t)(OPCACHE_CTLR_IDX_MODE_ADDR |
                                    OPCACHE_CTLR_OP_ICACHE_INVAL)) : "memory");
}

/**
 * @brief   Programs a new cache strategy.
 *
 * @param[in] strtg     OR of @p CACHE_STRTG_CTLR_IC_* and optionally
 *                      @p CACHE_STRTG_CTLR_IC_DISABLE
 *
 * @notapi
 */
void ch32h417_icache_set(uint32_t strtg) {

  /* The lines fetched under the previous strategy are not valid under
     the new one. */
  ch32h417_icache_invalidate();
  __asm__ volatile ("csrw 0xBC2, %0" : : "r" (strtg) : "memory");
  __asm__ volatile ("fence.i" : : : "memory");
}

/**
 * @brief   Returns the frequency of a clock point in Hz.
 */
uint32_t hal_lld_get_clock_point(uint32_t clkpt) {

  (void)clkpt;

  return ch32h417_hclk;
}

/** @} */
