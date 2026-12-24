/*++

Module Name:   spi.c

Abstract:      Qualcomm QUPv3 GENI SPI master (QUP0_SE2) in FIFO polling mode,
               GCC clock voting, and the GPIO 86 hardware-reset pulse.

Safety rules enforced here:
  * Only three MMIO windows are ever mapped: the SE (0x04A88000), the GCC
    (0x01400000) and the single TLMM page of GPIO 86.  The TLMM pages of GPIO
    6, 7, 71, 80 (SPI pins) and 105 (IRQ) are never mapped, so a stray write
    to them is impossible by construction.
  * Every wait loop is bounded; no function here can spin forever.
  * Nothing here runs above PASSIVE_LEVEL.

NOTE: the 8-bit TX/RX packing vectors (SpiProgramPacking) follow the Linux
      geni_se_config_packing() layout, one byte per FIFO word.  If the very
      first Identify read in CreekTouch.log shows garbage instead of 0xA5,
      that function is the first thing to re-check against the SE hardware
      programming guide.

--*/

#include "driver.h"

#define RD32(base, off)         READ_REGISTER_ULONG((PULONG)((base) + (off)))
#define WR32(base, off, val)    WRITE_REGISTER_ULONG((PULONG)((base) + (off)), (ULONG)(val))

#define SE_RD(c, off)           RD32((c)->SeBase,  (off))
#define SE_WR(c, off, v)        WR32((c)->SeBase,  (off), (v))
#define GCC_RD(c, off)          RD32((c)->GccBase, (off))
#define GCC_WR(c, off, v)       WR32((c)->GccBase, (off), (v))

/* ------------------------------------------------------------------------ */
/*  MMIO mapping                                                            */
/* ------------------------------------------------------------------------ */

static PUCHAR CtMapOne(_In_ ULONGLONG Phys, _In_ SIZE_T Size, _In_ PCSTR Name)
{
    PHYSICAL_ADDRESS pa;
    PVOID            va;

    pa.QuadPart = (LONGLONG)Phys;
    va = MmMapIoSpaceEx(pa, Size, PAGE_READWRITE | PAGE_NOCACHE);
    if (va == NULL) {
        CtLog("SPI: MmMapIoSpaceEx(%s phys=0x%I64X size=0x%IX) FAILED", Name, Phys, Size);
    } else {
        CtLog("SPI: mapped %s phys=0x%I64X size=0x%IX -> %p", Name, Phys, Size, va);
    }
    return (PUCHAR)va;
}

