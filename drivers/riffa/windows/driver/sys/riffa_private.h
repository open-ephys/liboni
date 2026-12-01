#if !defined(_RIFFA_H_)
#define _RIFFA_H_

// Adjusts register offsets for each channel
#define CHNL_REG(c, o) (((c)<<4) + o)

// Register offsets
#define RIFFA_RX_SG_LEN_REG			0x0
#define RIFFA_RX_SG_ADDR_LO_REG		0x1
#define RIFFA_RX_SG_ADDR_HI_REG		0x2
#define RIFFA_RX_LEN_REG			0x3
#define RIFFA_RX_OFFLAST_REG		0x4
#define RIFFA_TX_SG_LEN_REG			0x5
#define RIFFA_TX_SG_ADDR_LO_REG		0x6
#define RIFFA_TX_SG_ADDR_HI_REG		0x7
#define RIFFA_TX_LEN_REG			0x8
#define RIFFA_TX_OFFLAST_REG		0x9
#define RIFFA_INFO_REG				0xA
#define RIFFA_IRQ_0_REG				0xB
#define RIFFA_IRQ_1_REG				0xC
#define RIFFA_RX_TNFR_LEN_REG		0xD
#define RIFFA_TX_TNFR_LEN_REG		0xE
#define RIFFA_NAME_REG				0xF
#define RIFFA_CAPS_REG				0x0		// Read, channel 0, only if RIFFA_INFO_HAS_CAPS
#define RIFFA_CANCEL_REG			0xF		// Write: bit 0 cancels the channel's send, bit 1 its recv

// Info register bit: the FPGA has a capability register (RIFFA_CAPS_REG)
#define RIFFA_INFO_HAS_CAPS			0x80000000

// Capability register bit: the FPGA can cancel the transaction of one channel
// direction (RIFFA_CANCEL_REG)
#define RIFFA_CAP_CANCEL			0x1

// Size of common buffer for scatter gather elements
#define RIFFA_MIN_SG_BUF_SIZE (4*1024)

// Size of common buffer for receive data spill
#define RIFFA_SPILL_BUF_SIZE (4*1024)

// Maximum number of scatter gather elements for each transfer
#define RIFFA_MIN_NUM_SG_ELEMS (200)

// Maximum bus width (multiply by 32 to get bit width)
#define RIFFA_MAX_BUS_WIDTH_PARAM (4)

// Maximum DMA transfer size (in bytes).
#define RIFFA_MAX_TNFR_LEN (0xFFFFFFFF)

// Number of DMA channels supported
#define RIFFA_MAX_NUM_CHNLS (12)

// Maximum number of RIFFA FPGAs
#define RIFFA_MAX_NUM_FPGAS (5)

// Watchdog timer interval (in milliseconds)
#define RIFFA_WATCHDOG_INTERVAL (1000) 

// Tolerance when checking a timeout deadline (1 ms, in 100 ns units)
#define RIFFA_TIMER_SLACK (10000)

// Time the send buffers stay mapped after a reset that interrupted DMA, before
// the second reset and their release (in milliseconds). It must exceed the PCIe
// completion timeout (default range 50 us - 50 ms): reads the FPGA issued before
// the reset can still be served by the host until then.
#define RIFFA_RESET_GRACE_MS (100)

// Time to wait for the done of a cancelled transaction before the device is
// reset instead (in milliseconds). The FPGA answers once the DMA in flight has
// ended: normally microseconds.
#define RIFFA_CANCEL_WAIT_MS (100)

// Largest send offset (in words): the FPGA gets it in 31 bits
// (RX_OFFLAST = offset << 1 | last)
#define RIFFA_MAX_OFFSET (0x7FFFFFFF)

// The structure used to hold data transfer information
typedef struct RIFFA_FPGA_CHNL_IO {
	UINT32					Id;
	UINT32					Chnl;
	UINT32					Length;
	UINT32					Offset;
	UINT32					Last;
	UINT64					Timeout;
} RIFFA_FPGA_CHNL_IO, * PRIFFA_FPGA_CHNL_IO;

