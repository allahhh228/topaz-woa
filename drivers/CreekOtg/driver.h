/*++

Module Name:

    driver.h

Abstract:

    Core definitions, Qualcomm SM6225 (Khaje) hardware register maps,
    Southchip SC6601/SC660x TCPC & FSA4480 I2C definitions, device context,
    and internal prototypes for CreekOtg.sys (Windows 11 ARM64 KMDF).

Target Hardware:

    Redmi 15 4G (codename: creek) / Qualcomm SM6225 (Khaje)

Environment:

    Kernel mode (KMDF, Windows 11 ARM64, PASSIVE_LEVEL worker thread)

--*/

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <stdarg.h>

//
// Driver constants & pool tag ('OkrC')
//
#define CREEK_OTG_POOL_TAG              'OkrC'
#define CREEK_LOG_FILE_PATH             L"\\??\\C:\\CreekOtg.log"
#define CREEK_FORCE_FLAG_PATH           L"\\??\\C:\\topaz\\otg.force"
#define CREEK_POLL_INTERVAL_MS          500UL
#define CREEK_MAX_I2C_TIMEOUT_US        25000UL
#define CREEK_MAX_CLK_TIMEOUT_US        5000UL
#define CREEK_MAX_ABORT_TIMEOUT_US      10000UL
#define CREEK_MAX_THREAD_EXIT_MS        5000UL
#define CREEK_LOG_MAX_LINE              512

//
// Qualcomm SM6225 (Khaje) Global Clock Controller (GCC)
// Physical Base: 0x01400000
// We map page-aligned 4 KB windows around the exact clock registers so we
// never hold an unnecessarily large virtual mapping or touch unrelated clocks.
//
#define GCC_PHYS_BASE                   0x01400000ULL
#define GCC_CBCR_PAGE_PHYS              0x0141F000ULL
#define GCC_CBCR_PAGE_SIZE              0x1000UL
#define GCC_QUP0_S1_CBCR_OFFSET         0x01F274UL
#define GCC_QUP0_S1_CBCR_PAGE_OFF       0x274UL
#define GCC_QUP0_S1_RCG_CMD_OFFSET      0x01F278UL
#define GCC_QUP0_S1_RCG_CMD_PAGE_OFF    0x278UL

#define GCC_APCS_PAGE_PHYS              0x01479000ULL
#define GCC_APCS_PAGE_SIZE              0x1000UL
#define GCC_APCS_VOTE_OFFSET            0x07900CUL
#define GCC_APCS_VOTE_PAGE_OFF          0x00CUL

// GCC APCS Clock Branch Vote bits for QUP0_SE1
#define GCC_APCS_VOTE_M_AHB_BIT         (1UL << 6)
#define GCC_APCS_VOTE_S_AHB_BIT         (1UL << 7)
#define GCC_APCS_VOTE_CORE_BIT          (1UL << 8)
#define GCC_APCS_VOTE_CORE2X_BIT        (1UL << 9)
#define GCC_APCS_VOTE_S1_BIT            (1UL << 11)
#define GCC_APCS_VOTE_QUP0_SE1_MASK     (GCC_APCS_VOTE_M_AHB_BIT  | \
                                         GCC_APCS_VOTE_S_AHB_BIT  | \
                                         GCC_APCS_VOTE_CORE_BIT   | \
                                         GCC_APCS_VOTE_CORE2X_BIT | \
                                         GCC_APCS_VOTE_S1_BIT)

// GCC CBCR & RCG bits
#define GCC_CBCR_CLK_ENABLE             (1UL << 0)
#define GCC_CBCR_CLK_OFF                (1UL << 31)
#define GCC_RCG_CMD_UPDATE              (1UL << 0)
#define GCC_RCG_CMD_ROOT_EN             (1UL << 1)
#define GCC_RCG_CMD_ROOT_OFF            (1UL << 31)

//
// Qualcomm QUPv3 GENI Serial Engine (QUP0_SE1) - I2C Master
// Physical Base: 0x04A84000, Size: 0x4000
// Note: Do NOT modify TLMM pinmux for GPIO 4/5; ABL/UEFI configures them.
//
#define QUP0_SE1_PHYS_BASE              0x04A84000ULL
#define QUP0_SE1_SIZE                   0x4000UL

