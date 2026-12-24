/*++

Module Name:   driver.h

Abstract:      CreekTouch - Windows 11 ARM64 KMDF + VHF touchscreen driver
               for Redmi 15 4G (creek, Qualcomm SM6225 / Khaje).

               Touch controller : Omnivision / Synaptics TCM (TD4376) over SPI
               SPI controller   : QUPv3 GENI SE (QUP0_SE2), FIFO polling mode
               HID front-end    : Virtual HID Framework (vhfkm.lib)

Hard rules baked into this driver (see spi.c):
  * TLMM CTL/IO registers of GPIO 6, 7, 71, 80 (SPI) and GPIO 105 (IRQ)
    are NEVER mapped or touched.  Only GPIO 86 (reset) is mapped.
  * Touch is polled from a system thread (no hardware interrupts).
  * Hardware bring-up runs on a worker thread, never inside a PnP callback,
    so an unresponsive controller can never block or crash device start.

--*/

#pragma once

#ifndef POOL_NX_OPTIN
#define POOL_NX_OPTIN 1
#endif

#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <hidport.h>
#include <vhf.h>

/* ========================================================================
 *  Identity / paths
 * ====================================================================== */
#define CT_POOL_TAG             'hTkC'

#define CT_LOG_FILE_PATH        L"\\??\\C:\\CreekTouch.log"
#define CT_FW_FILE_PATH         L"\\??\\C:\\topaz\\omnivision_hdl_firmware.img"

/* ========================================================================
 *  Panel / HID geometry
 * ====================================================================== */
#define CT_MAX_CONTACTS         10
#define CT_X_MAX                1079            /* 1080 px wide  */
#define CT_Y_MAX                2339            /* 2340 px tall  */
#define CT_PHYS_X_CM01          740             /* 7.40 cm, unit 0.01 cm */
#define CT_PHYS_Y_CM01          1590            /* 15.90 cm              */

#define CT_HID_VID              0x2717          /* arbitrary, test VID/PID */
#define CT_HID_PID              0x5A01
#define CT_HID_VERSION          0x0001

#define CT_REPORT_ID_TOUCH      1
#define CT_REPORT_ID_FEATURE    2

/* ========================================================================
 *  Physical hardware map (from runtime FDT)
 * ====================================================================== */

/* QUPv3 wrapper 0, serial engine 2 (GENI SPI) */
#define CT_SE_PHYS              0x04A88000ULL
#define CT_SE_SIZE              0x4000

/* GCC */
#define CT_GCC_PHYS             0x01400000ULL
#define CT_GCC_SIZE             0x20000         /* covers 0x7900C and 0x1F3AC */

#define GCC_APCS_CLK_VOTE       0x7900C
#define GCC_VOTE_M_AHB          (1u << 6)
#define GCC_VOTE_S_AHB          (1u << 7)
#define GCC_VOTE_CORE           (1u << 8)
#define GCC_VOTE_CORE2X         (1u << 9)
#define GCC_VOTE_S2             (1u << 12)
#define GCC_VOTE_ALL            (GCC_VOTE_M_AHB | GCC_VOTE_S_AHB | \
                                 GCC_VOTE_CORE  | GCC_VOTE_CORE2X | GCC_VOTE_S2)

#define GCC_QUP0_S2_CBCR        0x1F3A4         /* branch clock status */
#define GCC_QUP0_S2_RCG_CMD     0x1F3A8
#define GCC_QUP0_S2_RCG_CFG     0x1F3AC
#define GCC_CBCR_CLK_OFF        (1u << 31)
#define GCC_RCG_CMD_UPDATE      (1u << 0)
#define GCC_RCG_CMD_ROOT_OFF    (1u << 31)

/* TLMM - only the reset GPIO tile page is ever mapped */
#define CT_TLMM_BASE            0x00400000ULL
#define CT_TLMM_WEST_OFFSET     0x00100000ULL
#define CT_TLMM_GPIO_STRIDE     0x1000ULL
#define CT_RESET_GPIO           86
#define CT_RESET_PHYS           (CT_TLMM_BASE + CT_TLMM_WEST_OFFSET + \
                                 ((ULONGLONG)CT_RESET_GPIO * CT_TLMM_GPIO_STRIDE))
