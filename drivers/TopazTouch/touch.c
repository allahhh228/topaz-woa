#include "driver.h"

#define REPORTID_TOUCH  0x01
#define REPORTID_MAXCNT 0x02
#define LE16(v) (UCHAR)((v) & 0xFF), (UCHAR)(((v) >> 8) & 0xFF)

/* 6.88" 1080x2340 panel in 0.01 cm units */
#define PHYS_X 740
#define PHYS_Y 1590

#define FINGER_COLLECTION(maxx, maxy)                                       0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02,                                     0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,     0x95, 0x07, 0x81, 0x03,                                                 0x09, 0x51, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,             0x05, 0x01, 0x75, 0x10, 0x55, 0x0E, 0x65, 0x11, 0x35, 0x00,             0x26, LE16(maxx), 0x46, LE16(PHYS_X), 0x09, 0x30, 0x81, 0x02,           0x26, LE16(maxy), 0x46, LE16(PHYS_Y), 0x09, 0x31, 0x81, 0x02,           0x55, 0x00, 0x65, 0x00, 0x45, 0x00, 0xC0

static const UCHAR g_ReportDescriptor[] = {
    0x05, 0x0D, 0x09, 0x04, 0xA1, 0x01, 0x85, REPORTID_TOUCH,
    FINGER_COLLECTION(TS_RAW_MAX_X, TS_RAW_MAX_Y),
    FINGER_COLLECTION(TS_RAW_MAX_X, TS_RAW_MAX_Y),
    FINGER_COLLECTION(TS_RAW_MAX_X, TS_RAW_MAX_Y),
    FINGER_COLLECTION(TS_RAW_MAX_X, TS_RAW_MAX_Y),
    FINGER_COLLECTION(TS_RAW_MAX_X, TS_RAW_MAX_Y),
    FINGER_COLLECTION(TS_RAW_MAX_X, TS_RAW_MAX_Y),
    FINGER_COLLECTION(TS_RAW_MAX_X, TS_RAW_MAX_Y),
    FINGER_COLLECTION(TS_RAW_MAX_X, TS_RAW_MAX_Y),
    FINGER_COLLECTION(TS_RAW_MAX_X, TS_RAW_MAX_Y),
    FINGER_COLLECTION(TS_RAW_MAX_X, TS_RAW_MAX_Y),
    0x05, 0x0D, 0x55, 0x0C, 0x66, 0x01, 0x10,
    0x47, 0xFF, 0xFF, 0x00, 0x00, 0x27, 0xFF, 0xFF, 0x00, 0x00,
    0x75, 0x10, 0x95, 0x01, 0x09, 0x56, 0x81, 0x02,
    0x55, 0x00, 0x65, 0x00, 0x45, 0x00,
    0x09, 0x54, 0x15, 0x00, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0x85, REPORTID_MAXCNT, 0x09, 0x55, 0x25, TS_MAX_CONTACTS, 0x75, 0x08, 0x95, 0x01, 0xB1, 0x02,
    0xC0
};

#pragma pack(push, 1)
typedef struct _TOUCH_FINGER { UCHAR Tip; UCHAR Id; USHORT X; USHORT Y; } TOUCH_FINGER;
typedef struct _TOUCH_REPORT { UCHAR ReportId; TOUCH_FINGER Finger[TS_MAX_CONTACTS]; USHORT ScanTime; UCHAR Count; } TOUCH_REPORT;
#pragma pack(pop)

static VOID EvtVhfGetFeature(PVOID ClientContext, VHFOPERATIONHANDLE Op, PVOID OpContext, PHID_XFER_PACKET Packet)
{
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    UNREFERENCED_PARAMETER(ClientContext);
    UNREFERENCED_PARAMETER(OpContext);
    if (Packet->reportId == REPORTID_MAXCNT && Packet->reportBufferLen >= 2) {
        Packet->reportBuffer[0] = REPORTID_MAXCNT;
        Packet->reportBuffer[1] = TS_MAX_CONTACTS;
        status = STATUS_SUCCESS;
    }
    VhfAsyncOperationComplete(Op, status);
}

