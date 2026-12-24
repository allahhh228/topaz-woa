/*++

Module Name:   hid.c

Abstract:      Virtual HID Framework front end: multi-touch digitizer
               descriptor, input report generation (including explicit
               finger-up reports) and the Contact Count Maximum feature report.

--*/

#include "driver.h"

/* ------------------------------------------------------------------------ */
/*  Report descriptor: Windows touch screen, 10 contacts                    */
/* ------------------------------------------------------------------------ */

#define LO(v)   ((UCHAR)((v) & 0xFF))
#define HI(v)   ((UCHAR)(((v) >> 8) & 0xFF))

/* One finger = 6 bytes: Tip(1+7 pad) | ContactId(8) | X(16) | Y(16) */
#define CT_FINGER_DESC()                                                      \
    0x05, 0x0D,                 /* Usage Page (Digitizer)               */    \
    0x09, 0x22,                 /* Usage (Finger)                       */    \
    0xA1, 0x02,                 /* Collection (Logical)                 */    \
    0x15, 0x00,                 /*   Logical Minimum (0)                */    \
    0x25, 0x01,                 /*   Logical Maximum (1)                */    \
    0x09, 0x42,                 /*   Usage (Tip Switch)                 */    \
    0x75, 0x01,                 /*   Report Size (1)                    */    \
    0x95, 0x01,                 /*   Report Count (1)                   */    \
    0x81, 0x02,                 /*   Input (Data,Var,Abs)               */    \
    0x75, 0x07,                 /*   Report Size (7)                    */    \
    0x95, 0x01,                 /*   Report Count (1)                   */    \
    0x81, 0x03,                 /*   Input (Const,Var,Abs) - padding    */    \
    0x09, 0x51,                 /*   Usage (Contact Identifier)         */    \
    0x75, 0x08,                 /*   Report Size (8)                    */    \
    0x95, 0x01,                 /*   Report Count (1)                   */    \
    0x25, 0x0F,                 /*   Logical Maximum (15)               */    \
    0x81, 0x02,                 /*   Input (Data,Var,Abs)               */    \
    0x05, 0x01,                 /*   Usage Page (Generic Desktop)       */    \
    0x26, LO(CT_X_MAX), HI(CT_X_MAX), /* Logical Maximum (X max)        */    \
    0x75, 0x10,                 /*   Report Size (16)                   */    \
    0x55, 0x0E,                 /*   Unit Exponent (-2)                 */    \
    0x65, 0x11,                 /*   Unit (SI Linear, centimetre)       */    \
    0x09, 0x30,                 /*   Usage (X)                          */    \
    0x35, 0x00,                 /*   Physical Minimum (0)               */    \
    0x46, LO(CT_PHYS_X_CM01), HI(CT_PHYS_X_CM01), /* Physical Max       */    \
    0x81, 0x02,                 /*   Input (Data,Var,Abs)               */    \
    0x26, LO(CT_Y_MAX), HI(CT_Y_MAX), /* Logical Maximum (Y max)        */    \
    0x46, LO(CT_PHYS_Y_CM01), HI(CT_PHYS_Y_CM01), /* Physical Max       */    \
    0x09, 0x31,                 /*   Usage (Y)                          */    \
    0x81, 0x02,                 /*   Input (Data,Var,Abs)               */    \
    0xC0                        /* End Collection                       */

static const UCHAR g_HidReportDescriptor[] = {
    0x05, 0x0D,                 /* Usage Page (Digitizer)               */
    0x09, 0x04,                 /* Usage (Touch Screen)                 */
    0xA1, 0x01,                 /* Collection (Application)             */
    0x85, CT_REPORT_ID_TOUCH,   /*   Report ID (1)                      */

    CT_FINGER_DESC(), CT_FINGER_DESC(), CT_FINGER_DESC(), CT_FINGER_DESC(),
    CT_FINGER_DESC(), CT_FINGER_DESC(), CT_FINGER_DESC(), CT_FINGER_DESC(),
    CT_FINGER_DESC(), CT_FINGER_DESC(),

    0x05, 0x0D,                 /*   Usage Page (Digitizer)             */
    0x55, 0x0C,                 /*   Unit Exponent (-4)                 */
    0x66, 0x01, 0x10,           /*   Unit (seconds)                     */
    0x47, 0xFF, 0xFF, 0x00, 0x00, /* Physical Maximum (65535)           */
    0x27, 0xFF, 0xFF, 0x00, 0x00, /* Logical Maximum (65535)            */
    0x75, 0x10,                 /*   Report Size (16)                   */
    0x95, 0x01,                 /*   Report Count (1)                   */
    0x09, 0x56,                 /*   Usage (Scan Time)                  */
    0x81, 0x02,                 /*   Input (Data,Var,Abs)               */

    0x55, 0x00,                 /*   Unit Exponent (0)                  */
    0x65, 0x00,                 /*   Unit (None)                        */
    0x45, 0x00,                 /*   Physical Maximum (0)               */
    0x15, 0x00,                 /*   Logical Minimum (0)                */
    0x25, 0x7F,                 /*   Logical Maximum (127)              */
    0x75, 0x08,                 /*   Report Size (8)                    */
    0x95, 0x01,                 /*   Report Count (1)                   */
    0x09, 0x54,                 /*   Usage (Contact Count)              */
    0x81, 0x02,                 /*   Input (Data,Var,Abs)               */

    0x85, CT_REPORT_ID_FEATURE, /*   Report ID (2)                      */
    0x09, 0x55,                 /*   Usage (Contact Count Maximum)      */
    0x25, CT_MAX_CONTACTS,      /*   Logical Maximum (10)               */
    0xB1, 0x02,                 /*   Feature (Data,Var,Abs)             */
    0xC0                        /* End Collection                       */
};

