/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <vhf.h>

#include "AppleKeyboardFn.h"
#include "AppleMtpBootstrap.h"
#include "AppleMtpHid.h"
#include "AppleMtpPrebootHandoff.h"
#include "AppleMtpScmTransport.h"
#include "AppleMtpStream.h"
#include "AppleTrackpadHaptics.h"
#include "../AppleSpiHid/AppleTrackpadMouse.h"
#include "../AppleSpiHid/AppleTrackpadPrecision.h"
#include "../../include/AppleMtpHidIoctl.h"

#define APPLE_MTP_HID_POOL_TAG              'ptMA'
#define APPLE_MTP_HID_DOCKCHANNEL_INDEX     1U
#define APPLE_MTP_HID_FIFO_SIZE             0x800U
#define APPLE_MTP_HID_ENDPOINT_COUNT        4U
#define APPLE_MTP_HID_MAX_REPORT_SIZE       4096U
#define APPLE_MTP_HID_GPIO_CONNECTION_COUNT 2U
/* A GPIO request is 5 bytes on J414s and 20 on J514s; the ACK echoes it whole. */
#define APPLE_MTP_HID_GPIO_EVENT_SIZE       APPLE_MTP_MAX_GPIO_EVENT_SIZE
#define APPLE_MTP_HID_GPIO_FAILURE          UINT32_C(0xe000f00d)
#define APPLE_MTP_HID_GPIO_PULSE_100NS      INT64_C(-100000)
#define APPLE_MTP_HID_DIMENSIONS_TIMEOUT_MS 1000U
#define APPLE_MTP_HID_OPERATION_TIMEOUT_MS_DEFAULT 10000U
#define APPLE_MTP_HID_OPERATION_TIMEOUT_MS_MIN 250U
#define APPLE_MTP_HID_OPERATION_TIMEOUT_MS_MAX 60000U
#define APPLE_MTP_HID_WATCHDOG_PERIOD_MS    100U
#define APPLE_MTP_HID_TAP_MAX_TIME_MS_DEFAULT 220U
#define APPLE_MTP_HID_TAP_MAX_DISTANCE_DEFAULT 250U
#define APPLE_MTP_HID_PALM_REJECTION_ENABLED_DEFAULT 1U
#define APPLE_MTP_HID_PALM_TYPING_DELAY_MS_MAX 2000U
#define APPLE_MTP_HID_PALM_EDGE_ZONE_PERCENT_MAX 35U
#define APPLE_MTP_HID_PALM_AREA_MAX 32767U
#define APPLE_MTP_HID_TELEMETRY_INTERVAL_100NS (500ULL * 10000ULL)
#define APPLE_MTP_HID_TELEMETRY_VERSION 0x00020C00UL
#define APPLE_MTP_HID_ACTUATOR_INIT_TIMEOUT_100NS (1500ULL * 10000ULL)

typedef enum _APPLE_MTP_ACTUATOR_INIT_STAGE {
    AppleMtpActuatorInitIdle = 0,
    AppleMtpActuatorInitGetPress,
    AppleMtpActuatorInitGetRelease,
    AppleMtpActuatorInitSetHostMode,
    AppleMtpActuatorInitDone
} APPLE_MTP_ACTUATOR_INIT_STAGE;
#define APPLE_MTP_HID_VHF_INSTANCE_ID_CHARS 8U
#define APPLE_MTP_HID_VHF_INSTANCE_ID_BUFFER_CHARS \
    (APPLE_MTP_HID_VHF_INSTANCE_ID_CHARS + 1U)
/* hidvhf.inf normally writes these values for the VHF child.  Windows Setup's
 * WinPE does not perform that child install, so the driver supplies the same
 * minimal binding only when the child has no Service value. */
#define APPLE_MTP_HID_VHF_CHILD_SERVICE L"mshidkmdf"
#define APPLE_MTP_HID_HID_CLASS_GUID \
    L"{745a17a0-74d3-11d0-b6fe-00a0c90f57da}"
/* The trackpad CBOR image is machine-specific and intentionally not bundled.
 * Installers may stage any filename and override FirmwarePath in the service
 * Parameters key; the generic default keeps the driver board-neutral. */
#define APPLE_MTP_HID_FIRMWARE_PATH_DEFAULT \
    L"\\SystemRoot\\System32\\drivers\\tpmtfw.bin"
#define APPLE_MTP_HID_FIRMWARE_PATH_CHARS   260U

typedef enum _APPLE_MTP_TRANSPORT_KIND {
    AppleMtpTransportDockChannel = 0,
    AppleMtpTransportScmRtkit = 1
} APPLE_MTP_TRANSPORT_KIND;

typedef struct _APPLE_MTP_MMIO {
    PUCHAR Base;
    ULONG Length;
    PHYSICAL_ADDRESS DeviceAddress;
} APPLE_MTP_MMIO, *PAPPLE_MTP_MMIO;