// Common GENI SE registers
#define GENI_FORCE_DEFAULT_REG          0x020UL
#define GENI_OUTPUT_CTRL                0x024UL
#define GENI_CGC_CTRL                   0x028UL
#define GENI_STATUS                     0x040UL
#define GENI_SER_M_CLK_CFG              0x048UL
#define GENI_FW_REVISION_RO             0x068UL
#define GENI_S_FW_REVISION_RO           0x06CUL
#define GENI_CLK_SEL                    0x07CUL

// GENI packing & DMA registers
#define GENI_BYTE_GRAN                  0x254UL
#define GENI_DMA_MODE_EN                0x258UL
#define GENI_TX_PACKING_CFG0            0x260UL
#define GENI_TX_PACKING_CFG1            0x264UL
#define GENI_I2C_TX_TRANS_LEN           0x26CUL
#define GENI_I2C_RX_TRANS_LEN           0x270UL
#define GENI_I2C_DELAY_COUNTER          0x274UL
#define GENI_I2C_SCL_COUNTERS           0x278UL
#define GENI_RX_PACKING_CFG0            0x284UL
#define GENI_RX_PACKING_CFG1            0x288UL

// GENI Master command, IRQ, and FIFO registers
#define GENI_M_CMD0                     0x600UL
#define GENI_M_CMD_CTRL_REG             0x604UL
#define GENI_M_IRQ_STATUS               0x610UL
#define GENI_M_IRQ_EN                   0x614UL
#define GENI_M_IRQ_CLEAR                0x618UL
#define GENI_TX_FIFO0                   0x700UL
#define GENI_RX_FIFO0                   0x780UL
#define GENI_TX_FIFO_STATUS             0x800UL
#define GENI_RX_FIFO_STATUS             0x804UL
#define GENI_TX_WATERMARK_REG           0x80CUL
#define GENI_RX_WATERMARK_REG           0x810UL
#define GENI_HW_PARAM_0                 0xE24UL
#define GENI_HW_PARAM_1                 0xE28UL

// GENI Status & Control bits
#define GENI_STATUS_M_CMD_ACTIVE        (1UL << 0)
#define GENI_M_CMD_CTRL_ABORT           (1UL << 1)
#define GENI_M_CMD_CTRL_CANCEL          (1UL << 2)
#define GENI_SER_CLK_EN                 (1UL << 0)
#define GENI_SER_CLK_DIV_SHFT           4
#define GENI_FW_REV_PROTO_SHFT          8
#define GENI_FW_REV_PROTO_MASK          0xFFUL
#define GENI_PROTO_I2C                  3UL

// GENI Master IRQ bits (per Qualcomm i2c-qcom-geni.c)
#define GENI_M_IRQ_CMD_DONE             (1UL << 0)
#define GENI_M_IRQ_CMD_OVERRUN          (1UL << 1)
#define GENI_M_IRQ_ILLEGAL_CMD          (1UL << 2)
#define GENI_M_IRQ_CMD_FAILURE          (1UL << 3)
#define GENI_M_IRQ_CMD_CANCEL           (1UL << 4)
#define GENI_M_IRQ_CMD_ABORT            (1UL << 5)
#define GENI_M_IRQ_GP_SYNC_IRQ_0        (1UL << 8)
#define GENI_M_IRQ_GP_IRQ_0             (1UL << 9)
#define GENI_M_IRQ_I2C_NACK             (1UL << 10)  // M_GP_IRQ_1
#define GENI_M_IRQ_I2C_BUS_PROTO        (1UL << 12)  // M_GP_IRQ_3
#define GENI_M_IRQ_I2C_ARB_LOST         (1UL << 13)  // M_GP_IRQ_4
#define GENI_M_IRQ_RX_FIFO_RD_ERR       (1UL << 24)
#define GENI_M_IRQ_RX_FIFO_WR_ERR       (1UL << 25)
#define GENI_M_IRQ_RX_FIFO_WATERMARK    (1UL << 26)
#define GENI_M_IRQ_RX_FIFO_LAST         (1UL << 27)
#define GENI_M_IRQ_TX_FIFO_RD_ERR       (1UL << 28)
#define GENI_M_IRQ_TX_FIFO_WR_ERR       (1UL << 29)
#define GENI_M_IRQ_TX_FIFO_WATERMARK    (1UL << 30)