#define CT_RESET_SIZE           0x1000

C_ASSERT(CT_RESET_PHYS == 0x00556000ULL);
/* compile-time guard: reset pin must never be one of the protected pins */
C_ASSERT(CT_RESET_GPIO != 6  && CT_RESET_GPIO != 7  &&
         CT_RESET_GPIO != 71 && CT_RESET_GPIO != 80 &&
         CT_RESET_GPIO != 105);

#define TLMM_GPIO_CFG           0x00
#define TLMM_GPIO_IO            0x04
#define TLMM_CFG_PULL_UP        (3u << 0)
#define TLMM_CFG_FUNC_GPIO      (0u << 2)
#define TLMM_CFG_DRV_8MA        (3u << 6)
#define TLMM_CFG_OE             (1u << 9)
#define TLMM_IO_OUT             (1u << 1)
#define TLMM_IO_IN              (1u << 0)
#define CT_RESET_CFG_VALUE      (TLMM_CFG_PULL_UP | TLMM_CFG_FUNC_GPIO | \
                                 TLMM_CFG_DRV_8MA | TLMM_CFG_OE)

/* ========================================================================
 *  GENI serial-engine register map (offsets inside the SE window)
 * ====================================================================== */
#define GENI_FORCE_DEFAULT_REG      0x020
#define GENI_OUTPUT_CTRL            0x024
#define SE_GENI_CGC_CTRL            0x028
#define SE_GENI_STATUS              0x040
#define GENI_SER_M_CLK_CFG          0x048
#define GENI_SER_S_CLK_CFG          0x04C
#define GENI_FW_REVISION_RO         0x068
#define GENI_S_FW_REVISION_RO       0x06C
#define SE_GENI_CLK_SEL             0x07C
#define SE_GENI_DMA_MODE_EN         0x258
#define SE_SPI_CPHA                 0x224
#define SE_SPI_LOOPBACK             0x22C
#define SE_SPI_CPOL                 0x230
#define SE_SPI_DEMUX_OUTPUT_INV     0x24C
#define SE_SPI_DEMUX_SEL            0x250
#define SE_GENI_TX_PACKING_CFG0     0x260
#define SE_GENI_TX_PACKING_CFG1     0x264
#define SE_SPI_WORD_LEN             0x268
#define SE_SPI_TX_TRANS_LEN         0x26C
#define SE_SPI_RX_TRANS_LEN         0x270
#define SE_GENI_RX_PACKING_CFG0     0x284
#define SE_GENI_RX_PACKING_CFG1     0x288
#define SE_SPI_SLAVE_EN             0x2BC
#define SE_SPI_TRANS_CFG            0x25C
#define SE_GENI_M_CMD0              0x600
#define SE_GENI_M_CMD_CTRL_REG      0x604
#define SE_GENI_M_IRQ_STATUS        0x610
#define SE_GENI_M_IRQ_EN            0x614
#define SE_GENI_M_IRQ_CLEAR         0x618
#define SE_GENI_S_IRQ_EN            0x644
#define SE_GENI_S_IRQ_CLEAR         0x648
#define SE_GENI_TX_FIFOn            0x700
#define SE_GENI_RX_FIFOn            0x780
#define SE_GENI_TX_FIFO_STATUS      0x800
#define SE_GENI_RX_FIFO_STATUS      0x804
#define SE_GENI_TX_WATERMARK_REG    0x80C
#define SE_GENI_RX_WATERMARK_REG    0x810
#define SE_GENI_RX_RFR_WATERMARK_REG 0x814
#define SE_HW_PARAM_0               0xE24
#define SE_HW_PARAM_1               0xE28
#define SE_DMA_GENERAL_CFG          0xE30

#define GENI_FW_PROTO_SHIFT         8
#define GENI_FW_PROTO_MASK          0xFFu
#define GENI_PROTO_SPI              1u

#define M_OPCODE_SHFT               27
#define SPI_TX_ONLY                 1u
#define SPI_RX_ONLY                 2u
#define SPI_FULL_DUPLEX             3u
#define SPI_CS_ASSERT               8u
#define SPI_CS_DEASSERT             9u