typedef struct _APPLE_MTP_GPIO_CONNECTION {
    BOOLEAN Present;
    ULONG IdLowPart;
    ULONG IdHighPart;
} APPLE_MTP_GPIO_CONNECTION, *PAPPLE_MTP_GPIO_CONNECTION;

typedef struct _APPLE_MTP_GPIO_INTERFACE {
    BOOLEAN Present;
    BOOLEAN Invalid;
    BOOLEAN InitComplete;
    BOOLEAN EventPending;
    UCHAR Interface;
    APPLE_MTP_INTERFACE_KIND InterfaceKind;
    APPLE_MTP_GPIO_REQUIREMENT Requirement;
    WDFIOTARGET Target;
    USHORT PendingWireLength;
    UCHAR PendingWire[APPLE_MTP_HID_GPIO_EVENT_SIZE];
} APPLE_MTP_GPIO_INTERFACE, *PAPPLE_MTP_GPIO_INTERFACE;

typedef struct _APPLE_MTP_ENDPOINT {
    struct _APPLE_MTP_DEVICE_CONTEXT *Device;
    APPLE_MTP_HID_ENDPOINT_KIND Kind;
    UCHAR Interface;
    BOOLEAN Present;
    BOOLEAN DescriptorComplete;
    BOOLEAN Ready;
    BOOLEAN UsesReportIds;
    BOOLEAN CreatePending;
    BOOLEAN FirmwarePrepared;
    USHORT DescriptorLength;
    UCHAR Descriptor[APPLE_MTP_MAX_HID_DESCRIPTOR_SIZE];
    WCHAR VhfInstanceId[APPLE_MTP_HID_VHF_INSTANCE_ID_BUFFER_CHARS];
    volatile LONG VhfCreateStarted;
    BOOLEAN VhfChildSeeded;
    VHFHANDLE Vhf;
    APPLE_MTP_BOOTSTRAP_CONTEXT Bootstrap;
    APPLE_MTP_BOOTSTRAP_COMMAND BootstrapPendingCommand;
    UCHAR BootstrapPendingSequence;
    UCHAR BootstrapPendingReportId;
    ULONGLONG BootstrapDeadline100ns;
    ULONG FirmwareLength;
    APPLE_KBD_FN_STATE KeyboardFn;
    UCHAR LastPressedKeys[6];
    APPLE_TRACKPAD_PRECISION_STATE Precision;
    APPLE_TRACKPAD_MOUSE_STATE Mouse;
    ULONG PrecisionReportsTranslated;
    BOOLEAN PrecisionDimensionsPending;
    BOOLEAN PrecisionDimensionsComplete;
    UCHAR PrecisionDimensionsSequence;

    VHFOPERATIONHANDLE PendingHandle;
    PHID_XFER_PACKET PendingPacket;
    UCHAR PendingSequence;
    UCHAR PendingReportId;
    APPLE_MTP_REPORT_TYPE PendingReportType;
    APPLE_MTP_REQUEST_TYPE PendingRequestType;
    ULONGLONG PendingDeadline100ns;
} APPLE_MTP_ENDPOINT, *PAPPLE_MTP_ENDPOINT;