/* ------------------------------------------------------------------------ */
/*  VHF callbacks                                                           */
/* ------------------------------------------------------------------------ */

static VOID CtEvtVhfGetFeature(_In_ PVOID VhfClientContext,
                               _In_ VHFOPERATIONHANDLE VhfOperationHandle,
                               _In_opt_ PVOID VhfOperationContext,
                               _In_ PHID_XFER_PACKET HidTransferPacket)
{
    PCT_DEVICE_CONTEXT ctx = (PCT_DEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_INVALID_PARAMETER;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket != NULL &&
        HidTransferPacket->reportId == CT_REPORT_ID_FEATURE &&
        HidTransferPacket->reportBuffer != NULL &&
        HidTransferPacket->reportBufferLen >= 2) {

        HidTransferPacket->reportBuffer[0] = CT_REPORT_ID_FEATURE;
        HidTransferPacket->reportBuffer[1] = CT_MAX_CONTACTS;
        HidTransferPacket->reportBufferLen = 2;
        status = STATUS_SUCCESS;
        CtLog("HID: GET_FEATURE id=2 -> max contacts %d", CT_MAX_CONTACTS);
    } else {
        CtLog("HID: unsupported GET_FEATURE (id=%u)",
              HidTransferPacket ? HidTransferPacket->reportId : 0);
    }

    UNREFERENCED_PARAMETER(ctx);
    VhfAsyncOperationComplete(VhfOperationHandle, status);
}

/* ------------------------------------------------------------------------ */
/*  Lifetime                                                                */
/* ------------------------------------------------------------------------ */

NTSTATUS HidCreate(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    VHF_CONFIG cfg;
    NTSTATUS   status;

    if (Ctx->VhfHandle != NULL) {
        return STATUS_SUCCESS;
    }

    VHF_CONFIG_INIT(&cfg,
                    WdfDeviceWdmGetDeviceObject(Ctx->Device),
                    sizeof(g_HidReportDescriptor),
                    (PUCHAR)g_HidReportDescriptor);

    cfg.VendorID                        = CT_HID_VID;
    cfg.ProductID                       = CT_HID_PID;
    cfg.VersionNumber                   = CT_HID_VERSION;
    cfg.VhfClientContext                = Ctx;
    cfg.EvtVhfAsyncOperationGetFeature  = CtEvtVhfGetFeature;

    status = VhfCreate(&cfg, &Ctx->VhfHandle);
    if (!NT_SUCCESS(status)) {
        Ctx->VhfHandle = NULL;
        CtLog("HID: VhfCreate failed 0x%08lX", status);
        return status;
    }

    CtLog("HID: VHF device created (descriptor %u bytes)", (ULONG)sizeof(g_HidReportDescriptor));
    return STATUS_SUCCESS;
}

NTSTATUS HidStart(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    NTSTATUS status;

    if (Ctx->VhfHandle == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Ctx->VhfStarted) {
        return STATUS_SUCCESS;
    }

    status = VhfStart(Ctx->VhfHandle);
    if (!NT_SUCCESS(status)) {
        CtLog("HID: VhfStart failed 0x%08lX", status);
        return status;
    }

    Ctx->VhfStarted = TRUE;
    Ctx->PrevMask = 0;
    CtLog("HID: VHF started - digitizer visible to Windows");
    return STATUS_SUCCESS;
}

VOID HidDestroy(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    if (Ctx->VhfHandle != NULL) {
        VhfDelete(Ctx->VhfHandle, TRUE);
        Ctx->VhfHandle = NULL;
        CtLog("HID: VHF device deleted");
    }
    Ctx->VhfStarted = FALSE;
    Ctx->PrevMask = 0;
}

/* ------------------------------------------------------------------------ */
/*  Reports                                                                 */
/* ------------------------------------------------------------------------ */

