#include "driver.h"

#define SPMI_CORE_BASE      0x01C40000ULL
#define SPMI_CORE_SIZE      0x1100
#define SPMI_APID_MAP       0x900
#define SPMI_OBSRVR_BASE    0x03E00000ULL
#define SPMI_OBS_STRIDE     0x80ULL
#define ARB_CMD             0x00
#define ARB_STATUS          0x08
#define ARB_RDATA0          0x18
#define ARB_DONE            (1u << 0)
#define ARB_ERR             (7u << 1)
#define PON_PPID            0x0008
#define PON_INT_RT_STS      0x10
#define RT_KPDPWR           (1u << 0)
#define RT_RESIN            (1u << 1)
#define GPIO5_PPID          0x00C4
#define GPIO_RT_STS         0x10
#define POLL_MS             30

typedef struct _DEVICE_CONTEXT {
    WDFDEVICE        Device;
    VHFHANDLE        Vhf;
    volatile UCHAR  *Obs;
    volatile UCHAR  *GpioObs;
    BOOLEAN          VolUpSeenHigh;
    UCHAR            LastVol;
    BOOLEAN          HwReady;
    PKTHREAD         Thread;
    KEVENT           StopEvent;
    UCHAR            LastRt;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, DeviceGetContext)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_UNLOAD           EvtDriverUnload;
static EVT_WDF_DRIVER_DEVICE_ADD       EvtDeviceAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE EvtPrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE EvtReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY         EvtD0Entry;
static EVT_WDF_DEVICE_D0_EXIT          EvtD0Exit;

/* Report 1: Power, Report 2: Consumer Vol, Report 3: Keyboard (Space = 0x2C, Enter = 0x28) */
static const UCHAR g_ReportDescriptor[] = {
    0x05, 0x01, 0x09, 0x80, 0xA1, 0x01,
    0x85, 0x01,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01,
    0x09, 0x81, 0x81, 0x02,
    0x95, 0x07, 0x81, 0x03,
    0xC0,
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, /* Keyboard */
    0x85, 0x03,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08,
    0x81, 0x02,
    0x95, 0x01, 0x75, 0x08, 0x81, 0x03,
    0x95, 0x02, 0x75, 0x08,
    0x15, 0x00, 0x25, 0x65,
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65,
    0x81, 0x00,
    0xC0,
};

static ULONG FindChannel(volatile UCHAR *Core, ULONG Ppid)
{
    ULONG n, v;
    for (n = 0; n < (SPMI_CORE_SIZE - SPMI_APID_MAP) / 4; n++) {
        v = READ_REGISTER_ULONG((volatile ULONG *)(Core + SPMI_APID_MAP + 4 * n));
        if (v != 0 && ((v >> 8) & 0xFFF) == Ppid) return n;
    }
    return MAXULONG;
}

static NTSTATUS ObsRead(volatile UCHAR *Obs, UCHAR Offset, PUCHAR Value)
{
    ULONG i, st;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Obs + ARB_CMD), (1u << 27) | ((ULONG)Offset << 4));
    for (i = 0; i < 1000; i++) {
        st = READ_REGISTER_ULONG((volatile ULONG *)(Obs + ARB_STATUS));
        if (st & ARB_DONE) {
            if (st & ARB_ERR) return STATUS_DEVICE_PROTOCOL_ERROR;
            *Value = (UCHAR)READ_REGISTER_ULONG((volatile ULONG *)(Obs + ARB_RDATA0));
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS PonRead(PDEVICE_CONTEXT Ctx, UCHAR Offset, PUCHAR Value)
{
    return ObsRead(Ctx->Obs, Offset, Value);
}

static volatile UCHAR *MapChannel(ULONG Apid)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)(SPMI_OBSRVR_BASE + Apid * SPMI_OBS_STRIDE);
    return (volatile UCHAR *)MmMapIoSpaceEx(pa, SPMI_OBS_STRIDE, PAGE_READWRITE | PAGE_NOCACHE);
}