#define M_GENI_CMD_ABORT            (1u << 1)
#define M_GENI_CMD_CANCEL           (1u << 2)

#define M_CMD_DONE                  (1u << 0)
#define M_CMD_OVERRUN               (1u << 1)
#define M_ILLEGAL_CMD               (1u << 2)
#define M_CMD_FAILURE               (1u << 3)
#define M_CMD_CANCEL                (1u << 4)
#define M_CMD_ABORT                 (1u << 5)
#define M_IRQ_ERR_MASK              (M_CMD_OVERRUN | M_ILLEGAL_CMD | M_CMD_FAILURE)
#define M_IRQ_EN_MASK               (M_CMD_DONE | M_IRQ_ERR_MASK | M_CMD_CANCEL | M_CMD_ABORT)

#define TX_FIFO_WC_MSK              0x0FFFFFFFu
#define RX_FIFO_WC_MSK              0x01FFFFFFu

#define SPI_CPHA_BIT                (1u << 0)
#define SPI_CPOL_BIT                (1u << 2)
#define SPI_CS_TOGGLE_BIT           (1u << 1)
#define SPI_MIN_WORD_LEN            4u

/* GENI serial clock: XO 19.2 MHz / 2 = 9.6 MHz */
#define CT_SPI_CLK_DIV              2u
#define CT_SPI_CLK_SEL              0u
#define CT_SPI_MAX_XFER             8192u
#define CT_SPI_XFER_TIMEOUT_MS      100u

/* ========================================================================
 *  TCM protocol
 * ====================================================================== */
#define TCM_MSG_MARKER              0xA5
#define TCM_PAYLOAD_MARKER          0x5A

/* status codes (< 0x10) */
#define TCM_STATUS_IDLE             0x00
#define TCM_STATUS_OK               0x01
#define TCM_STATUS_BUSY             0x02
/* report codes (>= 0x10) */
#define TCM_REPORT_IDENTIFY         0x10
#define TCM_REPORT_TOUCH            0x11

/* commands (values as specified for this controller) */
#define TCM_CMD_IDENTIFY            0x02
#define TCM_CMD_GET_APP_INFO        0x20
#define TCM_CMD_ENABLE_REPORT       0x25
#define TCM_CMD_DOWNLOAD_CONFIG     0x30
#define TCM_CMD_ROMBOOT_RUN_BL      0x42
#define TCM_CMD_ROMBOOT_DOWNLOAD    0x45

/* Fallback opcode tried only if TCM_CMD_ENABLE_REPORT is rejected.
 * (Public Synaptics TCM v1 numbering uses 0x05.)  Set to 0 to disable. */
#define TCM_CMD_ENABLE_REPORT_ALT   0x05

/* Optional: opcode used to fetch the touch report config for the bit-packed
 * parser.  0 = disabled (built-in default layout is used).  Only set this
 * once the opcode is confirmed for this controller. */
#define CT_TCM_CMD_GET_TOUCH_REPORT_CONFIG  0

#define TCM_MODE_APPLICATION        0x01

/* SPI filler byte clocked out during reads (spec: zeros) */
#define CT_TCM_READ_FILL            0x00
/* Require 0x5A,0x5A at the start of every payload read */
#define CT_TCM_STRICT_PAYLOAD_MARKER 1

#define CT_TCM_MAX_PAYLOAD          4096
#define CT_XFER_BUF_SIZE            8192

/* HDL firmware image layout */
#define CT_FW_S1_FILE_OFF           0x0015C
#define CT_FW_S1_SIZE               0x19000     /* 102400 */
#define CT_FW_S1_CHUNK              1024
#define CT_FW_S2_FILE_OFF           0x19180
#define CT_FW_S2_SIZE               0x00C46     /* 3142   */
#define CT_FW_MIN_FILE_SIZE         (CT_FW_S2_FILE_OFF + CT_FW_S2_SIZE)
#define CT_FW_MAX_FILE_SIZE         (4u * 1024u * 1024u)

