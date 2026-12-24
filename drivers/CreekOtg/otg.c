/*++

Module Name:

    otg.c

Abstract:

    Runtime USB Host / OTG control loop for Redmi 15 4G (SM6225 / Khaje).
    All hardware I/O runs exclusively inside this PASSIVE_LEVEL system thread:
      1. Enable GCC clocks and initialize QUP0_SE1 GENI I2C (0x04A84000)
      2. Configure TLMM WEST GPIO 66 (0x00542000) D+/D- mux LOW -> SoC DWC3
      3. Audit & log QUSB2 High-Speed PHY registers (0x01613000, 0x00..0x240)
      4. Ensure FSA4480 analog switch (0x42) routes D+/D- to USB host/SoC
      5. Poll SC660x TCPC (0x62) & SC6601 charger (0x63) every 500 ms:
           - External VBUS present -> force OTG_EN=0 (0x3C=0x04), TCPC 0x23=0x66
           - No external VBUS + (Rd sink OR C:\topaz\otg.force) ->
               clear SC6601 WDT bits [2:0] (0x39), write 0x3D/0x3E/0x3F,
               set 0x3C=0x01 (5V VBUS boost), TCPC 0x1A=0x0A, 0x23=0x77
           - Otherwise -> safe DRP idle (TCPC 0x1A=0x05), boost disabled

Environment:

    Kernel mode (PASSIVE_LEVEL system thread)

--*/

#include "driver.h"

