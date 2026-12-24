/*++

Module Name:   log.c

Abstract:      Persistent file logger -> \??\C:\CreekTouch.log

               * PASSIVE_LEVEL only.  At any higher IRQL the message is dropped
                 (never blocks, never bugchecks).
               * Serialised with a KMUTEX.
               * File is opened lazily (the volume may not be mounted yet when
                 DriverEntry runs) and every write uses FILE_WRITE_THROUGH so
                 the log survives a hang or a hard power-off.
               * Logging is strictly best effort: any failure is swallowed.

--*/

#include "driver.h"

#define LOG_LINE_MAX        512
#define LOG_HEX_MAX_BYTES   256
#define LOG_HEX_PER_LINE    32
#define LOG_OPEN_RETRY_MS   1000
#define LOG_MAX_FILE_BYTES  (8LL * 1024 * 1024)

static KMUTEX       g_LogMutex;
static BOOLEAN      g_LogInitialised = FALSE;
static HANDLE       g_LogFile = NULL;
static ULONGLONG    g_LogLastOpenAttemptMs = 0;
static LONGLONG     g_LogBytesWritten = 0;
static BOOLEAN      g_LogFull = FALSE;
static CHAR         g_LogLine[LOG_LINE_MAX];

static ULONGLONG LogNowMs(VOID)
{
    return KeQueryInterruptTime() / 10000ULL;   /* 100 ns -> ms */
}

/* Caller holds g_LogMutex. */
static VOID LogTryOpen(VOID)
{
    UNICODE_STRING      name;
    OBJECT_ATTRIBUTES   oa;
    IO_STATUS_BLOCK     iosb;
    HANDLE              h = NULL;
    NTSTATUS            status;
    ULONGLONG           now = LogNowMs();

    if (g_LogFile != NULL) {
        return;
    }
    if (g_LogLastOpenAttemptMs != 0 &&
        (now - g_LogLastOpenAttemptMs) < LOG_OPEN_RETRY_MS) {
        return;
    }
    g_LogLastOpenAttemptMs = now ? now : 1;

    RtlInitUnicodeString(&name, CT_LOG_FILE_PATH);
    InitializeObjectAttributes(&oa, &name,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL, NULL);

    status = ZwCreateFile(&h,
                          FILE_APPEND_DATA | SYNCHRONIZE,
                          &oa,
                          &iosb,
                          NULL,
                          FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ | FILE_SHARE_WRITE,
                          FILE_OPEN_IF,
                          FILE_NON_DIRECTORY_FILE |
                              FILE_SYNCHRONOUS_IO_NONALERT |
                              FILE_WRITE_THROUGH,
                          NULL, 0);
    if (NT_SUCCESS(status)) {
        g_LogFile = h;
        g_LogBytesWritten = 0;
    }
}

/* Caller holds g_LogMutex. */
static VOID LogWriteRaw(_In_reads_bytes_(Length) const CHAR *Text, _In_ ULONG Length)
{
    IO_STATUS_BLOCK iosb;
    LARGE_INTEGER   offset;
    NTSTATUS        status;

    if (g_LogFull) {
        return;
    }

    LogTryOpen();
    if (g_LogFile == NULL) {
        return;
    }

    if (g_LogBytesWritten + (LONGLONG)Length > LOG_MAX_FILE_BYTES) {
        static const CHAR msg[] = "\r\n*** log size limit reached, logging stopped ***\r\n";
        offset.QuadPart = FILE_WRITE_TO_END_OF_FILE;
        offset.HighPart = -1;
        offset.LowPart  = FILE_WRITE_TO_END_OF_FILE;
        ZwWriteFile(g_LogFile, NULL, NULL, NULL, &iosb,
                    (PVOID)msg, (ULONG)(sizeof(msg) - 1), &offset, NULL);
        g_LogFull = TRUE;
        return;
    }

    offset.HighPart = -1;
    offset.LowPart  = FILE_WRITE_TO_END_OF_FILE;

    status = ZwWriteFile(g_LogFile, NULL, NULL, NULL, &iosb,
                         (PVOID)Text, Length, &offset, NULL);
    if (NT_SUCCESS(status)) {
        g_LogBytesWritten += Length;
    } else {
        /* handle went bad (volume dismounted?) - drop it, reopen later */
        ZwClose(g_LogFile);
        g_LogFile = NULL;
    }
}

