/*++

Module Name:

    i2c.c

Abstract:

    Qualcomm SM6225 (Khaje) GCC clock branch enablement and QUPv3 GENI
    I2C master (QUP0_SE1 @ 0x04A84000, 400 kHz Fast Mode from 19.2 MHz XO).

    Every polling loop enforces a strict timeout using KeStallExecutionProcessor
    or KeDelayExecutionThread. On NACK, bus error, or timeout, the controller
    cancels/aborts the active command and clears IRQ flags so the serial engine
    never hangs.

Environment:

    Kernel mode (PASSIVE_LEVEL only)

--*/

#include "driver.h"

static __forceinline
ULONG
CreekMmioRead32(
    _In_ PUCHAR Base,
    _In_ ULONG Offset
    )
{
    return READ_REGISTER_ULONG((PULONG)(Base + Offset));
}

static __forceinline
VOID
CreekMmioWrite32(
    _In_ PUCHAR Base,
    _In_ ULONG Offset,
    _In_ ULONG Value
    )
{
    WRITE_REGISTER_ULONG((PULONG)(Base + Offset), Value);
}

static
VOID
CreekI2cDelayUs(
    _In_ ULONG Microseconds
    )
{
    if (Microseconds >= 1000UL && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER interval;
        interval.QuadPart = -((LONGLONG)Microseconds * 10LL);
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
    } else {
        KeStallExecutionProcessor(Microseconds);
    }
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CreekClockEnableQup0Se1(
    _In_ PCREEK_DEVICE_CONTEXT Context
    )
{
    ULONG voteBefore;
    ULONG voteAfter;
    ULONG cbcr;
    ULONG rcgCmd;
    ULONG elapsedUs = 0;

    if (Context->GccApcsBase == NULL || Context->GccCbcrBase == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    // Read-modify-write APCS vote register so unrelated clocks remain untouched.
    voteBefore = CreekMmioRead32(Context->GccApcsBase, GCC_APCS_VOTE_PAGE_OFF);
    voteAfter = voteBefore | GCC_APCS_VOTE_QUP0_SE1_MASK;
    CreekMmioWrite32(Context->GccApcsBase, GCC_APCS_VOTE_PAGE_OFF, voteAfter);

    cbcr = CreekMmioRead32(Context->GccCbcrBase, GCC_QUP0_S1_CBCR_PAGE_OFF);
    rcgCmd = CreekMmioRead32(Context->GccCbcrBase, GCC_QUP0_S1_RCG_CMD_PAGE_OFF);

    CreekLog(
        "GCC QUP0_SE1 pre-enable: APCS_VOTE(0x%05X)=0x%08X->0x%08X, CBCR(0x%05X)=0x%08X, RCG_CMD(0x%05X)=0x%08X",
        GCC_APCS_VOTE_OFFSET,
        voteBefore,
        voteAfter,
        GCC_QUP0_S1_CBCR_OFFSET,
        cbcr,
        GCC_QUP0_S1_RCG_CMD_OFFSET,
        rcgCmd);

    // Ensure root clock generator is running (XO 19.2 MHz is already configured by ABL/UEFI).
    if ((rcgCmd & GCC_RCG_CMD_ROOT_OFF) != 0) {
        CreekMmioWrite32(
            Context->GccCbcrBase,
            GCC_QUP0_S1_RCG_CMD_PAGE_OFF,
            rcgCmd | GCC_RCG_CMD_ROOT_EN | GCC_RCG_CMD_UPDATE);

        elapsedUs = 0;
        while (elapsedUs < CREEK_MAX_CLK_TIMEOUT_US) {
            rcgCmd = CreekMmioRead32(Context->GccCbcrBase, GCC_QUP0_S1_RCG_CMD_PAGE_OFF);
            if ((rcgCmd & GCC_RCG_CMD_UPDATE) == 0 && (rcgCmd & GCC_RCG_CMD_ROOT_OFF) == 0) {
                break;
            }
            KeStallExecutionProcessor(10);
            elapsedUs += 10;
        }

        if (elapsedUs >= CREEK_MAX_CLK_TIMEOUT_US) {
            CreekLog("GCC WARNING: QUP0_S1 RCG_CMD did not settle (0x%08X)", rcgCmd);
        }
    }

    // Enable branch clock if disabled.
    if ((cbcr & GCC_CBCR_CLK_ENABLE) == 0) {
        CreekMmioWrite32(
            Context->GccCbcrBase,
            GCC_QUP0_S1_CBCR_PAGE_OFF,
            cbcr | GCC_CBCR_CLK_ENABLE);
    }

    // Wait for CLK_OFF (bit 31) to clear.
    elapsedUs = 0;
    while (elapsedUs < CREEK_MAX_CLK_TIMEOUT_US) {
        cbcr = CreekMmioRead32(Context->GccCbcrBase, GCC_QUP0_S1_CBCR_PAGE_OFF);
        if ((cbcr & GCC_CBCR_CLK_OFF) == 0) {
            break;
        }
        KeStallExecutionProcessor(10);
        elapsedUs += 10;
    }

    CreekLog(
        "GCC QUP0_SE1 post-enable: CBCR=0x%08X, RCG_CMD=0x%08X, elapsed=%lu us",
        cbcr,
        CreekMmioRead32(Context->GccCbcrBase, GCC_QUP0_S1_RCG_CMD_PAGE_OFF),
        elapsedUs);

    if ((cbcr & GCC_CBCR_CLK_OFF) != 0) {
        CreekLog("GCC ERROR: QUP0_S1_CBCR CLK_OFF remained asserted!");
        return STATUS_IO_TIMEOUT;
    }

    Context->ClocksEnabled = TRUE;
    return STATUS_SUCCESS;
}

static
VOID
CreekI2cCancelAndAbort(
    _In_ PCREEK_DEVICE_CONTEXT Context
    )
{
    ULONG elapsedUs;
    ULONG irq;
    ULONG statusReg;

    statusReg = CreekMmioRead32(Context->QupBase, GENI_STATUS);
    if ((statusReg & GENI_STATUS_M_CMD_ACTIVE) == 0) {
        CreekMmioWrite32(Context->QupBase, GENI_M_IRQ_CLEAR, 0xFFFFFFFFUL);
        return;
    }

    // First try graceful CANCEL.
    CreekMmioWrite32(Context->QupBase, GENI_M_IRQ_CLEAR, GENI_M_IRQ_CMD_CANCEL);
    CreekMmioWrite32(Context->QupBase, GENI_M_CMD_CTRL_REG, GENI_M_CMD_CTRL_CANCEL);

    elapsedUs = 0;
    while (elapsedUs < CREEK_MAX_ABORT_TIMEOUT_US) {
        irq = CreekMmioRead32(Context->QupBase, GENI_M_IRQ_STATUS);
        if ((irq & GENI_M_IRQ_CMD_CANCEL) != 0) {
            break;
        }
        KeStallExecutionProcessor(20);
        elapsedUs += 20;
    }

    // If still active, force ABORT.
    statusReg = CreekMmioRead32(Context->QupBase, GENI_STATUS);
    if ((statusReg & GENI_STATUS_M_CMD_ACTIVE) != 0) {
        CreekMmioWrite32(Context->QupBase, GENI_M_IRQ_CLEAR, GENI_M_IRQ_CMD_ABORT);
        CreekMmioWrite32(Context->QupBase, GENI_M_CMD_CTRL_REG, GENI_M_CMD_CTRL_ABORT);

        elapsedUs = 0;
        while (elapsedUs < CREEK_MAX_ABORT_TIMEOUT_US) {
            irq = CreekMmioRead32(Context->QupBase, GENI_M_IRQ_STATUS);
            if ((irq & GENI_M_IRQ_CMD_ABORT) != 0) {
                break;
            }
            KeStallExecutionProcessor(20);
            elapsedUs += 20;
        }
    }

    // Drain any stale RX FIFO words with a bounded loop.
    for (elapsedUs = 0; elapsedUs < 64; elapsedUs++) {
        ULONG rxCnt = CreekMmioRead32(Context->QupBase, GENI_RX_FIFO_STATUS) & 0x3FUL;
        if (rxCnt == 0) {
            break;
        }
        (VOID)CreekMmioRead32(Context->QupBase, GENI_RX_FIFO0);
    }

    CreekMmioWrite32(Context->QupBase, GENI_M_IRQ_CLEAR, 0xFFFFFFFFUL);
}

static
NTSTATUS
CreekI2cWaitForCommand(
    _In_ PCREEK_DEVICE_CONTEXT Context,
    _Out_ PULONG FinalIrqStatus
    )
{
    ULONG elapsedUs = 0;
    ULONG irq = 0;

    *FinalIrqStatus = 0;

    while (elapsedUs < CREEK_MAX_I2C_TIMEOUT_US) {
        irq = CreekMmioRead32(Context->QupBase, GENI_M_IRQ_STATUS);

        if ((irq & GENI_M_IRQ_ERR_MASK) != 0) {
            *FinalIrqStatus = irq;
            CreekI2cCancelAndAbort(Context);

            if ((irq & GENI_M_IRQ_I2C_NACK) != 0) {
                return STATUS_DEVICE_NOT_CONNECTED;
            }
            if ((irq & (GENI_M_IRQ_I2C_BUS_PROTO | GENI_M_IRQ_I2C_ARB_LOST)) != 0) {
                return STATUS_IO_DEVICE_ERROR;
            }
            return STATUS_UNSUCCESSFUL;
        }

        if ((irq & GENI_M_IRQ_CMD_DONE) != 0) {
            *FinalIrqStatus = irq;
            CreekMmioWrite32(Context->QupBase, GENI_M_IRQ_CLEAR, irq);
            return STATUS_SUCCESS;
        }

        CreekI2cDelayUs(25);
        elapsedUs += 25;
    }

    *FinalIrqStatus = irq;
    CreekI2cCancelAndAbort(Context);
    return STATUS_IO_TIMEOUT;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CreekI2cInitialize(
    _In_ PCREEK_DEVICE_CONTEXT Context
    )
{
    ULONG fwRev;
    ULONG sFwRev;
    ULONG proto;
    ULONG hwParam0;
    ULONG hwParam1;
    ULONG serClkCfg;
    ULONG statusReg;

    if (Context->QupBase == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (!Context->ClocksEnabled) {
        NTSTATUS clkStatus = CreekClockEnableQup0Se1(Context);
        if (!NT_SUCCESS(clkStatus)) {
            return clkStatus;
        }
    }

    fwRev = CreekMmioRead32(Context->QupBase, GENI_FW_REVISION_RO);
    sFwRev = CreekMmioRead32(Context->QupBase, GENI_S_FW_REVISION_RO);
    hwParam0 = CreekMmioRead32(Context->QupBase, GENI_HW_PARAM_0);
    hwParam1 = CreekMmioRead32(Context->QupBase, GENI_HW_PARAM_1);
    proto = (fwRev >> GENI_FW_REV_PROTO_SHFT) & GENI_FW_REV_PROTO_MASK;

    CreekLog(
        "QUP0_SE1 GENI: FW_REV=0x%08X (proto=%lu), S_FW_REV=0x%08X, HW_PARAM0=0x%08X, HW_PARAM1=0x%08X",
        fwRev,
        proto,
        sFwRev,
        hwParam0,
        hwParam1);

    if (proto != GENI_PROTO_I2C) {
        CreekLog("QUP0_SE1 WARNING: Expected I2C proto (3), read %lu; aborting init for safety", proto);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    // Abort any leftover transfer from UEFI/bootloader.
    statusReg = CreekMmioRead32(Context->QupBase, GENI_STATUS);
    if ((statusReg & GENI_STATUS_M_CMD_ACTIVE) != 0) {
        CreekLog("QUP0_SE1: Clearing stale active command (GENI_STATUS=0x%08X)", statusReg);
        CreekI2cCancelAndAbort(Context);
    }

    // Select FIFO mode and clear pending interrupts.
    CreekMmioWrite32(Context->QupBase, GENI_DMA_MODE_EN, 0UL);
    CreekMmioWrite32(Context->QupBase, GENI_M_IRQ_EN, 0UL);
    CreekMmioWrite32(Context->QupBase, GENI_M_IRQ_CLEAR, 0xFFFFFFFFUL);

    // Select default SE root clock source (19.2 MHz XO) & 400 kHz Fast Mode timings.
    CreekMmioWrite32(Context->QupBase, GENI_CLK_SEL, 0UL);
    serClkCfg = (GENI_I2C_400KHZ_CLK_DIV << GENI_SER_CLK_DIV_SHFT) | GENI_SER_CLK_EN;
    CreekMmioWrite32(Context->QupBase, GENI_SER_M_CLK_CFG, serClkCfg);
    CreekMmioWrite32(Context->QupBase, GENI_I2C_SCL_COUNTERS, GENI_I2C_400KHZ_SCL_COUNTERS);
    CreekMmioWrite32(Context->QupBase, GENI_I2C_DELAY_COUNTER, 0UL);

    // Configure deterministic 1-byte-per-word LSB-first packing for TX and RX.
    CreekMmioWrite32(Context->QupBase, GENI_BYTE_GRAN, 0UL);
    CreekMmioWrite32(Context->QupBase, GENI_TX_PACKING_CFG0, GENI_PACKING_1BPW_8BIT_CFG0);
    CreekMmioWrite32(Context->QupBase, GENI_TX_PACKING_CFG1, GENI_PACKING_1BPW_8BIT_CFG1);
    CreekMmioWrite32(Context->QupBase, GENI_RX_PACKING_CFG0, GENI_PACKING_1BPW_8BIT_CFG0);
    CreekMmioWrite32(Context->QupBase, GENI_RX_PACKING_CFG1, GENI_PACKING_1BPW_8BIT_CFG1);

    // Reset watermarks (we poll status directly, no NVIC interrupt line claimed).
    CreekMmioWrite32(Context->QupBase, GENI_TX_WATERMARK_REG, 1UL);
    CreekMmioWrite32(Context->QupBase, GENI_RX_WATERMARK_REG, 1UL);

    // Enable IRQ status latch bits (CPU interrupt remains masked if desired, polling IRQ_STATUS).
    CreekMmioWrite32(
        Context->QupBase,
        GENI_M_IRQ_EN,
        GENI_M_IRQ_CMD_DONE |
        GENI_M_IRQ_CMD_CANCEL |
        GENI_M_IRQ_CMD_ABORT |
        GENI_M_IRQ_RX_FIFO_LAST |
        GENI_M_IRQ_RX_FIFO_WATERMARK |
        GENI_M_IRQ_TX_FIFO_WATERMARK |
        GENI_M_IRQ_ERR_MASK);

    CreekLog(
        "QUP0_SE1 initialized: SER_M_CLK_CFG=0x%08X, SCL_COUNTERS=0x%08X, PACKING=0x%08X",
        serClkCfg,
        GENI_I2C_400KHZ_SCL_COUNTERS,
        GENI_PACKING_1BPW_8BIT_CFG0);

    Context->I2cInitialized = TRUE;
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CreekI2cWriteByte(
    _In_ PCREEK_DEVICE_CONTEXT Context,
    _In_ UCHAR SlaveAddress,
    _In_ UCHAR Register,
    _In_ UCHAR Value
    )
{
    ULONG cmd0;
    ULONG irq = 0;
    NTSTATUS status;

    if (!Context->I2cInitialized || Context->QupBase == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    if ((CreekMmioRead32(Context->QupBase, GENI_STATUS) & GENI_STATUS_M_CMD_ACTIVE) != 0) {
        CreekI2cCancelAndAbort(Context);
    }

    CreekMmioWrite32(Context->QupBase, GENI_M_IRQ_CLEAR, 0xFFFFFFFFUL);
    CreekMmioWrite32(Context->QupBase, GENI_I2C_TX_TRANS_LEN, 2UL);

    cmd0 = (GENI_I2C_OP_WRITE << GENI_M_CMD0_OPCODE_SHFT) |
           (((ULONG)(SlaveAddress & GENI_I2C_SLV_ADDR_MASK)) << GENI_I2C_SLV_ADDR_SHFT);

    CreekMmioWrite32(Context->QupBase, GENI_M_CMD0, cmd0);

    // 1 byte per FIFO word packing (GENI_PACKING_1BPW_8BIT_CFG0)
    CreekMmioWrite32(Context->QupBase, GENI_TX_FIFO0, (ULONG)Register);
    CreekMmioWrite32(Context->QupBase, GENI_TX_FIFO0, (ULONG)Value);

    status = CreekI2cWaitForCommand(Context, &irq);
    if (!NT_SUCCESS(status)) {
        CreekLog(
            "I2C WR FAIL: addr=0x%02X reg=0x%02X val=0x%02X status=0x%08X irq=0x%08X",
            SlaveAddress,
            Register,
            Value,
            status,
            irq);
    }

    return status;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CreekI2cReadByte(
    _In_ PCREEK_DEVICE_CONTEXT Context,
    _In_ UCHAR SlaveAddress,
    _In_ UCHAR Register,
    _Out_ PUCHAR Value
    )
{
    ULONG cmd0;
    ULONG irq = 0;
    ULONG elapsedUs = 0;
    ULONG rxCount;
    NTSTATUS status;

    *Value = 0;

    if (!Context->I2cInitialized || Context->QupBase == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    if ((CreekMmioRead32(Context->QupBase, GENI_STATUS) & GENI_STATUS_M_CMD_ACTIVE) != 0) {
        CreekI2cCancelAndAbort(Context);
    }

    // Phase 1: Write register offset with STOP_STRETCH (issues repeated START before read).
    CreekMmioWrite32(Context->QupBase, GENI_M_IRQ_CLEAR, 0xFFFFFFFFUL);
    CreekMmioWrite32(Context->QupBase, GENI_I2C_TX_TRANS_LEN, 1UL);

    cmd0 = (GENI_I2C_OP_WRITE << GENI_M_CMD0_OPCODE_SHFT) |
           (((ULONG)(SlaveAddress & GENI_I2C_SLV_ADDR_MASK)) << GENI_I2C_SLV_ADDR_SHFT) |
           GENI_I2C_PARAM_STOP_STRETCH;

    CreekMmioWrite32(Context->QupBase, GENI_M_CMD0, cmd0);
    CreekMmioWrite32(Context->QupBase, GENI_TX_FIFO0, (ULONG)Register);

    status = CreekI2cWaitForCommand(Context, &irq);
    if (!NT_SUCCESS(status)) {
        CreekLog(
            "I2C RD(addr) FAIL: addr=0x%02X reg=0x%02X status=0x%08X irq=0x%08X",
            SlaveAddress,
            Register,
            status,
            irq);
        return status;
    }

    // Phase 2: Read 1 data byte and issue STOP.
    CreekMmioWrite32(Context->QupBase, GENI_M_IRQ_CLEAR, 0xFFFFFFFFUL);
    CreekMmioWrite32(Context->QupBase, GENI_I2C_RX_TRANS_LEN, 1UL);

    cmd0 = (GENI_I2C_OP_READ << GENI_M_CMD0_OPCODE_SHFT) |
           (((ULONG)(SlaveAddress & GENI_I2C_SLV_ADDR_MASK)) << GENI_I2C_SLV_ADDR_SHFT);

    CreekMmioWrite32(Context->QupBase, GENI_M_CMD0, cmd0);

    // Wait for byte to land in RX FIFO before completing command check.
    while (elapsedUs < CREEK_MAX_I2C_TIMEOUT_US) {
        rxCount = CreekMmioRead32(Context->QupBase, GENI_RX_FIFO_STATUS) & 0x3FUL;
        if (rxCount > 0) {
            break;
        }
        irq = CreekMmioRead32(Context->QupBase, GENI_M_IRQ_STATUS);
        if ((irq & GENI_M_IRQ_ERR_MASK) != 0) {
            CreekI2cCancelAndAbort(Context);
            CreekLog(
                "I2C RD(data) ERR: addr=0x%02X reg=0x%02X irq=0x%08X",
                SlaveAddress,
                Register,
                irq);
            return ((irq & GENI_M_IRQ_I2C_NACK) != 0) ? STATUS_DEVICE_NOT_CONNECTED : STATUS_IO_DEVICE_ERROR;
        }
        CreekI2cDelayUs(20);
        elapsedUs += 20;
    }

    if (elapsedUs >= CREEK_MAX_I2C_TIMEOUT_US) {
        CreekI2cCancelAndAbort(Context);
        CreekLog("I2C RD(data) TIMEOUT: addr=0x%02X reg=0x%02X", SlaveAddress, Register);
        return STATUS_IO_TIMEOUT;
    }

    *Value = (UCHAR)(CreekMmioRead32(Context->QupBase, GENI_RX_FIFO0) & 0xFFU);

    status = CreekI2cWaitForCommand(Context, &irq);
    if (!NT_SUCCESS(status)) {
        CreekLog(
            "I2C RD(done) FAIL: addr=0x%02X reg=0x%02X status=0x%08X irq=0x%08X",
            SlaveAddress,
            Register,
            status,
            irq);
        return status;
    }

    return STATUS_SUCCESS;
}
