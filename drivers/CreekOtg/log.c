/*++

Module Name:

    log.c

Abstract:

    PASSIVE_LEVEL-safe file logger synchronized with a KMUTEX, writing
    FILE_WRITE_THROUGH lines to \??\C:\CreekOtg.log so register traces and
    state transitions survive unexpected resets.

Environment:

    Kernel mode (Windows 11 ARM64 KMDF)

--*/

#include "driver.h"

static KMUTEX g_LogMutex;
static BOOLEAN g_LogInitialized = FALSE;

static
VOID
CreekFormatTimestamp(
    _Out_writes_(BufferSize) PSTR Buffer,
    _In_ SIZE_T BufferSize
    )
{
    LARGE_INTEGER systemTime;
    LARGE_INTEGER localTime;
    TIME_FIELDS tf;

    KeQuerySystemTimePrecise(&systemTime);
    ExSystemTimeToLocalTime(&systemTime, &localTime);
    RtlTimeToTimeFields(&localTime, &tf);

    (VOID)RtlStringCbPrintfA(
        Buffer,
        BufferSize,
        "%04d-%02d-%02d %02d:%02d:%02d.%03d",
        tf.Year,
        tf.Month,
        tf.Day,
        tf.Hour,
        tf.Minute,
        tf.Second,
        tf.Milliseconds);
}

NTSTATUS
CreekLogInitialize(
    VOID
    )
{
    if (!g_LogInitialized) {
        KeInitializeMutex(&g_LogMutex, 0);
        g_LogInitialized = TRUE;
    }

    return STATUS_SUCCESS;
}

VOID
CreekLogCleanup(
    VOID
    )
{
    g_LogInitialized = FALSE;
}

VOID
CreekLog(
    _In_ _Printf_format_string_ PCSTR Format,
    ...
    )
{
    va_list args;
    CHAR message[CREEK_LOG_MAX_LINE];
    CHAR timestamp[32];
    CHAR line[CREEK_LOG_MAX_LINE + 48];
    NTSTATUS status;
    UNICODE_STRING fileName;
    OBJECT_ATTRIBUTES objAttr;
    IO_STATUS_BLOCK ioStatus;
    HANDLE fileHandle = NULL;
    SIZE_T lineLen = 0;

    // Never touch kernel file APIs or wait on a mutex above PASSIVE_LEVEL.
    if (!g_LogInitialized || KeGetCurrentIrql() > PASSIVE_LEVEL) {
        return;
    }

    va_start(args, Format);
    status = RtlStringCbVPrintfA(message, sizeof(message), Format, args);
    va_end(args);

    if (!NT_SUCCESS(status) && status != STATUS_BUFFER_OVERFLOW) {
        return;
    }

    CreekFormatTimestamp(timestamp, sizeof(timestamp));

    status = RtlStringCbPrintfA(
        line,
        sizeof(line),
        "[%s] [CreekOtg] %s\r\n",
        timestamp,
        message);
    if (!NT_SUCCESS(status) && status != STATUS_BUFFER_OVERFLOW) {
        return;
    }

    // Mirror to kernel debugger when attached.
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "%s", line);

    status = RtlStringCbLengthA(line, sizeof(line), &lineLen);
    if (!NT_SUCCESS(status) || lineLen == 0) {
        return;
    }

    (VOID)KeWaitForSingleObject(
        &g_LogMutex,
        Executive,
        KernelMode,
        FALSE,
        NULL);

    RtlInitUnicodeString(&fileName, CREEK_LOG_FILE_PATH);
    InitializeObjectAttributes(
        &objAttr,
        &fileName,
        OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
        NULL,
        NULL);

    status = ZwCreateFile(
        &fileHandle,
        FILE_APPEND_DATA | SYNCHRONIZE,
        &objAttr,
        &ioStatus,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_OPEN_IF,
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_WRITE_THROUGH,
        NULL,
        0);

    if (NT_SUCCESS(status) && fileHandle != NULL) {
        (VOID)ZwWriteFile(
            fileHandle,
            NULL,
            NULL,
            NULL,
            &ioStatus,
            line,
            (ULONG)lineLen,
            NULL,
            NULL);

        (VOID)ZwClose(fileHandle);
    }

    (VOID)KeReleaseMutex(&g_LogMutex, FALSE);
}