#define GENI_M_IRQ_ERR_MASK             (GENI_M_IRQ_CMD_OVERRUN  | \
                                         GENI_M_IRQ_ILLEGAL_CMD  | \
                                         GENI_M_IRQ_CMD_FAILURE  | \
                                         GENI_M_IRQ_I2C_NACK     | \
                                         GENI_M_IRQ_I2C_BUS_PROTO| \
                                         GENI_M_IRQ_I2C_ARB_LOST | \
                                         GENI_M_IRQ_RX_FIFO_RD_ERR | \
                                         GENI_M_IRQ_RX_FIFO_WR_ERR | \
                                         GENI_M_IRQ_TX_FIFO_RD_ERR | \
                                         GENI_M_IRQ_TX_FIFO_WR_ERR)

// GENI I2C M_CMD0 opcodes and parameters
#define GENI_M_CMD0_OPCODE_SHFT         27
#define GENI_I2C_OP_WRITE               1UL
#define GENI_I2C_OP_READ                2UL
#define GENI_I2C_OP_WRITE_READ          3UL
#define GENI_I2C_OP_ADDR_ONLY           4UL
#define GENI_I2C_OP_BUS_CLEAR           6UL
#define GENI_I2C_OP_STOP_ON_BUS         7UL

#define GENI_I2C_SLV_ADDR_SHFT          9
#define GENI_I2C_SLV_ADDR_MASK          0x7FUL
#define GENI_I2C_PARAM_STOP_STRETCH     (1UL << 2)
#define GENI_I2C_PARAM_PRE_CMD_DELAY    (1UL << 0)

// 400 kHz Fast Mode from 19.2 MHz XO (clk_div = 1, t_high=10, t_low=24, t_cycle=48)
#define GENI_I2C_400KHZ_CLK_DIV         1UL
#define GENI_I2C_400KHZ_T_HIGH          10UL
#define GENI_I2C_400KHZ_T_LOW           24UL
#define GENI_I2C_400KHZ_T_CYCLE         48UL
#define GENI_I2C_400KHZ_SCL_COUNTERS    ((GENI_I2C_400KHZ_T_HIGH << 20) | \
                                         (GENI_I2C_400KHZ_T_LOW  << 10) | \
                                         (GENI_I2C_400KHZ_T_CYCLE))

// 8-bit single-byte-per-word packing vector: START=7, DIR=0, LEN=7 (8-1), STOP=1
#define GENI_PACKING_1BPW_8BIT_CFG0     0x000000EFUL
#define GENI_PACKING_1BPW_8BIT_CFG1     0x00000000UL

//
// I2C Slave Addresses (7-bit) on QUP0_SE1 (0x04A84000)
//
#define I2C_ADDR_SC6601_CHARGER         0x63U
#define I2C_ADDR_SC660X_TCPC            0x62U
#define I2C_ADDR_FSA4480_SWITCH         0x42U

//
// Southchip SC6601 Sub-PMIC Charger Bank (0x63) registers
// Verified from Redmi 15 4G runtime sysfs showregs dump during active OTG
//
#define SC6601_REG_CHIP_ID              0x00U
#define SC6601_EXPECTED_CHIP_ID         0x62U
#define SC6601_REG_WDT_CTRL             0x39U
#define SC6601_WDT_MASK                 0x07U   // Clear bits [2:0] to prevent boost timeout
#define SC6601_WDT_EXPECTED_DUMP        0x6CU
#define SC6601_REG_OTG_CHG_CTRL         0x3CU
#define SC6601_VAL_OTG_ENABLE           0x01U   // OTG_EN = 1 (bit 0), CHG_EN = 0 (bit 2)
#define SC6601_VAL_OTG_DISABLE_CHG_EN   0x04U   // OTG_EN = 0 (bit 0), CHG_EN = 1 (bit 2)
#define SC6601_REG_OTG_CFG1             0x3DU
#define SC6601_VAL_OTG_CFG1             0x09U   // OTG boost voltage / current config
#define SC6601_REG_OTG_CFG2             0x3EU
#define SC6601_VAL_OTG_CFG2             0x02U
#define SC6601_REG_OTG_CFG3             0x3FU
#define SC6601_VAL_OTG_CFG3             0xE6U