NTSTATUS TouchVhfCreate(PDEVICE_CONTEXT Ctx)
{
    VHF_CONFIG cfg;
    NTSTATUS status;
    VHF_CONFIG_INIT(&cfg, WdfDeviceWdmGetDeviceObject(Ctx->Device),
                    (USHORT)sizeof(g_ReportDescriptor), (PUCHAR)g_ReportDescriptor);
    cfg.VhfClientContext = Ctx;
    cfg.VendorID = 0x06CB;
    cfg.ProductID = 0x4376;
    cfg.VersionNumber = 0x0001;
    cfg.EvtVhfAsyncOperationGetFeature = EvtVhfGetFeature;
    status = VhfCreate(&cfg, &Ctx->Vhf);
    LogPrint("VhfCreate: %08x\n", status);
    if (!NT_SUCCESS(status)) return status;
    status = VhfStart(Ctx->Vhf);
    LogPrint("VhfStart: %08x\n", status);
    Ctx->VhfStarted = NT_SUCCESS(status);
    return status;
}

VOID TouchVhfDelete(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->Vhf != NULL) { VhfDelete(Ctx->Vhf, TRUE); Ctx->Vhf = NULL; Ctx->VhfStarted = FALSE; }
}

static VOID SleepMs(ULONG Ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -10000LL * Ms;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

/* ---- TCM SPI helpers ---- */
static NTSTATUS TcmReadMessage(PDEVICE_CONTEXT Ctx, UCHAR *Code, UCHAR *Payload, ULONG MaxPayload, ULONG *OutLen)
{
    UCHAR hdr[4] = {0}, rxHdr[4] = {0};
    NTSTATUS st;
    ULONG len;
    *Code = 0; *OutLen = 0;
    st = GeniSpiTransfer(&Ctx->Bus, hdr, rxHdr, 4, FALSE);
    if (!NT_SUCCESS(st)) return st;
    if (rxHdr[0] != TCM_MSG_MARKER) return STATUS_DATA_NOT_ACCEPTED;
    *Code = rxHdr[1];
    len = (ULONG)rxHdr[2] | ((ULONG)rxHdr[3] << 8);
    *OutLen = len;
    if (len == 0) return STATUS_SUCCESS;
    if (len + 3 > MaxPayload) return STATUS_BUFFER_TOO_SMALL;
    {
        UCHAR *tx = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, len + 3, TOPAZ_POOL_TAG);
        UCHAR *rx = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, len + 3, TOPAZ_POOL_TAG);
        if (!tx || !rx) {
            if (tx) ExFreePoolWithTag(tx, TOPAZ_POOL_TAG);
            if (rx) ExFreePoolWithTag(rx, TOPAZ_POOL_TAG);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        st = GeniSpiTransfer(&Ctx->Bus, tx, rx, len + 3, FALSE);
        if (NT_SUCCESS(st) && rx[0] == TCM_CONT_MARKER && rx[1] == TCM_CONT_MARKER) {
            RtlCopyMemory(Payload, rx + 2, len);
        } else if (NT_SUCCESS(st)) {
            st = STATUS_DEVICE_PROTOCOL_ERROR;
        }
        ExFreePoolWithTag(tx, TOPAZ_POOL_TAG);
        ExFreePoolWithTag(rx, TOPAZ_POOL_TAG);
    }
    return st;
}