/* timing */
#define CT_POLL_INTERVAL_MS         4
#define CT_TIMER_RES_100NS          10000       /* 1 ms */
#define CT_RESET_LOW_MS             20
#define CT_RESET_HIGH_MS            50
#define CT_POST_RESET_MS            50
#define CT_CMD_TIMEOUT_MS           200
#define CT_CMD_POLL_MS              1
#define CT_BRINGUP_FAST_ATTEMPTS    10
#define CT_BRINGUP_FAST_DELAY_MS    3000
#define CT_BRINGUP_SLOW_DELAY_MS    30000
#define CT_RUN_ERR_REINIT_MS        2000

/* diagnostics */
#define CT_RAW_LOG_FRAMES           50

/* touch frame layout selection */
#define CT_LAYOUT_AUTO              0
#define CT_LAYOUT_SLOT8             1
#define CT_LAYOUT_PACKED            2

/* ========================================================================
 *  Types
 * ====================================================================== */
#pragma pack(push, 1)
typedef struct _CT_HID_FINGER {
    UCHAR   Tip;            /* bit0 = Tip Switch, bits1..7 padding */
    UCHAR   ContactId;
    USHORT  X;
    USHORT  Y;
} CT_HID_FINGER;

typedef struct _CT_HID_TOUCH_REPORT {
    UCHAR           ReportId;
    CT_HID_FINGER   Finger[CT_MAX_CONTACTS];
    USHORT          ScanTime;       /* 100 us units */
    UCHAR           ContactCount;
} CT_HID_TOUCH_REPORT;
#pragma pack(pop)

C_ASSERT(sizeof(CT_HID_FINGER) == 6);
C_ASSERT(sizeof(CT_HID_TOUCH_REPORT) == 64);

typedef struct _CT_CONTACT {
    UCHAR   Id;
    USHORT  X;              /* already normalised to 0..CT_X_MAX */
    USHORT  Y;              /* already normalised to 0..CT_Y_MAX */
} CT_CONTACT;

typedef struct _CT_FRAME {
    ULONG       Count;
    CT_CONTACT  C[CT_MAX_CONTACTS];
} CT_FRAME;

typedef struct _CT_DEVICE_CONTEXT {
    WDFDEVICE   Device;

    /* ---- mapped MMIO ---- */
    PUCHAR      SeBase;
    PUCHAR      GccBase;
    PUCHAR      RstBase;

    /* ---- SPI controller state ---- */
    BOOLEAN     SpiReady;
    ULONG       GccVotedByUs;
    ULONG       TxDepth;
    ULONG       RxDepth;

    /* ---- non-paged transfer buffers ---- */
    PUCHAR      TxBuf;
    PUCHAR      RxBuf;
    PUCHAR      PayBuf;

    /* ---- worker thread ---- */
    PVOID       Thread;
    KEVENT      StopEvent;

    /* ---- TCM state ---- */
    BOOLEAN     Running;
    BOOLEAN     IdValid;
    UCHAR       IdVersion;
    UCHAR       Mode;
    UCHAR       PartNumber[17];
    ULONG       BuildId;
    USHORT      MaxWriteSize;
    ULONG       RawMaxX;
    ULONG       RawMaxY;
    ULONG       MaxObjects;
    UCHAR       TouchCfg[64];
    ULONG       TouchCfgLen;

    /* ---- error / log throttling ---- */
    ULONG       ProtoErrLogged;
    ULONG       RunErrLogged;
    ULONGLONG   ErrStreakStartMs;
    ULONG       ErrStreak;

    /* ---- touch decoding ---- */
    ULONG       TouchFramesLogged;
    ULONG       Layout;
    ULONG       Slot8Votes;
    ULONG       PackedVotes;
    BOOLEAN     Div10;
    ULONG       DropLogged;

    /* ---- VHF / HID ---- */
    VHFHANDLE   VhfHandle;
    BOOLEAN     VhfStarted;
    ULONG       PrevMask;
    ULONG       PendingUp;
    USHORT      LastX[32];
    USHORT      LastY[32];
    ULONG       SubmitErrLogged;
} CT_DEVICE_CONTEXT, *PCT_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CT_DEVICE_CONTEXT, CtGetContext)