//
// Southchip SC660x Type-C / TCPC Controller (0x62) registers
//
#define SC660X_REG_ROLE_CONTROL         0x1AU
#define SC660X_ROLE_DRP_TOGGLE          0x05U   // DRP / Rp-Rd toggle (idle)
#define SC660X_ROLE_RP_SOURCE           0x0AU   // Rp source (Host / OTG)
#define SC660X_REG_CC_STATUS            0x1DU
#define SC660X_CC1_MASK                 0x03U
#define SC660X_CC2_SHFT                 2
#define SC660X_CC2_MASK                 0x03U
#define SC660X_CC_CONNECT_RESULT_BIT    (1U << 4) // 0=Rp (Source), 1=Rd (Sink)
#define SC660X_CC_STATE_RD              0x02U     // Sink Rd detected when presenting Rp
#define SC660X_REG_POWER_STATUS         0x1EU
#define SC660X_PWR_VBUS_PRESENT         (1U << 2) // 0x04
#define SC660X_PWR_SOURCING_VBUS        (1U << 4) // 0x10
#define SC660X_REG_COMMAND              0x23U
#define SC660X_CMD_DISABLE_SRC_VBUS     0x66U
#define SC660X_CMD_ENABLE_SRC_VBUS_DEF  0x77U

//
// FSA4480 USB / Audio Analog Switch (0x42) registers
//
#define FSA4480_REG_SWITCH_SELECT       0x04U
#define FSA4480_VAL_SELECT_USB          0x00U   // Route D+/D- to USB host/SoC
#define FSA4480_REG_SWITCH_ENABLE       0x05U
#define FSA4480_VAL_ENABLE_USB_DN_DP    0x18U   // Connect DN_L (bit 3) and DP_R (bit 4)

//
// TLMM WEST Tile GPIO 66 (USB D+/D- Mux Switch)
// Address: 0x00400000 + 0x00100000 + 66 * 0x1000 = 0x00542000
//
#define TLMM_PHYS_BASE                  0x00400000ULL
#define TLMM_WEST_OFFSET                0x00100000ULL
#define TLMM_GPIO66_INDEX               66UL
#define TLMM_GPIO66_PHYS_BASE           (TLMM_PHYS_BASE + TLMM_WEST_OFFSET + (TLMM_GPIO66_INDEX * 0x1000UL))
#define TLMM_GPIO_SIZE                  0x1000UL
#define TLMM_GPIO_CFG_OFF               0x00UL
#define TLMM_GPIO_IN_OUT_OFF            0x04UL

// Verified working GPIO 66 CFG value from Redmi 15 4G hardware spec (0x203)
// Reference: standard TLMM v2 bit layout is OE=[9], DRV=[8:6], FUNC=[5:2], PULL=[1:0].
// (0x2C0 corresponds to OE=1, DRV=8mA, FUNC=0, NO_PULL if board pull is adjusted.)
#define TLMM_GPIO66_CTL_VALUE           0x203UL
#define TLMM_GPIO66_IO_LOW              0x0UL

//
// Qualcomm QUSB2 High-Speed PHY (1613000.hsphy)
// Physical Base: 0x01613000, Size: 0x1000
//
#define QUSB2_PHY_PHYS_BASE             0x01613000ULL
#define QUSB2_PHY_SIZE                  0x1000UL
#define QUSB2_PHY_DUMP_END              0x240UL
#define QUSB2_PHY_PWR_CTRL1_OFF         0x210UL
#define QUSB2_PHY_PWR_CTRL2_OFF         0x220UL
#define QUSB2_PHY_PWR_DOWN_BIT          (1UL << 5)  // QUSB2 v2 POWER_DOWN

