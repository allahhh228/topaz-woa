/*++

Module Name:

    driver.c

Abstract:

    KMDF DriverEntry and PnP/Power callbacks for CreekOtg.sys.
    Strictly performs NO hardware I/O inside EvtDevicePrepareHardware,
    EvtD0Entry, EvtD0Exit, or EvtDeviceReleaseHardware:
      - PrepareHardware: maps page-aligned MMIO regions only
      - D0Entry:         spawns PASSIVE_LEVEL worker thread only
      - D0Exit:          signals worker stop event and joins thread safely
      - ReleaseHardware: unmaps MMIO regions idempotently

Environment:

    Kernel mode (Windows 11 ARM64 KMDF)

--*/

#include "driver.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, CreekEvtDeviceAdd)
#pragma alloc_text(PAGE, CreekEvtDevicePrepareHardware)
#pragma alloc_text(PAGE, CreekEvtDeviceReleaseHardware)
#pragma alloc_text(PAGE, CreekEvtDeviceD0Entry)
#pragma alloc_text(PAGE, CreekEvtDeviceD0Exit)
#endif

static
PVOID
CreekMapMmio(
    _In_ ULONGLONG PhysicalAddress,
    _In_ SIZE_T Size,
    _In_ PCSTR Label
    )
{
    PHYSICAL_ADDRESS pa;
    PVOID va;

    pa.QuadPart = (LONGLONG)PhysicalAddress;
    va = MmMapIoSpaceEx(pa, Size, PAGE_READWRITE | PAGE_NOCACHE);

    if (va == NULL) {
        CreekLog("MMIO MAP FAILED: %s (phys=0x%08I64X, size=0x%Ix)", Label, PhysicalAddress, Size);
    } else {
        CreekLog("MMIO mapped: %s (phys=0x%08I64X, size=0x%Ix -> va=0x%p)", Label, PhysicalAddress, Size, va);
    }

    return va;
}

static
VOID
CreekUnmapMmioAll(
    _Inout_ PCREEK_DEVICE_CONTEXT Context
    )
{
    if (Context->GccCbcrBase != NULL) {
        MmUnmapIoSpace(Context->GccCbcrBase, GCC_CBCR_PAGE_SIZE);
        Context->GccCbcrBase = NULL;
    }

    if (Context->GccApcsBase != NULL) {
        MmUnmapIoSpace(Context->GccApcsBase, GCC_APCS_PAGE_SIZE);
        Context->GccApcsBase = NULL;
    }

    if (Context->QupBase != NULL) {
        MmUnmapIoSpace(Context->QupBase, QUP0_SE1_SIZE);
        Context->QupBase = NULL;
    }

    if (Context->Gpio66Base != NULL) {
        MmUnmapIoSpace(Context->Gpio66Base, TLMM_GPIO_SIZE);
        Context->Gpio66Base = NULL;
    }

    if (Context->Qusb2PhyBase != NULL) {
        MmUnmapIoSpace(Context->Qusb2PhyBase, QUSB2_PHY_SIZE);
        Context->Qusb2PhyBase = NULL;
    }
}

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    (VOID)CreekLogInitialize();
    CreekLog("DriverEntry: CreekOtg.sys (SM6225 / Khaje, Redmi 15 4G) loading");

    WDF_DRIVER_CONFIG_INIT(&config, CreekEvtDeviceAdd);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.EvtCleanupCallback = CreekEvtDriverContextCleanup;

    status = WdfDriverCreate(
        DriverObject,
        RegistryPath,
        &attributes,
        &config,
        WDF_NO_HANDLE);

    if (!NT_SUCCESS(status)) {
        CreekLog("WdfDriverCreate failed: 0x%08X", status);
        CreekLogCleanup();
    }

    return status;
}

VOID
CreekEvtDriverContextCleanup(
    _In_ WDFOBJECT DriverObject
    )
{
    UNREFERENCED_PARAMETER(DriverObject);

    CreekLog("Driver unloading cleanly");
    CreekLogCleanup();
}

NTSTATUS
CreekEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_OBJECT_ATTRIBUTES deviceAttributes;
    WDFDEVICE device;
    PCREEK_DEVICE_CONTEXT ctx;
    NTSTATUS status;

    PAGED_CODE();
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware = CreekEvtDevicePrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware = CreekEvtDeviceReleaseHardware;
    pnpCallbacks.EvtDeviceD0Entry = CreekEvtDeviceD0Entry;
    pnpCallbacks.EvtDeviceD0Exit = CreekEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&deviceAttributes, CREEK_DEVICE_CONTEXT);

    status = WdfDeviceCreate(&DeviceInit, &deviceAttributes, &device);
    if (!NT_SUCCESS(status)) {
        CreekLog("WdfDeviceCreate failed: 0x%08X", status);
        return status;
    }

    ctx = CreekGetDeviceContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->WdfDevice = device;
    ctx->State = CreekOtgStateUnknown;
    KeInitializeEvent(&ctx->StopEvent, NotificationEvent, FALSE);

    CreekLog("EvtDeviceAdd completed for Root\\CreekOtg");
    return STATUS_SUCCESS;
}