/* ========================================================================
 *  Allocation helpers
 * ====================================================================== */
__forceinline PVOID CtAlloc(_In_ SIZE_T Size)
{
    PVOID p;
#if defined(NTDDI_WIN10_VB) && (NTDDI_VERSION >= NTDDI_WIN10_VB)
    p = ExAllocatePool2(POOL_FLAG_NON_PAGED, Size, CT_POOL_TAG);
#else
    p = ExAllocatePoolWithTag(NonPagedPoolNx, Size, CT_POOL_TAG);
    if (p != NULL) {
        RtlZeroMemory(p, Size);
    }
#endif
    return p;
}

__forceinline VOID CtFree(_In_opt_ PVOID P)
{
    if (P != NULL) {
        ExFreePoolWithTag(P, CT_POOL_TAG);
    }
}

/* ========================================================================
 *  log.c
 * ====================================================================== */
VOID CtLogInit(VOID);
VOID CtLogClose(VOID);
VOID CtLog(_In_ _Printf_format_string_ PCSTR Format, ...);
VOID LogHex(_In_ PCSTR Tag, _In_reads_bytes_opt_(Length) const UCHAR *Buffer, _In_ ULONG Length);

/* ========================================================================
 *  driver.c
 * ====================================================================== */
ULONGLONG CtNowMs(VOID);
/* Sleep; returns TRUE if the full time elapsed, FALSE if stop was requested */
BOOLEAN   CtSleepMs(_In_ PCT_DEVICE_CONTEXT Ctx, _In_ ULONG Milliseconds);
BOOLEAN   CtStopRequested(_In_ PCT_DEVICE_CONTEXT Ctx);

/* ========================================================================
 *  spi.c
 * ====================================================================== */
NTSTATUS CtMapHardware(_In_ PCT_DEVICE_CONTEXT Ctx);
VOID     CtUnmapHardware(_In_ PCT_DEVICE_CONTEXT Ctx);
NTSTATUS SpiEnableClocks(_In_ PCT_DEVICE_CONTEXT Ctx);
NTSTATUS SpiInit(_In_ PCT_DEVICE_CONTEXT Ctx);
VOID     SpiShutdown(_In_ PCT_DEVICE_CONTEXT Ctx);
NTSTATUS SpiTransfer(_In_ PCT_DEVICE_CONTEXT Ctx,
                     _In_reads_bytes_opt_(Length) const UCHAR *Tx,
                     _Out_writes_bytes_opt_(Length) UCHAR *Rx,
                     _In_ ULONG Length);
NTSTATUS HwResetPulse(_In_ PCT_DEVICE_CONTEXT Ctx);

/* ========================================================================
 *  tcm.c
 * ====================================================================== */
NTSTATUS CtAllocBuffers(_In_ PCT_DEVICE_CONTEXT Ctx);
VOID     CtFreeBuffers(_In_ PCT_DEVICE_CONTEXT Ctx);
NTSTATUS CtThreadStart(_In_ PCT_DEVICE_CONTEXT Ctx);
VOID     CtThreadStop(_In_ PCT_DEVICE_CONTEXT Ctx);

/* ========================================================================
 *  hid.c
 * ====================================================================== */
NTSTATUS HidCreate(_In_ PCT_DEVICE_CONTEXT Ctx);
NTSTATUS HidStart(_In_ PCT_DEVICE_CONTEXT Ctx);
VOID     HidDestroy(_In_ PCT_DEVICE_CONTEXT Ctx);
VOID     HidSubmitFrame(_In_ PCT_DEVICE_CONTEXT Ctx, _In_ const CT_FRAME *Frame);
VOID     HidReleaseAll(_In_ PCT_DEVICE_CONTEXT Ctx);

/* ========================================================================
 *  KMDF callback prototypes
 * ====================================================================== */
DRIVER_INITIALIZE                   DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD           CtEvtDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP      CtEvtDriverCleanup;
EVT_WDF_OBJECT_CONTEXT_CLEANUP      CtEvtDeviceCleanup;
EVT_WDF_DEVICE_PREPARE_HARDWARE     CtEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE     CtEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY             CtEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT              CtEvtD0Exit;
