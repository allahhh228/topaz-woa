/*++

Module Name:   tcm.c

Abstract:      Synaptics / Omnivision TCM protocol over SPI, HDL firmware
               download, touch-report decoding and the polling worker thread.

Threading model
  One system thread owns ALL hardware access (SPI, GPIO 86, GCC).  PnP
  callbacks only start/stop that thread.  Bring-up is retried forever with
  back-off, so an unresponsive controller costs a log line, never a bugcheck.

Wire format (as specified for this controller)
  Header read  : TX 00 00 00 00        -> RX A5 code lenLo lenHi
  Payload read : TX 00 x (len+3)       -> RX 5A 5A payload[len] crc
  Command write: cmd lenLo lenHi data..., then poll header reads every 1 ms
                 (max 200 ms) until a status code < 0x10 arrives.

--*/

#include "driver.h"

/* ------------------------------------------------------------------------ */
/*  Buffers                                                                 */
/* ------------------------------------------------------------------------ */

NTSTATUS CtAllocBuffers(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    Ctx->TxBuf  = (PUCHAR)CtAlloc(CT_XFER_BUF_SIZE);
    Ctx->RxBuf  = (PUCHAR)CtAlloc(CT_XFER_BUF_SIZE);
    Ctx->PayBuf = (PUCHAR)CtAlloc(CT_TCM_MAX_PAYLOAD + 16);

    if (Ctx->TxBuf == NULL || Ctx->RxBuf == NULL || Ctx->PayBuf == NULL) {
        CtFreeBuffers(Ctx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

VOID CtFreeBuffers(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    CtFree(Ctx->TxBuf);  Ctx->TxBuf  = NULL;
    CtFree(Ctx->RxBuf);  Ctx->RxBuf  = NULL;
    CtFree(Ctx->PayBuf); Ctx->PayBuf = NULL;
}

/* ------------------------------------------------------------------------ */
/*  Message layer                                                           */
/* ------------------------------------------------------------------------ */

/*
 * Reads one message.  On success *Code / *Len are valid and the payload (if
 * any) is in Ctx->PayBuf[0 .. *Len-1].
 */
static NTSTATUS TcmReadMessage(_In_ PCT_DEVICE_CONTEXT Ctx,
                               _Out_ PUCHAR Code,
                               _Out_ PULONG Len)
{
    NTSTATUS status;
    ULONG    len;
    PUCHAR   rx = Ctx->RxBuf;

    *Code = 0;
    *Len  = 0;

    status = SpiTransfer(Ctx, NULL, rx, 4);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (rx[0] != TCM_MSG_MARKER) {
        if (Ctx->ProtoErrLogged < 20) {
            Ctx->ProtoErrLogged++;
            LogHex("TCM: bad header marker", rx, 4);
        }
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    *Code = rx[1];
    len   = (ULONG)rx[2] | ((ULONG)rx[3] << 8);

    if (len == 0) {
        return STATUS_SUCCESS;
    }
    if (len > CT_TCM_MAX_PAYLOAD) {
        if (Ctx->ProtoErrLogged < 20) {
            Ctx->ProtoErrLogged++;
            CtLog("TCM: header code=0x%02X claims absurd length %lu - dropped", rx[1], len);
        }
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    status = SpiTransfer(Ctx, NULL, rx, len + 3);
    if (!NT_SUCCESS(status)) {
        return status;
    }

#if CT_TCM_STRICT_PAYLOAD_MARKER
    if (rx[0] != TCM_PAYLOAD_MARKER || rx[1] != TCM_PAYLOAD_MARKER) {
        if (Ctx->ProtoErrLogged < 20) {
            Ctx->ProtoErrLogged++;
            LogHex("TCM: bad payload marker", rx, (len + 3 > 16) ? 16 : (len + 3));
        }
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
#endif

    RtlCopyMemory(Ctx->PayBuf, rx + 2, len);
    *Len = len;
    return STATUS_SUCCESS;
}

/*
 * Sends a command and waits for its response.
 *   - code 0x00 (idle) with no data is "nothing yet", keep polling
 *   - any other code < 0x10 ends the wait (0x01 == OK)
 *   - AltDone (if non-zero) is an additional report code that ends the wait;
 *     IDENTIFY is answered by report 0x10 on some firmware.
 *   - other report codes (touch etc.) arriving meanwhile are discarded
 * Response payload is left in Ctx->PayBuf.
 */
static NTSTATUS TcmWriteCommand(_In_ PCT_DEVICE_CONTEXT Ctx,
                                _In_ UCHAR Cmd,
                                _In_reads_bytes_opt_(DataLen) const UCHAR *Data,
                                _In_ ULONG DataLen,
                                _In_ UCHAR AltDone,
                                _Out_opt_ PUCHAR OutCode,
                                _Out_opt_ PULONG OutLen)
{
    NTSTATUS    status;
    ULONGLONG   deadline;
    UCHAR       code = 0;
    ULONG       len = 0;
    BOOLEAN     got = FALSE;

    if (OutCode) { *OutCode = 0; }
    if (OutLen)  { *OutLen  = 0; }

    if (DataLen + 3 > CT_XFER_BUF_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }

    Ctx->TxBuf[0] = Cmd;
    Ctx->TxBuf[1] = (UCHAR)(DataLen & 0xFF);
    Ctx->TxBuf[2] = (UCHAR)((DataLen >> 8) & 0xFF);
    if (DataLen != 0 && Data != NULL) {
        RtlCopyMemory(Ctx->TxBuf + 3, Data, DataLen);
    }

    status = SpiTransfer(Ctx, Ctx->TxBuf, NULL, DataLen + 3);
    if (!NT_SUCCESS(status)) {
        CtLog("TCM: cmd 0x%02X write failed 0x%08lX", Cmd, status);
        return status;
    }

    deadline = CtNowMs() + CT_CMD_TIMEOUT_MS;
    do {
        if (!CtSleepMs(Ctx, CT_CMD_POLL_MS)) {
            return STATUS_CANCELLED;
        }
        status = TcmReadMessage(Ctx, &code, &len);
        if (!NT_SUCCESS(status)) {
            continue;                       /* not ready / noise: keep polling */
        }
        if (code == TCM_STATUS_IDLE) {
            continue;
        }
        if (code < 0x10 || (AltDone != 0 && code == AltDone)) {
            got = TRUE;
            break;
        }
        /* asynchronous report (touch, ...) - not our response */
    } while (CtNowMs() < deadline);

    if (!got) {
        CtLog("TCM: cmd 0x%02X timeout (%d ms)", Cmd, CT_CMD_TIMEOUT_MS);
        return STATUS_IO_TIMEOUT;
    }

    if (OutCode) { *OutCode = code; }
    if (OutLen)  { *OutLen  = len; }

    if (code != TCM_STATUS_OK && !(AltDone != 0 && code == AltDone)) {
        CtLog("TCM: cmd 0x%02X answered with status 0x%02X (len %lu)", Cmd, code, len);
        return STATUS_UNSUCCESSFUL;
    }
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/*  Identify / app info                                                     */
/* ------------------------------------------------------------------------ */

static VOID TcmParseIdentify(_In_ PCT_DEVICE_CONTEXT Ctx, _In_ ULONG Len)
{
    const UCHAR *p = Ctx->PayBuf;
    ULONG i;

    Ctx->IdValid = FALSE;
    if (Len < 2) {
        return;
    }

    Ctx->IdVersion = p[0];
    Ctx->Mode      = p[1];
    RtlZeroMemory(Ctx->PartNumber, sizeof(Ctx->PartNumber));
    Ctx->BuildId = 0;
    Ctx->MaxWriteSize = 0;

    if (Len >= 18) {
        RtlCopyMemory(Ctx->PartNumber, p + 2, 16);
        for (i = 0; i < 16; i++) {
            if (Ctx->PartNumber[i] < 0x20 || Ctx->PartNumber[i] > 0x7E) {
                Ctx->PartNumber[i] = (Ctx->PartNumber[i] == 0) ? 0 : '.';
            }
        }
    }
    if (Len >= 22) {
        Ctx->BuildId = (ULONG)p[18] | ((ULONG)p[19] << 8) |
                       ((ULONG)p[20] << 16) | ((ULONG)p[21] << 24);
    }
    if (Len >= 24) {
        Ctx->MaxWriteSize = (USHORT)(p[22] | (p[23] << 8));
    }
    Ctx->IdValid = TRUE;

    CtLog("TCM: Identify version=%u mode=0x%02X part='%s' build=%lu maxWrite=%u",
          Ctx->IdVersion, Ctx->Mode, (PCSTR)Ctx->PartNumber,
          Ctx->BuildId, Ctx->MaxWriteSize);
}

static NTSTATUS TcmIdentify(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    UCHAR    code;
    ULONG    len;
    NTSTATUS status;

    status = TcmWriteCommand(Ctx, TCM_CMD_IDENTIFY, NULL, 0,
                             TCM_REPORT_IDENTIFY, &code, &len);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    LogHex("TCM: Identify payload", Ctx->PayBuf, len);
    TcmParseIdentify(Ctx, len);
    return Ctx->IdValid ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
}

static NTSTATUS TcmGetAppInfo(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    UCHAR        code;
    ULONG        len;
    NTSTATUS     status;
    const UCHAR *p = Ctx->PayBuf;

    status = TcmWriteCommand(Ctx, TCM_CMD_GET_APP_INFO, NULL, 0, 0, &code, &len);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    LogHex("TCM: AppInfo", p, len);

    Ctx->RawMaxX = 0;
    Ctx->RawMaxY = 0;
    Ctx->MaxObjects = 0;

    /* Synaptics TCM v1 app_info: max_x @32, max_y @34, max_objects @36 */
    if (len >= 38) {
        ULONG mx = (ULONG)p[32] | ((ULONG)p[33] << 8);
        ULONG my = (ULONG)p[34] | ((ULONG)p[35] << 8);
        ULONG mo = (ULONG)p[36] | ((ULONG)p[37] << 8);
        if (mx >= 100 && my >= 100) {
            Ctx->RawMaxX = mx;
            Ctx->RawMaxY = my;
        }
        Ctx->MaxObjects = mo;
    }
    CtLog("TCM: AppInfo parsed rawMaxX=%lu rawMaxY=%lu maxObjects=%lu%s",
          Ctx->RawMaxX, Ctx->RawMaxY, Ctx->MaxObjects,
          (Ctx->RawMaxX == 0) ? " (no usable range, using sample heuristics)" : "");
    return STATUS_SUCCESS;
}

static NTSTATUS TcmEnableTouchReport(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    UCHAR    rpt = TCM_REPORT_TOUCH;
    UCHAR    code;
    ULONG    len;
    NTSTATUS status;

    status = TcmWriteCommand(Ctx, TCM_CMD_ENABLE_REPORT, &rpt, 1, 0, &code, &len);
#if TCM_CMD_ENABLE_REPORT_ALT
    if (!NT_SUCCESS(status) && status != STATUS_CANCELLED) {
        CtLog("TCM: ENABLE_REPORT 0x%02X failed, trying alternate opcode 0x%02X",
              TCM_CMD_ENABLE_REPORT, TCM_CMD_ENABLE_REPORT_ALT);
        status = TcmWriteCommand(Ctx, TCM_CMD_ENABLE_REPORT_ALT, &rpt, 1, 0, &code, &len);
    }
#endif
    CtLog("TCM: enable touch report -> 0x%08lX", status);
    return status;
}

/* ------------------------------------------------------------------------ */
/*  HDL firmware                                                            */
/* ------------------------------------------------------------------------ */

static NTSTATUS TcmReadFirmwareFile(_Outptr_ PUCHAR *Image, _Out_ PULONG Size)
{
    UNICODE_STRING          name;
    OBJECT_ATTRIBUTES       oa;
    IO_STATUS_BLOCK         iosb;
    FILE_STANDARD_INFORMATION info;
    HANDLE                  h = NULL;
    PUCHAR                  buf = NULL;
    ULONG                   size, done = 0;
    NTSTATUS                status;

    *Image = NULL;
    *Size  = 0;

    RtlInitUnicodeString(&name, CT_FW_FILE_PATH);
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    status = ZwCreateFile(&h, FILE_READ_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
                          FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                          FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
                          NULL, 0);
    if (!NT_SUCCESS(status)) {
        CtLog("FW: open '%ws' failed 0x%08lX", CT_FW_FILE_PATH, status);
        return status;
    }

    status = ZwQueryInformationFile(h, &iosb, &info, sizeof(info), FileStandardInformation);
    if (!NT_SUCCESS(status)) {
        CtLog("FW: query size failed 0x%08lX", status);
        goto done;
    }
    if (info.EndOfFile.QuadPart < (LONGLONG)CT_FW_MIN_FILE_SIZE ||
        info.EndOfFile.QuadPart > (LONGLONG)CT_FW_MAX_FILE_SIZE) {
        CtLog("FW: file size %I64d outside [%u, %u]",
              info.EndOfFile.QuadPart, CT_FW_MIN_FILE_SIZE, CT_FW_MAX_FILE_SIZE);
        status = STATUS_INVALID_IMAGE_FORMAT;
        goto done;
    }
    size = (ULONG)info.EndOfFile.QuadPart;

    buf = (PUCHAR)CtAlloc(size);
    if (buf == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto done;
    }

    while (done < size) {
        ULONG chunk = size - done;
        if (chunk > 65536) { chunk = 65536; }
        status = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf + done, chunk, NULL, NULL);
        if (!NT_SUCCESS(status) || iosb.Information == 0) {
            if (NT_SUCCESS(status)) { status = STATUS_END_OF_FILE; }
            CtLog("FW: read failed at %lu/%lu: 0x%08lX", done, size, status);
            goto done;
        }
        done += (ULONG)iosb.Information;
    }

    CtLog("FW: loaded %lu bytes from %ws", size, CT_FW_FILE_PATH);
    *Image = buf;
    *Size  = size;
    buf    = NULL;
    status = STATUS_SUCCESS;

done:
    if (h != NULL) { ZwClose(h); }
    CtFree(buf);
    return status;
}

static NTSTATUS TcmLoadFirmware(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    PUCHAR      img = NULL;
    ULONG       size = 0, off, n, chunkNo = 0;
    UCHAR       code;
    ULONG       len;
    NTSTATUS    status;
    PUCHAR      msg;

    status = TcmReadFirmwareFile(&img, &size);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    msg = (PUCHAR)CtAlloc(CT_FW_S1_CHUNK + 2);
    if (msg == NULL) {
        CtFree(img);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* ---- section 1: ROMBOOT_APP_CODE ---- */
    CtLog("FW: section 1 (APP_CODE) off=0x%X size=%u in %u-byte chunks",
          CT_FW_S1_FILE_OFF, CT_FW_S1_SIZE, CT_FW_S1_CHUNK);

    for (off = 0; off < CT_FW_S1_SIZE; off += n, chunkNo++) {
        USHORT wordAddr = (USHORT)(off >> 1);

        if (CtStopRequested(Ctx)) { status = STATUS_CANCELLED; goto out; }

        n = CT_FW_S1_SIZE - off;
        if (n > CT_FW_S1_CHUNK) { n = CT_FW_S1_CHUNK; }

        msg[0] = (UCHAR)(wordAddr & 0xFF);
        msg[1] = (UCHAR)(wordAddr >> 8);
        RtlCopyMemory(msg + 2, img + CT_FW_S1_FILE_OFF + off, n);

        status = TcmWriteCommand(Ctx, TCM_CMD_ROMBOOT_DOWNLOAD, msg, n + 2, 0, &code, &len);
        if (!NT_SUCCESS(status)) {
            CtLog("FW: chunk %lu (off 0x%lX, wordAddr 0x%04X) FAILED 0x%08lX",
                  chunkNo, off, wordAddr, status);
            goto out;
        }
        if ((chunkNo % 10) == 0 || (off + n) >= CT_FW_S1_SIZE) {
            CtLog("FW: HDL chunk %lu/%u ok (%lu/%u bytes)",
                  chunkNo + 1, CT_FW_S1_SIZE / CT_FW_S1_CHUNK, off + n, CT_FW_S1_SIZE);
        }
    }

    /* ---- run bootloader ---- */
    status = TcmWriteCommand(Ctx, TCM_CMD_ROMBOOT_RUN_BL, NULL, 0, 0, &code, &len);
    CtLog("FW: ROMBOOT_RUN_BL -> 0x%08lX (non-fatal, device may reboot)", status);
    if (status == STATUS_CANCELLED) { goto out; }
    if (!CtSleepMs(Ctx, 20)) { status = STATUS_CANCELLED; goto out; }
    (VOID)TcmReadMessage(Ctx, &code, &len);         /* flush any pending report */

    /* ---- section 2: APP_CONFIG ---- */
    CtLog("FW: section 2 (APP_CONFIG) off=0x%X size=%u", CT_FW_S2_FILE_OFF, CT_FW_S2_SIZE);
    status = TcmWriteCommand(Ctx, TCM_CMD_DOWNLOAD_CONFIG,
                             img + CT_FW_S2_FILE_OFF, CT_FW_S2_SIZE, 0, &code, &len);
    if (!NT_SUCCESS(status)) {
        CtLog("FW: DOWNLOAD_CONFIG FAILED 0x%08lX", status);
        goto out;
    }
    CtLog("FW: APP_CONFIG downloaded");

    /* ---- verify ---- */
    status = TcmIdentify(Ctx);
    if (!NT_SUCCESS(status)) {
        CtLog("FW: verify Identify FAILED 0x%08lX", status);
        goto out;
    }
    if (Ctx->Mode != TCM_MODE_APPLICATION) {
        CtLog("FW: still not in application mode (mode=0x%02X) after download", Ctx->Mode);
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto out;
    }
    status = TcmGetAppInfo(Ctx);

out:
    CtFree(msg);
    CtFree(img);
    return status;
}

/* ------------------------------------------------------------------------ */
/*  Bring-up                                                                */
/* ------------------------------------------------------------------------ */

static NTSTATUS TcmBringUp(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    NTSTATUS status;
    UCHAR    code;
    ULONG    len;

    Ctx->ProtoErrLogged = 0;

    /* a) probe without touching reset */
    status = TcmIdentify(Ctx);
    if (NT_SUCCESS(status) && Ctx->Mode == TCM_MODE_APPLICATION) {
        CtLog("BOOT: controller already in application mode - skipping firmware download");
        status = TcmGetAppInfo(Ctx);
        if (!NT_SUCCESS(status)) {
            CtLog("BOOT: GetAppInfo failed 0x%08lX (continuing)", status);
        }
    } else {
        CtLog("BOOT: probe %s (0x%08lX, mode=0x%02X) - resetting and loading HDL firmware",
              NT_SUCCESS(status) ? "not in app mode" : "failed",
              status, Ctx->IdValid ? Ctx->Mode : 0);
        if (status == STATUS_CANCELLED) {
            return status;
        }

        /* b) hardware reset, then firmware */
        status = HwResetPulse(Ctx);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if (!CtSleepMs(Ctx, CT_POST_RESET_MS)) {
            return STATUS_CANCELLED;
        }

        /* the controller announces itself with an identify report after reset */
        status = TcmReadMessage(Ctx, &code, &len);
        if (NT_SUCCESS(status) && code == TCM_REPORT_IDENTIFY) {
            LogHex("BOOT: post-reset identify report", Ctx->PayBuf, len);
            TcmParseIdentify(Ctx, len);
        } else {
            CtLog("BOOT: post-reset read -> 0x%08lX code=0x%02X len=%lu", status, code, len);
        }

        status = TcmLoadFirmware(Ctx);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    /* c) turn on touch reports */
    status = TcmEnableTouchReport(Ctx);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    CtLog("BOOT: controller ready (rawMax %lux%lu)", Ctx->RawMaxX, Ctx->RawMaxY);
    return STATUS_SUCCESS;
}

static NTSTATUS CtBringUp(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    NTSTATUS status;

    status = CtMapHardware(Ctx);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = SpiEnableClocks(Ctx);
    if (!NT_SUCCESS(status)) {
        CtLog("BOOT: GCC clock enable failed 0x%08lX", status);
        return status;
    }

    if (!Ctx->SpiReady) {
        status = SpiInit(Ctx);
        if (!NT_SUCCESS(status)) {
            CtLog("BOOT: SpiInit failed 0x%08lX", status);
            return status;
        }
    }

    status = TcmBringUp(Ctx);
    if (!NT_SUCCESS(status)) {
        CtLog("BOOT: TCM bring-up failed 0x%08lX", status);
        return status;
    }

    status = HidStart(Ctx);
    if (!NT_SUCCESS(status)) {
        CtLog("BOOT: HidStart failed 0x%08lX", status);
        return status;
    }
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/*  Touch decoding                                                          */
/* ------------------------------------------------------------------------ */

static USHORT TcmScale(_In_ PCT_DEVICE_CONTEXT Ctx, _In_ ULONG Raw,
                       _In_ ULONG RawMax, _In_ ULONG OutMax)
{
    ULONGLONG v = Raw;

    if (RawMax >= 100) {
        /* range known from AppInfo: map [0..RawMax] -> [0..OutMax] */
        if (RawMax != OutMax && RawMax != OutMax + 1) {
            v = (v * OutMax) / RawMax;
        }
    } else {
        /* range unknown: apply the 10x heuristic */
        if (Ctx->Div10 || Raw > (2u * CT_X_MAX)) {
            Ctx->Div10 = TRUE;
            v /= 10;
        }
    }
    if (v > OutMax) {
        v = OutMax;
    }
    return (USHORT)v;
}

/*
 * Default TCM layout: 8 bytes per slot
 *   [0] bits3:0 status/classification, bits7:4 object id
 *   [1..2] X  [3..4] Y  [5..7] pressure / width / etc.
 * An optional leading count byte is tolerated (len % 8 == 1).
 */
static BOOLEAN TcmParseSlots(_In_ PCT_DEVICE_CONTEXT Ctx,
                             _In_reads_bytes_(Len) const UCHAR *P,
                             _In_ ULONG Len,
                             _Out_ CT_FRAME *Frame)
{
    ULONG skip, slots, i;
    ULONG seen = 0;

    RtlZeroMemory(Frame, sizeof(*Frame));

    if ((Len & 7) == 0)      { skip = 0; }
    else if ((Len & 7) == 1) { skip = 1; }
    else                     { return FALSE; }

    slots = (Len - skip) / 8;
    if (slots > CT_MAX_CONTACTS) {
        slots = CT_MAX_CONTACTS;
    }

    for (i = 0; i < slots; i++) {
        const UCHAR *s = P + skip + i * 8;
        UCHAR  status = s[0] & 0x0F;
        UCHAR  id     = (s[0] >> 4) & 0x0F;
        ULONG  rx, ry;
        CT_CONTACT *c;

        if (status == 0) {
            continue;                       /* empty / lifted slot */
        }
        if (seen & (1u << id)) {
            continue;                       /* duplicate id in one frame */
        }
        seen |= (1u << id);

        rx = (ULONG)s[1] | ((ULONG)s[2] << 8);
        ry = (ULONG)s[3] | ((ULONG)s[4] << 8);

        c = &Frame->C[Frame->Count++];
        c->Id = id;
        c->X  = TcmScale(Ctx, rx, Ctx->RawMaxX, CT_X_MAX);
        c->Y  = TcmScale(Ctx, ry, Ctx->RawMaxY, CT_Y_MAX);
    }
    return TRUE;
}

static VOID TcmHandleTouch(_In_ PCT_DEVICE_CONTEXT Ctx, _In_ ULONG Len)
{
    CT_FRAME frame;

    if (Ctx->TouchFramesLogged < CT_RAW_LOG_FRAMES) {
        Ctx->TouchFramesLogged++;
        CtLog("TOUCH: raw frame #%lu", Ctx->TouchFramesLogged);
        LogHex("TOUCH raw", Ctx->PayBuf, Len);
    }

    /* Bit-packed / config-driven layouts are not decoded here: the raw frames
     * logged above are what is needed to add one for TD4376 if SLOT8 is wrong. */
    if (!TcmParseSlots(Ctx, Ctx->PayBuf, Len, &frame)) {
        if (Ctx->DropLogged < 10) {
            Ctx->DropLogged++;
            CtLog("TOUCH: payload length %lu does not fit the 8-byte slot layout - frame dropped", Len);
        }
        return;
    }

    HidSubmitFrame(Ctx, &frame);
}

/* ------------------------------------------------------------------------ */
/*  Worker thread                                                           */
/* ------------------------------------------------------------------------ */

/* Returns TRUE if the caller should re-run bring-up, FALSE if stopping. */
static BOOLEAN CtPollLoop(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    ULONGLONG errStart = 0;
    ULONG     errCount = 0;
    UCHAR     code;
    ULONG     len;
    NTSTATUS  status;

    while (!CtStopRequested(Ctx)) {
        status = TcmReadMessage(Ctx, &code, &len);

        if (NT_SUCCESS(status)) {
            errCount = 0;

            if (code == TCM_REPORT_TOUCH) {
                if (len != 0) {
                    TcmHandleTouch(Ctx, len);
                }
            } else if (code == TCM_REPORT_IDENTIFY) {
                CtLog("RUN: unexpected identify report - controller restarted, re-initialising");
                LogHex("RUN: identify", Ctx->PayBuf, len);
                return TRUE;
            } else if (code >= 0x10 && Ctx->RunErrLogged < 10) {
                Ctx->RunErrLogged++;
                CtLog("RUN: ignoring report code 0x%02X len %lu", code, len);
            }
        } else {
            if (errCount == 0) {
                errStart = CtNowMs();
            }
            errCount++;
            if (status == STATUS_CANCELLED) {
                return FALSE;
            }
            if (CtNowMs() - errStart >= CT_RUN_ERR_REINIT_MS) {
                CtLog("RUN: %lu consecutive read errors (last 0x%08lX) - re-initialising",
                      errCount, status);
                return TRUE;
            }
        }

        if (!CtSleepMs(Ctx, CT_POLL_INTERVAL_MS)) {
            break;
        }
    }
    return FALSE;
}

static VOID CtThreadMain(_In_ PVOID Context)
{
    PCT_DEVICE_CONTEXT ctx = (PCT_DEVICE_CONTEXT)Context;
    ULONG attempt = 0;

    ExSetTimerResolution(CT_TIMER_RES_100NS, TRUE);
    CtLog("THREAD: touch worker started (poll %d ms)", CT_POLL_INTERVAL_MS);

    while (!CtStopRequested(ctx)) {
        NTSTATUS status = CtBringUp(ctx);

        if (NT_SUCCESS(status)) {
            attempt = 0;
            ctx->Running = TRUE;
            CtLog("THREAD: polling");
            (VOID)CtPollLoop(ctx);
            ctx->Running = FALSE;
            HidReleaseAll(ctx);

            if (CtStopRequested(ctx)) {
                break;
            }
            if (!CtSleepMs(ctx, 500)) {         /* never spin on a flapping device */
                break;
            }
        } else {
            ULONG delay = (attempt < CT_BRINGUP_FAST_ATTEMPTS)
                              ? CT_BRINGUP_FAST_DELAY_MS : CT_BRINGUP_SLOW_DELAY_MS;
            attempt++;
            if (status == STATUS_CANCELLED) {
                break;
            }
            CtLog("THREAD: bring-up attempt %lu failed 0x%08lX, retry in %lu ms",
                  attempt, status, delay);
            if (!CtSleepMs(ctx, delay)) {
                break;
            }
        }
    }

    ctx->Running = FALSE;
    HidReleaseAll(ctx);
    CtLog("THREAD: touch worker exiting");
    ExSetTimerResolution(CT_TIMER_RES_100NS, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS CtThreadStart(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    HANDLE   h = NULL;
    NTSTATUS status;

    if (Ctx->Thread != NULL) {
        return STATUS_SUCCESS;
    }

    KeClearEvent(&Ctx->StopEvent);

    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                                  CtThreadMain, Ctx);
    if (!NT_SUCCESS(status)) {
        CtLog("THREAD: PsCreateSystemThread failed 0x%08lX", status);
        return status;
    }

    status = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType,
                                       KernelMode, &Ctx->Thread, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(status)) {
        /* thread is running but unreferenced: ask it to stop and let it die */
        KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        Ctx->Thread = NULL;
        return status;
    }
    return STATUS_SUCCESS;
}

VOID CtThreadStop(_In_ PCT_DEVICE_CONTEXT Ctx)
{
    if (Ctx->Thread == NULL) {
        return;
    }
    KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
    /* every wait in the worker is bounded and checks StopEvent */
    KeWaitForSingleObject(Ctx->Thread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(Ctx->Thread);
    Ctx->Thread = NULL;
}