// The structure used to hold FPGA information
typedef struct RIFFA_FPGA_INFO {
	UINT32					num_fpgas;
	UINT32					id[RIFFA_MAX_NUM_FPGAS];
	UINT32					num_chnls[RIFFA_MAX_NUM_FPGAS];
	CHAR					name[RIFFA_MAX_NUM_FPGAS][16];
	UINT32					vendor_id[RIFFA_MAX_NUM_FPGAS];
	UINT32					device_id[RIFFA_MAX_NUM_FPGAS];
} RIFFA_FPGA_INFO, * PRIFFA_FPGA_INFO;

// Struct for holding DMA transaction state
typedef struct CHNL_DIR_STATE {
	LONG					Ready;
	LONG					InUse;
	LONG					ReqdDone;
	LONG					ExpectDone;
	LONG					TxnActive;	// A transaction was programmed for the current request
	LONG					DmaActive;	// DmaTransaction is executing (initialized + executed)
	PKTHREAD				LockOwner;	// Thread holding SpinLock (NULL if free)
	PSCATTER_GATHER_LIST	PendingSgList;	// SG list of a deferred RiffaEvtProgramDma
	WDFDPC					ProgramDmaDpc;	// Programs PendingSgList with the lock held
	ULONGLONG				TimerDeadline;	// Interrupt time at which the armed timeout expires
	WDFREQUEST				CplRequest;	// Request to complete once SpinLock is released
	NTSTATUS				CplStatus;
	ULONG_PTR				CplInfo;
	WDFREQUEST				ActiveRequest;	// Request currently owning the channel direction
	LIST_ENTRY				CanceledList;	// Cancelled requests waiting for CancelWorkItem (CancelLock)
	WDFWORKITEM				CancelWorkItem;
	LONG					Cancelling;	// Transaction being cancelled: 1 waiting for its done, 2 one done seen (a second may follow)
	BOOLEAN					CancelPartial;	// A partial done was requested when the cancel was written
	BOOLEAN					CancelFallback;	// The cancel is not possible or was not answered: reset (CancelWorkItem)
	BOOLEAN					CancelTimedOut;	// The cancelled request ends as a timeout
	NTSTATUS				CancelStatus;	// Completion status of the cancelled request
	WDFREQUEST				CancelRequest;	// Cancelled request already out of the pending queue, or NULL
	ULONG					TxnSeq;		// recv: AnnounceSeq of the transaction announced last
	ULONG					ActiveSeq;	// recv: AnnounceSeq of the transaction of the current request
	UINT64					Length;
	UINT64					Offset;
	UINT32					Last;
	UINT64					Timeout;
	UINT64					Capacity;
	UINT64					Provided;
	UINT64					ProvidedPrev;
	UINT64					Confirmed;
	UINT64					ConfirmedPrev;
	UINT64					SpillAfter;
	PMDL					Mdl;
	PSCATTER_GATHER_LIST	SgList;
	UINT32					SgPos;
	WDFSPINLOCK				SpinLock;
	WDFTIMER				Timer;
	WDFQUEUE 				PendingQueue;
	WDFDMATRANSACTION 		DmaTransaction;
	WDFCOMMONBUFFER 		CommonBuffer;
	PULONG 					CommonBufferBase;
	PHYSICAL_ADDRESS 		CommonBufferBaseLA;	// Logical Address
} CHNL_DIR_STATE, *PCHNL_DIR_STATE;

// Struct for holding interrupt signals and data
typedef struct INTR_CHNL_DIR_DATA {
	BOOLEAN 				NewTxn;
	ULONG					Seq;		// AnnounceSeq of NewTxn
	UINT32 					OffLast;
	UINT32 					Length;
	BOOLEAN 				SgRead;
	BOOLEAN 				Done;
} INTR_CHNL_DIR_DATA, *PINTR_CHNL_DIR_DATA;