NTSTATUS CtMapHardware(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    if (Ctx->SeBase != NULL) {
        return STATUS_SUCCESS;
    }

    Ctx->SeBase = CtMapOne(CT_SE_PHYS, CT_SE_SIZE, "QUP0_SE2");
    Ctx->GccBase = CtMapOne(CT_GCC_PHYS, CT_GCC_SIZE, "GCC");
    Ctx->RstBase = CtMapOne(CT_RESET_PHYS, CT_RESET_SIZE, "TLMM-GPIO86");

    if (Ctx->SeBase == NULL || Ctx->GccBase == NULL || Ctx->RstBase == NULL) {
        CtUnmapHardware(Ctx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

VOID CtUnmapHardware(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    if (Ctx->SeBase != NULL) {
        MmUnmapIoSpace(Ctx->SeBase, CT_SE_SIZE);
        Ctx->SeBase = NULL;
    }
    if (Ctx->GccBase != NULL) {
        MmUnmapIoSpace(Ctx->GccBase, CT_GCC_SIZE);
        Ctx->GccBase = NULL;
    }
    if (Ctx->RstBase != NULL) {
        MmUnmapIoSpace(Ctx->RstBase, CT_RESET_SIZE);
        Ctx->RstBase = NULL;
    }
}

/* ------------------------------------------------------------------------ */
/*  GCC clocks                                                              */
/* ------------------------------------------------------------------------ */

NTSTATUS SpiEnableClocks(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    ULONG vote, cbcr, rcg, rcgCfg;
    ULONG i;

    if (Ctx->GccBase == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    vote = GCC_RD(Ctx, GCC_APCS_CLK_VOTE);
    CtLog("GCC: APCS vote before = 0x%08lX", vote);

    /* remember which bits WE turn on, so shutdown never drops anyone else's */
    Ctx->GccVotedByUs |= GCC_VOTE_ALL & ~vote;
    GCC_WR(Ctx, GCC_APCS_CLK_VOTE, vote | GCC_VOTE_ALL);
    (VOID)GCC_RD(Ctx, GCC_APCS_CLK_VOTE);           /* post the write */

    rcg    = GCC_RD(Ctx, GCC_QUP0_S2_RCG_CMD);
    rcgCfg = GCC_RD(Ctx, GCC_QUP0_S2_RCG_CFG);
    CtLog("GCC: QUP0_S2 RCG_CMD=0x%08lX RCG_CFG=0x%08lX", rcg, rcgCfg);

    if (rcg & GCC_RCG_CMD_ROOT_OFF) {
        /* root is parked: kick an update so the (already programmed) config applies */
        GCC_WR(Ctx, GCC_QUP0_S2_RCG_CMD, rcg | GCC_RCG_CMD_UPDATE);
        for (i = 0; i < 100; i++) {
            if (!(GCC_RD(Ctx, GCC_QUP0_S2_RCG_CMD) & GCC_RCG_CMD_UPDATE)) {
                break;
            }
            KeStallExecutionProcessor(10);
        }
        rcg = GCC_RD(Ctx, GCC_QUP0_S2_RCG_CMD);
        CtLog("GCC: QUP0_S2 RCG_CMD after update = 0x%08lX", rcg);
    }

    /* branch clock must report ON (bit31 CLK_OFF == 0) */
    cbcr = 0;
    for (i = 0; i < 1000; i++) {
        cbcr = GCC_RD(Ctx, GCC_QUP0_S2_CBCR);
        if (!(cbcr & GCC_CBCR_CLK_OFF)) {
            break;
        }
        KeStallExecutionProcessor(10);
    }

    CtLog("GCC: APCS vote after = 0x%08lX, QUP0_S2_CBCR = 0x%08lX (%s)",
          GCC_RD(Ctx, GCC_APCS_CLK_VOTE), cbcr,
          (cbcr & GCC_CBCR_CLK_OFF) ? "CLK_OFF still set" : "clock ON");

    if (cbcr & GCC_CBCR_CLK_OFF) {
        return STATUS_DEVICE_NOT_READY;
    }
    return STATUS_SUCCESS;
}

static VOID SpiReleaseClocks(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    if (Ctx->GccBase != NULL && Ctx->GccVotedByUs != 0) {
        ULONG vote = GCC_RD(Ctx, GCC_APCS_CLK_VOTE);
        GCC_WR(Ctx, GCC_APCS_CLK_VOTE, vote & ~Ctx->GccVotedByUs);
        CtLog("GCC: released our vote bits 0x%lX", Ctx->GccVotedByUs);
    }
    Ctx->GccVotedByUs = 0;
}

/* ------------------------------------------------------------------------ */
/*  GENI SPI master                                                         */
/* ------------------------------------------------------------------------ */

/* geni_se_config_packing(): 8-bit words, ONE word per FIFO entry. */
static VOID SpiProgramPacking(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    /* vector: [9:5]=start bit, [4]=direction, [3]=stop, [2:0]=bits-1 */
    ULONG vec = (0u << 5) | (1u << 4) | (1u << 3) | (8u - 1u);

    SE_WR(Ctx, SE_GENI_TX_PACKING_CFG0, vec);
    SE_WR(Ctx, SE_GENI_TX_PACKING_CFG1, 0);
    SE_WR(Ctx, SE_GENI_RX_PACKING_CFG0, vec);
    SE_WR(Ctx, SE_GENI_RX_PACKING_CFG1, 0);
}

static VOID SpiClearIrq(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    SE_WR(Ctx, SE_GENI_M_IRQ_CLEAR, SE_RD(Ctx, SE_GENI_M_IRQ_STATUS));
    SE_WR(Ctx, SE_GENI_S_IRQ_CLEAR, 0xFFFFFFFFu);
}

static VOID SpiDrainRx(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    ULONG guard = 256;
    while (guard--) {
        ULONG wc = SE_RD(Ctx, SE_GENI_RX_FIFO_STATUS) & RX_FIFO_WC_MSK;
        if (wc == 0) {
            break;
        }
        while (wc--) {
            (VOID)SE_RD(Ctx, SE_GENI_RX_FIFOn);
        }
    }
}

/* Cancel, then abort, a running command.  Bounded. */
static VOID SpiCancel(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    ULONG i;
    BOOLEAN done = FALSE;

    SE_WR(Ctx, SE_GENI_M_CMD_CTRL_REG, M_GENI_CMD_CANCEL);
    for (i = 0; i < 2000; i++) {                    /* ~20 ms */
        if (SE_RD(Ctx, SE_GENI_M_IRQ_STATUS) & (M_CMD_CANCEL | M_CMD_DONE)) {
            done = TRUE;
            break;
        }
        KeStallExecutionProcessor(10);
    }
    if (!done) {
        SE_WR(Ctx, SE_GENI_M_CMD_CTRL_REG, M_GENI_CMD_ABORT);
        for (i = 0; i < 2000; i++) {
            if (SE_RD(Ctx, SE_GENI_M_IRQ_STATUS) & (M_CMD_ABORT | M_CMD_DONE)) {
                break;
            }
            KeStallExecutionProcessor(10);
        }
    }
    SpiClearIrq(Ctx);
    SpiDrainRx(Ctx);
}

NTSTATUS SpiInit(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    ULONG fw, sfw, proto, hw0, hw1, status;

    if (Ctx->SeBase == NULL || Ctx->GccBase == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    Ctx->SpiReady = FALSE;

    status = SE_RD(Ctx, SE_GENI_STATUS);
    fw     = SE_RD(Ctx, GENI_FW_REVISION_RO);
    sfw    = SE_RD(Ctx, GENI_S_FW_REVISION_RO);
    proto  = (fw >> GENI_FW_PROTO_SHIFT) & GENI_FW_PROTO_MASK;
    hw0    = SE_RD(Ctx, SE_HW_PARAM_0);
    hw1    = SE_RD(Ctx, SE_HW_PARAM_1);

    CtLog("GENI: STATUS=0x%08lX FW_REV=0x%08lX S_FW_REV=0x%08lX proto=%lu (SPI=%lu)",
          status, fw, sfw, proto, GENI_PROTO_SPI);
    CtLog("GENI: HW_PARAM_0=0x%08lX HW_PARAM_1=0x%08lX", hw0, hw1);

    if (fw == 0 || fw == 0xFFFFFFFFu) {
        CtLog("GENI: FW revision reads 0x%08lX - SE not alive, aborting SPI init", fw);
        return STATUS_DEVICE_NOT_READY;
    }
    if (proto != GENI_PROTO_SPI) {
        /* Firmware for another protocol is loaded; never reprogram it blindly. */
        CtLog("GENI: SE firmware protocol %lu is not SPI - refusing to init", proto);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Ctx->TxDepth = (hw0 >> 16) & 0x3F;
    Ctx->RxDepth = (hw1 >> 16) & 0x3F;
    if (Ctx->TxDepth == 0) { Ctx->TxDepth = 16; }
    if (Ctx->RxDepth == 0) { Ctx->RxDepth = 16; }
    CtLog("GENI: TX FIFO depth=%lu words, RX FIFO depth=%lu words", Ctx->TxDepth, Ctx->RxDepth);

    /* clock gating on, IO defaults, FIFO (non-DMA) mode */
    SE_WR(Ctx, SE_GENI_CGC_CTRL, SE_RD(Ctx, SE_GENI_CGC_CTRL) | 0x7Fu);
    SE_WR(Ctx, SE_DMA_GENERAL_CFG, 0x0Fu);
    SE_WR(Ctx, SE_GENI_DMA_MODE_EN, 0);

    /* serial clock: XO / 2 = 9.6 MHz */
    SE_WR(Ctx, SE_GENI_CLK_SEL, CT_SPI_CLK_SEL);
    SE_WR(Ctx, GENI_SER_M_CLK_CFG, (CT_SPI_CLK_DIV << 4) | 1u /* SER_CLK_EN */);

    /* Mode 3: CPOL=1 CPHA=1, CS0, 8-bit words, master */
    SE_WR(Ctx, SE_SPI_CPHA, SPI_CPHA_BIT);
    SE_WR(Ctx, SE_SPI_CPOL, SPI_CPOL_BIT);
    SE_WR(Ctx, SE_SPI_LOOPBACK, 0);
    SE_WR(Ctx, SE_SPI_DEMUX_SEL, 0);                /* CS0 */
    SE_WR(Ctx, SE_SPI_DEMUX_OUTPUT_INV, 0);         /* CS active low */
    SE_WR(Ctx, SE_SPI_TRANS_CFG, 0);                /* no CS toggle, no fragmentation */
    SE_WR(Ctx, SE_SPI_WORD_LEN, 8u - SPI_MIN_WORD_LEN);
    SpiProgramPacking(Ctx);

    SE_WR(Ctx, SE_GENI_M_IRQ_EN, M_IRQ_EN_MASK);
    SpiClearIrq(Ctx);
    SpiDrainRx(Ctx);

    CtLog("GENI: SPI mode 3 @ 9.6 MHz configured (M_CLK_CFG=0x%08lX CPOL=0x%lX CPHA=0x%lX WORD_LEN=0x%lX)",
          SE_RD(Ctx, GENI_SER_M_CLK_CFG), SE_RD(Ctx, SE_SPI_CPOL),
          SE_RD(Ctx, SE_SPI_CPHA), SE_RD(Ctx, SE_SPI_WORD_LEN));

    Ctx->SpiReady = TRUE;
    return STATUS_SUCCESS;
}

VOID SpiShutdown(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    if (Ctx->SeBase != NULL && Ctx->SpiReady) {
        SpiCancel(Ctx);
        SE_WR(Ctx, SE_GENI_M_IRQ_EN, 0);
    }
    Ctx->SpiReady = FALSE;
    SpiReleaseClocks(Ctx);
}

/*
 * One chip-select-framed, full-duplex transfer of Length bytes.
 * Tx == NULL  -> zeros are clocked out.
 * Rx == NULL  -> received bytes are discarded.
 * Bounded by CT_SPI_XFER_TIMEOUT_MS.
 */
NTSTATUS SpiTransfer(_In_ PCT_DEVICE_CONTEXT Ctx,
                     _In_reads_bytes_opt_(Length) const UCHAR *Tx,
                     _Out_writes_bytes_opt_(Length) UCHAR *Rx,
                     _In_ ULONG Length)
{
    ULONG       txDone = 0, rxDone = 0;
    ULONG       irq;
    ULONGLONG   deadline;
    NTSTATUS    status = STATUS_SUCCESS;

    if (!Ctx->SpiReady || Ctx->SeBase == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Length == 0 || Length > CT_SPI_MAX_XFER) {
        return STATUS_INVALID_PARAMETER;
    }

    SpiClearIrq(Ctx);
    SE_WR(Ctx, SE_SPI_TX_TRANS_LEN, Length);
    SE_WR(Ctx, SE_SPI_RX_TRANS_LEN, Length);
    SE_WR(Ctx, SE_GENI_M_CMD0, (SPI_FULL_DUPLEX << M_OPCODE_SHFT));

    deadline = KeQueryInterruptTime() + (ULONGLONG)CT_SPI_XFER_TIMEOUT_MS * 10000ULL;

    for (;;) {
        BOOLEAN progress = FALSE;

        /* ---- fill TX ---- */
        if (txDone < Length) {
            ULONG used = SE_RD(Ctx, SE_GENI_TX_FIFO_STATUS) & TX_FIFO_WC_MSK;
            while (txDone < Length && used < Ctx->TxDepth) {
                SE_WR(Ctx, SE_GENI_TX_FIFOn, (Tx != NULL) ? Tx[txDone] : 0u);
                txDone++;
                used++;
                progress = TRUE;
            }
        }

        /* ---- drain RX ---- */
        {
            ULONG wc = SE_RD(Ctx, SE_GENI_RX_FIFO_STATUS) & RX_FIFO_WC_MSK;
            while (wc != 0 && rxDone < Length) {
                ULONG w = SE_RD(Ctx, SE_GENI_RX_FIFOn);
                if (Rx != NULL) {
                    Rx[rxDone] = (UCHAR)(w & 0xFF);
                }
                rxDone++;
                wc--;
                progress = TRUE;
            }
        }

        irq = SE_RD(Ctx, SE_GENI_M_IRQ_STATUS);
        if (irq & M_IRQ_ERR_MASK) {
            CtLog("SPI: xfer error irq=0x%08lX (tx=%lu rx=%lu of %lu)", irq, txDone, rxDone, Length);
            status = STATUS_IO_DEVICE_ERROR;
            break;
        }
        if ((irq & M_CMD_DONE) && rxDone >= Length) {
            break;
        }
        if ((irq & M_CMD_DONE) && !progress) {
            /* command finished; pick up whatever is left once more, then stop */
            ULONG wc = SE_RD(Ctx, SE_GENI_RX_FIFO_STATUS) & RX_FIFO_WC_MSK;
            if (wc == 0) {
                CtLog("SPI: xfer done early (rx=%lu of %lu)", rxDone, Length);
                status = STATUS_IO_DEVICE_ERROR;
                break;
            }
        }

        if (KeQueryInterruptTime() > deadline) {
            CtLog("SPI: xfer TIMEOUT irq=0x%08lX tx=%lu rx=%lu of %lu", irq, txDone, rxDone, Length);
            status = STATUS_IO_TIMEOUT;
            break;
        }
        if (!progress) {
            KeStallExecutionProcessor(2);
        }
    }

    if (!NT_SUCCESS(status)) {
        SpiCancel(Ctx);
    } else {
        SpiClearIrq(Ctx);
    }
    return status;
}

/* ------------------------------------------------------------------------ */
/*  Hardware reset: GPIO 86 only                                            */
/* ------------------------------------------------------------------------ */

NTSTATUS HwResetPulse(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    if (Ctx->RstBase == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    /* GPIO function, output enabled, pull-up, 8 mA - then drive */
    WR32(Ctx->RstBase, TLMM_GPIO_CFG, CT_RESET_CFG_VALUE);
    WR32(Ctx->RstBase, TLMM_GPIO_IO, TLMM_IO_OUT);              /* high (idle) */
    (VOID)RD32(Ctx->RstBase, TLMM_GPIO_IO);

    CtLog("RESET: GPIO%d CFG=0x%08lX -> low %d ms, high %d ms",
          CT_RESET_GPIO, RD32(Ctx->RstBase, TLMM_GPIO_CFG),
          CT_RESET_LOW_MS, CT_RESET_HIGH_MS);

    WR32(Ctx->RstBase, TLMM_GPIO_IO, 0);                        /* assert reset */
    if (!CtSleepMs(Ctx, CT_RESET_LOW_MS)) {
        WR32(Ctx->RstBase, TLMM_GPIO_IO, TLMM_IO_OUT);          /* never leave it held */
        return STATUS_CANCELLED;
    }
    WR32(Ctx->RstBase, TLMM_GPIO_IO, TLMM_IO_OUT);              /* release */
    if (!CtSleepMs(Ctx, CT_RESET_HIGH_MS)) {
        return STATUS_CANCELLED;
    }

    CtLog("RESET: GPIO%d IO readback=0x%08lX", CT_RESET_GPIO, RD32(Ctx->RstBase, TLMM_GPIO_IO));
    return STATUS_SUCCESS;
}