_IRQL_requires_max_(PASSIVE_LEVEL)
BOOLEAN
CreekOtgIsForceFlagPresent(
    VOID
    )
{
    UNICODE_STRING flagPath;
    OBJECT_ATTRIBUTES objAttr;
    IO_STATUS_BLOCK ioStatus;
    HANDLE fileHandle = NULL;
    NTSTATUS status;

    RtlInitUnicodeString(&flagPath, CREEK_FORCE_FLAG_PATH);
    InitializeObjectAttributes(
        &objAttr,
        &flagPath,
        OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
        NULL,
        NULL);

    status = ZwCreateFile(
        &fileHandle,
        FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        &objAttr,
        &ioStatus,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        FILE_OPEN,
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
        NULL,
        0);

    if (NT_SUCCESS(status)) {
        if (fileHandle != NULL) {
            (VOID)ZwClose(fileHandle);
        }
        return TRUE;
    }

    return FALSE;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CreekOtgConfigureGpio66Mux(
    _In_ PCREEK_DEVICE_CONTEXT Context
    )
{
    ULONG cfgBefore;
    ULONG ioBefore;
    ULONG cfgAfter;
    ULONG ioAfter;

    if (Context->Gpio66Base == NULL) {
        return;
    }

    cfgBefore = READ_REGISTER_ULONG((PULONG)(Context->Gpio66Base + TLMM_GPIO_CFG_OFF));
    ioBefore = READ_REGISTER_ULONG((PULONG)(Context->Gpio66Base + TLMM_GPIO_IN_OUT_OFF));

    // Drive IO LOW first before asserting output enable to avoid a mux glitch.
    WRITE_REGISTER_ULONG((PULONG)(Context->Gpio66Base + TLMM_GPIO_IN_OUT_OFF), TLMM_GPIO66_IO_LOW);
    WRITE_REGISTER_ULONG((PULONG)(Context->Gpio66Base + TLMM_GPIO_CFG_OFF), TLMM_GPIO66_CTL_VALUE);
    KeStallExecutionProcessor(10);

    cfgAfter = READ_REGISTER_ULONG((PULONG)(Context->Gpio66Base + TLMM_GPIO_CFG_OFF));
    ioAfter = READ_REGISTER_ULONG((PULONG)(Context->Gpio66Base + TLMM_GPIO_IN_OUT_OFF));

    CreekLog(
        "TLMM WEST GPIO66 (0x%08I64X): CFG 0x%08X->0x%08X, IO 0x%08X->0x%08X (USB D+/D- -> SoC)",
        TLMM_GPIO66_PHYS_BASE,
        cfgBefore,
        cfgAfter,
        ioBefore,
        ioAfter);

    Context->GpioConfigured = TRUE;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CreekOtgAuditQusb2Phy(
    _In_ PCREEK_DEVICE_CONTEXT Context
    )
{
    ULONG off;
    ULONG pwrCtrl1;
    ULONG pwrCtrl2;

    if (Context->Qusb2PhyBase == NULL) {
        return;
    }

    CreekLog("QUSB2 PHY (0x%08I64X) register dump 0x000..0x240:", QUSB2_PHY_PHYS_BASE);

    for (off = 0; off <= QUSB2_PHY_DUMP_END; off += 0x10UL) {
        ULONG r0 = READ_REGISTER_ULONG((PULONG)(Context->Qusb2PhyBase + off + 0x0));
        ULONG r1 = READ_REGISTER_ULONG((PULONG)(Context->Qusb2PhyBase + off + 0x4));
        ULONG r2 = READ_REGISTER_ULONG((PULONG)(Context->Qusb2PhyBase + off + 0x8));
        ULONG r3 = READ_REGISTER_ULONG((PULONG)(Context->Qusb2PhyBase + off + 0xC));

        CreekLog(
            "  PHY+0x%03X: %08X %08X %08X %08X",
            off,
            r0,
            r1,
            r2,
            r3);
    }

    pwrCtrl1 = READ_REGISTER_ULONG((PULONG)(Context->Qusb2PhyBase + QUSB2_PHY_PWR_CTRL1_OFF));
    pwrCtrl2 = READ_REGISTER_ULONG((PULONG)(Context->Qusb2PhyBase + QUSB2_PHY_PWR_CTRL2_OFF));

    CreekLog(
        "QUSB2 PHY power summary: PWR_CTRL1(0x210)=0x%08X, PWR_CTRL2(0x220)=0x%08X",
        pwrCtrl1,
        pwrCtrl2);

    // If UEFI left POWER_DOWN asserted on QUSB2v2, de-assert cleanly and log readback.
    if ((pwrCtrl1 & QUSB2_PHY_PWR_DOWN_BIT) != 0) {
        ULONG newVal = pwrCtrl1 & ~QUSB2_PHY_PWR_DOWN_BIT;
        WRITE_REGISTER_ULONG((PULONG)(Context->Qusb2PhyBase + QUSB2_PHY_PWR_CTRL1_OFF), newVal);
        KeStallExecutionProcessor(100);
        CreekLog(
            "QUSB2 PHY: De-asserted PWR_CTRL1 POWER_DOWN: 0x%08X -> 0x%08X",
            pwrCtrl1,
            READ_REGISTER_ULONG((PULONG)(Context->Qusb2PhyBase + QUSB2_PHY_PWR_CTRL1_OFF)));
    } else {
        CreekLog("QUSB2 PHY: Already powered on by UEFI (leaving PHY state intact)");
    }

    Context->PhyAudited = TRUE;
}

static
NTSTATUS
CreekOtgEnsureFsa4480UsbMux(
    _In_ PCREEK_DEVICE_CONTEXT Context
    )
{
    NTSTATUS st1;
    NTSTATUS st2;
    UCHAR sel = 0;
    UCHAR en = 0;

    (VOID)CreekI2cReadByte(Context, I2C_ADDR_FSA4480_SWITCH, FSA4480_REG_SWITCH_SELECT, &sel);
    (VOID)CreekI2cReadByte(Context, I2C_ADDR_FSA4480_SWITCH, FSA4480_REG_SWITCH_ENABLE, &en);

    st1 = CreekI2cWriteByte(
        Context,
        I2C_ADDR_FSA4480_SWITCH,
        FSA4480_REG_SWITCH_SELECT,
        FSA4480_VAL_SELECT_USB);
    st2 = CreekI2cWriteByte(
        Context,
        I2C_ADDR_FSA4480_SWITCH,
        FSA4480_REG_SWITCH_ENABLE,
        FSA4480_VAL_ENABLE_USB_DN_DP);

    CreekLog(
        "FSA4480(0x42): SEL 0x%02X->0x%02X (st=0x%08X), EN 0x%02X->0x%02X (st=0x%08X)",
        sel,
        FSA4480_VAL_SELECT_USB,
        st1,
        en,
        FSA4480_VAL_ENABLE_USB_DN_DP,
        st2);

    return NT_SUCCESS(st1) ? st2 : st1;
}

static
NTSTATUS
CreekOtgProbeSc6601(
    _In_ PCREEK_DEVICE_CONTEXT Context
    )
{
    UCHAR chipId = 0;
    UCHAR r39 = 0, r3c = 0, r3d = 0, r3e = 0, r3f = 0;
    NTSTATUS status;

    status = CreekI2cReadByte(Context, I2C_ADDR_SC6601_CHARGER, SC6601_REG_CHIP_ID, &chipId);
    if (!NT_SUCCESS(status)) {
        CreekLog("SC6601(0x63) CHIP_ID read failed: 0x%08X", status);
        return status;
    }

    Context->Sc6601ChipId = chipId;
    (VOID)CreekI2cReadByte(Context, I2C_ADDR_SC6601_CHARGER, SC6601_REG_WDT_CTRL, &r39);
    (VOID)CreekI2cReadByte(Context, I2C_ADDR_SC6601_CHARGER, SC6601_REG_OTG_CHG_CTRL, &r3c);
    (VOID)CreekI2cReadByte(Context, I2C_ADDR_SC6601_CHARGER, SC6601_REG_OTG_CFG1, &r3d);
    (VOID)CreekI2cReadByte(Context, I2C_ADDR_SC6601_CHARGER, SC6601_REG_OTG_CFG2, &r3e);
    (VOID)CreekI2cReadByte(Context, I2C_ADDR_SC6601_CHARGER, SC6601_REG_OTG_CFG3, &r3f);

    CreekLog(
        "SC6601(0x63): ID=0x%02X (expected 0x%02X), 0x39=0x%02X, 0x3C=0x%02X, 0x3D=0x%02X, 0x3E=0x%02X, 0x3F=0x%02X",
        chipId,
        SC6601_EXPECTED_CHIP_ID,
        r39,
        r3c,
        r3d,
        r3e,
        r3f);

    return STATUS_SUCCESS;
}

static
NTSTATUS
CreekOtgEnableBoost(
    _In_ PCREEK_DEVICE_CONTEXT Context,
    _In_ BOOLEAN Forced
    )
{
    NTSTATUS status;
    UCHAR wdtVal = 0;
    UCHAR newWdt;

    // Step 1: Ensure USB D+/D- lines route to the SoC DWC3 controller.
    if (!Context->GpioConfigured) {
        CreekOtgConfigureGpio66Mux(Context);
    }
    (VOID)CreekOtgEnsureFsa4480UsbMux(Context);

    // Step 2: Clear SC6601 watchdog timer bits [2:0] so 5V boost never auto-times out.
    status = CreekI2cReadByte(Context, I2C_ADDR_SC6601_CHARGER, SC6601_REG_WDT_CTRL, &wdtVal);
    if (NT_SUCCESS(status)) {
        newWdt = (UCHAR)(wdtVal & ~SC6601_WDT_MASK);
        if (newWdt != wdtVal) {
            status = CreekI2cWriteByte(
                Context,
                I2C_ADDR_SC6601_CHARGER,
                SC6601_REG_WDT_CTRL,
                newWdt);
            CreekLog("SC6601(0x63): WDT reg 0x39 0x%02X -> 0x%02X (st=0x%08X)", wdtVal, newWdt, status);
        }
    }

    // Step 3: Program verified Linux showregs OTG boost parameters (0x3D, 0x3E, 0x3F).
    (VOID)CreekI2cWriteByte(Context, I2C_ADDR_SC6601_CHARGER, SC6601_REG_OTG_CFG1, SC6601_VAL_OTG_CFG1);
    (VOID)CreekI2cWriteByte(Context, I2C_ADDR_SC6601_CHARGER, SC6601_REG_OTG_CFG2, SC6601_VAL_OTG_CFG2);
    (VOID)CreekI2cWriteByte(Context, I2C_ADDR_SC6601_CHARGER, SC6601_REG_OTG_CFG3, SC6601_VAL_OTG_CFG3);

    // Step 4: Set TCPC role to Rp source and issue EnableSourceVbusDefaultVoltage (0x77).
    (VOID)CreekI2cWriteByte(Context, I2C_ADDR_SC660X_TCPC, SC660X_REG_ROLE_CONTROL, SC660X_ROLE_RP_SOURCE);
    (VOID)CreekI2cWriteByte(Context, I2C_ADDR_SC660X_TCPC, SC660X_REG_COMMAND, SC660X_CMD_ENABLE_SRC_VBUS_DEF);

    // Step 5: Enable 5V VBUS OTG boost on SC6601 (0x3C = 0x01: OTG_EN=1, CHG_EN=0).
    status = CreekI2cWriteByte(
        Context,
        I2C_ADDR_SC6601_CHARGER,
        SC6601_REG_OTG_CHG_CTRL,
        SC6601_VAL_OTG_ENABLE);

    if (NT_SUCCESS(status)) {
        UCHAR readback = 0;
        (VOID)CreekI2cReadByte(Context, I2C_ADDR_SC6601_CHARGER, SC6601_REG_OTG_CHG_CTRL, &readback);
        Context->OtgBoostActive = TRUE;
        Context->State = Forced ? CreekOtgStateHostBoostForced : CreekOtgStateHostBoostActive;
        CreekLog(
            "OTG BOOST ENABLED (%s): SC6601 0x3C=0x%02X (rb=0x%02X), 0x3D=0x09, 0x3E=0x02, 0x3F=0xE6, TCPC 0x1A=0x0A, 0x23=0x77",
            Forced ? "FORCED" : "RD_SINK",
            SC6601_VAL_OTG_ENABLE,
            readback);
    } else {
        Context->State = CreekOtgStateError;
        CreekLog("OTG BOOST ENABLE FAILED: SC6601 0x3C write status=0x%08X", status);
    }

    return status;
}

static
NTSTATUS
CreekOtgDisableBoost(
    _In_ PCREEK_DEVICE_CONTEXT Context,
    _In_ BOOLEAN ExternalVbusPresent
    )
{
    NTSTATUS stSc;
    NTSTATUS stTcpc;

    // Disable SC6601 OTG boost and restore charging (0x3C = 0x04: OTG_EN=0, CHG_EN=1).
    stSc = CreekI2cWriteByte(
        Context,
        I2C_ADDR_SC6601_CHARGER,
        SC6601_REG_OTG_CHG_CTRL,
        SC6601_VAL_OTG_DISABLE_CHG_EN);

    // Issue TCPC DisableSourceVbus (0x66) and return ROLE_CONTROL to DRP toggle (0x05).
    stTcpc = CreekI2cWriteByte(
        Context,
        I2C_ADDR_SC660X_TCPC,
        SC660X_REG_COMMAND,
        SC660X_CMD_DISABLE_SRC_VBUS);
    (VOID)CreekI2cWriteByte(
        Context,
        I2C_ADDR_SC660X_TCPC,
        SC660X_REG_ROLE_CONTROL,
        SC660X_ROLE_DRP_TOGGLE);

    Context->OtgBoostActive = FALSE;
    Context->State = ExternalVbusPresent ? CreekOtgStateExternalVbus : CreekOtgStateIdleDrp;

    CreekLog(
        "OTG BOOST DISABLED (%s): SC6601 0x3C=0x04 (st=0x%08X), TCPC 0x23=0x66 (st=0x%08X), 0x1A=0x05",
        ExternalVbusPresent ? "EXTERNAL_VBUS" : "IDLE_DRP",
        stSc,
        stTcpc);

    return NT_SUCCESS(stSc) ? stTcpc : stSc;
}

static
BOOLEAN
CreekIsSinkRdDetected(
    _In_ UCHAR CcStatus
    )
{
    UCHAR cc1 = (UCHAR)(CcStatus & SC660X_CC1_MASK);
    UCHAR cc2 = (UCHAR)((CcStatus >> SC660X_CC2_SHFT) & SC660X_CC2_MASK);
    BOOLEAN presentingRd = (CcStatus & SC660X_CC_CONNECT_RESULT_BIT) != 0;

    // When presenting Rp (or DRP resolved as Source), CC == 0b10 indicates sink Rd attached.
    if (!presentingRd && (cc1 == SC660X_CC_STATE_RD || cc2 == SC660X_CC_STATE_RD)) {
        return TRUE;
    }

    return FALSE;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CreekOtgRunSinglePoll(
    _In_ PCREEK_DEVICE_CONTEXT Context
    )
{
    UCHAR ccStatus = 0;
    UCHAR pwrStatus = 0;
    NTSTATUS stCc;
    NTSTATUS stPwr;
    BOOLEAN vbusPresent;
    BOOLEAN tcpcSourcing;
    BOOLEAN extVbusPresent;
    BOOLEAN sinkAttached;
    BOOLEAN forceFlag;
    BOOLEAN stateChanged;

    if (!Context->I2cInitialized) {
        return;
    }

    stCc = CreekI2cReadByte(Context, I2C_ADDR_SC660X_TCPC, SC660X_REG_CC_STATUS, &ccStatus);
    stPwr = CreekI2cReadByte(Context, I2C_ADDR_SC660X_TCPC, SC660X_REG_POWER_STATUS, &pwrStatus);

    if (!NT_SUCCESS(stCc) || !NT_SUCCESS(stPwr)) {
        Context->ConsecutiveI2cErrors++;
        if (Context->ConsecutiveI2cErrors == 1 || (Context->ConsecutiveI2cErrors % 20) == 0) {
            CreekLog(
                "TCPC(0x62) poll error #%lu: CC st=0x%08X, PWR st=0x%08X",
                Context->ConsecutiveI2cErrors,
                stCc,
                stPwr);
        }
        return;
    }

    Context->ConsecutiveI2cErrors = 0;

    vbusPresent = (pwrStatus & SC660X_PWR_VBUS_PRESENT) != 0;
    tcpcSourcing = (pwrStatus & SC660X_PWR_SOURCING_VBUS) != 0;

    // Guard against treating our own 5V boost as an external charger/PC cable,
    // while still backing off immediately if the TCPC resolves as a Sink (Rp seen).
    extVbusPresent = (vbusPresent && !tcpcSourcing && !Context->OtgBoostActive) ||
                     ((ccStatus & SC660X_CC_CONNECT_RESULT_BIT) != 0 && vbusPresent);
    sinkAttached = CreekIsSinkRdDetected(ccStatus);
    forceFlag = CreekOtgIsForceFlagPresent();

    stateChanged = (ccStatus != Context->LastCcStatus) ||
                   (pwrStatus != Context->LastPowerStatus) ||
                   (extVbusPresent != Context->LastExtVbusPresent) ||
                   (sinkAttached != Context->LastSinkAttached) ||
                   (forceFlag != Context->LastForceFlag) ||
                   (Context->State == CreekOtgStateUnknown);

    if (stateChanged) {
        CreekLog(
            "Type-C state: CC=0x%02X (sinkRd=%d), PWR=0x%02X (vbus=%d, src=%d, extVbus=%d), force=%d, boost=%d",
            ccStatus,
            sinkAttached ? 1 : 0,
            pwrStatus,
            vbusPresent ? 1 : 0,
            tcpcSourcing ? 1 : 0,
            extVbusPresent ? 1 : 0,
            forceFlag ? 1 : 0,
            Context->OtgBoostActive ? 1 : 0);

        Context->LastCcStatus = ccStatus;
        Context->LastPowerStatus = pwrStatus;
        Context->LastExtVbusPresent = extVbusPresent;
        Context->LastSinkAttached = sinkAttached;
        Context->LastForceFlag = forceFlag;
    }

    // Safety rule #1: NEVER enable OTG boost when external 5V VBUS (PC/charger) is present.
    if (extVbusPresent) {
        if (Context->OtgBoostActive || Context->State != CreekOtgStateExternalVbus) {
            (VOID)CreekOtgDisableBoost(Context, TRUE);
        }
        return;
    }

    // Rule #2: External VBUS absent -> enable boost if Rd sink is attached or otg.force exists.
    if (sinkAttached || forceFlag) {
        if (!Context->OtgBoostActive) {
            (VOID)CreekOtgEnableBoost(Context, (!sinkAttached && forceFlag));
        }
        return;
    }

    // Rule #3: No external VBUS, no sink, no force flag -> safe DRP idle with boost disabled.
    if (Context->OtgBoostActive || Context->State != CreekOtgStateIdleDrp) {
        (VOID)CreekOtgDisableBoost(Context, FALSE);
    }
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CreekOtgSafeTeardown(
    _In_ PCREEK_DEVICE_CONTEXT Context
    )
{
    if (Context->I2cInitialized && Context->OtgBoostActive) {
        CreekLog("Worker teardown: safely disabling 5V VBUS OTG boost before exit");
        (VOID)CreekOtgDisableBoost(Context, FALSE);
    }
}

VOID
CreekOtgWorkerThread(
    _In_ PVOID StartContext
    )
{
    PCREEK_DEVICE_CONTEXT ctx = (PCREEK_DEVICE_CONTEXT)StartContext;
    LARGE_INTEGER waitInterval;
    NTSTATUS status;

    CreekLog("OTG worker thread started (IRQL=%u)", KeGetCurrentIrql());

    // Phase 1: Configure GPIO 66 mux and audit QUSB2 PHY (read + log 0x00..0x240).
    CreekOtgConfigureGpio66Mux(ctx);
    CreekOtgAuditQusb2Phy(ctx);

    // Phase 2: Enable GCC clocks & initialize QUP0_SE1 GENI I2C.
    status = CreekClockEnableQup0Se1(ctx);
    if (NT_SUCCESS(status)) {
        status = CreekI2cInitialize(ctx);
    }

    if (NT_SUCCESS(status)) {
        (VOID)CreekOtgProbeSc6601(ctx);
        (VOID)CreekOtgEnsureFsa4480UsbMux(ctx);
        // Start TCPC in safe DRP toggle mode until first poll evaluates VBUS/CC.
        (VOID)CreekI2cWriteByte(
            ctx,
            I2C_ADDR_SC660X_TCPC,
            SC660X_REG_ROLE_CONTROL,
            SC660X_ROLE_DRP_TOGGLE);
    } else {
        CreekLog("Initial clock/I2C setup failed (0x%08X); worker will idle until stopped", status);
        ctx->State = CreekOtgStateError;
    }

    // 500 ms relative timeout (negative 100 ns units).
    waitInterval.QuadPart = -((LONGLONG)CREEK_POLL_INTERVAL_MS * 10000LL);

    for (;;) {
        if (ctx->I2cInitialized) {
            CreekOtgRunSinglePoll(ctx);
        }

        status = KeWaitForSingleObject(
            &ctx->StopEvent,
            Executive,
            KernelMode,
            FALSE,
            &waitInterval);

        if (status == STATUS_SUCCESS) {
            CreekLog("OTG worker thread received stop signal");
            break;
        }
    }

    CreekOtgSafeTeardown(ctx);
    InterlockedExchange(&ctx->WorkerRunning, 0);
    CreekLog("OTG worker thread exiting cleanly");

    (VOID)PsTerminateSystemThread(STATUS_SUCCESS);
}