// The device extension for the device object
typedef struct _DEVICE_EXTENSION {
	WDFDEVICE 				Device;
	PULONG 					Bar0;
	UINT32 					Bar0Length;
	UINT32					MaxNumScatterGatherElems;
	WDFINTERRUPT 			Interrupt;
	WDFDMAENABLER 			DmaEnabler;
	WDFQUEUE 				IoctlQueue;
	UINT32 					NumChnls;
	UINT32 					VendorId;
	UINT32 					DeviceId;
	CHAR 					Name[16];
	INTR_CHNL_DIR_DATA		IntrData[2 * RIFFA_MAX_NUM_CHNLS];	// Send is the first bank,
	CHNL_DIR_STATE			Chnl[(2*RIFFA_MAX_NUM_CHNLS)];		// recv is the second bank
	WDFCOMMONBUFFER 		SpillBuffer;
	PUCHAR 					SpillBufferBase;
	PHYSICAL_ADDRESS 		SpillBufferBaseLA;	// Logical Address
	WDFFILEOBJECT			lockedFile;
	BOOLEAN					HardwarePresent;	// BAR0 mapped, device in D0 and answering
	WDFSPINLOCK				DevLock;		// Serializes resets and InterruptsEnabled
	WDFSPINLOCK				CancelLock;		// Guards the CanceledList of all channels (never held across WDF calls)
	LONG					ResetSeq;		// Incremented by every RiffaResetDevice (all channel locks held)
	volatile LONG			ResetInProgress;	// Reset without the interrupt lock: the ISR stays out of BAR0
	volatile LONG			IsrActive;		// Number of ISRs running (see ResetInProgress)
	BOOLEAN					InterruptsEnabled;	// Between D0EntryPostInterruptsEnabled and D0ExitPreInterruptsDisabled
	WDFTIMER				WatchdogTimer;
	WDFWORKITEM				WatchdogWorkItem;
	LONG					ReloadRequested; // reload driver request after reconfiguration
	UINT32					Capabilities;	// Capability register of the FPGA (0 if it has none)
	ULONG					AnnounceSeq[RIFFA_MAX_NUM_CHNLS];	// recv: transactions acknowledged by the ISR (TX_LEN reads)
	LONG					GraceActive;	// Resets with a grace period running: no new transfers
} DEVICE_EXTENSION, *PDEVICE_EXTENSION;

// The request extension for the request object
typedef struct _REQUEST_EXTENSION {
	UINT32 					Chnl;
	LIST_ENTRY				CancelEntry;	// Link in the channel's CanceledList
} REQUEST_EXTENSION, *PREQUEST_EXTENSION;

// The timer extension for the timer object (channel number context, also used
// by the cancel work items)
typedef struct _TIMER_EXTENSION {
	UINT32 					Chnl;
} TIMER_EXTENSION, *PTIMER_EXTENSION;

// This will generate the function named RiffaGetDeviceContext to be used for
// retreiving the DEVICE_EXTENSION pointer.
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_EXTENSION, RiffaGetDeviceContext)

// This will generate the function named RiffaGetTimerContext to be used for
// retreiving the TIMER_EXTENSION pointer.
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(TIMER_EXTENSION, RiffaGetTimerContext)

// This will generate the function named RiffaGetRequestContext to be used for
// retreiving the REQUEST_EXTENSION pointer.
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(REQUEST_EXTENSION, RiffaGetRequestContext)


// Function prototypes
DRIVER_INITIALIZE DriverEntry;

EVT_WDF_DRIVER_DEVICE_ADD RiffaEvtDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP RiffaEvtDriverContextCleanup;

EVT_WDF_DEVICE_PREPARE_HARDWARE RiffaEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE RiffaEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY RiffaEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT RiffaEvtDeviceD0Exit;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED RiffaEvtDeviceD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED RiffaEvtDeviceD0ExitPreInterruptsDisabled;
EVT_WDF_DEVICE_SURPRISE_REMOVAL RiffaEvtDeviceSurpriseRemoval;
NTSTATUS RiffaReadHardwareIds(IN PDEVICE_EXTENSION DevExt);

EVT_WDF_IO_QUEUE_IO_CANCELED_ON_QUEUE RiffaEvtIoCanceledOnQueue;

EVT_WDF_FILE_CLEANUP RiffaFileCleanup;

EVT_WDF_INTERRUPT_ISR RiffaEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC RiffaEvtInterruptDpc;
BOOLEAN RiffaProcessInterrupt(IN PDEVICE_EXTENSION DevExt, IN UINT32 Offset, IN UINT32 Vect);

