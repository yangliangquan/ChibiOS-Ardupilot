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
 * @file    I2Cv1/hal_i2c_lld.c
 * @brief   CH32H417 I2C subsystem low level driver source.
 *
 * @details Blocking polled master implementation on the WCH vendor
 *          library with deadline based timeouts. The transfer loop
 *          runs with the kernel tick enabled (thread context, kernel
 *          unlocked by the generic driver).
 *
 * @addtogroup I2C
 * @{
 */

#include "hal.h"

#if (HAL_USE_I2C == TRUE) || defined(__DOXYGEN__)

#include "ch32h417_i2c.h"

/*===========================================================================*/
/* Driver local functions.                                                   */
/*===========================================================================*/

/**
 * @brief   Checks the bus error flags, records and clears them.
 *
 * @return              True if a bus error was found.
 */
static bool check_errors(I2CDriver *i2cp) {
  I2C_TypeDef *i2c = i2cp->i2c;
  bool err = false;

  if (I2C_GetFlagStatus(i2c, I2C_FLAG_AF) == SET) {
    i2cp->errors |= I2C_ACK_FAILURE;
    I2C_ClearFlag(i2c, I2C_FLAG_AF);
    err = true;
  }
  if (I2C_GetFlagStatus(i2c, I2C_FLAG_ARLO) == SET) {
    i2cp->errors |= I2C_ARBITRATION_LOST;
    I2C_ClearFlag(i2c, I2C_FLAG_ARLO);
    err = true;
  }
  if (I2C_GetFlagStatus(i2c, I2C_FLAG_BERR) == SET) {
    i2cp->errors |= I2C_BUS_ERROR;
    I2C_ClearFlag(i2c, I2C_FLAG_BERR);
    err = true;
  }

  return err;
}

/**
 * @brief   Waits until the bus is idle with deadline and error checking.
 *
 * @return              MSG_OK, MSG_TIMEOUT or MSG_RESET.
 */
static msg_t wait_bus_idle(I2CDriver *i2cp,
                           systime_t start,
                           systime_t deadline) {
  I2C_TypeDef *i2c = i2cp->i2c;

  for (;;) {
    if (I2C_GetFlagStatus(i2c, I2C_FLAG_BUSY) == RESET) {
      return MSG_OK;
    }
    if (check_errors(i2cp)) {
      return MSG_RESET;
    }
    if (!chTimeIsInRangeX(chVTGetSystemTimeX(), start, deadline)) {
      i2cp->errors |= I2C_TIMEOUT;
      return MSG_TIMEOUT;
    }
  }
}

/**
 * @brief   Waits for an I2C event with deadline and error checking.
 *
 * @return              MSG_OK, MSG_TIMEOUT or MSG_RESET.
 */
static msg_t wait_event(I2CDriver *i2cp,
                        uint32_t event,
                        systime_t start,
                        systime_t deadline) {
  I2C_TypeDef *i2c = i2cp->i2c;

  for (;;) {
    if (I2C_CheckEvent(i2c, event) == READY) {
      return MSG_OK;
    }
    if (check_errors(i2cp)) {
      return MSG_RESET;
    }
    if (!chTimeIsInRangeX(chVTGetSystemTimeX(), start, deadline)) {
      i2cp->errors |= I2C_TIMEOUT;
      return MSG_TIMEOUT;
    }

    osalThreadSleepS(TIME_US2I(30));
  }
}

static msg_t wait_dma(I2CDriver *i2cp,
                      const ch32_dma_stream_t *dmastp,
                      systime_t start,
                      systime_t deadline) {
  (void)dmastp;

  const systime_t now = chVTGetSystemTimeX();
  if (!chTimeIsInRangeX(now, start, deadline)) {
    i2cp->errors |= I2C_TIMEOUT;
    return MSG_TIMEOUT;
  }
  const msg_t msg = osalThreadSuspendTimeoutS(&i2cp->thread,
                                              (sysinterval_t)(deadline - now));
  if (msg == MSG_TIMEOUT) {
    i2cp->errors |= I2C_TIMEOUT;
  }
  return msg;
}

/**
 * @brief   Aborts a transfer on error or timeout.
 */
static void abort_transfer(I2CDriver *i2cp) {

  I2C_DMACmd(i2cp->i2c, DISABLE);
  I2C_DMALastTransferCmd(i2cp->i2c, DISABLE);
  I2C_GenerateSTOP(i2cp->i2c, ENABLE);
  I2C_AcknowledgeConfig(i2cp->i2c, ENABLE);
}

static void i2c_dma_isr(void *p, uint32_t flags) {
  I2CDriver *i2cp = (I2CDriver *)p;

  osalSysLockFromISR();
  const msg_t m = ((flags & CH32_DMA_ISR_TEIF) != 0U)
                      ? (i2cp->errors |= I2C_BUS_ERROR, MSG_RESET)
                      : MSG_OK;
  if (i2cp->thread != NULL) {
    osalThreadResumeI(&i2cp->thread, m);
  }
  osalSysUnlockFromISR();
}

/**
 * @brief   Allocates and routes the DMA channels of an I2C unit.
 * @details Uses the resolver-assigned channels when CH32_*_DMA_STREAM macros
 *          are present, otherwise takes both channels from the free pool. The
 *          RX and TX request are then routed onto the allocated channels.
 *
 * @return              MSG_OK or MSG_RESET.
 */
static msg_t dma_setup(I2CDriver *i2cp) {
  uint32_t rxreq, txreq, prio;
  uint32_t rxstream = CH32_DMA_STREAM_ID_ANY;
  uint32_t txstream = CH32_DMA_STREAM_ID_ANY;

  if (i2cp->i2c == I2C1) {
    rxreq = CH32_DMAMUX_I2C1_RX;
    txreq = CH32_DMAMUX_I2C1_TX;
    prio  = CH32H417_I2C_I2C1_DMA_PRIORITY;
#if defined(CH32_I2C1_RX_DMA_STREAM) && defined(CH32_I2C1_TX_DMA_STREAM)
    rxstream = CH32_I2C1_RX_DMA_STREAM;
    txstream = CH32_I2C1_TX_DMA_STREAM;
#endif
  }
#if CH32H417_I2C_USE_I2C2
  else if (i2cp->i2c == I2C2) {
    rxreq = CH32_DMAMUX_I2C2_RX;
    txreq = CH32_DMAMUX_I2C2_TX;
    prio  = CH32H417_I2C_I2C2_DMA_PRIORITY;
#if defined(CH32_I2C2_RX_DMA_STREAM) && defined(CH32_I2C2_TX_DMA_STREAM)
    rxstream = CH32_I2C2_RX_DMA_STREAM;
    txstream = CH32_I2C2_TX_DMA_STREAM;
#endif
  }
#endif
#if CH32H417_I2C_USE_I2C3
  else if (i2cp->i2c == I2C3) {
    rxreq = CH32_DMAMUX_I2C3_RX;
    txreq = CH32_DMAMUX_I2C3_TX;
    prio  = CH32H417_I2C_I2C3_DMA_PRIORITY;
#if defined(CH32_I2C3_RX_DMA_STREAM) && defined(CH32_I2C3_TX_DMA_STREAM)
    rxstream = CH32_I2C3_RX_DMA_STREAM;
    txstream = CH32_I2C3_TX_DMA_STREAM;
#endif
  }
#endif
#if CH32H417_I2C_USE_I2C4
  else if (i2cp->i2c == I2C4) {
    rxreq = CH32_DMAMUX_I2C4_RX;
    txreq = CH32_DMAMUX_I2C4_TX;
    prio  = CH32H417_I2C_I2C4_DMA_PRIORITY;
#if defined(CH32_I2C4_RX_DMA_STREAM) && defined(CH32_I2C4_TX_DMA_STREAM)
    rxstream = CH32_I2C4_RX_DMA_STREAM;
    txstream = CH32_I2C4_TX_DMA_STREAM;
#endif
  }
#endif
  else {
    osalDbgAssert(false, "invalid I2C instance");
    return MSG_RESET;
  }
  if (i2cp->dmarx == NULL) {
    i2cp->dmarx = dmaStreamAllocI(rxstream, prio, i2c_dma_isr, i2cp);
    osalDbgAssert(i2cp->dmarx != NULL, "I2C RX DMA channel not available");
    if (i2cp->dmarx == NULL) {
      return MSG_RESET;
    }
  }
  if (i2cp->dmatx == NULL) {
    i2cp->dmatx = dmaStreamAllocI(txstream, prio, i2c_dma_isr, i2cp);
    osalDbgAssert(i2cp->dmatx != NULL, "I2C TX DMA channel not available");
    if (i2cp->dmatx == NULL) {
      ch32DmaStreamFreeI(i2cp->dmarx);
      i2cp->dmarx = NULL;
      return MSG_RESET;
    }
  }

  ch32DmaStreamSetPeripheral(i2cp->dmarx, &i2cp->i2c->DATAR);
  ch32DmaStreamSetPeripheral(i2cp->dmatx, &i2cp->i2c->DATAR);
  ch32DmaStreamSetRequest(i2cp->dmarx, rxreq);
  ch32DmaStreamSetRequest(i2cp->dmatx, txreq);

  return MSG_OK;
}

/*===========================================================================*/
/* Driver exported functions.                                                */
/*===========================================================================*/

/**
 * @brief   Low level I2C driver initialization.
 *
 * @notapi
 */
void i2c_lld_init(void) {

#if CH32H417_I2C_USE_I2C1 == TRUE
  i2cObjectInit(&I2CD1);
  I2CD1.thread = NULL;
#endif
#if CH32H417_I2C_USE_I2C2 == TRUE
  i2cObjectInit(&I2CD2);
  I2CD2.thread = NULL;
#endif
#if CH32H417_I2C_USE_I2C3 == TRUE
  i2cObjectInit(&I2CD3);
  I2CD3.thread = NULL;
#endif
#if CH32H417_I2C_USE_I2C4 == TRUE
  i2cObjectInit(&I2CD4);
  I2CD4.thread = NULL;
#endif
}

/**
 * @brief   Enables the bus clock of an I2C unit.
 */
static void unit_enable(I2C_TypeDef *u) {

  if (u == I2C1) {
    RCC_HB1PeriphClockCmd(RCC_HB1Periph_I2C1, ENABLE);
  }
#if CH32H417_I2C_USE_I2C2
  else if (u == I2C2) {
    RCC_HB1PeriphClockCmd(RCC_HB1Periph_I2C2, ENABLE);
  }
#endif
#if CH32H417_I2C_USE_I2C3
  else if (u == I2C3) {
    RCC_HB1PeriphClockCmd(RCC_HB1Periph_I2C3, ENABLE);
  }
#endif
#if CH32H417_I2C_USE_I2C4
  else if (u == I2C4) {
    RCC_HB2PeriphClockCmd(RCC_HB2Periph_I2C4, ENABLE);
  }
#endif
}

/**
 * @brief   I2C driver configuration and start.
 *
 * @param[in] i2cp      pointer to an @p I2CDriver object
 *
 * @notapi
 */
msg_t i2c_lld_start(I2CDriver *i2cp) {
  I2C_InitTypeDef init;
  msg_t dma_msg;

  unit_enable(i2cp->i2c);

  I2C_StructInit(&init);
  init.I2C_Mode = I2C_Mode_I2C;
  init.I2C_ClockSpeed = CH32H417_I2C1_CLOCK_SPEED;
  I2C_Init(i2cp->i2c, &init);
  I2C_Cmd(i2cp->i2c, ENABLE);

  dma_msg = dma_setup(i2cp);
  osalDbgAssert(dma_msg == MSG_OK, "I2C DMA channels not available");
  return (dma_msg == MSG_OK) ? HAL_RET_SUCCESS : HAL_RET_NO_RESOURCE;
}

/**
 * @brief   I2C driver stop.
 *
 * @param[in] i2cp      pointer to an @p I2CDriver object
 *
 * @notapi
 */
void i2c_lld_stop(I2CDriver *i2cp) {

  I2C_Cmd(i2cp->i2c, DISABLE);

  if (i2cp->dmarx != NULL) {
    ch32DmaStreamFreeI(i2cp->dmarx);
    i2cp->dmarx = NULL;
  }
  if (i2cp->dmatx != NULL) {
    ch32DmaStreamFreeI(i2cp->dmatx);
    i2cp->dmatx = NULL;
  }
}

/**
 * @brief   Releases the bus without disabling the peripheral.
 *
 * @notapi
 */
void i2c_lld_soft_stop(I2CDriver *i2cp) {

  abort_transfer(i2cp);

  /* Release the DMA streams on every soft stop, as the STM32 I2C LLD does.
     AP_HAL only calls i2cStart()/i2cSoftStop() around each transfer, so
     keeping the streams allocated here leaks two of the 16 DMA streams for
     every bus that is used and starves the SPI/IMU DMA allocations. */
  if (i2cp->dmarx != NULL) {
    ch32DmaStreamFreeI(i2cp->dmarx);
    i2cp->dmarx = NULL;
  }
  if (i2cp->dmatx != NULL) {
    ch32DmaStreamFreeI(i2cp->dmatx);
    i2cp->dmatx = NULL;
  }
}

/**
 * @brief   Master transmission with optional reception phase.
 *
 * @return              Operation status.
 *
 * @notapi
 */
msg_t i2c_lld_master_transmit_timeout(I2CDriver *i2cp,
                                      i2caddr_t addr,
                                      const uint8_t *txbuf,
                                      size_t txbytes,
                                      uint8_t *rxbuf,
                                      size_t rxbytes,
                                      sysinterval_t timeout) {
  I2C_TypeDef *i2c = i2cp->i2c;
  systime_t start = chVTGetSystemTimeX();
  systime_t deadline = chTimeAddX(start, timeout);
  msg_t msg;

  /* No channel could be allocated at start, the transfer cannot run.*/
  osalDbgAssert((i2cp->dmarx != NULL) && (i2cp->dmatx != NULL),
                "I2C DMA channels not allocated");
  if ((i2cp->dmarx == NULL) || (i2cp->dmatx == NULL)) {
    return MSG_RESET;
  }

  I2C_AcknowledgeConfig(i2c, ENABLE);

  /* The first START must be generated by software before waiting for EVT5.
     The WCH examples do the same: wait for an idle bus, generate START,
     then wait for I2C_EVENT_MASTER_MODE_SELECT.*/
  msg = wait_bus_idle(i2cp, start, deadline);
  if (msg != MSG_OK) {
    abort_transfer(i2cp);
    return msg;
  }

  I2C_GenerateSTART(i2c, ENABLE);
  msg = wait_event(i2cp, I2C_EVENT_MASTER_MODE_SELECT, start, deadline);
  if (msg != MSG_OK) {
    abort_transfer(i2cp);
    return msg;
  }

  I2C_Send7bitAddress(i2c, (uint8_t)(addr << 1),
                      I2C_Direction_Transmitter);
  msg = wait_event(i2cp, I2C_EVENT_MASTER_TRANSMITTER_MODE_SELECTED,
                   start, deadline);
  if (msg != MSG_OK) {
    abort_transfer(i2cp);
    return msg;
  }

  /* Data phase moved by DMA, the address phase above stays in PIO.*/
  if (txbytes > 0U) {
    ch32DmaStreamDisable(i2cp->dmatx);
    ch32DmaStreamSetMemory0(i2cp->dmatx, txbuf);
    ch32DmaStreamSetTransactionSize(i2cp->dmatx, txbytes);
    ch32DmaStreamSetMode(i2cp->dmatx,
                         CH32_DMA_CFGR_DIR_M2P | CH32_DMA_CFGR_MINC |
                         CH32_DMA_CFGR_PSIZE_BYTE | CH32_DMA_CFGR_MSIZE_BYTE);
    ch32DmaStreamClearInterrupt(i2cp->dmatx);
    /* 使能传输完成/错误中断, 供 i2c_dma_isr 唤醒 wait_dma */
    i2cp->dmatx->channel->CFGR |= CH32_DMA_CFGR_TCIE | CH32_DMA_CFGR_TEIE;

    I2C_DMACmd(i2c, ENABLE);
    ch32DmaStreamEnable(i2cp->dmatx);

    msg = wait_dma(i2cp, i2cp->dmatx, start, deadline);
    ch32DmaStreamDisable(i2cp->dmatx);
    I2C_DMACmd(i2c, DISABLE);
    if (msg != MSG_OK) {
      abort_transfer(i2cp);
      return msg;
    }
  }

  /* Waiting for the last byte to leave the shift register.*/
  msg = wait_event(i2cp, I2C_EVENT_MASTER_BYTE_TRANSMITTED, start, deadline);
  if (msg != MSG_OK) {
    abort_transfer(i2cp);
    return msg;
  }

  if (rxbytes == 0U) {
    I2C_GenerateSTOP(i2c, ENABLE);
    return MSG_OK;
  }

  /* Repeated start, read phase. */
  I2C_GenerateSTART(i2c, ENABLE);
  msg = wait_event(i2cp, I2C_EVENT_MASTER_MODE_SELECT, start, deadline);
  if (msg != MSG_OK) {
    abort_transfer(i2cp);
    return msg;
  }

  I2C_Send7bitAddress(i2c, (uint8_t)(addr << 1),
                      I2C_Direction_Receiver);
  msg = wait_event(i2cp, I2C_EVENT_MASTER_RECEIVER_MODE_SELECTED,
                   start, deadline);
  if (msg != MSG_OK) {
    abort_transfer(i2cp);
    return msg;
  }

  /* Receive phase via DMA. The last transfer command makes the hardware
     generate NACK and STOP after the last byte.*/
  ch32DmaStreamDisable(i2cp->dmarx);
  ch32DmaStreamSetMemory0(i2cp->dmarx, rxbuf);
  ch32DmaStreamSetTransactionSize(i2cp->dmarx, rxbytes);
  ch32DmaStreamSetMode(i2cp->dmarx,
                       CH32_DMA_CFGR_DIR_P2M | CH32_DMA_CFGR_MINC |
                       CH32_DMA_CFGR_PSIZE_BYTE | CH32_DMA_CFGR_MSIZE_BYTE);
  ch32DmaStreamClearInterrupt(i2cp->dmarx);
  /* 使能传输完成/错误中断, 供 i2c_dma_isr 唤醒 wait_dma */
  i2cp->dmarx->channel->CFGR |= CH32_DMA_CFGR_TCIE | CH32_DMA_CFGR_TEIE;

  I2C_DMALastTransferCmd(i2c, ENABLE);
  I2C_DMACmd(i2c, ENABLE);
  ch32DmaStreamEnable(i2cp->dmarx);

  msg = wait_dma(i2cp, i2cp->dmarx, start, deadline);
  ch32DmaStreamDisable(i2cp->dmarx);
  I2C_DMACmd(i2c, DISABLE);
  I2C_DMALastTransferCmd(i2c, DISABLE);
  if (msg != MSG_OK) {
    abort_transfer(i2cp);
    return msg;
  }

  I2C_AcknowledgeConfig(i2c, ENABLE);

  return MSG_OK;
}

/**
 * @brief   Master reception.
 *
 * @return              Operation status.
 *
 * @notapi
 */
msg_t i2c_lld_master_receive_timeout(I2CDriver *i2cp,
                                     i2caddr_t addr,
                                     uint8_t *rxbuf,
                                     size_t rxbytes,
                                     sysinterval_t timeout) {

  return i2c_lld_master_transmit_timeout(i2cp, addr, NULL, 0U,
                                         rxbuf, rxbytes, timeout);
}

#if (CH32H417_I2C_USE_I2C1 == TRUE) && !defined(__DOXYGEN__)
I2CDriver I2CD1 = {
  .i2c = I2C1
};
#endif
#if (CH32H417_I2C_USE_I2C2 == TRUE) && !defined(__DOXYGEN__)
I2CDriver I2CD2 = {
  .i2c = I2C2
};
#endif
#if (CH32H417_I2C_USE_I2C3 == TRUE) && !defined(__DOXYGEN__)
I2CDriver I2CD3 = {
  .i2c = I2C3
};
#endif
#if (CH32H417_I2C_USE_I2C4 == TRUE) && !defined(__DOXYGEN__)
I2CDriver I2CD4 = {
  .i2c = I2C4
};
#endif

#endif /* HAL_USE_I2C == TRUE */

/** @} */