static VOID HidSend(_In_ PCT_DEVICE_CONTEXT Ctx, _In_ CT_HID_TOUCH_REPORT *Report)
{
    HID_XFER_PACKET pkt;
    NTSTATUS        status;

    if (!Ctx->VhfStarted || Ctx->VhfHandle == NULL) {
        return;
    }

    pkt.reportBuffer    = (PUCHAR)Report;
    pkt.reportBufferLen = sizeof(*Report);
    pkt.reportId        = CT_REPORT_ID_TOUCH;

    status = VhfReadReportSubmit(Ctx->VhfHandle, &pkt);
    if (!NT_SUCCESS(status) && Ctx->SubmitErrLogged < 10) {
        Ctx->SubmitErrLogged++;
        CtLog("HID: VhfReadReportSubmit failed 0x%08lX", status);
    }
}

static USHORT HidScanTime(VOID)
{
    /* 100 us units, wraps at 16 bits */
    return (USHORT)((KeQueryInterruptTime() / 1000ULL) & 0xFFFF);
}

static VOID HidFillFinger(_Out_ CT_HID_FINGER *F, _In_ BOOLEAN Tip,
                          _In_ UCHAR Id, _In_ USHORT X, _In_ USHORT Y)
{
    F->Tip       = Tip ? 1 : 0;
    F->ContactId = Id;
    F->X         = X;
    F->Y         = Y;
}

/*
 * Turns one decoded frame into HID reports.
 *   - contacts present in the frame             -> Tip = 1
 *   - contacts that were down in the last frame
 *     and are now missing                       -> Tip = 0 at their last position
 * If both together would exceed 10 slots the lifts are sent first in their
 * own report so no contact is ever left stuck down.
 */
VOID HidSubmitFrame(_In_ PCT_DEVICE_CONTEXT Ctx, _In_ const CT_FRAME *Frame)
{
    CT_HID_TOUCH_REPORT rep;
    ULONG   curMask = 0;
    ULONG   upMask;
    ULONG   i, nUp = 0, nAct, n;
    USHORT  now = HidScanTime();

    nAct = Frame->Count;
    if (nAct > CT_MAX_CONTACTS) {
        nAct = CT_MAX_CONTACTS;
    }

    for (i = 0; i < nAct; i++) {
        curMask |= (1u << (Frame->C[i].Id & 0x0F));
    }
    upMask = Ctx->PrevMask & ~curMask;

    for (i = 0; i < 16; i++) {
        if (upMask & (1u << i)) {
            nUp++;
        }
    }

    if (nAct == 0 && nUp == 0) {
        return;                                 /* nothing changed, nothing down */
    }

    /* lifts first, alone, when they would not fit next to the active contacts */
    if (nUp != 0 && (nUp + nAct) > CT_MAX_CONTACTS) {
        RtlZeroMemory(&rep, sizeof(rep));
        rep.ReportId = CT_REPORT_ID_TOUCH;
        n = 0;
        for (i = 0; i < 16 && n < CT_MAX_CONTACTS; i++) {
            if (upMask & (1u << i)) {
                HidFillFinger(&rep.Finger[n++], FALSE, (UCHAR)i, Ctx->LastX[i], Ctx->LastY[i]);
            }
        }
        rep.ScanTime     = now;
        rep.ContactCount = (UCHAR)n;
        HidSend(Ctx, &rep);
        nUp = 0;
        upMask = 0;
    }

    RtlZeroMemory(&rep, sizeof(rep));
    rep.ReportId = CT_REPORT_ID_TOUCH;
    n = 0;

    for (i = 0; i < nAct; i++) {
        const CT_CONTACT *c = &Frame->C[i];
        UCHAR id = c->Id & 0x0F;
        HidFillFinger(&rep.Finger[n++], TRUE, id, c->X, c->Y);
        Ctx->LastX[id] = c->X;
        Ctx->LastY[id] = c->Y;
    }
    for (i = 0; i < 16 && n < CT_MAX_CONTACTS; i++) {
        if (upMask & (1u << i)) {
            HidFillFinger(&rep.Finger[n++], FALSE, (UCHAR)i, Ctx->LastX[i], Ctx->LastY[i]);
        }
    }

    rep.ScanTime     = now;
    rep.ContactCount = (UCHAR)n;
    HidSend(Ctx, &rep);

    Ctx->PrevMask = curMask;
}

/* Lift every contact that is still down (stop, re-init, power transition). */
VOID HidReleaseAll(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    CT_FRAME empty;

    RtlZeroMemory(&empty, sizeof(empty));
    if (Ctx->PrevMask != 0) {
        HidSubmitFrame(Ctx, &empty);
    }
    Ctx->PrevMask = 0;
}