static NTSTATUS HwInit(PDEVICE_CONTEXT Ctx)
{
    PHYSICAL_ADDRESS pa;
    volatile UCHAR *core;
    ULONG ch, gch;
    UCHAR rt = 0, lvl = 0;
    NTSTATUS status;

    pa.QuadPart = (LONGLONG)SPMI_CORE_BASE;
    core = (volatile UCHAR *)MmMapIoSpaceEx(pa, SPMI_CORE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (core == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    ch = FindChannel(core, PON_PPID);
    gch = FindChannel(core, GPIO5_PPID);
    MmUnmapIoSpace((PVOID)core, SPMI_CORE_SIZE);
    if (ch > 511) return STATUS_NOT_FOUND;

    Ctx->Obs = MapChannel(ch);
    if (Ctx->Obs == NULL) return STATUS_INSUFFICIENT_RESOURCES;

    Ctx->GpioObs = gch <= 511 ? MapChannel(gch) : NULL;
    if (Ctx->GpioObs != NULL && NT_SUCCESS(ObsRead(Ctx->GpioObs, GPIO_RT_STS, &lvl))) {
        Ctx->VolUpSeenHigh = (lvl & 1) != 0;
    }
    status = PonRead(Ctx, PON_INT_RT_STS, &rt);
    if (!NT_SUCCESS(status)) return status;

    Ctx->LastRt = rt & (RT_KPDPWR | RT_RESIN);
    Ctx->LastVol = (rt & RT_RESIN) ? 2 : 0;
    Ctx->HwReady = TRUE;
    return STATUS_SUCCESS;
}

static VOID HwDeinit(PDEVICE_CONTEXT Ctx)
{
    Ctx->HwReady = FALSE;
    if (Ctx->Obs != NULL) { MmUnmapIoSpace((PVOID)Ctx->Obs, SPMI_OBS_STRIDE); Ctx->Obs = NULL; }
    if (Ctx->GpioObs != NULL) { MmUnmapIoSpace((PVOID)Ctx->GpioObs, SPMI_OBS_STRIDE); Ctx->GpioObs = NULL; }
}

static VOID SendPowerReport(PDEVICE_CONTEXT Ctx, UCHAR Bits)
{
    UCHAR buf[2] = { 1, Bits };
    HID_XFER_PACKET pkt = { buf, sizeof(buf), 1 };
    if (Ctx->Vhf != NULL) VhfReadReportSubmit(Ctx->Vhf, &pkt);
}

static VOID SendKeyReport(PDEVICE_CONTEXT Ctx, UCHAR Key1, UCHAR Key2)
{
    UCHAR buf[5] = { 3, 0, 0, Key1, Key2 };
    HID_XFER_PACKET pkt = { buf, sizeof(buf), 3 };
    if (Ctx->Vhf != NULL) VhfReadReportSubmit(Ctx->Vhf, &pkt);
}

static VOID PollThread(PVOID Context)
{
    PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)Context;
    LARGE_INTEGER period;
    UCHAR rt, lvl, vol, changed;

    period.QuadPart = -10000LL * POLL_MS;
    LogPrint("poll thread started (Vol+ = Space, Vol- = Enter)\n");
    while (KeWaitForSingleObject(&ctx->StopEvent, Executive, KernelMode, FALSE, &period) == STATUS_TIMEOUT) {
        rt = 0;
        if (!NT_SUCCESS(PonRead(ctx, PON_INT_RT_STS, &rt))) continue;
        rt &= RT_KPDPWR | RT_RESIN;

        vol = (rt & RT_RESIN) ? 2 : 0;
        lvl = 1;
        if (ctx->GpioObs != NULL && NT_SUCCESS(ObsRead(ctx->GpioObs, GPIO_RT_STS, &lvl))) {
            if (lvl & 1) ctx->VolUpSeenHigh = TRUE;
            else if (ctx->VolUpSeenHigh) vol |= 1;
        }

        changed = rt ^ ctx->LastRt;
        if (changed & RT_KPDPWR) {
            LogPrint("keys: power=%u\n", (rt & RT_KPDPWR) ? 1 : 0);
            SendPowerReport(ctx, (rt & RT_KPDPWR) ? 1 : 0);
        }
        ctx->LastRt = rt;

        if (vol != ctx->LastVol) {
            UCHAR k1 = (vol & 1) ? 0x2C : 0; /* 0x2C = Space */
            UCHAR k2 = (vol & 2) ? 0x28 : 0; /* 0x28 = Enter */
            LogPrint("keys: vol+=%u (Space) vol-=%u (Enter)\n", vol & 1, (vol >> 1) & 1);
            SendKeyReport(ctx, k1, k2);
            ctx->LastVol = vol;
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status;
    LogOpen();
    LogPrint("==== TopazButtons v0.5 (Space/Enter) ====\n");
    WDF_DRIVER_CONFIG_INIT(&config, EvtDeviceAdd);
    config.EvtDriverUnload = EvtDriverUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) LogClose();
    return status;
}

static VOID EvtDriverUnload(WDFDRIVER Driver) { UNREFERENCED_PARAMETER(Driver); LogClose(); }

static NTSTATUS EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDFDEVICE device;
    PDEVICE_CONTEXT ctx;
    VHF_CONFIG cfg;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
    pnp.EvtDeviceD0Entry = EvtD0Entry;
    pnp.EvtDeviceD0Exit = EvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) return status;

    ctx = DeviceGetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;

    VHF_CONFIG_INIT(&cfg, WdfDeviceWdmGetDeviceObject(device),
                    (USHORT)sizeof(g_ReportDescriptor), (PUCHAR)g_ReportDescriptor);
    cfg.VhfClientContext = ctx;
    cfg.VendorID = 0x05C6;
    cfg.ProductID = 0x6126;
    status = VhfCreate(&cfg, &ctx->Vhf);
    if (NT_SUCCESS(status)) status = VhfStart(ctx->Vhf);
    return STATUS_SUCCESS;
}

static NTSTATUS EvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw); UNREFERENCED_PARAMETER(Translated);
    LogPrint("HwInit: %08x\n", HwInit(DeviceGetContext(Device)));
    return STATUS_SUCCESS;
}

static NTSTATUS EvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT ctx = DeviceGetContext(Device);
    UNREFERENCED_PARAMETER(Translated);
    if (ctx->Vhf != NULL) { VhfDelete(ctx->Vhf, TRUE); ctx->Vhf = NULL; }
    HwDeinit(ctx);
    return STATUS_SUCCESS;
}

static NTSTATUS EvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PDEVICE_CONTEXT ctx = DeviceGetContext(Device);
    HANDLE h;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(PreviousState);
    if (!ctx->HwReady) return STATUS_SUCCESS;
    KeInitializeEvent(&ctx->StopEvent, NotificationEvent, FALSE);
    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, PollThread, ctx);
    if (!NT_SUCCESS(status)) return status;
    status = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&ctx->Thread, NULL);
    ZwClose(h);
    return status;
}

static VOID EvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PDEVICE_CONTEXT ctx = DeviceGetContext(Device);
    UNREFERENCED_PARAMETER(TargetState);
    if (ctx->Thread != NULL) {
        KeSetEvent(&ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(ctx->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(ctx->Thread);
        ctx->Thread = NULL;
    }
}
