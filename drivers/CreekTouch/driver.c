/*++

Module Name:   driver.c

Abstract:      CreekTouch KMDF entry points and PnP / power callbacks.

Lifecycle
  EvtDeviceAdd          create device + context, no hardware access
  EvtPrepareHardware    allocate buffers, create the VHF device (no MMIO)
  EvtD0Entry            start the worker thread (all MMIO happens there)
  EvtD0Exit             stop the worker, lift contacts, drop clock votes
  EvtReleaseHardware    full teardown: thread, SPI, MMIO, VHF, buffers
  EvtDeviceCleanup      last-resort idempotent teardown

Every teardown step is idempotent and tolerates a half-initialised device, so
any failure path (and surprise removal) ends in the same safe state.

--*/

#include "driver.h"

/* ------------------------------------------------------------------------ */
/*  Time helpers shared with the other modules                              */
/* ------------------------------------------------------------------------ */

ULONGLONG CtNowMs(VOID)
{
    return KeQueryInterruptTime() / 10000ULL;
}

BOOLEAN CtStopRequested(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    return (KeReadStateEvent(&Ctx->StopEvent) != 0);
}

/* TRUE: slept the whole time.  FALSE: stop requested (woke early). */
BOOLEAN CtSleepMs(_In_ PCT_DEVICE_CONTEXT Ctx, _In_ ULONG Milliseconds)
{
    LARGE_INTEGER timeout;
    NTSTATUS      status;

    timeout.QuadPart = -((LONGLONG)Milliseconds * 10000LL);
    status = KeWaitForSingleObject(&Ctx->StopEvent, Executive, KernelMode, FALSE, &timeout);
    return (status == STATUS_TIMEOUT);
}

/* ------------------------------------------------------------------------ */
/*  Shared teardown                                                         */
/* ------------------------------------------------------------------------ */

static VOID CtQuiesce(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    CtThreadStop(Ctx);          /* after this nothing touches the hardware */
    HidReleaseAll(Ctx);
    SpiShutdown(Ctx);           /* cancels any command, drops our clock votes */
}

static VOID CtTeardown(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    CtQuiesce(Ctx);
    CtUnmapHardware(Ctx);
    HidDestroy(Ctx);
    CtFreeBuffers(Ctx);
}

/* ------------------------------------------------------------------------ */
/*  DriverEntry                                                             */
/* ------------------------------------------------------------------------ */

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG       config;
    WDF_OBJECT_ATTRIBUTES   attrs;
    NTSTATUS                status;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    CtLogInit();
    CtLog("=== CreekTouch driver loaded (Redmi 15 4G / creek, SM6225) ===");

    WDF_DRIVER_CONFIG_INIT(&config, CtEvtDeviceAdd);
    config.DriverPoolTag = CT_POOL_TAG;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.EvtCleanupCallback = CtEvtDriverCleanup;

    status = WdfDriverCreate(DriverObject, RegistryPath, &attrs, &config, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        CtLog("DriverEntry: WdfDriverCreate failed 0x%08lX", status);
        CtLogClose();
    }
    return status;
}

VOID CtEvtDriverCleanup(_In_ WDFOBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    CtLog("=== CreekTouch driver unloading ===");
    CtLogClose();
}

/* ------------------------------------------------------------------------ */
/*  Device add                                                              */
/* ------------------------------------------------------------------------ */

NTSTATUS CtEvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS    pnp;
    WDF_OBJECT_ATTRIBUTES           attrs;
    WDFDEVICE                       device;
    PCT_DEVICE_CONTEXT              ctx;
    NTSTATUS                        status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = CtEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = CtEvtReleaseHardware;
    pnp.EvtDeviceD0Entry         = CtEvtD0Entry;
    pnp.EvtDeviceD0Exit          = CtEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, CT_DEVICE_CONTEXT);
    attrs.EvtCleanupCallback = CtEvtDeviceCleanup;

    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        CtLog("DeviceAdd: WdfDeviceCreate failed 0x%08lX", status);
        return status;
    }

    ctx = CtGetContext(device);
    ctx->Device = device;
    KeInitializeEvent(&ctx->StopEvent, NotificationEvent, FALSE);

    CtLog("DeviceAdd: device created");
    return STATUS_SUCCESS;
}

VOID CtEvtDeviceCleanup(_In_ WDFOBJECT Device)
{
    PCT_DEVICE_CONTEXT ctx = CtGetContext((WDFDEVICE)Device);

    CtLog("DeviceCleanup");
    CtTeardown(ctx);
}

/* ------------------------------------------------------------------------ */
/*  PnP / power                                                             */
/* ------------------------------------------------------------------------ */

NTSTATUS CtEvtPrepareHardware(_In_ WDFDEVICE Device,
                              _In_ WDFCMRESLIST ResourcesRaw,
                              _In_ WDFCMRESLIST ResourcesTranslated)
{
    PCT_DEVICE_CONTEXT ctx = CtGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    CtLog("PrepareHardware");

    status = CtAllocBuffers(ctx);
    if (!NT_SUCCESS(status)) {
        CtLog("PrepareHardware: buffer allocation failed 0x%08lX", status);
        return status;
    }

    status = HidCreate(ctx);
    if (!NT_SUCCESS(status)) {
        CtTeardown(ctx);
        return status;
    }

    return STATUS_SUCCESS;
}

NTSTATUS CtEvtReleaseHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST ResourcesTranslated)
{
    PCT_DEVICE_CONTEXT ctx = CtGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    CtLog("ReleaseHardware");
    CtTeardown(ctx);
    return STATUS_SUCCESS;
}

NTSTATUS CtEvtD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PCT_DEVICE_CONTEXT ctx = CtGetContext(Device);
    NTSTATUS status;

    CtLog("D0Entry (from D%d)", (int)PreviousState - (int)WdfPowerDeviceD0);

    /* The worker does all MMIO and retries forever; failing to start it is
     * logged but must not fail the power transition. */
    status = CtThreadStart(ctx);
    if (!NT_SUCCESS(status)) {
        CtLog("D0Entry: worker start failed 0x%08lX (device stays up without touch)", status);
    }
    return STATUS_SUCCESS;
}

NTSTATUS CtEvtD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PCT_DEVICE_CONTEXT ctx = CtGetContext(Device);

    CtLog("D0Exit (to state %d)", (int)TargetState);
    CtQuiesce(ctx);
    return STATUS_SUCCESS;
}
