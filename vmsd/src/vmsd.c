#include <ntddk.h>
#include <kbdmou.h>
#include <ntddmou.h>
#include <ntimage.h>
#define VMSD_POOL_TAG 'vMsD'

#define VMSD_HEX_PREFIX_CCH 8
#define VMSD_DEVICE_NAME_CCH 64

#define VMSD_VERSION 1
#define VMSD_MAX_BATCH 64
#define VMSD_OP_READ 1
#define VMSD_OP_WRITE 2
#define VMSD_OP_MOUSE 3
#define VMSD_MOUSE_QUEUE_DEPTH 8
#define VMSD_MOUSE_EXTENSION_SCAN_BYTES 0x200

#define VMSD_HANDSHAKE_FUNC 0x800
/* // VERIFICAR: rango de function por sesion 0x801-0xFFF (0x7FF valores). */
#define VMSD_FUNC_MIN 0x801
#define VMSD_FUNC_MAX 0xFFF
#define VMSD_FUNC_COUNT (VMSD_FUNC_MAX - VMSD_FUNC_MIN + 1)

#define VMSD_IOCTL_ACCESS (FILE_READ_DATA | FILE_WRITE_DATA)

#define IOCTL_VMSD_HANDSHAKE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, VMSD_HANDSHAKE_FUNC, METHOD_BUFFERED, VMSD_IOCTL_ACCESS)

#define VMSD_BATCH_IOCTL(function) \
    CTL_CODE(FILE_DEVICE_UNKNOWN, (function), METHOD_BUFFERED, VMSD_IOCTL_ACCESS)

#define IOCTL_VMSD_LANDING \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x7FF, METHOD_BUFFERED, VMSD_IOCTL_ACCESS)

#define IOCTL_VMSD_FOCUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x7FE, METHOD_BUFFERED, VMSD_IOCTL_ACCESS)

#pragma pack(push, 8)

typedef struct _VMSD_REQUEST {
    ULONG ver;
    ULONG pid;
    ULONG64 base;
    ULONG64 size;
    ULONG64 out;
    ULONG op;
} VMSD_REQUEST, *PVMSD_REQUEST;

typedef struct _VMSD_HANDSHAKE {
    ULONG ver;
    ULONG function;
    ULONG ioctl;
} VMSD_HANDSHAKE, *PVMSD_HANDSHAKE;

typedef struct _VMSD_LANDING_REPORT {
    ULONG Tick;
    ULONG LandedTick;
    LONG ErrorX;
    LONG ErrorY;
    LONG Radius;
    ULONG DwellMs;
    ULONG EarlyTicks;
    ULONG Flags;
} VMSD_LANDING_REPORT, *PVMSD_LANDING_REPORT;

#define VMSD_LANDING_FLAG_LANDED 0x00000001
#define VMSD_LANDING_FLAG_EARLY 0x00000002

#pragma pack(pop)

C_ASSERT(sizeof(VMSD_REQUEST) == 40);
C_ASSERT(sizeof(VMSD_HANDSHAKE) == 12);
C_ASSERT(sizeof(VMSD_LANDING_REPORT) == 32);

typedef struct _VMSD_MOUSE_QUEUE {
    KSPIN_LOCK Lock;
    MOUSE_INPUT_DATA Entries[VMSD_MOUSE_QUEUE_DEPTH];
    ULONG Head;
    ULONG Count;
} VMSD_MOUSE_QUEUE;

static PDEVICE_OBJECT g_DeviceObject = NULL;
static ULONG g_SessionFunction = 0;
static ULONG g_OwnerPid = 0;
static volatile LONG g_ForegroundPid = 0;

typedef struct _VMSD_PROCESS_ENTRY {
    PEPROCESS Process;
    ULONG Pid;
    PVOID ImageBase;
    BOOLEAN Valid;
} VMSD_PROCESS_ENTRY;

#define VMSD_MDL_MAX_BYTES (64 * 1024)
#define VMSD_MDL_PAGES ((VMSD_MDL_MAX_BYTES / PAGE_SIZE) + 1)
#define VMSD_MDL_BLOCK_SIZE \
    (sizeof(MDL) + ((VMSD_MDL_PAGES - 1) * sizeof(PFN_NUMBER)))
#define VMSD_MDL_TAG 'dMlV'

static VMSD_PROCESS_ENTRY g_ProcessCache;
static KSPIN_LOCK g_ProcessCacheLock;
static NPAGED_LOOKASIDE_LIST g_MdlLookaside;

static PDRIVER_OBJECT g_MouclassDriver = NULL;
static PFILE_OBJECT g_MouseClassFileObject = NULL;
static PDEVICE_OBJECT g_MouseClassDevice = NULL;
static PVOID g_MouseClassServiceCallback = NULL;
static PVOID *g_MouseServiceSlot = NULL;
static PVOID g_MouseServiceExport = NULL;
static VMSD_MOUSE_QUEUE g_MouseQueue;

static KTIMER g_MouseTimer;
static KDPC g_MouseDpc;
static KSPIN_LOCK g_MouseTimerLock;
static BOOLEAN g_MouseTimerRunning = FALSE;
static LARGE_INTEGER g_MouseInterval;
static LARGE_INTEGER g_MouseNextTick;
static LARGE_INTEGER g_MouseQpcFrequency;

/*
 * \Device\ + nombre de sesion del driver. El loader registra el servicio con
 * 8 digitos hexadecimales delante (p.ej. a1b2c3d4_vMsD) y el device usa ese
 * mismo nombre. Sin allocaciones: el buffer lo pone el llamador.
 */
static NTSTATUS
VmsdBuildDeviceName(
    _In_ PDRIVER_OBJECT DriverObject,
    _Out_ PUNICODE_STRING DeviceName,
    _Out_writes_(VMSD_DEVICE_NAME_CCH) PWSTR Buffer
    )
{
    static const WCHAR devicePrefix[] = L"\\Device\\";
    const SIZE_T prefixBytes = sizeof(devicePrefix) - sizeof(WCHAR);
    UNICODE_STRING sessionName;
    SIZE_T sessionBytes;
    SIZE_T totalBytes;
    USHORT i;

    DeviceName->Buffer = NULL;
    DeviceName->Length = 0;
    DeviceName->MaximumLength = 0;

    if (DriverObject->DriverName.Buffer == NULL ||
        DriverObject->DriverName.Length == 0) {
        return STATUS_OBJECT_NAME_INVALID;
    }

    /* Quedarse con lo que sigue al ultimo backslash: \Driver\<sesion>. */
    sessionName = DriverObject->DriverName;
    i = (USHORT)(sessionName.Length / sizeof(WCHAR));
    while (i > 0 && sessionName.Buffer[i - 1] != L'\\') {
        i--;
    }
    if (i == 0) {
        return STATUS_OBJECT_NAME_INVALID;
    }
    sessionName.Buffer += i;
    sessionName.Length -= (USHORT)(i * sizeof(WCHAR));

    sessionBytes = sessionName.Length;
    if (sessionBytes < VMSD_HEX_PREFIX_CCH * sizeof(WCHAR)) {
        return STATUS_OBJECT_NAME_INVALID;
    }

    /* El prefijo de la sesion son 8 digitos hexadecimales. */
    for (i = 0; i < VMSD_HEX_PREFIX_CCH; i++) {
        const WCHAR c = sessionName.Buffer[i];

        if (!((c >= L'0' && c <= L'9') ||
              (c >= L'a' && c <= L'f') ||
              (c >= L'A' && c <= L'F'))) {
            return STATUS_OBJECT_NAME_INVALID;
        }
    }

    totalBytes = prefixBytes + sessionBytes;
    if (totalBytes + sizeof(WCHAR) > VMSD_DEVICE_NAME_CCH * sizeof(WCHAR)) {
        return STATUS_OBJECT_NAME_INVALID;
    }

    RtlCopyMemory(Buffer, devicePrefix, prefixBytes);
    RtlCopyMemory(
        (PUCHAR)Buffer + prefixBytes,
        sessionName.Buffer,
        sessionBytes
        );
    Buffer[totalBytes / sizeof(WCHAR)] = L'\0';

    DeviceName->Buffer = Buffer;
    DeviceName->Length = (USHORT)totalBytes;
    DeviceName->MaximumLength = (USHORT)(VMSD_DEVICE_NAME_CCH * sizeof(WCHAR));

    return STATUS_SUCCESS;
}

static ULONG
VmsdGenerateSessionFunction(VOID)
{
    GUID guid;
    LARGE_INTEGER counter;
    ULONG value;

    if (NT_SUCCESS(ExUuidCreate(&guid))) {
        value = guid.Data1 ^ guid.Data2 ^ guid.Data3 ^
                ((ULONG)guid.Data4[0] << 24) ^
                ((ULONG)guid.Data4[1] << 16) ^
                ((ULONG)guid.Data4[2] << 8) ^
                (ULONG)guid.Data4[3];
    } else {
        counter = KeQueryPerformanceCounter(NULL);
        value = (ULONG)counter.QuadPart ^ (ULONG)(counter.QuadPart >> 32);
    }

    return VMSD_FUNC_MIN + (value % VMSD_FUNC_COUNT);
}

static NTSTATUS
VmsdDispatchCreateClose(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp
    )
{
    PIO_STACK_LOCATION irpSp;

    UNREFERENCED_PARAMETER(DeviceObject);

    irpSp = IoGetCurrentIrpStackLocation(Irp);
    if (irpSp->MajorFunction == IRP_MJ_CREATE) {
        g_OwnerPid = (ULONG)(ULONG_PTR)PsGetCurrentProcessId();
    }

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    return STATUS_SUCCESS;
}

/*
 * El servicio empuja el pid del thread de primer plano; el DPC solo compara
 * contra el pid del que abrio el device, sin salir a user mode.
 */