/* Caller holds g_LogMutex.  Formats "[sssss.mmm] text\r\n" into g_LogLine. */
static VOID LogEmitV(_In_ PCSTR Format, _In_ va_list Args)
{
    ULONGLONG   ms = LogNowMs();
    size_t      remaining = 0;
    PSTR        end = NULL;
    size_t      len;
    NTSTATUS    status;

    status = RtlStringCbPrintfExA(g_LogLine, sizeof(g_LogLine) - 3, &end, &remaining,
                                  STRSAFE_IGNORE_NULLS | STRSAFE_NULL_ON_FAILURE,
                                  "[%05I64u.%03I64u] ",
                                  ms / 1000ULL, ms % 1000ULL);
    if (!NT_SUCCESS(status) || end == NULL) {
        return;
    }

    status = RtlStringCbVPrintfExA(end, remaining, &end, &remaining,
                                   STRSAFE_IGNORE_NULLS, Format, Args);
    /* STATUS_BUFFER_OVERFLOW => truncated text is still valid, keep it */
    if (end == NULL) {
        return;
    }
    UNREFERENCED_PARAMETER(status);

    len = (size_t)(end - g_LogLine);
    if (len > sizeof(g_LogLine) - 3) {
        len = sizeof(g_LogLine) - 3;
    }
    g_LogLine[len++] = '\r';
    g_LogLine[len++] = '\n';

    LogWriteRaw(g_LogLine, (ULONG)len);
}

VOID CtLogInit(VOID)
{
    if (!g_LogInitialised) {
        KeInitializeMutex(&g_LogMutex, 0);
        g_LogFile = NULL;
        g_LogLastOpenAttemptMs = 0;
        g_LogBytesWritten = 0;
        g_LogFull = FALSE;
        g_LogInitialised = TRUE;
    }
}

VOID CtLogClose(VOID)
{
    if (!g_LogInitialised) {
        return;
    }
    if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
        return;
    }

    KeWaitForSingleObject(&g_LogMutex, Executive, KernelMode, FALSE, NULL);
    if (g_LogFile != NULL) {
        ZwClose(g_LogFile);
        g_LogFile = NULL;
    }
    KeReleaseMutex(&g_LogMutex, FALSE);
}

VOID CtLog(_In_ _Printf_format_string_ PCSTR Format, ...)
{
    va_list args;

    if (!g_LogInitialised || Format == NULL) {
        return;
    }
    if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
        return;     /* ZwCreateFile / ZwWriteFile / KMUTEX are PASSIVE only */
    }

    KeWaitForSingleObject(&g_LogMutex, Executive, KernelMode, FALSE, NULL);

    va_start(args, Format);
    LogEmitV(Format, args);
    va_end(args);

    KeReleaseMutex(&g_LogMutex, FALSE);
}

VOID LogHex(_In_ PCSTR Tag, _In_reads_bytes_opt_(Length) const UCHAR *Buffer, _In_ ULONG Length)
{
    static const CHAR digits[] = "0123456789ABCDEF";
    ULONG   shown;
    ULONG   i, j, n;
    CHAR    hex[LOG_HEX_PER_LINE * 3 + 1];

    if (!g_LogInitialised) {
        return;
    }
    if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
        return;
    }
    if (Tag == NULL) {
        Tag = "hex";
    }
    if (Buffer == NULL || Length == 0) {
        CtLog("%s: (%lu bytes)", Tag, Length);
        return;
    }

    shown = (Length > LOG_HEX_MAX_BYTES) ? LOG_HEX_MAX_BYTES : Length;

    for (i = 0; i < shown; i += LOG_HEX_PER_LINE) {
        n = shown - i;
        if (n > LOG_HEX_PER_LINE) {
            n = LOG_HEX_PER_LINE;
        }
        for (j = 0; j < n; j++) {
            UCHAR b = Buffer[i + j];
            hex[j * 3 + 0] = digits[b >> 4];
            hex[j * 3 + 1] = digits[b & 0x0F];
            hex[j * 3 + 2] = ' ';
        }
        hex[n * 3] = '\0';

        if (i == 0) {
            CtLog("%s [%lu bytes%s]: %s", Tag, Length,
                  (shown < Length) ? ", truncated" : "", hex);
        } else {
            CtLog("%s +%04lX: %s", Tag, i, hex);
        }
    }
}