typedef struct _APPLE_MTP_DEVICE_CONTEXT {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    WDFWORKITEM EndpointWorkItem;
    WDFWORKITEM KblWorkItem;
    WDFIOTARGET KblTarget;
    volatile LONG KblPendingDelta;
    /* Key/trackpad activity for the backlight's idle-off timer: set by the
     * input path at most once a second, sent by the KBL work item. */
    volatile LONG KblActivityPending;
    ULONGLONG KblLastActivity100ns;
    LONG KblRepeatDir;
    ULONGLONG KblRepeatStart100ns;
    WDFTIMER PrecisionDimensionsTimer;
    WDFTIMER OperationTimer;
    volatile LONG DisplayOff;
    PVOID DisplayStateHandle;
    APPLE_MTP_TRANSPORT_KIND TransportKind;
    APPLE_MTP_MMIO Irq;
    APPLE_MTP_MMIO Config;
    APPLE_MTP_MMIO Data;
    APPLE_MTP_MMIO FirmwareStaging;
    /* T8152 (M6) SCM-over-RTKit transport windows (_CRS ranges 0..4 when
     * 5 memory resources are present: mailbox, TX ring, RX ring, staging,
     * wake ring). */
    APPLE_MTP_MMIO ScmMailbox;
    PUCHAR ScmMailboxRegs;
    APPLE_MTP_MMIO ScmTxRingMmio;
    APPLE_MTP_MMIO ScmRxRingMmio;
    APPLE_MTP_MMIO ScmWakeRingMmio;
    APPLE_MTP_SCM_RING ScmTxRing;
    APPLE_MTP_SCM_RING ScmRxRing;
    UCHAR ScmRxFrame[APPLE_MTP_STREAM_MAX_PACKET_SIZE];
    volatile LONG ScmRxDraining;
    volatile LONG ScmRxDrainPending;
    APPLE_MTP_GPIO_CONNECTION
        GpioConnections[APPLE_MTP_HID_GPIO_CONNECTION_COUNT];
    APPLE_MTP_GPIO_INTERFACE GpioInterfaces[APPLE_MTP_MAX_INTERFACES];
    WDFIOTARGET Pm2AfeResetTarget;
    /* TransportLock: coordinates concurrent bootstrap send passes across the
     * unlocked AFE reset / settle window and prevents stalled bounces. */
    APPLE_MTP_BOOTSTRAP_SEND_GATE BootstrapSendGate;
    ULONG MtDiagLastState;
    NTSTATUS MtDiagGpioStatus;
    NTSTATUS MtDiagFwStatus;
    ULONG MtDiagLastCmd;
    NTSTATUS MtDiagLastCmdStatus;
    NTSTATUS MtDiagVhfStatus;
    ULONG MtDiagGpioWrites;
    /* AFE reset writes that went through AppleSmcGpio's SET_MTP_RESET (the
     * GpioClx connection missing or refused), and that path's last status. */
    ULONG MtDiagGpioSmcWrites;
    NTSTATUS MtDiagGpioSmcStatus;
    KSPIN_LOCK TransportLock;
    APPLE_MTP_STREAM Stream;
    APPLE_MTP_ENDPOINT Endpoints[APPLE_MTP_HID_ENDPOINT_COUNT];
    UCHAR TxSequence[APPLE_MTP_MAX_INTERFACES];
    UCHAR TxPacket[APPLE_MTP_STREAM_MAX_PACKET_SIZE];
    volatile LONG Active;
    volatile LONG StmReady;
    volatile LONG PrebootReplaying;
    /* Set by a D0 exit into hibernation, cleared once the coprocessor has
     * proven which way the machine came back: a fresh preboot handoff or a
     * second INIT batch means it lost power and booted again. */
    volatile LONG PowerLossPossible;
    ULONG PowerLossCount;
    ULONG InterruptCount;
    ULONG PacketCount;
    ULONG FramingErrors;
    ULONG ReportsSubmitted;
    ULONG ReportsDropped;
    ULONG VhfChildrenSeeded;
    ULONG KeyboardDwtTriggers;
    ULONG LastTelemetrySeq;
    ULONGLONG LastTelemetryPublish100ns;
    BOOLEAN TelemetryForcePublish;
    BOOLEAN SettingsPersistPending;
    APPLE_HAPTIC_STATE Haptics;
    APPLE_MTP_ACTUATOR_INIT_STAGE ActuatorInitStage;
    BOOLEAN ActuatorInitPending;
    UCHAR ActuatorInitSequence;
    UCHAR ActuatorInitReportId;
    APPLE_MTP_REQUEST_TYPE ActuatorInitRequestType;
    ULONGLONG ActuatorInitDeadline100ns;
    BOOLEAN HapticFeedbackEnabled;
    UCHAR HapticIntensity;
    UCHAR ClickLevel;
    BOOLEAN SilentClick;
    BOOLEAN ForceClickEnabled;
    BOOLEAN TapToClickFallback;
    BOOLEAN ButtonDisabled;
    USHORT TapMaxTime100us;
    USHORT TapMaxDistanceRaw;
    BOOLEAN PalmRejectionEnabled;
    /* WinPE: the trackpad is a relative mouse, not a Precision Touchpad. */
    BOOLEAN TrackpadMouseMode;
    USHORT PalmClassToolMajor;
    USHORT PalmLargeToolMajor;
    USHORT PalmTouchMajor;
    USHORT PalmTypingDelayMs;
    UCHAR PalmEdgeZonePercent;
    ULONG OperationTimeoutMs;
    ULONG FnMode;
    WCHAR FirmwarePath[APPLE_MTP_HID_FIRMWARE_PATH_CHARS];
} APPLE_MTP_DEVICE_CONTEXT, *PAPPLE_MTP_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(
    APPLE_MTP_DEVICE_CONTEXT,
    AppleMtpGetDeviceContext
    );

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleMtpEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleMtpEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleMtpEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleMtpEvtD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED
    AppleMtpEvtD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED
    AppleMtpEvtD0ExitPreInterruptsDisabled;
EVT_WDF_DEVICE_D0_EXIT AppleMtpEvtD0Exit;
EVT_WDF_TIMER AppleMtpEvtPrecisionDimensionsTimeout;
EVT_WDF_TIMER AppleMtpEvtOperationTimeout;
EVT_WDF_INTERRUPT_ISR AppleMtpEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC AppleMtpEvtInterruptDpc;
EVT_WDF_WORKITEM AppleMtpEvtEndpointWorkItem;
EVT_WDF_WORKITEM AppleMtpEvtKblWorkItem;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleMtpEvtIoDeviceControl;
EVT_VHF_ASYNC_OPERATION AppleMtpEvtVhfGetFeature;
EVT_VHF_ASYNC_OPERATION AppleMtpEvtVhfSetFeature;
EVT_VHF_ASYNC_OPERATION AppleMtpEvtVhfWriteReport;