static NTSTATUS
VmsdHandleFocus(
    _In_ PIRP Irp
    )
{
    PIO_STACK_LOCATION irpSp;
    PVOID systemBuffer;

    irpSp = IoGetCurrentIrpStackLocation(Irp);
    if (irpSp->Parameters.DeviceIoControl.InputBufferLength < sizeof(ULONG)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    systemBuffer = Irp->AssociatedIrp.SystemBuffer;
    if (systemBuffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    InterlockedExchange(
        &g_ForegroundPid,
        (LONG)(*(ULONG *)systemBuffer)
        );

    return STATUS_SUCCESS;
}

static NTSTATUS
VmsdHandleHandshake(
    _In_ PIRP Irp
    )
{
    PIO_STACK_LOCATION irpSp;
    PVOID systemBuffer;
    PVMSD_HANDSHAKE handshake;

    irpSp = IoGetCurrentIrpStackLocation(Irp);
    if (irpSp->Parameters.DeviceIoControl.OutputBufferLength <
        sizeof(VMSD_HANDSHAKE)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    systemBuffer = Irp->AssociatedIrp.SystemBuffer;
    if (systemBuffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    handshake = (PVMSD_HANDSHAKE)systemBuffer;
    handshake->ver = VMSD_VERSION;
    handshake->function = g_SessionFunction;
    handshake->ioctl = VMSD_BATCH_IOCTL(g_SessionFunction);

    return STATUS_SUCCESS;
}

static BOOLEAN
VmsdAttachProcess(
    _In_ PEPROCESS Process,
    _Out_ PKAPC_STATE ApcState
    )
{
    if (Process == PsGetCurrentProcess()) {
        return FALSE;
    }

    KeStackAttachProcess(Process, ApcState);
    return TRUE;
}

static VOID
VmsdDetachProcess(
    _In_ BOOLEAN Attached,
    _In_ PKAPC_STATE ApcState
    )
{
    if (Attached) {
        KeUnstackDetachProcess(ApcState);
    }
}

/*
 * Cache de proceso por pid: el lote atacha una vez y los primitivos no
 * vuelven a resolver. La base de imagen se invalida con el mismo pid.
 */

NTKERNELAPI
PVOID
PsGetProcessSectionBaseAddress(
    _In_ PEPROCESS Process
    );

static VOID
VmsdProcessCacheInitialize(VOID)
{
    RtlZeroMemory(&g_ProcessCache, sizeof(g_ProcessCache));
    KeInitializeSpinLock(&g_ProcessCacheLock);
}

static NTSTATUS
VmsdProcessAcquire(
    _In_ ULONG ProcessId,
    _Out_ PEPROCESS *Process
    )
{
    KIRQL oldIrql;
    PEPROCESS cached = NULL;
    PEPROCESS found = NULL;
    PVOID imageBase;
    NTSTATUS status;

    *Process = NULL;

    KeAcquireSpinLock(&g_ProcessCacheLock, &oldIrql);
    if (g_ProcessCache.Valid && g_ProcessCache.Pid == ProcessId) {
        cached = g_ProcessCache.Process;
        ObReferenceObject(cached);
    }
    KeReleaseSpinLock(&g_ProcessCacheLock, oldIrql);

    if (cached != NULL) {
        *Process = cached;
        return STATUS_SUCCESS;
    }

    status = PsLookupProcessByProcessId(
        (HANDLE)(ULONG_PTR)ProcessId,
        &found
        );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    imageBase = PsGetProcessSectionBaseAddress(found);

    KeAcquireSpinLock(&g_ProcessCacheLock, &oldIrql);
    cached = g_ProcessCache.Valid ? g_ProcessCache.Process : NULL;
    g_ProcessCache.Process = found;
    g_ProcessCache.Pid = ProcessId;
    g_ProcessCache.ImageBase = imageBase;
    g_ProcessCache.Valid = TRUE;
    KeReleaseSpinLock(&g_ProcessCacheLock, oldIrql);

    if (cached != NULL) {
        ObDereferenceObject(cached);
    }

    *Process = found;

    return STATUS_SUCCESS;
}

static VOID
VmsdProcessRelease(
    _In_ PEPROCESS Process
    )
{
    if (Process != NULL) {
        ObDereferenceObject(Process);
    }
}

static VOID
VmsdProcessCacheUninitialize(VOID)
{
    KIRQL oldIrql;
    PEPROCESS cached = NULL;

    KeAcquireSpinLock(&g_ProcessCacheLock, &oldIrql);
    if (g_ProcessCache.Valid) {
        cached = g_ProcessCache.Process;
        g_ProcessCache.Process = NULL;
        g_ProcessCache.Valid = FALSE;
    }
    KeReleaseSpinLock(&g_ProcessCacheLock, oldIrql);

    VmsdProcessRelease(cached);
}

/* MDLs de hasta 64 KB salen de lookaside; mas grandes, de IoAllocateMdl. */
static PMDL
VmsdMdlAllocate(
    _In_ PVOID Buffer,
    _In_ ULONG Length
    )
{
    PMDL mdl;

    if (Length <= VMSD_MDL_MAX_BYTES) {
        mdl = (PMDL)ExAllocateFromNPagedLookasideList(&g_MdlLookaside);
        if (mdl == NULL) {
            return NULL;
        }

        MmInitializeMdl(mdl, Buffer, Length);
        return mdl;
    }

    return IoAllocateMdl(Buffer, Length, FALSE, FALSE, NULL);
}

static VOID
VmsdMdlFree(
    _In_ PMDL Mdl,
    _In_ ULONG Length
    )
{
    if (Mdl->MdlFlags & MDL_MAPPED_TO_SYSTEM_VA) {
        MmUnmapLockedPages(Mdl->MappedSystemVa, Mdl);
    }

    if (Length <= VMSD_MDL_MAX_BYTES) {
        ExFreeToNPagedLookasideList(&g_MdlLookaside, Mdl);
    } else {
        IoFreeMdl(Mdl);
    }
}

/*
 * Lee Size bytes de SourceAddress (proceso ya atachado por el lote) y los
 * copia en Destination. Pagina por pagina, con origen y destino alineados:
 * ProbeForRead y copia; en la primera pagina ilegible corta y devuelve
 * STATUS_PARTIAL_COPY si algo se copio.
 */
static NTSTATUS
VmsdReadProcessMemory(
    _In_ PVOID Destination,
    _In_ PVOID SourceAddress,
    _In_ SIZE_T Size,
    _Out_ PSIZE_T BytesRead
    )
{
    NTSTATUS status = STATUS_SUCCESS;
    SIZE_T offset = 0;
    SIZE_T remaining;
    SIZE_T toPageEnd;
    SIZE_T sourceToPageEnd;
    SIZE_T destinationToPageEnd;
    ULONG_PTR currentSource;
    ULONG chunk;
    BOOLEAN operationOk;
    NTSTATUS exceptionStatus;

    if (BytesRead == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *BytesRead = 0;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (Destination == NULL ||
        SourceAddress == NULL ||
        Size == 0 ||
        Size > MAXULONG) {
        return STATUS_INVALID_PARAMETER;
    }

    if ((ULONG_PTR)SourceAddress + Size < (ULONG_PTR)SourceAddress) {
        return STATUS_INVALID_PARAMETER;
    }

    while (offset < Size) {
        currentSource = (ULONG_PTR)SourceAddress + offset;
        remaining = Size - offset;

        sourceToPageEnd = PAGE_SIZE - (currentSource & (PAGE_SIZE - 1));
        destinationToPageEnd = PAGE_SIZE -
            (((ULONG_PTR)Destination + offset) & (PAGE_SIZE - 1));

        toPageEnd = (sourceToPageEnd < destinationToPageEnd) ?
            sourceToPageEnd : destinationToPageEnd;
        chunk = (ULONG)((remaining < toPageEnd) ? remaining : toPageEnd);

        operationOk = FALSE;
        exceptionStatus = STATUS_SUCCESS;
        __try {
            ProbeForRead((PVOID)currentSource, chunk, 1);
            RtlCopyMemory(
                (PUCHAR)Destination + offset,
                (PVOID)currentSource,
                chunk
                );
            operationOk = TRUE;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            exceptionStatus = GetExceptionCode();
        }

        if (!operationOk) {
            status = exceptionStatus;
            break;
        }

        offset += chunk;
    }

    *BytesRead = offset;

    if (offset == Size) {
        status = STATUS_SUCCESS;
    } else if (offset > 0) {
        status = STATUS_PARTIAL_COPY;
    } else if (status == STATUS_SUCCESS) {
        status = STATUS_ACCESS_VIOLATION;
    }

    return status;
}

/*
 * Espejo de VmsdReadProcessMemory: Source es el buffer del llamador (MDL
 * IoReadAccess, lockeado antes de atachar) y TargetAddress la VA del proceso
 * ProcessId. Pagina por pagina: ProbeForWrite y copia; mismo corte y
 * STATUS_PARTIAL_COPY que la lectura.
 */
static NTSTATUS
VmsdWriteProcessMemory(
    _In_ ULONG ProcessId,
    _In_ PVOID TargetAddress,
    _In_ PVOID Source,
    _In_ SIZE_T Size,
    _Out_ PSIZE_T BytesWritten
    )
{
    NTSTATUS status = STATUS_SUCCESS;
    PEPROCESS targetProcess = NULL;
    PMDL sourceMdl = NULL;
    PVOID mappedSource = NULL;
    BOOLEAN sourceLocked = FALSE;
    BOOLEAN attached = FALSE;
    KAPC_STATE apcState;
    SIZE_T offset = 0;
    SIZE_T remaining;
    SIZE_T toPageEnd;
    SIZE_T targetToPageEnd;
    SIZE_T sourceToPageEnd;
    ULONG_PTR currentTarget;
    ULONG chunk;
    BOOLEAN operationOk;
    NTSTATUS exceptionStatus;

    if (BytesWritten == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *BytesWritten = 0;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (ProcessId == 0 ||
        TargetAddress == NULL ||
        Source == NULL ||
        Size == 0 ||
        Size > MAXULONG) {
        return STATUS_INVALID_PARAMETER;
    }

    if ((ULONG_PTR)TargetAddress + Size < (ULONG_PTR)TargetAddress) {
        return STATUS_INVALID_PARAMETER;
    }

    status = VmsdProcessAcquire(ProcessId, &targetProcess);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    sourceMdl = VmsdMdlAllocate(Source, (ULONG)Size);
    if (sourceMdl == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Cleanup;
    }

    operationOk = FALSE;
    exceptionStatus = STATUS_SUCCESS;
    __try {
        MmProbeAndLockPages(sourceMdl, UserMode, IoReadAccess);
        operationOk = TRUE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        exceptionStatus = GetExceptionCode();
    }
    if (!operationOk) {
        status = exceptionStatus;
        goto Cleanup;
    }
    sourceLocked = TRUE;

    mappedSource = MmGetSystemAddressForMdlSafe(
        sourceMdl,
        NormalPagePriority
        );
    if (mappedSource == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Cleanup;
    }

    attached = VmsdAttachProcess(targetProcess, &apcState);

    status = STATUS_SUCCESS;
    while (offset < Size) {
        currentTarget = (ULONG_PTR)TargetAddress + offset;
        remaining = Size - offset;

        targetToPageEnd = PAGE_SIZE - (currentTarget & (PAGE_SIZE - 1));
        sourceToPageEnd = PAGE_SIZE -
            (((ULONG_PTR)mappedSource + offset) & (PAGE_SIZE - 1));

        toPageEnd = (targetToPageEnd < sourceToPageEnd) ?
            targetToPageEnd : sourceToPageEnd;
        chunk = (ULONG)((remaining < toPageEnd) ? remaining : toPageEnd);

        operationOk = FALSE;
        exceptionStatus = STATUS_SUCCESS;
        __try {
            ProbeForWrite((PVOID)currentTarget, chunk, 1);
            RtlCopyMemory(
                (PVOID)currentTarget,
                (PUCHAR)mappedSource + offset,
                chunk
                );
            operationOk = TRUE;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            exceptionStatus = GetExceptionCode();
        }

        if (!operationOk) {
            status = exceptionStatus;
            break;
        }

        offset += chunk;
    }

    VmsdDetachProcess(attached, &apcState);
    attached = FALSE;

    *BytesWritten = offset;

    if (offset == Size) {
        status = STATUS_SUCCESS;
    } else if (offset > 0) {
        status = STATUS_PARTIAL_COPY;
    } else if (status == STATUS_SUCCESS) {
        status = STATUS_ACCESS_VIOLATION;
    }

Cleanup:
    if (attached) {
        VmsdDetachProcess(attached, &apcState);
    }
    if (targetProcess != NULL) {
        VmsdProcessRelease(targetProcess);
    }
    if (sourceLocked && sourceMdl != NULL) {
        MmUnlockPages(sourceMdl);
    }
    if (sourceMdl != NULL) {
        VmsdMdlFree(sourceMdl, (ULONG)Size);
    }

    return status;
}

static NTSTATUS
VmsdHandleBatch(
    _In_ PIRP Irp,
    _Out_ PULONG_PTR BytesTransferred
    )
{
    PIO_STACK_LOCATION irpSp;
    ULONG inputLength;
    ULONG outputLength;
    ULONG count;
    ULONG i;
    SIZE_T totalBytes;
    SIZE_T offset;
    SIZE_T written;
    SIZE_T transferred;
    PVOID systemBuffer;
    PVMSD_REQUEST requests;
    PMDL outputMdl;
    PVOID outputBuffer;
    BOOLEAN operationOk;
    NTSTATUS exceptionStatus;
    NTSTATUS status;
    PEPROCESS currentProcess = NULL;
    ULONG currentPid = 0;
    BOOLEAN attached = FALSE;
    BOOLEAN inContext = FALSE;
    KAPC_STATE apcState;

    *BytesTransferred = 0;

    irpSp = IoGetCurrentIrpStackLocation(Irp);
    inputLength = irpSp->Parameters.DeviceIoControl.InputBufferLength;
    outputLength = irpSp->Parameters.DeviceIoControl.OutputBufferLength;
    systemBuffer = Irp->AssociatedIrp.SystemBuffer;

    if (inputLength == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    if ((inputLength % sizeof(VMSD_REQUEST)) != 0) {
        return STATUS_INFO_LENGTH_MISMATCH;
    }

    count = (ULONG)(inputLength / sizeof(VMSD_REQUEST));
    if (count > VMSD_MAX_BATCH) {
        return STATUS_INVALID_PARAMETER;
    }

    if (systemBuffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    requests = (PVMSD_REQUEST)systemBuffer;

    /*
     * Validar el lote entero antes de ejecutar: si una entrada no cierra no
     * se aplica ninguna.
     */
    for (i = 0; i < count; i++) {
        if (requests[i].ver != VMSD_VERSION) {
            return STATUS_REVISION_MISMATCH;
        }
    }

    /* Solo las lecturas consumen OutputBufferLength. */
    totalBytes = 0;
    for (i = 0; i < count; i++) {
        if (requests[i].op == VMSD_OP_MOUSE) {
            continue;
        }

        if (requests[i].size == 0 ||
            requests[i].size > MAXULONG) {
            return STATUS_INVALID_PARAMETER;
        }

        if (requests[i].op == VMSD_OP_WRITE) {
            continue;
        }

        totalBytes += (SIZE_T)requests[i].size;
        if (totalBytes > MAXULONG) {
            return STATUS_INVALID_PARAMETER;
        }
    }

    if ((SIZE_T)outputLength < totalBytes) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    if (totalBytes > 0) {
        outputMdl = VmsdMdlAllocate(systemBuffer, (ULONG)totalBytes);
        if (outputMdl == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        operationOk = FALSE;
        exceptionStatus = STATUS_SUCCESS;
        __try {
            MmProbeAndLockPages(outputMdl, KernelMode, IoWriteAccess);
            operationOk = TRUE;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            exceptionStatus = GetExceptionCode();
        }
        if (!operationOk) {
            VmsdMdlFree(outputMdl, (ULONG)totalBytes);
            return exceptionStatus;
        }

        outputBuffer = MmGetSystemAddressForMdlSafe(
            outputMdl,
            NormalPagePriority
            );
        if (outputBuffer == NULL) {
            MmUnlockPages(outputMdl);
            VmsdMdlFree(outputMdl, (ULONG)totalBytes);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    } else {
        outputMdl = NULL;
        outputBuffer = NULL;
    }

    offset = 0;
    written = 0;
    status = STATUS_SUCCESS;
    for (i = 0; i < count; i++) {
        transferred = 0;

        if (requests[i].op == VMSD_OP_READ) {
            if (requests[i].pid == 0) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }

            /* Un attach por corrida de pid, no por descriptor. */
            if (!inContext || currentPid != requests[i].pid) {
                if (attached) {
                    VmsdDetachProcess(TRUE, &apcState);
                    attached = FALSE;
                    inContext = FALSE;
                }

                if (currentProcess == NULL ||
                    currentPid != requests[i].pid) {
                    VmsdProcessRelease(currentProcess);
                    currentProcess = NULL;

                    status = VmsdProcessAcquire(
                        requests[i].pid,
                        &currentProcess
                        );
                    if (!NT_SUCCESS(status)) {
                        break;
                    }

                    currentPid = requests[i].pid;
                }

                attached = VmsdAttachProcess(currentProcess, &apcState);
                inContext = TRUE;
            }

            status = VmsdReadProcessMemory(
                (PUCHAR)outputBuffer + offset,
                (PVOID)(ULONG_PTR)requests[i].base,
                (SIZE_T)requests[i].size,
                &transferred
                );
            offset += transferred;
        } else if (requests[i].op == VMSD_OP_WRITE) {
            if (requests[i].pid == 0) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }

            /* La MDL de origen se lockea en contexto del llamador. */
            if (attached) {
                VmsdDetachProcess(TRUE, &apcState);
                attached = FALSE;
            }
            inContext = FALSE;

            status = VmsdWriteProcessMemory(
                requests[i].pid,
                (PVOID)(ULONG_PTR)requests[i].base,
                (PVOID)(ULONG_PTR)requests[i].out,
                (SIZE_T)requests[i].size,
                &transferred
                );
            written += transferred;
        } else if (requests[i].op == VMSD_OP_MOUSE) {
            status = VmsdMouseControl(&requests[i]);
        } else {
            status = STATUS_INVALID_PARAMETER;
        }

        if (!NT_SUCCESS(status)) {
            break;
        }
    }

    if (attached) {
        VmsdDetachProcess(TRUE, &apcState);
    }
    VmsdProcessRelease(currentProcess);

    if (outputMdl != NULL) {
        MmUnlockPages(outputMdl);
        VmsdMdlFree(outputMdl, (ULONG)totalBytes);
    }

    *BytesTransferred = offset + written;

    if (NT_SUCCESS(status) && offset != totalBytes) {
        status = STATUS_PARTIAL_COPY;
    }

    return status;
}

static NTSTATUS
VmsdHandleLanding(
    _In_ PIRP Irp
    );

static NTSTATUS
VmsdDispatchDeviceControl(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp
    )
{
    PIO_STACK_LOCATION irpSp;
    NTSTATUS status;
    ULONG_PTR information = 0;
    ULONG_PTR bytesRead = 0;

    UNREFERENCED_PARAMETER(DeviceObject);

    irpSp = IoGetCurrentIrpStackLocation(Irp);

    if (irpSp->Parameters.DeviceIoControl.IoControlCode ==
        IOCTL_VMSD_HANDSHAKE) {
        status = VmsdHandleHandshake(Irp);
        if (NT_SUCCESS(status)) {
            information = (ULONG_PTR)sizeof(VMSD_HANDSHAKE);
        }
    } else if (irpSp->Parameters.DeviceIoControl.IoControlCode ==
               VMSD_BATCH_IOCTL(g_SessionFunction)) {
        status = VmsdHandleBatch(Irp, &bytesRead);
        information = bytesRead;
    } else if (irpSp->Parameters.DeviceIoControl.IoControlCode ==
               IOCTL_VMSD_FOCUS) {
        status = VmsdHandleFocus(Irp);
    } else if (irpSp->Parameters.DeviceIoControl.IoControlCode ==
               IOCTL_VMSD_LANDING) {
        status = VmsdHandleLanding(Irp);
        if (NT_SUCCESS(status)) {
            information = (ULONG_PTR)sizeof(VMSD_LANDING_REPORT);
        }
    } else {
        status = STATUS_INVALID_DEVICE_REQUEST;
    }

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = information;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    return status;
}

/*
 * Enganche a mouclass sin pattern scan.
 *
 * 1. ObReferenceObjectByName(\Driver\Mouclass) da el driver y su imagen.
 * 2. MouseClassServiceCallback se resuelve por el directorio de exports del
 *    PE: DriverStart + IMAGE_EXPORT_DIRECTORY, siguiendo thunks 0xE9 y
 *    forwarders.
 * 3. Fallback: primer puntero de la extension del device que caiga dentro de
 *    la imagen de mouclass.
 * 4. El puntero queda guardado; el callback no se llama todavia.
 */

static BOOLEAN
VmsdAsciiEqualNoCase(
    _In_ PCSTR Left,
    _In_ PCSTR Right,
    _In_ SIZE_T Length
    )
{
    SIZE_T i;

    for (i = 0; i < Length; i++) {
        CHAR a = Left[i];
        CHAR b = Right[i];

        if (a >= 'A' && a <= 'Z') {
            a = (CHAR)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = (CHAR)(b - 'A' + 'a');
        }
        if (a != b) {
            return FALSE;
        }
    }

    return TRUE;
}

static BOOLEAN
VmsdAsciiEqual(
    _In_ PCSTR Left,
    _In_ PCSTR Right
    )
{
    while (*Left != '\0' && *Left == *Right) {
        Left++;
        Right++;
    }

    return (*Left == '\0' && *Right == '\0');
}

static PVOID
VmsdImageRvaToPtr(
    _In_ PVOID ImageBase,
    _In_ ULONG ImageSize,
    _In_ ULONG Rva
    )
{
    if (Rva == 0 || Rva >= ImageSize) {
        return NULL;
    }

    return (PVOID)((PUCHAR)ImageBase + Rva);
}

static PVOID
VmsdResolveForwarder(
    _In_ PCSTR ForwarderName
    )
{
    WCHAR functionName[64];
    UNICODE_STRING routineName;
    PCSTR separator;
    PCSTR function;
    SIZE_T moduleLength;
    SIZE_T i;

    separator = ForwarderName;
    while (*separator != '\0' && *separator != '.') {
        separator++;
    }

    if (*separator != '.') {
        return NULL;
    }

    moduleLength = (SIZE_T)(separator - ForwarderName);
    if (!((moduleLength == 8 &&
           VmsdAsciiEqualNoCase(ForwarderName, "ntoskrnl", 8)) ||
          (moduleLength == 3 &&
           VmsdAsciiEqualNoCase(ForwarderName, "hal", 3)))) {
        return NULL;
    }

    function = separator + 1;
    if (*function == '\0') {
        return NULL;
    }

    for (i = 0; i + 1 < sizeof(functionName) / sizeof(functionName[0]); i++) {
        if (function[i] == '\0') {
            break;
        }
        functionName[i] = (WCHAR)function[i];
    }
    functionName[i] = L'\0';

    RtlInitUnicodeString(&routineName, functionName);
    return MmGetSystemRoutineAddress(&routineName);
}

static PVOID
VmsdFindExportUnsafe(
    _In_ PVOID ImageBase,
    _In_ ULONG ImageSize,
    _In_ PCSTR Name
    )
{
    PIMAGE_DOS_HEADER dosHeader;
    PIMAGE_NT_HEADERS ntHeaders;
    PIMAGE_EXPORT_DIRECTORY exportDirectory;
    PULONG nameTable;
    PULONG functionTable;
    PUSHORT ordinalTable;
    ULONG exportRva;
    ULONG exportSize;
    ULONG i;

    if (ImageBase == NULL || ImageSize < sizeof(IMAGE_DOS_HEADER)) {
        return NULL;
    }

    dosHeader = (PIMAGE_DOS_HEADER)ImageBase;
    if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE ||
        dosHeader->e_lfanew <= 0 ||
        (ULONG)dosHeader->e_lfanew + sizeof(IMAGE_NT_HEADERS) > ImageSize) {
        return NULL;
    }

    ntHeaders = (PIMAGE_NT_HEADERS)((PUCHAR)ImageBase + dosHeader->e_lfanew);
    if (ntHeaders->Signature != IMAGE_NT_SIGNATURE ||
        ntHeaders->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return NULL;
    }

    exportRva = ntHeaders->OptionalHeader.
        DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
    exportSize = ntHeaders->OptionalHeader.
        DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size;
    if (exportRva == 0 || exportSize == 0) {
        return NULL;
    }

    exportDirectory = (PIMAGE_EXPORT_DIRECTORY)VmsdImageRvaToPtr(
        ImageBase,
        ImageSize,
        exportRva
        );
    if (exportDirectory == NULL) {
        return NULL;
    }

    nameTable = (PULONG)VmsdImageRvaToPtr(
        ImageBase,
        ImageSize,
        exportDirectory->AddressOfNames
        );
    functionTable = (PULONG)VmsdImageRvaToPtr(
        ImageBase,
        ImageSize,
        exportDirectory->AddressOfFunctions
        );
    ordinalTable = (PUSHORT)VmsdImageRvaToPtr(
        ImageBase,
        ImageSize,
        exportDirectory->AddressOfNameOrdinals
        );
    if (nameTable == NULL || functionTable == NULL || ordinalTable == NULL) {
        return NULL;
    }

    for (i = 0; i < exportDirectory->NumberOfNames; i++) {
        PCSTR exportName;
        ULONG functionRva;
        PVOID function;
        USHORT ordinal;

        exportName = (PCSTR)VmsdImageRvaToPtr(
            ImageBase,
            ImageSize,
            nameTable[i]
            );
        if (exportName == NULL || !VmsdAsciiEqual(exportName, Name)) {
            continue;
        }

        ordinal = ordinalTable[i];
        if (ordinal >= exportDirectory->NumberOfFunctions) {
            return NULL;
        }

        functionRva = functionTable[ordinal];
        function = VmsdImageRvaToPtr(ImageBase, ImageSize, functionRva);
        if (function == NULL) {
            return NULL;
        }

        /* Forwarder: el RVA cae dentro del propio directorio de exports. */
        if (functionRva >= exportRva && functionRva < exportRva + exportSize) {
            return VmsdResolveForwarder((PCSTR)function);
        }

        return function;
    }

    return NULL;
}

static PVOID
VmsdFindExport(
    _In_ PVOID ImageBase,
    _In_ ULONG ImageSize,
    _In_ PCSTR Name
    )
{
    PVOID result = NULL;

    __try {
        result = VmsdFindExportUnsafe(ImageBase, ImageSize, Name);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        result = NULL;
    }

    return result;
}

static PVOID
VmsdFollowThunks(
    _In_ PVOID Address,
    _In_ PVOID ImageBase,
    _In_ ULONG ImageSize
    )
{
    ULONG i;
    ULONG_PTR imageEnd;

    imageEnd = (ULONG_PTR)ImageBase + ImageSize;

    for (i = 0; i < 8; i++) {
        PUCHAR code;
        LONG displacement;

        code = (PUCHAR)Address;
        if ((ULONG_PTR)code < (ULONG_PTR)ImageBase ||
            (ULONG_PTR)code + 5 > imageEnd) {
            break;
        }

        if (code[0] != 0xE9) {
            break;
        }

        displacement = *(PLONG)(code + 1);
        Address = (PVOID)(code + 5 + displacement);
    }

    return Address;
}

static PVOID *
VmsdFindCallbackSlot(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PVOID ImageBase,
    _In_ ULONG ImageSize,
    _Out_ PVOID *Callback
    )
{
    PUCHAR extension;
    ULONG_PTR imageEnd;
    ULONG offset;
    PVOID *result = NULL;

    *Callback = NULL;

    extension = (PUCHAR)DeviceObject->DeviceExtension;
    if (extension == NULL || ImageSize == 0) {
        return NULL;
    }

    imageEnd = (ULONG_PTR)ImageBase + ImageSize;

    __try {
        for (offset = 0;
             offset + sizeof(PVOID) <= VMSD_MOUSE_EXTENSION_SCAN_BYTES;
             offset += sizeof(PVOID)) {
            PVOID value;

            value = *(PVOID *)(extension + offset);
            if ((ULONG_PTR)value >= (ULONG_PTR)ImageBase &&
                (ULONG_PTR)value < imageEnd) {
                *Callback = value;
                result = (PVOID *)(extension + offset);
                break;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *Callback = NULL;
        result = NULL;
    }

    return result;
}

/*
 * El callback se relee de la extension en cada inyeccion: si un hook
 * reemplazo el puntero, la inyeccion lo atraviesa. El export queda de
 * fallback.
 */
static PVOID
VmsdResolveServiceCallback(VOID)
{
    PVOID value = NULL;

    if (g_MouseServiceSlot != NULL) {
        __try {
            value = *(PVOID *)g_MouseServiceSlot;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            value = NULL;
        }

        if ((ULONG_PTR)value >= (ULONG_PTR)MmSystemRangeStart) {
            return value;
        }
    }

    if (g_MouseServiceExport != NULL) {
        return g_MouseServiceExport;
    }

    return g_MouseClassServiceCallback;
}

static VOID
VmsdMouseQueueInitialize(VOID)
{
    RtlZeroMemory(&g_MouseQueue, sizeof(g_MouseQueue));
    KeInitializeSpinLock(&g_MouseQueue.Lock);
}

VOID
VmsdMouseQueuePush(
    _In_ const MOUSE_INPUT_DATA *Packet
    )
{
    KIRQL oldIrql;
    ULONG index;

    if (Packet == NULL) {
        return;
    }

    KeAcquireSpinLock(&g_MouseQueue.Lock, &oldIrql);

    index = g_MouseQueue.Head;
    g_MouseQueue.Entries[index] = *Packet;
    g_MouseQueue.Head = (index + 1) % VMSD_MOUSE_QUEUE_DEPTH;

    if (g_MouseQueue.Count < VMSD_MOUSE_QUEUE_DEPTH) {
        g_MouseQueue.Count++;
    }

    KeReleaseSpinLock(&g_MouseQueue.Lock, oldIrql);
}

static BOOLEAN
VmsdMouseQueuePop(
    _Out_ PMOUSE_INPUT_DATA Packet
    )
{
    KIRQL oldIrql;
    BOOLEAN havePacket;
    ULONG tail;

    KeAcquireSpinLock(&g_MouseQueue.Lock, &oldIrql);

    havePacket = (g_MouseQueue.Count != 0);
    if (havePacket) {
        tail = (g_MouseQueue.Head + VMSD_MOUSE_QUEUE_DEPTH -
                g_MouseQueue.Count) % VMSD_MOUSE_QUEUE_DEPTH;
        *Packet = g_MouseQueue.Entries[tail];
        g_MouseQueue.Count--;
    }

    KeReleaseSpinLock(&g_MouseQueue.Lock, oldIrql);

    return havePacket;
}

static VOID
VmsdMouseQueueDrain(VOID)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&g_MouseQueue.Lock, &oldIrql);
    g_MouseQueue.Head = 0;
    g_MouseQueue.Count = 0;
    KeReleaseSpinLock(&g_MouseQueue.Lock, oldIrql);
}

/*
 * Rearme por QPC: el proximo tick se calcula sobre una grilla fija, no sobre
 * "ahora + periodo", para que el error no se acumule.
 */
static VOID
VmsdMouseTimerRearm(VOID)
{
    LARGE_INTEGER now;
    LARGE_INTEGER delta;
    LARGE_INTEGER dueTime;
    KIRQL oldIrql;

    KeAcquireSpinLock(&g_MouseTimerLock, &oldIrql);

    if (!g_MouseTimerRunning) {
        KeReleaseSpinLock(&g_MouseTimerLock, oldIrql);
        return;
    }

    now = KeQueryPerformanceCounter(NULL);

    g_MouseNextTick.QuadPart += g_MouseInterval.QuadPart;
    delta.QuadPart = g_MouseNextTick.QuadPart - now.QuadPart;
    if (delta.QuadPart <= 0) {
        g_MouseNextTick.QuadPart = now.QuadPart + g_MouseInterval.QuadPart;
        delta.QuadPart = g_MouseInterval.QuadPart;
    }

    dueTime.QuadPart = -(delta.QuadPart * 10000000 /
                         g_MouseQpcFrequency.QuadPart);
    if (dueTime.QuadPart >= 0) {
        dueTime.QuadPart = -1;
    }

    KeSetTimer(&g_MouseTimer, dueTime, &g_MouseDpc);

    KeReleaseSpinLock(&g_MouseTimerLock, oldIrql);
}

static BOOLEAN
VmsdHasForegroundFocus(VOID)
{
    ULONG owner;
    ULONG foreground;

    owner = g_OwnerPid;
    foreground = (ULONG)g_ForegroundPid;

    return (owner != 0 && owner == foreground);
}

static VOID
VmsdMouseDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2
    )
{
    MOUSE_INPUT_DATA packet;
    ULONG consumed = 0;
    PVOID callback;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(DeferredContext);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    /* Sin foco no se toca la cola ni el pendiente: se retoma sin salto. */
    if (!VmsdHasForegroundFocus()) {
        VmsdMouseTimerRearm();
        return;
    }

    callback = VmsdResolveServiceCallback();

    if (VmsdMouseQueuePop(&packet) &&
        callback != NULL &&
        g_MouseClassDevice != NULL) {
        packet.Flags = MOUSE_MOVE_RELATIVE;

#pragma warning(push)
#pragma warning(disable:4055) /* PVOID -> puntero a funcion */
#pragma warning(disable:4152) /* puntero a datos -> puntero a funcion */
        ((PSERVICE_CALLBACK_ROUTINE)callback)(
            g_MouseClassDevice,
            &packet,
            &packet + 1,
            &consumed
            );
#pragma warning(pop)
    }

    VmsdMouseTimerRearm();
}

static VOID
VmsdMouseTimerInitialize(VOID)
{
    LARGE_INTEGER counter;

    KeInitializeSpinLock(&g_MouseTimerLock);
    KeInitializeTimer(&g_MouseTimer);
    KeInitializeDpc(&g_MouseDpc, VmsdMouseDpc, NULL);

    counter = KeQueryPerformanceCounter(&g_MouseQpcFrequency);
    UNREFERENCED_PARAMETER(counter);

    if (g_MouseQpcFrequency.QuadPart <= 0) {
        g_MouseQpcFrequency.QuadPart = 10000000;
    }
}

static VOID
VmsdMouseTimerStart(
    _In_ ULONG Rate
    )
{
    LARGE_INTEGER now;
    LARGE_INTEGER dueTime;
    LARGE_INTEGER interval100ns;
    KIRQL oldIrql;

    KeAcquireSpinLock(&g_MouseTimerLock, &oldIrql);

    g_MouseInterval.QuadPart = g_MouseQpcFrequency.QuadPart / Rate;
    if (g_MouseInterval.QuadPart <= 0) {
        g_MouseInterval.QuadPart = 1;
    }

    now = KeQueryPerformanceCounter(NULL);
    g_MouseNextTick.QuadPart = now.QuadPart + g_MouseInterval.QuadPart;
    g_MouseTimerRunning = TRUE;

    interval100ns.QuadPart = 10000000 / (LONGLONG)Rate;
    if (interval100ns.QuadPart <= 0) {
        interval100ns.QuadPart = 1;
    }

    dueTime.QuadPart = -interval100ns.QuadPart;
    KeSetTimer(&g_MouseTimer, dueTime, &g_MouseDpc);

    KeReleaseSpinLock(&g_MouseTimerLock, oldIrql);
}

static VOID
VmsdMouseTimerStop(VOID)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&g_MouseTimerLock, &oldIrql);
    g_MouseTimerRunning = FALSE;
    (VOID)KeCancelTimer(&g_MouseTimer);
    KeReleaseSpinLock(&g_MouseTimerLock, oldIrql);
}

/*
 * El IOCTL solo encola el objetivo y arranca o para el timer; la inyeccion
 * la hace el DPC, sin locks tomados.
 */
static NTSTATUS
VmsdMouseControl(
    _In_ PVMSD_REQUEST Request
    )
{
    MOUSE_INPUT_DATA packet;
    ULONG rate;

    rate = Request->pid;

    if (rate == 0) {
        VmsdMouseTimerStop();
        return STATUS_SUCCESS;
    }

    /* // VERIFICAR: 125/500/1000; cualquier otro valor cae a 500. */
    if (rate != 125 && rate != 500 && rate != 1000) {
        rate = 500;
    }

    RtlZeroMemory(&packet, sizeof(packet));
    packet.LastX = (LONG)(ULONG)Request->base;
    packet.LastY = (LONG)(ULONG)Request->size;
    packet.Buttons = (ULONG)(Request->out & 0xFFFFFFFF);

    VmsdMouseQueuePush(&packet);
    VmsdMouseTimerStart(rate);

    return STATUS_SUCCESS;
}

/*
 * Perfil de aproximacion por eje.
 *
 * Por tick: v = restante * ganancia, escalado por una rampa lineal al
 * principio (ease-in); como v es proporcional a lo que falta, la llegada
 * frena sola (ease-out). El residuo fraccionario se acumula en Q16.16 para
 * que las velocidades menores a 1 cuenta/tick no se cuantizen a cero.
 */

#define VMSD_PROFILE_GAIN_MIN 0x0800
#define VMSD_PROFILE_GAIN_MAX 0x10000
#define VMSD_PROFILE_GAIN_DEFAULT 0x4000

#define VMSD_PROFILE_EASEIN_MIN 0
#define VMSD_PROFILE_EASEIN_MAX 32
#define VMSD_PROFILE_EASEIN_DEFAULT 4

#define VMSD_PROFILE_MAXSTEP_MIN 1
#define VMSD_PROFILE_MAXSTEP_MAX 127
#define VMSD_PROFILE_MAXSTEP_DEFAULT 20

typedef struct _VMSD_PROFILE_CONFIG {
    ULONG GainQ16;
    ULONG EaseInTicks;
    LONG MaxPerTick;
} VMSD_PROFILE_CONFIG;

typedef struct _VMSD_AXIS_STATE {
    LONG Remaining;
    LONGLONG AccumQ16;
    ULONG Ticks;
} VMSD_AXIS_STATE;

typedef struct _VMSD_PROFILE_STATE {
    VMSD_PROFILE_CONFIG Config;
    VMSD_AXIS_STATE X;
    VMSD_AXIS_STATE Y;
    BOOLEAN Active;
} VMSD_PROFILE_STATE;

static LONG
VmsdProfileClampLong(
    _In_ LONG Value,
    _In_ LONG Minimum,
    _In_ LONG Maximum
    )
{
    if (Value < Minimum) {
        return Minimum;
    }
    if (Value > Maximum) {
        return Maximum;
    }

    return Value;
}

static ULONG
VmsdProfileClampUlong(
    _In_ ULONG Value,
    _In_ ULONG Minimum,
    _In_ ULONG Maximum
    )
{
    if (Value < Minimum) {
        return Minimum;
    }
    if (Value > Maximum) {
        return Maximum;
    }

    return Value;
}

VOID
VmsdProfileInitialize(
    _Out_ VMSD_PROFILE_STATE *Profile
    )
{
    RtlZeroMemory(Profile, sizeof(*Profile));

    Profile->Config.GainQ16 = VMSD_PROFILE_GAIN_DEFAULT;
    Profile->Config.EaseInTicks = VMSD_PROFILE_EASEIN_DEFAULT;
    Profile->Config.MaxPerTick = VMSD_PROFILE_MAXSTEP_DEFAULT;
}

VOID
VmsdProfileSetConfig(
    _Inout_ VMSD_PROFILE_STATE *Profile,
    _In_ ULONG GainQ16,
    _In_ ULONG EaseInTicks,
    _In_ LONG MaxPerTick
    )
{
    Profile->Config.GainQ16 = VmsdProfileClampUlong(
        GainQ16,
        VMSD_PROFILE_GAIN_MIN,
        VMSD_PROFILE_GAIN_MAX
        );
    Profile->Config.EaseInTicks = VmsdProfileClampUlong(
        EaseInTicks,
        VMSD_PROFILE_EASEIN_MIN,
        VMSD_PROFILE_EASEIN_MAX
        );
    Profile->Config.MaxPerTick = VmsdProfileClampLong(
        MaxPerTick,
        VMSD_PROFILE_MAXSTEP_MIN,
        VMSD_PROFILE_MAXSTEP_MAX
        );
}

static VOID
VmsdProfileResetAxis(
    _Out_ VMSD_AXIS_STATE *Axis,
    _In_ LONG Remaining
    )
{
    Axis->Remaining = Remaining;
    Axis->AccumQ16 = 0;
    Axis->Ticks = 0;
}

VOID
VmsdProfileStart(
    _Inout_ VMSD_PROFILE_STATE *Profile,
    _In_ LONG DeltaX,
    _In_ LONG DeltaY
    )
{
    VmsdProfileResetAxis(&Profile->X, DeltaX);
    VmsdProfileResetAxis(&Profile->Y, DeltaY);

    Profile->Active = (DeltaX != 0 || DeltaY != 0);
}

static LONG
VmsdProfileStepAxis(
    _Inout_ VMSD_AXIS_STATE *Axis,
    _In_ const VMSD_PROFILE_CONFIG *Config
    )
{
    LONGLONG velocityQ16;
    LONGLONG limitQ16;
    LONGLONG rampQ16;
    LONG step;

    if (Axis->Remaining == 0) {
        Axis->AccumQ16 = 0;
        return 0;
    }

    velocityQ16 = (LONGLONG)Axis->Remaining * (LONGLONG)Config->GainQ16;

    /* Ease-in: rampa lineal durante los primeros EaseInTicks. */
    if (Config->EaseInTicks != 0 &&
        Axis->Ticks < Config->EaseInTicks) {
        rampQ16 = (((LONGLONG)Axis->Ticks + 1) << 16) /
                  (LONGLONG)Config->EaseInTicks;
        if (rampQ16 < 1) {
            rampQ16 = 1;
        }
        velocityQ16 = (velocityQ16 * rampQ16) / 65536;
    }

    /* Tope de velocidad en cuentas por reporte. */
    limitQ16 = (LONGLONG)Config->MaxPerTick << 16;
    if (limitQ16 <= 0) {
        limitQ16 = 65536;
    }
    if (velocityQ16 > limitQ16) {
        velocityQ16 = limitQ16;
    } else if (velocityQ16 < -limitQ16) {
        velocityQ16 = -limitQ16;
    }

    Axis->AccumQ16 += velocityQ16;

    step = (LONG)(Axis->AccumQ16 / 65536);
    Axis->AccumQ16 -= (LONGLONG)step * 65536;

    if (step > 0 && step > Axis->Remaining) {
        step = Axis->Remaining;
    } else if (step < 0 && step < Axis->Remaining) {
        step = Axis->Remaining;
    }

    Axis->Remaining -= step;
    Axis->Ticks++;

    if (Axis->Remaining == 0) {
        Axis->AccumQ16 = 0;
    }

    return step;
}

BOOLEAN
VmsdProfileStep(
    _Inout_ VMSD_PROFILE_STATE *Profile,
    _Out_ LONG *StepX,
    _Out_ LONG *StepY
    )
{
    *StepX = VmsdProfileStepAxis(&Profile->X, &Profile->Config);
    *StepY = VmsdProfileStepAxis(&Profile->Y, &Profile->Config);

    if (Profile->X.Remaining == 0 && Profile->Y.Remaining == 0) {
        Profile->Active = FALSE;
    }

    return Profile->Active;
}

/*
 * Punto final humanizado.
 *
 * El movimiento base apunta a un punto muestreado alrededor del objetivo
 * (gaussiano, radio 1-3 px). En 3 de 10 casos el error queda asi; en el
 * resto, tras una pausa de 15-40 ms, se corrige en 2-4 ticks lentos para
 * que se lea como ajuste y no como un segundo movimiento.
 */

#define VMSD_AIM_LEAVE_PERCENT 30
#define VMSD_AIM_RADIUS_MAX 3
#define VMSD_AIM_LEAVE_RADIUS_MAX 2
#define VMSD_AIM_PAUSE_MIN_MS 15
#define VMSD_AIM_PAUSE_MAX_MS 40
#define VMSD_AIM_CORRECT_MIN_TICKS 2
#define VMSD_AIM_CORRECT_MAX_TICKS 4

typedef enum _VMSD_AIM_PHASE {
    VmsdAimPhaseIdle = 0,
    VmsdAimPhaseBase,
    VmsdAimPhasePause,
    VmsdAimPhaseCorrect
} VMSD_AIM_PHASE;

typedef struct _VMSD_AIM_CONFIG {
    ULONG LeavePercent;
    ULONG RadiusMax;
    ULONG LeaveRadiusMax;
    ULONG PauseMinMs;
    ULONG PauseMaxMs;
    ULONG CorrectMinTicks;
    ULONG CorrectMaxTicks;
} VMSD_AIM_CONFIG;

typedef struct _VMSD_AIM_STATE {
    VMSD_AIM_PHASE Phase;
    BOOLEAN Leave;
    LONG OffsetX;
    LONG OffsetY;
    ULONG PauseTicks;
    ULONG CorrectTicksLeft;
    LONG CorrectX;
    LONG CorrectY;
    LONGLONG CorrectAccumX;
    LONGLONG CorrectAccumY;
} VMSD_AIM_STATE;

typedef struct _VMSD_AIM {
    VMSD_AIM_CONFIG Config;
    VMSD_AIM_STATE State;
    VMSD_PROFILE_STATE Profile;
    ULONG Seed;
} VMSD_AIM;

static ULONG
VmsdAimRandom(
    _Inout_ PULONG Seed
    )
{
    ULONG value;

    value = *Seed;
    if (value == 0) {
        value = 0x9E3779B9;
    }

    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;

    *Seed = value;
    return value;
}

/* Irwin-Hall: suma de 12 uniformes, centrada, en Q16.16 con sigma 1. */
static LONG
VmsdAimGaussian(
    _Inout_ PULONG Seed
    )
{
    LONGLONG sum = 0;
    ULONG i;

    for (i = 0; i < 12; i++) {
        sum += (LONGLONG)VmsdAimRandom(Seed);
    }

    return (LONG)((sum - (6LL << 32)) >> 16);
}

static VOID
VmsdAimScaleOffset(
    _Inout_ PLONG OffsetX,
    _Inout_ PLONG OffsetY,
    _In_ LONG Maximum
    )
{
    LONG x = *OffsetX;
    LONG y = *OffsetY;
    LONG magnitude;

    if (x > Maximum) {
        x = Maximum;
    } else if (x < -Maximum) {
        x = -Maximum;
    }
    if (y > Maximum) {
        y = Maximum;
    } else if (y < -Maximum) {
        y = -Maximum;
    }

    magnitude = (x < 0 ? -x : x) + (y < 0 ? -y : y);
    if (magnitude > Maximum && magnitude != 0) {
        x = x * Maximum / magnitude;
        y = y * Maximum / magnitude;
    }

    if (x == 0 && y == 0) {
        x = 1;
    }

    *OffsetX = x;
    *OffsetY = y;
}

static VOID
VmsdAimSampleOffset(
    _Inout_ VMSD_AIM *Aim,
    _Out_ PLONG OffsetX,
    _Out_ PLONG OffsetY
    )
{
    LONG x;
    LONG y;

    x = VmsdAimGaussian(&Aim->Seed) / 65536;
    y = VmsdAimGaussian(&Aim->Seed) / 65536;

    VmsdAimScaleOffset(&x, &y, (LONG)Aim->Config.RadiusMax);

    *OffsetX = x;
    *OffsetY = y;
}

static LONG
VmsdAimCorrectAxis(
    _Inout_ PLONG Remaining,
    _Inout_ PLONGLONG AccumQ16,
    _In_ ULONG TicksLeft
    )
{
    LONGLONG partQ16;
    LONG step;

    if (*Remaining == 0 || TicksLeft == 0) {
        return 0;
    }

    if (TicksLeft == 1) {
        partQ16 = (LONGLONG)(*Remaining) << 16;
    } else {
        partQ16 = ((LONGLONG)(*Remaining) << 16) / (LONGLONG)TicksLeft;
    }

    *AccumQ16 += partQ16;

    step = (LONG)(*AccumQ16 / 65536);
    *AccumQ16 -= (LONGLONG)step * 65536;

    if (step > 0 && step > *Remaining) {
        step = *Remaining;
    } else if (step < 0 && step < *Remaining) {
        step = *Remaining;
    }

    *Remaining -= step;

    if (*Remaining == 0) {
        *AccumQ16 = 0;
    }

    return step;
}

VOID
VmsdAimInitialize(
    _Out_ VMSD_AIM *Aim
    )
{
    LARGE_INTEGER counter;

    RtlZeroMemory(Aim, sizeof(*Aim));

    Aim->Config.LeavePercent = VMSD_AIM_LEAVE_PERCENT;
    Aim->Config.RadiusMax = VMSD_AIM_RADIUS_MAX;
    Aim->Config.LeaveRadiusMax = VMSD_AIM_LEAVE_RADIUS_MAX;
    Aim->Config.PauseMinMs = VMSD_AIM_PAUSE_MIN_MS;
    Aim->Config.PauseMaxMs = VMSD_AIM_PAUSE_MAX_MS;
    Aim->Config.CorrectMinTicks = VMSD_AIM_CORRECT_MIN_TICKS;
    Aim->Config.CorrectMaxTicks = VMSD_AIM_CORRECT_MAX_TICKS;

    VmsdProfileInitialize(&Aim->Profile);

    counter = KeQueryPerformanceCounter(NULL);
    Aim->Seed = counter.LowPart ^ 0x9E3779B9;
    if (Aim->Seed == 0) {
        Aim->Seed = 0x9E3779B9;
    }
}

VOID
VmsdAimStart(
    _Inout_ VMSD_AIM *Aim,
    _In_ LONG DeltaX,
    _In_ LONG DeltaY,
    _In_ ULONG RateHz
    )
{
    LONG offsetX;
    LONG offsetY;
    ULONG pauseMs;
    ULONG range;

    RtlZeroMemory(&Aim->State, sizeof(Aim->State));

    if (DeltaX == 0 && DeltaY == 0) {
        Aim->State.Phase = VmsdAimPhaseIdle;
        return;
    }

    Aim->State.Leave =
        ((VmsdAimRandom(&Aim->Seed) % 100) < Aim->Config.LeavePercent);

    VmsdAimSampleOffset(Aim, &offsetX, &offsetY);
    if (Aim->State.Leave) {
        VmsdAimScaleOffset(
            &offsetX,
            &offsetY,
            (LONG)Aim->Config.LeaveRadiusMax
            );
    }

    Aim->State.OffsetX = offsetX;
    Aim->State.OffsetY = offsetY;
    Aim->State.CorrectX = -offsetX;
    Aim->State.CorrectY = -offsetY;
    Aim->State.CorrectAccumX = 0;
    Aim->State.CorrectAccumY = 0;

    range = Aim->Config.CorrectMaxTicks - Aim->Config.CorrectMinTicks + 1;
    Aim->State.CorrectTicksLeft = Aim->Config.CorrectMinTicks +
        (VmsdAimRandom(&Aim->Seed) % range);

    if (RateHz == 0) {
        RateHz = 500;
    }

    range = Aim->Config.PauseMaxMs - Aim->Config.PauseMinMs + 1;
    pauseMs = Aim->Config.PauseMinMs + (VmsdAimRandom(&Aim->Seed) % range);
    Aim->State.PauseTicks = (ULONG)(
        ((LONGLONG)pauseMs * (LONGLONG)RateHz + 999) / 1000
        );
    if (Aim->State.PauseTicks == 0) {
        Aim->State.PauseTicks = 1;
    }

    Aim->State.Phase = VmsdAimPhaseBase;

    VmsdProfileStart(
        &Aim->Profile,
        DeltaX + offsetX,
        DeltaY + offsetY
        );
}

BOOLEAN
VmsdAimStep(
    _Inout_ VMSD_AIM *Aim,
    _Out_ LONG *StepX,
    _Out_ LONG *StepY
    )
{
    LONG stepX = 0;
    LONG stepY = 0;

    switch (Aim->State.Phase) {
    case VmsdAimPhaseBase:
        if (!VmsdProfileStep(&Aim->Profile, &stepX, &stepY)) {
            if (Aim->State.Leave) {
                Aim->State.Phase = VmsdAimPhaseIdle;
            } else {
                Aim->State.Phase = VmsdAimPhasePause;
            }
        }
        break;

    case VmsdAimPhasePause:
        if (Aim->State.PauseTicks > 0) {
            Aim->State.PauseTicks--;
        }
        if (Aim->State.PauseTicks == 0) {
            Aim->State.Phase = VmsdAimPhaseCorrect;
        }
        break;

    case VmsdAimPhaseCorrect:
        stepX = VmsdAimCorrectAxis(
            &Aim->State.CorrectX,
            &Aim->State.CorrectAccumX,
            Aim->State.CorrectTicksLeft
            );
        stepY = VmsdAimCorrectAxis(
            &Aim->State.CorrectY,
            &Aim->State.CorrectAccumY,
            Aim->State.CorrectTicksLeft
            );

        if (Aim->State.CorrectTicksLeft > 0) {
            Aim->State.CorrectTicksLeft--;
        }

        if (Aim->State.CorrectTicksLeft == 0 ||
            (Aim->State.CorrectX == 0 && Aim->State.CorrectY == 0)) {
            Aim->State.Phase = VmsdAimPhaseIdle;
        }
        break;

    default:
        break;
    }

    *StepX = stepX;
    *StepY = stepY;

    return (Aim->State.Phase != VmsdAimPhaseIdle);
}

/*
 * Actividad de fondo y cadencia no uniforme.
 *
 * - Sin desplazamiento pendiente, una cuenta cada 250-900 ms (eje aleatorio
 *   con sesgo fijo por sesion).
 * - Los intervalos se estiran: 70% en [0.8x,1.0x] del base y 30% en
 *   [1.0x,1.6x], de ahi la cola a la derecha del histograma.
 * - Tras 2 s sin objetivo, la proxima cuenta es de 1-2 unidades.
 * - 1 de 5 cambios de objetivo arranca 10-15% en contra.
 * - 1 de 8 movimientos corre a mitad de rate los primeros 3 ticks.
 * - Entre objetivos, pausa de 300-800 ms.
 */

#define VMSD_CADENCE_IDLE_MIN_MS 250
#define VMSD_CADENCE_IDLE_MAX_MS 900
#define VMSD_CADENCE_TAIL_PERCENT 30
#define VMSD_CADENCE_SHORT_MIN_PERCENT 80
#define VMSD_CADENCE_SHORT_MAX_PERCENT 100
#define VMSD_CADENCE_LONG_MIN_PERCENT 100
#define VMSD_CADENCE_LONG_MAX_PERCENT 160
#define VMSD_CADENCE_BIAS_PERCENT 60
#define VMSD_CADENCE_KICK_PERCENT 20
#define VMSD_CADENCE_KICK_MIN_PERCENT 10
#define VMSD_CADENCE_KICK_MAX_PERCENT 15
#define VMSD_CADENCE_SPONTANEOUS_DELAY_MS 2000
#define VMSD_CADENCE_SPONTANEOUS_MIN 1
#define VMSD_CADENCE_SPONTANEOUS_MAX 2
#define VMSD_CADENCE_SLOW_ONE_IN 8
#define VMSD_CADENCE_SLOW_TICKS 3
#define VMSD_CADENCE_PAUSE_MIN_MS 300
#define VMSD_CADENCE_PAUSE_MAX_MS 800

typedef struct _VMSD_CADENCE_CONFIG {
    ULONG IdleMinMs;
    ULONG IdleMaxMs;
    ULONG TailPercent;
    ULONG ShortMinPercent;
    ULONG ShortMaxPercent;
    ULONG LongMinPercent;
    ULONG LongMaxPercent;
    ULONG BiasPercent;
    ULONG KickPercent;
    ULONG KickMinPercent;
    ULONG KickMaxPercent;
    ULONG SpontaneousDelayMs;
    ULONG SpontaneousMin;
    ULONG SpontaneousMax;
    ULONG SlowOneIn;
    ULONG SlowTicks;
    ULONG PauseMinMs;
    ULONG PauseMaxMs;
} VMSD_CADENCE_CONFIG;

typedef struct _VMSD_CADENCE_STATE {
    ULONG Seed;
    ULONGLONG NextIdleMs;
    ULONGLONG LastTargetMs;
    LONG BiasX;
    LONG BiasY;
    ULONG BiasPercent;
    BOOLEAN TargetActive;
    BOOLEAN SlowMove;
    ULONG SlowTicksLeft;
    ULONG SlowPhase;
} VMSD_CADENCE_STATE;

typedef struct _VMSD_CADENCE {
    VMSD_CADENCE_CONFIG Config;
    VMSD_CADENCE_STATE State;
} VMSD_CADENCE;

static ULONG
VmsdCadenceRandom(
    _Inout_ PULONG Seed
    )
{
    ULONG value;

    value = *Seed;
    if (value == 0) {
        value = 0x85EBCA6B;
    }

    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;

    *Seed = value;
    return value;
}

static ULONG
VmsdCadenceRange(
    _Inout_ PULONG Seed,
    _In_ ULONG Minimum,
    _In_ ULONG Maximum
    )
{
    if (Maximum <= Minimum) {
        return Minimum;
    }

    return Minimum + (VmsdCadenceRandom(Seed) % (Maximum - Minimum + 1));
}

static ULONG
VmsdCadenceNextIntervalMs(
    _Inout_ VMSD_CADENCE *Cadence
    )
{
    ULONG base;
    ULONG percent;

    base = VmsdCadenceRange(
        &Cadence->State.Seed,
        Cadence->Config.IdleMinMs,
        Cadence->Config.IdleMaxMs
        );

    if ((VmsdCadenceRandom(&Cadence->State.Seed) % 100) <
        Cadence->Config.TailPercent) {
        percent = VmsdCadenceRange(
            &Cadence->State.Seed,
            Cadence->Config.LongMinPercent,
            Cadence->Config.LongMaxPercent
            );
    } else {
        percent = VmsdCadenceRange(
            &Cadence->State.Seed,
            Cadence->Config.ShortMinPercent,
            Cadence->Config.ShortMaxPercent
            );
    }

    return base * percent / 100;
}

VOID
VmsdCadenceInitialize(
    _Out_ VMSD_CADENCE *Cadence,
    _In_ ULONGLONG NowMs
    )
{
    LARGE_INTEGER counter;

    RtlZeroMemory(Cadence, sizeof(*Cadence));

    Cadence->Config.IdleMinMs = VMSD_CADENCE_IDLE_MIN_MS;
    Cadence->Config.IdleMaxMs = VMSD_CADENCE_IDLE_MAX_MS;
    Cadence->Config.TailPercent = VMSD_CADENCE_TAIL_PERCENT;
    Cadence->Config.ShortMinPercent = VMSD_CADENCE_SHORT_MIN_PERCENT;
    Cadence->Config.ShortMaxPercent = VMSD_CADENCE_SHORT_MAX_PERCENT;
    Cadence->Config.LongMinPercent = VMSD_CADENCE_LONG_MIN_PERCENT;
    Cadence->Config.LongMaxPercent = VMSD_CADENCE_LONG_MAX_PERCENT;
    Cadence->Config.BiasPercent = VMSD_CADENCE_BIAS_PERCENT;
    Cadence->Config.KickPercent = VMSD_CADENCE_KICK_PERCENT;
    Cadence->Config.KickMinPercent = VMSD_CADENCE_KICK_MIN_PERCENT;
    Cadence->Config.KickMaxPercent = VMSD_CADENCE_KICK_MAX_PERCENT;
    Cadence->Config.SpontaneousDelayMs = VMSD_CADENCE_SPONTANEOUS_DELAY_MS;
    Cadence->Config.SpontaneousMin = VMSD_CADENCE_SPONTANEOUS_MIN;
    Cadence->Config.SpontaneousMax = VMSD_CADENCE_SPONTANEOUS_MAX;
    Cadence->Config.SlowOneIn = VMSD_CADENCE_SLOW_ONE_IN;
    Cadence->Config.SlowTicks = VMSD_CADENCE_SLOW_TICKS;
    Cadence->Config.PauseMinMs = VMSD_CADENCE_PAUSE_MIN_MS;
    Cadence->Config.PauseMaxMs = VMSD_CADENCE_PAUSE_MAX_MS;

    counter = KeQueryPerformanceCounter(NULL);
    Cadence->State.Seed = counter.LowPart ^ 0x85EBCA6B;
    if (Cadence->State.Seed == 0) {
        Cadence->State.Seed = 0x85EBCA6B;
    }

    Cadence->State.BiasPercent = Cadence->Config.BiasPercent;
    if (VmsdCadenceRandom(&Cadence->State.Seed) & 1) {
        Cadence->State.BiasX =
            (VmsdCadenceRandom(&Cadence->State.Seed) & 1) ? 1 : -1;
    } else {
        Cadence->State.BiasY =
            (VmsdCadenceRandom(&Cadence->State.Seed) & 1) ? 1 : -1;
    }

    Cadence->State.LastTargetMs = NowMs;
    Cadence->State.NextIdleMs = NowMs + VmsdCadenceNextIntervalMs(Cadence);
}

VOID
VmsdCadenceBeginTarget(
    _Inout_ VMSD_CADENCE *Cadence,
    _In_ ULONGLONG NowMs,
    _In_ LONG DeltaX,
    _In_ LONG DeltaY,
    _Out_ PLONG KickX,
    _Out_ PLONG KickY,
    _Out_ PULONG PauseMs
    )
{
    ULONG percent;

    *KickX = 0;
    *KickY = 0;

    Cadence->State.TargetActive = TRUE;
    Cadence->State.LastTargetMs = NowMs;

    *PauseMs = VmsdCadenceRange(
        &Cadence->State.Seed,
        Cadence->Config.PauseMinMs,
        Cadence->Config.PauseMaxMs
        );

    if ((VmsdCadenceRandom(&Cadence->State.Seed) % 100) <
        Cadence->Config.KickPercent) {
        percent = VmsdCadenceRange(
            &Cadence->State.Seed,
            Cadence->Config.KickMinPercent,
            Cadence->Config.KickMaxPercent
            );

        *KickX = (LONG)(-((LONGLONG)DeltaX * (LONGLONG)percent / 100));
        *KickY = (LONG)(-((LONGLONG)DeltaY * (LONGLONG)percent / 100));

        if (*KickX == 0 && *KickY == 0) {
            if (DeltaX != 0) {
                *KickX = (DeltaX > 0) ? -1 : 1;
            } else if (DeltaY != 0) {
                *KickY = (DeltaY > 0) ? -1 : 1;
            }
        }
    }

    Cadence->State.SlowMove = (Cadence->Config.SlowOneIn != 0) &&
        ((VmsdCadenceRandom(&Cadence->State.Seed) %
          Cadence->Config.SlowOneIn) == 0);
    Cadence->State.SlowTicksLeft = Cadence->State.SlowMove ?
        Cadence->Config.SlowTicks : 0;
    Cadence->State.SlowPhase = 0;
}

VOID
VmsdCadenceEndTarget(
    _Inout_ VMSD_CADENCE *Cadence,
    _In_ ULONGLONG NowMs
    )
{
    Cadence->State.TargetActive = FALSE;
    Cadence->State.LastTargetMs = NowMs;
    Cadence->State.NextIdleMs = NowMs + VmsdCadenceNextIntervalMs(Cadence);
}

BOOLEAN
VmsdCadenceSkipTick(
    _Inout_ VMSD_CADENCE *Cadence
    )
{
    if (!Cadence->State.SlowMove || Cadence->State.SlowTicksLeft == 0) {
        return FALSE;
    }

    Cadence->State.SlowTicksLeft--;
    Cadence->State.SlowPhase ^= 1;

    return (Cadence->State.SlowPhase != 0);
}

BOOLEAN
VmsdCadenceIdleCount(
    _Inout_ VMSD_CADENCE *Cadence,
    _In_ ULONGLONG NowMs,
    _Out_ PLONG DeltaX,
    _Out_ PLONG DeltaY
    )
{
    ULONG count;

    *DeltaX = 0;
    *DeltaY = 0;

    if (Cadence->State.TargetActive || NowMs < Cadence->State.NextIdleMs) {
        return FALSE;
    }

    if ((VmsdCadenceRandom(&Cadence->State.Seed) % 100) <
        Cadence->State.BiasPercent) {
        *DeltaX = Cadence->State.BiasX;
        *DeltaY = Cadence->State.BiasY;
    } else if (VmsdCadenceRandom(&Cadence->State.Seed) & 1) {
        *DeltaX = (VmsdCadenceRandom(&Cadence->State.Seed) & 1) ? 1 : -1;
    } else {
        *DeltaY = (VmsdCadenceRandom(&Cadence->State.Seed) & 1) ? 1 : -1;
    }

    if (NowMs - Cadence->State.LastTargetMs >=
        Cadence->Config.SpontaneousDelayMs) {
        count = VmsdCadenceRange(
            &Cadence->State.Seed,
            Cadence->Config.SpontaneousMin,
            Cadence->Config.SpontaneousMax
            );

        *DeltaX *= (LONG)count;
        *DeltaY *= (LONG)count;

        Cadence->State.LastTargetMs = NowMs;
    }

    Cadence->State.NextIdleMs = NowMs + VmsdCadenceNextIntervalMs(Cadence);

    return TRUE;
}

/*
 * Reparto de deltas grandes.
 *
 * - Tope por reporte: 10 cuentas a 500 Hz, escalado por rate
 *   (cap = 10 * rate / 500).
 * - Las magnitudes no crecen dentro de un movimiento.
 * - Nunca dos pares (dx, dy) iguales seguidos: si se repite, se recorta una
 *   cuenta del eje dominante y el reporte puede quedar en cero.
 */

#define VMSD_DELTA_REF_RATE_HZ 500
#define VMSD_DELTA_REF_CAP 10
#define VMSD_DELTA_CAP_MIN 1
#define VMSD_DELTA_CAP_MAX 64

typedef struct _VMSD_DELTA_CONFIG {
    ULONG ReferenceRateHz;
    ULONG ReferenceCap;
    ULONG CapMin;
    ULONG CapMax;
} VMSD_DELTA_CONFIG;

typedef struct _VMSD_DELTA_STATE {
    ULONG RateHz;
    LONG Cap;
    LONG LastX;
    LONG LastY;
    LONG LastMagnitude;
    BOOLEAN HaveLast;
} VMSD_DELTA_STATE;

typedef struct _VMSD_DELTA {
    VMSD_DELTA_CONFIG Config;
    VMSD_DELTA_STATE State;
} VMSD_DELTA;

static LONG
VmsdDeltaAbs(
    _In_ LONG Value
    )
{
    return (Value < 0) ? -Value : Value;
}

static LONG
VmsdDeltaSign(
    _In_ LONG Value
    )
{
    if (Value < 0) {
        return -1;
    }
    if (Value > 0) {
        return 1;
    }

    return 0;
}

VOID
VmsdDeltaInitialize(
    _Out_ VMSD_DELTA *Delta
    )
{
    RtlZeroMemory(Delta, sizeof(*Delta));

    Delta->Config.ReferenceRateHz = VMSD_DELTA_REF_RATE_HZ;
    Delta->Config.ReferenceCap = VMSD_DELTA_REF_CAP;
    Delta->Config.CapMin = VMSD_DELTA_CAP_MIN;
    Delta->Config.CapMax = VMSD_DELTA_CAP_MAX;

    Delta->State.RateHz = VMSD_DELTA_REF_RATE_HZ;
    Delta->State.Cap = VMSD_DELTA_REF_CAP;
}

VOID
VmsdDeltaSetRate(
    _Inout_ VMSD_DELTA *Delta,
    _In_ ULONG RateHz
    )
{
    ULONGLONG cap;

    if (RateHz == 0) {
        RateHz = VMSD_DELTA_REF_RATE_HZ;
    }

    cap = (ULONGLONG)Delta->Config.ReferenceCap * (ULONGLONG)RateHz /
          (ULONGLONG)Delta->Config.ReferenceRateHz;

    if (cap < Delta->Config.CapMin) {
        cap = Delta->Config.CapMin;
    } else if (cap > Delta->Config.CapMax) {
        cap = Delta->Config.CapMax;
    }

    Delta->State.RateHz = RateHz;
    Delta->State.Cap = (LONG)cap;
}

VOID
VmsdDeltaBegin(
    _Inout_ VMSD_DELTA *Delta
    )
{
    Delta->State.LastX = 0;
    Delta->State.LastY = 0;
    Delta->State.LastMagnitude = Delta->State.Cap * 2;
    Delta->State.HaveLast = FALSE;
}

VOID
VmsdDeltaShape(
    _Inout_ VMSD_DELTA *Delta,
    _Inout_ PLONG DeltaX,
    _Inout_ PLONG DeltaY
    )
{
    LONG dx = *DeltaX;
    LONG dy = *DeltaY;
    LONG cap = Delta->State.Cap;
    LONG magnitude;

    if (cap < 1) {
        cap = 1;
    }

    if (dx > cap) {
        dx = cap;
    } else if (dx < -cap) {
        dx = -cap;
    }
    if (dy > cap) {
        dy = cap;
    } else if (dy < -cap) {
        dy = -cap;
    }

    /* Magnitudes decrecientes dentro del movimiento. */
    magnitude = VmsdDeltaAbs(dx) + VmsdDeltaAbs(dy);
    if (Delta->State.HaveLast && magnitude > Delta->State.LastMagnitude) {
        if (Delta->State.LastMagnitude <= 0) {
            dx = 0;
            dy = 0;
        } else {
            dx = dx * Delta->State.LastMagnitude / magnitude;
            dy = dy * Delta->State.LastMagnitude / magnitude;
        }
    }

    /* Sin pares repetidos: recortar una cuenta del eje dominante. */
    if (Delta->State.HaveLast &&
        dx == Delta->State.LastX &&
        dy == Delta->State.LastY) {
        if (dx != 0 && VmsdDeltaAbs(dx) >= VmsdDeltaAbs(dy)) {
            dx -= VmsdDeltaSign(dx);
        } else if (dy != 0) {
            dy -= VmsdDeltaSign(dy);
        }
    }

    magnitude = VmsdDeltaAbs(dx) + VmsdDeltaAbs(dy);

    *DeltaX = dx;
    *DeltaY = dy;

    if (magnitude != 0) {
        Delta->State.LastX = dx;
        Delta->State.LastY = dy;
        Delta->State.LastMagnitude = magnitude;
        Delta->State.HaveLast = TRUE;
    }
}

/*
 * Reporte de aterrizaje.
 *
 * El driver no clickea: expone el tick, el error actual y el tick en que el
 * error bajo el radio. El servicio espera DwellMs (40-120 ms, distinto en
 * cada disparo) y clickea; en 1 de 10 disparos arranca EarlyTicks (1-2)
 * ticks antes de llegar.
 */

#define VMSD_LANDING_RADIUS 3
#define VMSD_LANDING_EARLY_PERCENT 10
#define VMSD_LANDING_EARLY_MIN_TICKS 1
#define VMSD_LANDING_EARLY_MAX_TICKS 2
#define VMSD_LANDING_DWELL_MIN_MS 40
#define VMSD_LANDING_DWELL_MAX_MS 120

typedef struct _VMSD_LANDING_CONFIG {
    LONG Radius;
    ULONG EarlyPercent;
    ULONG EarlyMinTicks;
    ULONG EarlyMaxTicks;
    ULONG DwellMinMs;
    ULONG DwellMaxMs;
} VMSD_LANDING_CONFIG;

typedef struct _VMSD_LANDING_STATE {
    ULONG Seed;
    ULONG Tick;
    ULONG LandedTick;
    LONG ErrorX;
    LONG ErrorY;
    ULONG DwellMs;
    ULONG EarlyTicks;
    BOOLEAN Landed;
} VMSD_LANDING_STATE;

typedef struct _VMSD_LANDING {
    VMSD_LANDING_CONFIG Config;
    VMSD_LANDING_STATE State;
} VMSD_LANDING;

static VMSD_LANDING g_Landing;

static LONG
VmsdLandingAbs(
    _In_ LONG Value
    )
{
    return (Value < 0) ? -Value : Value;
}

static ULONG
VmsdLandingRandom(
    _Inout_ PULONG Seed
    )
{
    ULONG value;

    value = *Seed;
    if (value == 0) {
        value = 0xC2B2AE35;
    }

    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;

    *Seed = value;
    return value;
}

static ULONG
VmsdLandingRange(
    _Inout_ PULONG Seed,
    _In_ ULONG Minimum,
    _In_ ULONG Maximum
    )
{
    if (Maximum <= Minimum) {
        return Minimum;
    }

    return Minimum + (VmsdLandingRandom(Seed) % (Maximum - Minimum + 1));
}

VOID
VmsdLandingInitialize(
    _Out_ VMSD_LANDING *Landing
    )
{
    LARGE_INTEGER counter;

    RtlZeroMemory(Landing, sizeof(*Landing));

    Landing->Config.Radius = VMSD_LANDING_RADIUS;
    Landing->Config.EarlyPercent = VMSD_LANDING_EARLY_PERCENT;
    Landing->Config.EarlyMinTicks = VMSD_LANDING_EARLY_MIN_TICKS;
    Landing->Config.EarlyMaxTicks = VMSD_LANDING_EARLY_MAX_TICKS;
    Landing->Config.DwellMinMs = VMSD_LANDING_DWELL_MIN_MS;
    Landing->Config.DwellMaxMs = VMSD_LANDING_DWELL_MAX_MS;

    counter = KeQueryPerformanceCounter(NULL);
    Landing->State.Seed = counter.LowPart ^ 0xC2B2AE35;
    if (Landing->State.Seed == 0) {
        Landing->State.Seed = 0xC2B2AE35;
    }
}

VOID
VmsdLandingBegin(
    _Inout_ VMSD_LANDING *Landing
    )
{
    Landing->State.Tick = 0;
    Landing->State.LandedTick = 0;
    Landing->State.ErrorX = 0;
    Landing->State.ErrorY = 0;
    Landing->State.Landed = FALSE;

    Landing->State.DwellMs = VmsdLandingRange(
        &Landing->State.Seed,
        Landing->Config.DwellMinMs,
        Landing->Config.DwellMaxMs
        );

    if ((VmsdLandingRandom(&Landing->State.Seed) % 100) <
        Landing->Config.EarlyPercent) {
        Landing->State.EarlyTicks = VmsdLandingRange(
            &Landing->State.Seed,
            Landing->Config.EarlyMinTicks,
            Landing->Config.EarlyMaxTicks
            );
    } else {
        Landing->State.EarlyTicks = 0;
    }
}

VOID
VmsdLandingUpdate(
    _Inout_ VMSD_LANDING *Landing,
    _In_ LONG ErrorX,
    _In_ LONG ErrorY
    )
{
    Landing->State.Tick++;
    Landing->State.ErrorX = ErrorX;
    Landing->State.ErrorY = ErrorY;

    if (!Landing->State.Landed &&
        VmsdLandingAbs(ErrorX) <= Landing->Config.Radius &&
        VmsdLandingAbs(ErrorY) <= Landing->Config.Radius) {
        Landing->State.Landed = TRUE;
        Landing->State.LandedTick = Landing->State.Tick;
    }
}

static VOID
VmsdLandingFill(
    _In_ const VMSD_LANDING *Landing,
    _Out_ PVMSD_LANDING_REPORT Report
    )
{
    LONG margin;
    ULONG flags = 0;

    RtlZeroMemory(Report, sizeof(*Report));

    Report->Tick = Landing->State.Tick;
    Report->LandedTick = Landing->State.LandedTick;
    Report->ErrorX = Landing->State.ErrorX;
    Report->ErrorY = Landing->State.ErrorY;
    Report->Radius = Landing->Config.Radius;
    Report->DwellMs = Landing->State.DwellMs;
    Report->EarlyTicks = Landing->State.EarlyTicks;

    if (Landing->State.Landed) {
        flags |= VMSD_LANDING_FLAG_LANDED;
    }

    margin = Landing->Config.Radius + (LONG)Landing->State.EarlyTicks;
    if (Landing->State.EarlyTicks != 0 &&
        VmsdLandingAbs(Landing->State.ErrorX) <= margin &&
        VmsdLandingAbs(Landing->State.ErrorY) <= margin) {
        flags |= VMSD_LANDING_FLAG_EARLY;
    }

    Report->Flags = flags;
}

static NTSTATUS
VmsdHandleLanding(
    _In_ PIRP Irp
    )
{
    PIO_STACK_LOCATION irpSp;
    PVOID systemBuffer;

    irpSp = IoGetCurrentIrpStackLocation(Irp);

    if (irpSp->Parameters.DeviceIoControl.OutputBufferLength <
        sizeof(VMSD_LANDING_REPORT)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    systemBuffer = Irp->AssociatedIrp.SystemBuffer;
    if (systemBuffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    VmsdLandingFill(&g_Landing, (PVMSD_LANDING_REPORT)systemBuffer);

    return STATUS_SUCCESS;
}

/*
 * Mouse fisico vs inyeccion.
 *
 * El puntero del callback del puerto se parchea a VmsdMouseInputHook, que
 * acumula los deltas reales y reenvia al callback original. La inyeccion
 * llama al original de forma directa, asi que el hook solo ve input humano.
 *
 * Antes de cada tick el acumulador se resta del pendiente con signo
 * invertido (lo que movio el usuario ya cuenta); si el usuario va mas
 * rapido que el tope, se pausa la inyeccion N ticks.
 */

#define VMSD_PHYSICAL_PAUSE_THRESHOLD 10 /* // VERIFICAR */
#define VMSD_PHYSICAL_PAUSE_TICKS 5 /* // VERIFICAR */
#define VMSD_MOUSE_PORT_SCAN_BYTES 0x400

typedef struct _VMSD_PHYSICAL_CONFIG {
    LONG PauseThreshold;
    ULONG PauseTicks;
} VMSD_PHYSICAL_CONFIG;

typedef struct _VMSD_PHYSICAL_STATE {
    ULONG PauseLeft;
} VMSD_PHYSICAL_STATE;

typedef struct _VMSD_PHYSICAL {
    VMSD_PHYSICAL_CONFIG Config;
    VMSD_PHYSICAL_STATE State;
} VMSD_PHYSICAL;

static volatile LONG g_PhysicalDeltaX = 0;
static volatile LONG g_PhysicalDeltaY = 0;
static PVOID g_MouseCallbackSlot = NULL;
static PDEVICE_OBJECT g_MousePortDevice = NULL;
static BOOLEAN g_MouseDeviceReferenced = FALSE;

static LONG
VmsdPhysicalAbs(
    _In_ LONG Value
    )
{
    return (Value < 0) ? -Value : Value;
}

static VOID
VmsdMouseInputHook(
    _In_ PVOID DeviceObject,
    _In_ PMOUSE_INPUT_DATA InputDataStart,
    _In_ PMOUSE_INPUT_DATA InputDataEnd,
    _Out_ PULONG InputDataConsumed
    )
{
    PMOUSE_INPUT_DATA data;
    LONG deltaX = 0;
    LONG deltaY = 0;

    for (data = InputDataStart; data < InputDataEnd; data++) {
        deltaX += data->LastX;
        deltaY += data->LastY;
    }

    if (deltaX != 0) {
        InterlockedExchangeAdd(&g_PhysicalDeltaX, deltaX);
    }
    if (deltaY != 0) {
        InterlockedExchangeAdd(&g_PhysicalDeltaY, deltaY);
    }

    if (g_MouseClassServiceCallback != NULL) {
#pragma warning(push)
#pragma warning(disable:4055) /* PVOID -> puntero a funcion */
#pragma warning(disable:4152) /* puntero a datos -> puntero a funcion */
        ((PSERVICE_CALLBACK_ROUTINE)g_MouseClassServiceCallback)(
            DeviceObject,
            InputDataStart,
            InputDataEnd,
            InputDataConsumed
            );
#pragma warning(pop)
    }
}

static NTSTATUS
VmsdMouseHookInstall(VOID)
{
    PDEVICE_OBJECT portDevice;
    PUCHAR extension;
    ULONG offset;

    if (g_MouseClassDevice == NULL || g_MouseClassServiceCallback == NULL) {
        return STATUS_NOT_FOUND;
    }

    if (g_MouseCallbackSlot != NULL) {
        return STATUS_SUCCESS;
    }

    portDevice = IoGetLowerDeviceObject(g_MouseClassDevice);
    if (portDevice == NULL) {
        return STATUS_NOT_FOUND;
    }

    extension = (PUCHAR)portDevice->DeviceExtension;
    if (extension != NULL) {
        for (offset = 0;
             offset + sizeof(PVOID) <= VMSD_MOUSE_PORT_SCAN_BYTES;
             offset += sizeof(PVOID)) {
#pragma warning(push)
#pragma warning(disable:4055)
#pragma warning(disable:4152)
            if (*(PVOID *)(extension + offset) ==
                (PVOID)g_MouseClassServiceCallback) {
                g_MouseCallbackSlot = extension + offset;
                g_MousePortDevice = portDevice;
                *(PVOID *)g_MouseCallbackSlot = (PVOID)VmsdMouseInputHook;
                return STATUS_SUCCESS;
            }
#pragma warning(pop)
        }
    }

    ObDereferenceObject(portDevice);
    return STATUS_NOT_FOUND;
}

static VOID
VmsdMouseHookUninstall(VOID)
{
    if (g_MouseCallbackSlot != NULL) {
#pragma warning(push)
#pragma warning(disable:4055)
#pragma warning(disable:4152)
        *(PVOID *)g_MouseCallbackSlot = (PVOID)g_MouseClassServiceCallback;
#pragma warning(pop)
        g_MouseCallbackSlot = NULL;
    }

    if (g_MousePortDevice != NULL) {
        ObDereferenceObject(g_MousePortDevice);
        g_MousePortDevice = NULL;
    }
}

VOID
VmsdPhysicalInitialize(
    _Out_ VMSD_PHYSICAL *Physical
    )
{
    RtlZeroMemory(Physical, sizeof(*Physical));

    Physical->Config.PauseThreshold = VMSD_PHYSICAL_PAUSE_THRESHOLD;
    Physical->Config.PauseTicks = VMSD_PHYSICAL_PAUSE_TICKS;
}

BOOLEAN
VmsdPhysicalCompensate(
    _Inout_ VMSD_PHYSICAL *Physical,
    _Inout_ VMSD_PROFILE_STATE *Profile
    )
{
    LONG deltaX;
    LONG deltaY;
    LONG remainingX;
    LONG remainingY;
    LONG magnitude;

    deltaX = InterlockedExchange(&g_PhysicalDeltaX, 0);
    deltaY = InterlockedExchange(&g_PhysicalDeltaY, 0);

    if (deltaX == 0 && deltaY == 0) {
        return FALSE;
    }

    /* Con signo invertido: se resta lo que movio el usuario. */
    remainingX = Profile->X.Remaining - deltaX;
    remainingY = Profile->Y.Remaining - deltaY;

    /* No invertir el sentido: si el usuario paso el objetivo, se corta. */
    if (Profile->X.Remaining > 0 && remainingX < 0) {
        remainingX = 0;
    } else if (Profile->X.Remaining < 0 && remainingX > 0) {
        remainingX = 0;
    }
    if (Profile->Y.Remaining > 0 && remainingY < 0) {
        remainingY = 0;
    } else if (Profile->Y.Remaining < 0 && remainingY > 0) {
        remainingY = 0;
    }

    Profile->X.Remaining = remainingX;
    Profile->Y.Remaining = remainingY;

    magnitude = VmsdPhysicalAbs(deltaX) + VmsdPhysicalAbs(deltaY);
    if (magnitude > Physical->Config.PauseThreshold) {
        Physical->State.PauseLeft = Physical->Config.PauseTicks;
    }

    return TRUE;
}

BOOLEAN
VmsdPhysicalTickAllowed(
    _Inout_ VMSD_PHYSICAL *Physical
    )
{
    if (Physical->State.PauseLeft > 0) {
        Physical->State.PauseLeft--;
        return FALSE;
    }

    return TRUE;
}

/*
 * Device del raton fisico: se recorre la lista de la clase y se elige el que
 * tiene extension y un HidClass por debajo en la pila (HID par).
 */

#define VMSD_MOUSE_STACK_DEPTH 8

static BOOLEAN
VmsdIsHidDriver(
    _In_ PDEVICE_OBJECT DeviceObject
    )
{
    UNICODE_STRING hidName;
    PDRIVER_OBJECT driver;

    driver = DeviceObject->DriverObject;
    if (driver == NULL || driver->DriverName.Buffer == NULL) {
        return FALSE;
    }

    RtlInitUnicodeString(&hidName, L"\\Driver\\HidClass");

    return RtlEqualUnicodeString(&driver->DriverName, &hidName, TRUE);
}

static BOOLEAN
VmsdHasHidBelow(
    _In_ PDEVICE_OBJECT DeviceObject
    )
{
    PDEVICE_OBJECT current;
    PDEVICE_OBJECT lower;
    ULONG depth;

    current = DeviceObject;

    for (depth = 0; depth < VMSD_MOUSE_STACK_DEPTH; depth++) {
        lower = IoGetLowerDeviceObject(current);
        if (lower == NULL) {
            break;
        }

        if (VmsdIsHidDriver(lower)) {
            ObDereferenceObject(lower);
            if (current != DeviceObject) {
                ObDereferenceObject(current);
            }
            return TRUE;
        }

        if (current != DeviceObject) {
            ObDereferenceObject(current);
        }

        current = lower;
    }

    if (current != DeviceObject) {
        ObDereferenceObject(current);
    }

    return FALSE;
}

static PDEVICE_OBJECT
VmsdFindPhysicalMouse(VOID)
{
    PDEVICE_OBJECT device;
    PDEVICE_OBJECT fallback = NULL;

    if (g_MouclassDriver == NULL) {
        return NULL;
    }

    for (device = g_MouclassDriver->DeviceObject;
         device != NULL;
         device = device->NextDevice) {
        if (device->DeviceExtension == NULL) {
            continue;
        }

        if (VmsdHasHidBelow(device)) {
            return device;
        }

        if (fallback == NULL) {
            fallback = device;
        }
    }

    return fallback;
}

static NTSTATUS
VmsdMouclassInitialize(VOID)
{
    NTSTATUS status;
    UNICODE_STRING driverName;
    UNICODE_STRING deviceName;
    PDRIVER_OBJECT driverObject = NULL;
    PFILE_OBJECT fileObject = NULL;
    PDEVICE_OBJECT deviceObject = NULL;
    PVOID imageBase;
    ULONG imageSize;
    PVOID callback;
    PVOID *slot;
    PVOID extensionCallback = NULL;
    PVOID exportCallback;

    RtlInitUnicodeString(&driverName, L"\\Driver\\Mouclass");
    status = ObReferenceObjectByName(
        &driverName,
        OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
        NULL,
        0,
        *IoDriverObjectType,
        KernelMode,
        NULL,
        (PVOID *)&driverObject
        );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    imageBase = driverObject->DriverStart;
    imageSize = driverObject->DriverSize;

    RtlInitUnicodeString(&deviceName, L"\\Device\\PointerClass0");
    status = IoGetDeviceObjectPointer(
        &deviceName,
        FILE_READ_ATTRIBUTES,
        &fileObject,
        &deviceObject
        );
    if (!NT_SUCCESS(status)) {
        ObDereferenceObject(driverObject);
        return status;
    }

    if (deviceObject->DriverObject != driverObject) {
        ObDereferenceObject(fileObject);
        ObDereferenceObject(driverObject);
        return STATUS_OBJECT_TYPE_MISMATCH;
    }

    /* Extension primero; el export queda de fallback. */
    slot = VmsdFindCallbackSlot(
        deviceObject,
        imageBase,
        imageSize,
        &extensionCallback
        );

    if (slot == NULL) {
        PDEVICE_OBJECT lowerDevice;

        lowerDevice = IoGetLowerDeviceObject(deviceObject);
        if (lowerDevice != NULL) {
            slot = VmsdFindCallbackSlot(
                lowerDevice,
                imageBase,
                imageSize,
                &extensionCallback
                );
            ObDereferenceObject(lowerDevice);
        }
    }

    exportCallback = VmsdFindExport(
        imageBase,
        imageSize,
        "MouseClassServiceCallback"
        );
    if (exportCallback != NULL) {
        exportCallback = VmsdFollowThunks(
            exportCallback,
            imageBase,
            imageSize
            );
    }

    callback = (extensionCallback != NULL) ? extensionCallback : exportCallback;

    if (callback == NULL ||
        (ULONG_PTR)callback < (ULONG_PTR)MmSystemRangeStart) {
        ObDereferenceObject(fileObject);
        ObDereferenceObject(driverObject);
        return STATUS_NOT_FOUND;
    }

    g_MouclassDriver = driverObject;
    g_MouseClassFileObject = fileObject;
    g_MouseClassDevice = VmsdFindPhysicalMouse();
    if (g_MouseClassDevice == NULL) {
        g_MouseClassDevice = deviceObject;
    } else if (g_MouseClassDevice != deviceObject) {
        ObReferenceObject(g_MouseClassDevice);
        g_MouseDeviceReferenced = TRUE;
    }
    g_MouseClassServiceCallback = callback;
    g_MouseServiceSlot = slot;
    g_MouseServiceExport = exportCallback;

    (VOID)VmsdMouseHookInstall();

#if DBG
    DbgPrint(
        "VMSD: mouclass=%p callback=%p\n",
        driverObject,
        callback
        );
#endif

    return STATUS_SUCCESS;
}

static VOID
VmsdMouclassUninitialize(VOID)
{
    VmsdMouseHookUninstall();

    if (g_MouseDeviceReferenced && g_MouseClassDevice != NULL) {
        ObDereferenceObject(g_MouseClassDevice);
        g_MouseDeviceReferenced = FALSE;
    }

    g_MouseClassServiceCallback = NULL;
    g_MouseServiceSlot = NULL;
    g_MouseServiceExport = NULL;
    g_MouseClassDevice = NULL;

    if (g_MouseClassFileObject != NULL) {
        ObDereferenceObject(g_MouseClassFileObject);
        g_MouseClassFileObject = NULL;
    }

    if (g_MouclassDriver != NULL) {
        ObDereferenceObject(g_MouclassDriver);
        g_MouclassDriver = NULL;
    }
}

static VOID
VmsdUnload(
    _In_ PDRIVER_OBJECT DriverObject
    )
{
    UNREFERENCED_PARAMETER(DriverObject);

    VmsdMouseTimerStop();
    KeFlushQueuedDpcs();
    VmsdMouseQueueDrain();

    VmsdMouclassUninitialize();

    VmsdProcessCacheUninitialize();
    ExDeleteNPagedLookasideList(&g_MdlLookaside);

    if (g_DeviceObject != NULL) {
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = NULL;
    }
}

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    WCHAR deviceNameBuffer[VMSD_DEVICE_NAME_CCH];
    UNICODE_STRING deviceName;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(RegistryPath);

    g_SessionFunction = VmsdGenerateSessionFunction();

    status = VmsdBuildDeviceName(
        DriverObject,
        &deviceName,
        deviceNameBuffer
        );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = IoCreateDevice(
        DriverObject,
        0,
        &deviceName,
        FILE_DEVICE_UNKNOWN,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &g_DeviceObject
        );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    g_DeviceObject->Flags |= DO_BUFFERED_IO;
    g_DeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

    DriverObject->MajorFunction[IRP_MJ_CREATE] = VmsdDispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = VmsdDispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] =
        VmsdDispatchDeviceControl;
    DriverObject->DriverUnload = VmsdUnload;

    VmsdMouseQueueInitialize();
    VmsdMouseTimerInitialize();

    VmsdProcessCacheInitialize();
    ExInitializeNPagedLookasideList(
        &g_MdlLookaside,
        NULL,
        NULL,
        0,
        VMSD_MDL_BLOCK_SIZE,
        VMSD_MDL_TAG,
        0
        );
    VmsdLandingInitialize(&g_Landing);
    (VOID)VmsdMouclassInitialize();

    return STATUS_SUCCESS;
}