//
// OTG runtime state machine tracking
//
typedef enum _CREEK_OTG_STATE {
    CreekOtgStateUnknown = 0,
    CreekOtgStateIdleDrp,
    CreekOtgStateExternalVbus,
    CreekOtgStateHostBoostActive,
    CreekOtgStateHostBoostForced,
    CreekOtgStateError
} CREEK_OTG_STATE;

//
// KMDF Device Context
//
typedef struct _CREEK_DEVICE_CONTEXT {
    WDFDEVICE               WdfDevice;

    // Mapped MMIO virtual addresses (mapped in PrepareHardware, unmapped in ReleaseHardware)
    PUCHAR                  GccCbcrBase;        // 0x0141F000 (4 KB)
    PUCHAR                  GccApcsBase;        // 0x01479000 (4 KB)
    PUCHAR                  QupBase;            // 0x04A84000 (16 KB)
    PUCHAR                  Gpio66Base;         // 0x00542000 (4 KB)
    PUCHAR                  Qusb2PhyBase;       // 0x01613000 (4 KB)

    // Worker thread synchronization (started in D0Entry, stopped in D0Exit)
    KEVENT                  StopEvent;
    PETHREAD                WorkerThreadObject;
    volatile LONG           WorkerRunning;

    // Hardware & OTG state (owned exclusively by the worker thread)
    BOOLEAN                 ClocksEnabled;
    BOOLEAN                 I2cInitialized;
    BOOLEAN                 PhyAudited;
    BOOLEAN                 GpioConfigured;
    BOOLEAN                 OtgBoostActive;
    BOOLEAN                 LastForceFlag;
    BOOLEAN                 LastExtVbusPresent;
    BOOLEAN                 LastSinkAttached;
    UCHAR                   LastCcStatus;
    UCHAR                   LastPowerStatus;
    UCHAR                   Sc6601ChipId;
    CREEK_OTG_STATE         State;
    ULONG                   ConsecutiveI2cErrors;
} CREEK_DEVICE_CONTEXT, *PCREEK_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CREEK_DEVICE_CONTEXT, CreekGetDeviceContext)

//
// DriverEntry & PnP/Power callbacks (driver.c)
//
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD CreekEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE CreekEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE CreekEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY CreekEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT CreekEvtDeviceD0Exit;
EVT_WDF_OBJECT_CONTEXT_CLEANUP CreekEvtDriverContextCleanup;

//
// PASSIVE_LEVEL logger (log.c)
//
NTSTATUS CreekLogInitialize(VOID);
VOID CreekLogCleanup(VOID);
VOID CreekLog(
    _In_ _Printf_format_string_ PCSTR Format,
    ...
    );

//
// GCC clocks & QUPv3 GENI I2C master (i2c.c)
//
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS CreekClockEnableQup0Se1(
    _In_ PCREEK_DEVICE_CONTEXT Context
    );

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS CreekI2cInitialize(
    _In_ PCREEK_DEVICE_CONTEXT Context
    );

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS CreekI2cWriteByte(
    _In_ PCREEK_DEVICE_CONTEXT Context,
    _In_ UCHAR SlaveAddress,
    _In_ UCHAR Register,
    _In_ UCHAR Value
    );

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS CreekI2cReadByte(
    _In_ PCREEK_DEVICE_CONTEXT Context,
    _In_ UCHAR SlaveAddress,
    _In_ UCHAR Register,
    _Out_ PUCHAR Value
    );

//
// OTG worker thread, SC6601/SC660x/FSA4480, GPIO 66, and QUSB2 PHY (otg.c)
//
KSTART_ROUTINE CreekOtgWorkerThread;

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID CreekOtgConfigureGpio66Mux(
    _In_ PCREEK_DEVICE_CONTEXT Context
    );

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID CreekOtgAuditQusb2Phy(
    _In_ PCREEK_DEVICE_CONTEXT Context
    );

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID CreekOtgRunSinglePoll(
    _In_ PCREEK_DEVICE_CONTEXT Context
    );

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID CreekOtgSafeTeardown(
    _In_ PCREEK_DEVICE_CONTEXT Context
    );

_IRQL_requires_max_(PASSIVE_LEVEL)
BOOLEAN CreekOtgIsForceFlagPresent(VOID);