static NTSTATUS TcmSendCommand(PDEVICE_CONTEXT Ctx, UCHAR Cmd, const UCHAR *Data, ULONG Len, UCHAR *RespCode, UCHAR *RespBuf, ULONG MaxResp, ULONG *RespLen)
{
    ULONG tot = 3 + Len, i;
    UCHAR *tx = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, tot, TOPAZ_POOL_TAG);
    UCHAR *rx = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, tot, TOPAZ_POOL_TAG);
    NTSTATUS st;
    if (!tx || !rx) {
        if (tx) ExFreePoolWithTag(tx, TOPAZ_POOL_TAG);
        if (rx) ExFreePoolWithTag(rx, TOPAZ_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    tx[0] = Cmd;
    tx[1] = (UCHAR)(Len & 0xFF);
    tx[2] = (UCHAR)((Len >> 8) & 0xFF);
    if (Len > 0 && Data != NULL) RtlCopyMemory(tx + 3, Data, Len);
    st = GeniSpiTransfer(&Ctx->Bus, tx, rx, tot, FALSE);
    ExFreePoolWithTag(tx, TOPAZ_POOL_TAG);
    ExFreePoolWithTag(rx, TOPAZ_POOL_TAG);
    if (!NT_SUCCESS(st)) return st;

    for (i = 0; i < 200; i++) {
        UCHAR code = 0; ULONG rlen = 0;
        SleepMs(1);
        st = TcmReadMessage(Ctx, &code, RespBuf, MaxResp, &rlen);
        if (NT_SUCCESS(st) && code != TCM_STATUS_IDLE && code < 0x10) {
            if (RespCode) *RespCode = code;
            if (RespLen) *RespLen = rlen;
            return (code == TCM_STATUS_OK) ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
        }
    }
    return STATUS_IO_TIMEOUT;
}

static VOID TcmLoadHdlFirmware(PDEVICE_CONTEXT Ctx)
{
    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\??\\C:\\topaz\\omnivision_hdl_firmware.img");
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    UCHAR *fw = NULL, resp[64] = {0};
    UCHAR rcode = 0; ULONG rlen = 0, off;
    NTSTATUS st;

    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                      FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(st)) {
        LogPrint("HDL: open omnivision_hdl_firmware.img failed: %08x\n", st);
        return;
    }
    fw = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, 160000, TOPAZ_POOL_TAG);
    if (!fw) { ZwClose(h); return; }
    st = ZwReadFile(h, NULL, NULL, NULL, &iosb, fw, 160000, NULL, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(st) || iosb.Information < 0x19dc6) {
        LogPrint("HDL: read fw failed: %08x bytes=%llu\n", st, (ULONGLONG)iosb.Information);
        ExFreePoolWithTag(fw, TOPAZ_POOL_TAG);
        return;
    }
    LogPrint("HDL: loaded %llu bytes, downloading ROMBOOT_APP_CODE (102400 B)...\n", (ULONGLONG)iosb.Information);

    /* Section 1: ROMBOOT_APP_CODE at file offset 0x15c, size 0x19000 (102400), target addr 0x0 */
    {
        const ULONG codeOff = 0x15c, codeLen = 0x19000, chunk = 1024;
        UCHAR *pkt = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, 2 + chunk, TOPAZ_POOL_TAG);
        if (pkt) {
            for (off = 0; off < codeLen; off += chunk) {
                USHORT wordAddr = (USHORT)(off >> 1);
                pkt[0] = (UCHAR)(wordAddr & 0xFF);
                pkt[1] = (UCHAR)((wordAddr >> 8) & 0xFF);
                RtlCopyMemory(pkt + 2, fw + codeOff + off, chunk);
                st = TcmSendCommand(Ctx, TCM_CMD_ROMBOOT_DOWNLOAD, pkt, 2 + chunk, &rcode, resp, sizeof(resp), &rlen);
                if (!NT_SUCCESS(st)) {
                    LogPrint("HDL: 0x45 failed at off=%x st=%08x rcode=%02x\n", off, st, rcode);
                    break;
                }
            }
            ExFreePoolWithTag(pkt, TOPAZ_POOL_TAG);
        }
    }
    st = TcmSendCommand(Ctx, TCM_CMD_ROMBOOT_RUN_BL, NULL, 0, &rcode, resp, sizeof(resp), &rlen);
    LogPrint("HDL: 0x42 run_bl st=%08x rcode=%02x\n", st, rcode);
    SleepMs(20);

    /* Section 2: APP_CONFIG at file offset 0x19180, size 0xc46 (3142) */
    st = TcmSendCommand(Ctx, TCM_CMD_DOWNLOAD_CONFIG, fw + 0x19180, 0xc46, &rcode, resp, sizeof(resp), &rlen);
    LogPrint("HDL: 0x30 app_config st=%08x rcode=%02x\n", st, rcode);
    ExFreePoolWithTag(fw, TOPAZ_POOL_TAG);
}