NTSTATUS
CreekEvtDevicePrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PCREEK_DEVICE_CONTEXT ctx;

    PAGED_CODE();
    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    ctx = CreekGetDeviceContext(Device);
    CreekLog("EvtDevicePrepareHardware: mapping MMIO windows only (no hardware I/O)");

    // Idempotent cleanup if PrepareHardware is re-entered after rebalance.
    CreekUnmapMmioAll(ctx);

    ctx->GccCbcrBase = (PUCHAR)CreekMapMmio(GCC_CBCR_PAGE_PHYS, GCC_CBCR_PAGE_SIZE, "GCC_QUP0_S1_CBCR");
    ctx->GccApcsBase = (PUCHAR)CreekMapMmio(GCC_APCS_PAGE_PHYS, GCC_APCS_PAGE_SIZE, "GCC_APCS_VOTE");
    ctx->QupBase = (PUCHAR)CreekMapMmio(QUP0_SE1_PHYS_BASE, QUP0_SE1_SIZE, "QUP0_SE1_GENI_I2C");
    ctx->Gpio66Base = (PUCHAR)CreekMapMmio(TLMM_GPIO66_PHYS_BASE, TLMM_GPIO_SIZE, "TLMM_WEST_GPIO66");
    ctx->Qusb2PhyBase = (PUCHAR)CreekMapMmio(QUSB2_PHY_PHYS_BASE, QUSB2_PHY_SIZE, "QUSB2_HS_PHY");

    if (ctx->GccCbcrBase == NULL ||
        ctx->GccApcsBase == NULL ||
        ctx->QupBase == NULL ||
        ctx->Gpio66Base == NULL ||
        ctx->Qusb2PhyBase == NULL) {
        CreekUnmapMmioAll(ctx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
CreekEvtDeviceReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PCREEK_DEVICE_CONTEXT ctx;

    PAGED_CODE();
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    ctx = CreekGetDeviceContext(Device);
    CreekLog("EvtDeviceReleaseHardware: unmapping MMIO windows");

    // Reset per-hardware-session flags cleanly and unmap idempotently.
    ctx->ClocksEnabled = FALSE;
    ctx->I2cInitialized = FALSE;
    ctx->PhyAudited = FALSE;
    ctx->GpioConfigured = FALSE;
    ctx->OtgBoostActive = FALSE;
    ctx->State = CreekOtgStateUnknown;

    CreekUnmapMmioAll(ctx);
    return STATUS_SUCCESS;
}

NTSTATUS
CreekEvtDeviceD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PCREEK_DEVICE_CONTEXT ctx;
    HANDLE threadHandle = NULL;
    NTSTATUS status;

    PAGED_CODE();

    ctx = CreekGetDeviceContext(Device);
    CreekLog("EvtD0Entry (prev=%d): spawning worker thread only (no hardware I/O)", PreviousState);

    if (ctx->WorkerThreadObject != NULL) {
        return STATUS_SUCCESS;
    }

    KeClearEvent(&ctx->StopEvent);
    InterlockedExchange(&ctx->WorkerRunning, 1);

    status = PsCreateSystemThread(
        &threadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        NULL,
        NULL,
        CreekOtgWorkerThread,
        ctx);

    if (!NT_SUCCESS(status)) {
        InterlockedExchange(&ctx->WorkerRunning, 0);
        CreekLog("PsCreateSystemThread failed: 0x%08X", status);
        return status;
    }

    status = ObReferenceObjectByHandle(
        threadHandle,
        THREAD_ALL_ACCESS,
        *PsThreadType,
        KernelMode,
        (PVOID*)&ctx->WorkerThreadObject,
        NULL);

    (VOID)ZwClose(threadHandle);

    if (!NT_SUCCESS(status)) {
        CreekLog("ObReferenceObjectByHandle failed: 0x%08X; signaling thread stop", status);
        KeSetEvent(&ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        ctx->WorkerThreadObject = NULL;
        return status;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
CreekEvtDeviceD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState
    )
{
    PCREEK_DEVICE_CONTEXT ctx;
    LARGE_INTEGER timeout;
    NTSTATUS waitStatus;

    PAGED_CODE();

    ctx = CreekGetDeviceContext(Device);
    CreekLog("EvtD0Exit (target=%d): stopping worker thread", TargetState);

    if (ctx->WorkerThreadObject != NULL) {
        KeSetEvent(&ctx->StopEvent, IO_NO_INCREMENT, FALSE);

        timeout.QuadPart = -((LONGLONG)CREEK_MAX_THREAD_EXIT_MS * 10000LL);
        waitStatus = KeWaitForSingleObject(
            ctx->WorkerThreadObject,
            Executive,
            KernelMode,
            FALSE,
            &timeout);

        if (waitStatus == STATUS_TIMEOUT) {
            CreekLog("EvtD0Exit: worker still unwinding past %lu ms; waiting for clean exit", CREEK_MAX_THREAD_EXIT_MS);
            (VOID)KeWaitForSingleObject(
                ctx->WorkerThreadObject,
                Executive,
                KernelMode,
                FALSE,
                NULL);
        }

        ObDereferenceObject(ctx->WorkerThreadObject);
        ctx->WorkerThreadObject = NULL;
    }

    return STATUS_SUCCESS;
}