VOID RiffaRecvDone(PDEVICE_EXTENSION devExt, UINT32 chnl);
VOID RiffaEarlyDone(PDEVICE_EXTENSION devExt, UINT32 chnl);
VOID RiffaSendDone(PDEVICE_EXTENSION devExt, UINT32 chnl);
UINT32 RiffaReadTnfrLen(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl, OUT NTSTATUS * Status);

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL  RiffaEvtIoDeviceControl;
VOID RiffaIoctlSend(IN PDEVICE_EXTENSION DevExt, IN WDFREQUEST Request,
	IN size_t OutputBufferLength, IN size_t InputBufferLength);
VOID RiffaIoctlRecv(IN PDEVICE_EXTENSION DevExt, IN WDFREQUEST Request,
	IN size_t OutputBufferLength, IN size_t InputBufferLength);
VOID RiffaIoctlList(IN PDEVICE_EXTENSION DevExt, IN WDFREQUEST Request,
	IN size_t OutputBufferLength, IN size_t InputBufferLength);
VOID RiffaIoctlReset(IN PDEVICE_EXTENSION DevExt, IN WDFREQUEST Request);
VOID RiffaIoctlLock(IN PDEVICE_EXTENSION DevExt, IN WDFREQUEST Request);
VOID RiffaIoctlUnlock(IN PDEVICE_EXTENSION DevExt, IN WDFREQUEST Request);
VOID RiffaIoctlRequestReload(IN PDEVICE_EXTENSION DevExt, IN WDFREQUEST Request);
EVT_WDF_WORKITEM RiffaEvtReloadDriver;

VOID RiffaCompleteRequest(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl, IN NTSTATUS Status, IN BOOLEAN TimedOut, IN BOOLEAN ClearReady);
VOID RiffaCompleteRequestEx(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl, IN NTSTATUS Status, IN BOOLEAN TimedOut,
	IN BOOLEAN ClearReady, IN WDFREQUEST Request);
VOID RiffaChnlLock(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl);
VOID RiffaChnlUnlock(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl);
BOOLEAN RiffaChnlValid(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl);
VOID RiffaStartTimer(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl);
VOID RiffaResetDevice(IN PDEVICE_EXTENSION DevExt, IN NTSTATUS Status, IN BOOLEAN PowerDown,
	IN WDFREQUEST CanceledRequest, IN UINT32 CanceledChnl, IN BOOLEAN EndGrace);
VOID RiffaMarkHardwareAbsent(IN PDEVICE_EXTENSION DevExt);
VOID RiffaResetHardware(IN PDEVICE_EXTENSION DevExt);
VOID RiffaResetWithGrace(IN PDEVICE_EXTENSION DevExt, IN NTSTATUS Status,
	IN WDFREQUEST CanceledRequest, IN UINT32 CanceledChnl, IN BOOLEAN GraceHeld);
VOID RiffaReleaseDma(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl);
EVT_WDF_TIMER RiffaEvtTimerFunc;
VOID RiffaStartCancel(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl, IN NTSTATUS Status,
	IN BOOLEAN TimedOut, IN WDFREQUEST Request);
VOID RiffaCancelDone(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl);
VOID RiffaChnlUnlockDev(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl);
EVT_WDF_WORKITEM RiffaEvtCancelWorker;
EVT_WDF_DPC RiffaEvtProgramDmaDpc;

EVT_WDF_TIMER RiffaWatchdogTimerFunc;
EVT_WDF_WORKITEM RiffaEvtWatchdogWorker;

VOID RiffaStartRecvTransaction(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl);
NTSTATUS RiffaStartDmaTransaction(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl,
	IN UINT64 Length, IN UINT64 Offset, IN WDF_DMA_DIRECTION DmaDirection);
VOID RiffaProgramScatterGather(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl);
VOID RiffaTransactionComplete(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl,
	IN UINT32 Transferred, IN NTSTATUS Status);
VOID RiffaProgramSend(IN PDEVICE_EXTENSION DevExt, IN UINT32 Chnl, IN UINT32 Length,
	IN UINT32 Offset, IN UINT32 Last);
EVT_WDF_PROGRAM_DMA RiffaEvtProgramDma;

#pragma warning(disable:4127) // avoid conditional expression is constant error with W4

#endif