NTSTATUS TouchHwInit(PDEVICE_CONTEXT Ctx)
{
    NTSTATUS status;
    UCHAR resp[128] = {0}, code = 0, rcode = 0;
    ULONG rlen = 0;

    LogPrint("STEP 1: TlmmPinMap...\n"); status = TlmmPinMap(&Ctx->PinMiso, TLMM_TILE_WEST, TS_PIN_SPI_MISO);
    if (NT_SUCCESS(status)) status = TlmmPinMap(&Ctx->PinMosi, TLMM_TILE_WEST, TS_PIN_SPI_MOSI);
    if (NT_SUCCESS(status)) status = TlmmPinMap(&Ctx->PinClk,  TLMM_TILE_WEST, TS_PIN_SPI_CLK);
    if (NT_SUCCESS(status)) status = TlmmPinMap(&Ctx->PinCs,   TLMM_TILE_WEST, TS_PIN_SPI_CS);
    if (NT_SUCCESS(status)) status = TlmmPinMap(&Ctx->PinIrq,  TLMM_TILE_WEST, TS_PIN_IRQ);
    if (NT_SUCCESS(status)) status = TlmmPinMap(&Ctx->PinReset,TLMM_TILE_WEST, TS_PIN_RESET);
    if (!NT_SUCCESS(status)) return status;

    TlmmConfig(&Ctx->PinMiso, TS_PIN_SPI_FUNC, TLMM_PULL_UP,   6, FALSE);
    TlmmConfig(&Ctx->PinMosi, TS_PIN_SPI_FUNC, TLMM_PULL_DOWN, 6, FALSE);
    TlmmConfig(&Ctx->PinClk,  TS_PIN_SPI_FUNC, TLMM_PULL_DOWN, 6, FALSE);
    TlmmConfig(&Ctx->PinCs,   TS_PIN_SPI_FUNC, TLMM_PULL_UP,   6, FALSE);
    TlmmConfig(&Ctx->PinIrq,  0,               TLMM_PULL_UP,   8, FALSE);
    TlmmSetOutput(&Ctx->PinReset, TRUE);
    TlmmConfig(&Ctx->PinReset, 0,              TLMM_PULL_UP,   8, TRUE);

    LogPrint("STEP 2: GccEnableQup0Se2...\n"); GccEnableQup0Se2(); LogPrint("STEP 3: GeniSpiInit...\n");
    status = GeniSpiInit(&Ctx->Bus, QUP0_SE2_BASE);
    LogPrint("GeniSpiInit: %08x\n", status);
    if (!NT_SUCCESS(status)) return status;

    /* Probe first without reset (warm reboot from Android may keep firmware running) */
    status = TcmSendCommand(Ctx, TCM_CMD_IDENTIFY, NULL, 0, &rcode, resp, sizeof(resp), &rlen);
    LogPrint("probe identify (no reset): st=%08x rcode=%02x len=%u mode=%02x\n", status, rcode, rlen, resp[1]);

    if (!NT_SUCCESS(status) || resp[1] != 0x01) {
        TlmmSetOutput(&Ctx->PinReset, FALSE);
        SleepMs(20);
        TlmmSetOutput(&Ctx->PinReset, TRUE);
        SleepMs(50);
        TcmReadMessage(Ctx, &code, resp, sizeof(resp), &rlen);
        LogPrint("after reset: code=%02x len=%u mode=%02x\n", code, rlen, resp[1]);
        TcmLoadHdlFirmware(Ctx);
        status = TcmSendCommand(Ctx, TCM_CMD_IDENTIFY, NULL, 0, &rcode, resp, sizeof(resp), &rlen);
        LogPrint("post-HDL identify: st=%08x rcode=%02x len=%u mode=%02x\n", status, rcode, rlen, resp[1]);
    }

    status = TcmSendCommand(Ctx, TCM_CMD_GET_APP_INFO, NULL, 0, &rcode, resp, sizeof(resp), &rlen);
    LogPrint("get_app_info: st=%08x rcode=%02x len=%u\n", status, rcode, rlen);
    if (NT_SUCCESS(status) && rlen >= 16) {
        LogHex("app_info", resp, min(rlen, 32u));
    }

    {
        UCHAR rep = TCM_REPORT_TOUCH;
        status = TcmSendCommand(Ctx, TCM_CMD_ENABLE_REPORT, &rep, 1, &rcode, resp, sizeof(resp), &rlen);
        LogPrint("enable touch report (0x11): st=%08x rcode=%02x\n", status, rcode);
    }

    Ctx->HwReady = TRUE;
    return STATUS_SUCCESS;
}

VOID TouchHwDeinit(PDEVICE_CONTEXT Ctx)
{
    Ctx->HwReady = FALSE;
    GeniSpiDeinit(&Ctx->Bus);
    TlmmPinUnmap(&Ctx->PinMiso);
    TlmmPinUnmap(&Ctx->PinMosi);
    TlmmPinUnmap(&Ctx->PinClk);
    TlmmPinUnmap(&Ctx->PinCs);
    TlmmPinUnmap(&Ctx->PinIrq);
    TlmmPinUnmap(&Ctx->PinReset);
}

static VOID TouchProcessTcm(PDEVICE_CONTEXT Ctx, const UCHAR *Buf, ULONG Len, ULONGLONG ReadTime)
{
    TOUCH_REPORT rpt;
    HID_XFER_PACKET pkt;
    ULONG i, n = 0, slots = Len / 8;
    USHORT mask = 0;

    if (Ctx->RawLogged < 150) {
        Ctx->RawLogged++;
        LogHex("touch_frame", Buf, min(Len, 48u));
    }
    if (slots > TS_MAX_CONTACTS) slots = TS_MAX_CONTACTS;
    RtlZeroMemory(&rpt, sizeof(rpt));
    rpt.ReportId = REPORTID_TOUCH;

    for (i = 0; i < slots; i++) {
        const UCHAR *p = Buf + i * 8;
        UCHAR status = p[0] & 0x0F;
        UCHAR id = (p[0] >> 4) & 0x0F;
        ULONG x = (ULONG)p[1] | ((ULONG)p[2] << 8);
        ULONG y = (ULONG)p[3] | ((ULONG)p[4] << 8);
        if (id >= TS_MAX_CONTACTS) id = (UCHAR)i;
        if (status == 0) continue;
        /* Scale 0..10799 -> 0..1079 if firmware reports 10x coordinates */
        if (x > TS_RAW_MAX_X * 2) x /= 10;
        if (y > TS_RAW_MAX_Y * 2) y /= 10;
        rpt.Finger[n].Tip = 1;
        rpt.Finger[n].Id = id;
        rpt.Finger[n].X = (USHORT)min(x, (ULONG)TS_RAW_MAX_X);
        rpt.Finger[n].Y = (USHORT)min(y, (ULONG)TS_RAW_MAX_Y);
        Ctx->LastX[id] = rpt.Finger[n].X;
        Ctx->LastY[id] = rpt.Finger[n].Y;
        mask |= (USHORT)(1u << id);
        n++;
    }
    for (i = 0; i < TS_MAX_CONTACTS && n < TS_MAX_CONTACTS; i++) {
        if ((Ctx->ActiveMask & (1u << i)) && !(mask & (1u << i))) {
            rpt.Finger[n].Tip = 0;
            rpt.Finger[n].Id = (UCHAR)i;
            rpt.Finger[n].X = Ctx->LastX[i];
            rpt.Finger[n].Y = Ctx->LastY[i];
            n++;
        }
    }
    Ctx->ActiveMask = mask;
    rpt.Count = (UCHAR)n;
    rpt.ScanTime = (USHORT)(ReadTime / 1000);
    if (n == 0 || !Ctx->VhfStarted) return;
    pkt.reportBuffer = (PUCHAR)&rpt;
    pkt.reportBufferLen = sizeof(rpt);
    pkt.reportId = REPORTID_TOUCH;
    VhfReadReportSubmit(Ctx->Vhf, &pkt);
}

static KSTART_ROUTINE TouchThread;
static VOID TouchThread(PVOID Context)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Context;
    UCHAR payload[256];
    LARGE_INTEGER period;
    ULONG polls = 0;
    period.QuadPart = -10000LL * 4;
    ExSetTimerResolution(10000, TRUE);
    LogPrint("TD4376 SPI touch thread started\n");
    while (KeWaitForSingleObject(&Ctx->StopEvent, Executive, KernelMode, FALSE, &period) == STATUS_TIMEOUT) {
        UCHAR code = 0; ULONG len = 0;
        BOOLEAN irqLow = !TlmmGetInput(&Ctx->PinIrq);
        polls++;
        if (!irqLow && Ctx->ActiveMask == 0 && (polls % 25) != 0) continue;
        if (NT_SUCCESS(TcmReadMessage(Ctx, &code, payload, sizeof(payload), &len)) && code == TCM_REPORT_TOUCH && len > 0) {
            TouchProcessTcm(Ctx, payload, len, KeQueryInterruptTime());
        }
    }
    ExSetTimerResolution(0, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS TouchThreadStart(PDEVICE_CONTEXT Ctx)
{
    NTSTATUS status;
    KeInitializeEvent(&Ctx->StopEvent, NotificationEvent, FALSE);
    status = PsCreateSystemThread(&Ctx->ThreadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL, TouchThread, Ctx);
    if (!NT_SUCCESS(status)) return status;
    status = ObReferenceObjectByHandle(Ctx->ThreadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&Ctx->Thread, NULL);
    ZwClose(Ctx->ThreadHandle);
    Ctx->ThreadHandle = NULL;
    return status;
}

VOID TouchThreadStop(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->Thread != NULL) {
        KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(Ctx->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Ctx->Thread);
        Ctx->Thread = NULL;
    }
}
