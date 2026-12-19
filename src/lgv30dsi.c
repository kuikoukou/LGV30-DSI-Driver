/*
 * lgv30dsi.sys -- LG V30 (joan / MSM8998) DSI backlight helper
 *
 * v2: configurable MMIO base + block read, so we can fingerprint the MDSS
 *     region (MDSS top / MDP / DSI0 / DSI1) before touching anything.
 *
 * Register map and DMA packet layout come from the LineageOS msm8998 kernel:
 *   drivers/gpu/drm/msm/dsi/dsi.xml.h
 *   drivers/gpu/drm/msm/dsi/dsi_host.c  (dsi_cmd_dma_add, cmd_xfer_commit)
 */

#include <ntddk.h>

#define DSI_DEFAULT_PHYS    0x0C994000UL
#define MMIO_WINDOW         0x1000
#define MMIO_MAX_WINDOW     0x10000

#define R_DSI_CTRL          0x000
#define R_DSI_STATUS0       0x004
#define R_DSI_FIFO_STATUS   0x008
#define R_DSI_CMD_DMA_CTRL  0x038
#define R_DSI_DMA_BASE      0x044
#define R_DSI_DMA_LEN       0x048
#define R_DSI_TRIG_DMA      0x08C
#define R_DSI_CLK_CTRL      0x118
#define R_DSI_VERSION       0x1F0

#define DSI_STATUS_BUSY     0x00000007UL

#define LGV_DEVICE_NAME     L"\\Device\\Lgv30Dsi"
#define LGV_SYMLINK_NAME    L"\\DosDevices\\Lgv30Dsi"

#define LGV_MAGIC_SEND      0x4231314BUL

#define IOCTL_LGV_PROBE     CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_LGV_SETBASE   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_LGV_READBLK   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_LGV_SEND      CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_LGV_WRITEREG  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_LGV_VER       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x80F, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define LGV_DRV_VERSION     0x00040000UL

typedef struct _LGV_WRITEREG {
    ULONG Offset;
    ULONG Value;
    ULONG ReadBack;
} LGV_WRITEREG;

typedef struct _LGV_PROBE {
    ULONG Version;
    ULONG Ctrl;
    ULONG Status0;
    ULONG FifoStatus;
    ULONG CmdDmaCtrl;
    ULONG DmaBase;
    ULONG DmaLen;
    ULONG TrigDma;
    ULONG ClkCtrl;
    ULONG PhysBase;
} LGV_PROBE;

typedef struct _LGV_SETBASE {
    ULONG PhysBase;
    ULONG WindowSize;
    ULONG Applied;
    ULONG Mapped;
} LGV_SETBASE;

typedef struct _LGV_READBLK {
    ULONG Offset;
    ULONG Count;        /* number of 32-bit words, max 1024 */
    ULONG Data[1];      /* out */
} LGV_READBLK;

typedef struct _LGV_SEND {
    ULONG Magic;
    ULONG Brightness;
    ULONG Level;
    ULONG Phys;
    ULONG Length;
    ULONG StatusBefore;
    ULONG StatusAfter;
    ULONG IdleWaitedUs;
} LGV_SEND;

static PVOID   g_Base = NULL;
static ULONG   g_PhysBase = DSI_DEFAULT_PHYS;
static ULONG   g_Window = MMIO_WINDOW;
static PDEVICE_OBJECT g_DeviceObject = NULL;

static ULONG RegRead(ULONG off)
{
    return READ_REGISTER_ULONG((PULONG)((PUCHAR)g_Base + off));
}

static void RegWrite(ULONG off, ULONG val)
{
    WRITE_REGISTER_ULONG((PULONG)((PUCHAR)g_Base + off), val);
}

static VOID UnmapWindow(VOID)
{
    if (g_Base != NULL) {
        MmUnmapIoSpace(g_Base, g_Window);
        g_Base = NULL;
    }
}

static NTSTATUS MapWindow(ULONG physBase)
{
    PHYSICAL_ADDRESS pa;

    if (physBase == 0 || (physBase & 0xFFF) != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    UnmapWindow();

    g_PhysBase = physBase;
    g_Window = MMIO_WINDOW;
    pa.QuadPart = (LONGLONG)physBase;
    g_Base = MmMapIoSpaceEx(pa, g_Window, PAGE_READWRITE | PAGE_NOCACHE);
    if (g_Base == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

static BOOLEAN WaitIdle(ULONG timeoutUs, PULONG lastStatus, PULONG waitedUs)
{
    ULONG elapsed = 0;
    ULONG st;

    for (;;) {
        st = RegRead(R_DSI_STATUS0);
        if ((st & DSI_STATUS_BUSY) == 0) {
            break;
        }
        if (elapsed >= timeoutUs) {
            break;
        }
        KeStallExecutionProcessor(50);
        elapsed += 50;
    }
    if (lastStatus) *lastStatus = st;
    if (waitedUs)  *waitedUs = elapsed;
    return ((st & DSI_STATUS_BUSY) == 0);
}

static NTSTATUS DoSetBase(LGV_SETBASE *io)
{
    NTSTATUS st;

    if (io->PhysBase == 0) {
        UnmapWindow();
        io->Applied = 0;
        io->Mapped = 0;
        return STATUS_SUCCESS;
    }

    st = MapWindow(io->PhysBase);
    io->Applied = g_PhysBase;
    io->Mapped = (g_Base != NULL) ? 1 : 0;
    io->WindowSize = g_Window;
    return st;
}

static NTSTATUS DoReadBlk(LGV_READBLK *io, ULONG outLen)
{
    ULONG i;
    ULONG need;

    if (g_Base == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (io->Count == 0 || io->Count > 1024) {
        return STATUS_INVALID_PARAMETER;
    }
    need = 8 + io->Count * 4;
    if (outLen < need) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (io->Offset + io->Count * 4 > g_Window) {
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < io->Count; i++) {
        io->Data[i] = RegRead(io->Offset + i * 4);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DoProbe(LGV_PROBE *out)
{
    if (g_Base == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    RtlZeroMemory(out, sizeof(*out));
    out->Version     = RegRead(R_DSI_VERSION);
    out->Ctrl        = RegRead(R_DSI_CTRL);
    out->Status0     = RegRead(R_DSI_STATUS0);
    out->FifoStatus  = RegRead(R_DSI_FIFO_STATUS);
    out->CmdDmaCtrl  = RegRead(R_DSI_CMD_DMA_CTRL);
    out->DmaBase     = RegRead(R_DSI_DMA_BASE);
    out->DmaLen      = RegRead(R_DSI_DMA_LEN);
    out->TrigDma     = RegRead(R_DSI_TRIG_DMA);
    out->ClkCtrl     = RegRead(R_DSI_CLK_CTRL);
    out->PhysBase    = g_PhysBase;
    return STATUS_SUCCESS;
}

static NTSTATUS DoSend(LGV_SEND *io)
{
    PHYSICAL_ADDRESS low, high, bound, pa;
    PUCHAR buf = NULL;
    ULONG level;
    ULONG len = 8;
    ULONG stBefore = 0, stAfter = 0, waited = 0;

    if (io->Magic != LGV_MAGIC_SEND) {
        return STATUS_INVALID_PARAMETER;
    }
    if (g_Base == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (io->Brightness > 100) io->Brightness = 100;
    level = (io->Brightness * 1023UL) / 100UL;
    io->Level = level;

    low.QuadPart   = 0;
    high.QuadPart  = 0x7FFFF;   /* DSI DMA_BASE 只有 19 位，必须落在低 512KB */
    bound.QuadPart = 0;

    buf = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(256, low, high, bound, MmNonCached);
    if (buf == NULL) {
        io->StatusBefore = 0xDEAD0001;   /* 低端内存分配失败 */
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    buf[0] = 0x39;
    buf[1] = 0x02;
    buf[2] = 0x00;
    buf[3] = 0xC0;
    buf[4] = 0x51;
    buf[5] = (UCHAR)(level & 0xFF);
    buf[6] = (UCHAR)((level >> 8) & 0x03);
    buf[7] = 0xFF;
    KeMemoryBarrier();

    pa = MmGetPhysicalAddress(buf);
    io->Phys = (ULONG)pa.LowPart;
    io->Length = len;

    if (pa.HighPart != 0 || pa.LowPart > 0x7FFFF) {
        MmFreeContiguousMemory(buf);
        io->StatusBefore = 0xDEAD0002;
        return STATUS_UNSUCCESSFUL;
    }

    if (!WaitIdle(100000, &stBefore, &waited)) {
        io->StatusBefore = stBefore;
        io->IdleWaitedUs = waited;
        MmFreeContiguousMemory(buf);
        return STATUS_DEVICE_BUSY;
    }
    io->StatusBefore = stBefore;
    io->IdleWaitedUs = waited;

    /* 与 Linux msm_dsi_host_cmd_tx 一致：先配置 CMD_DMA_CTRL */
    {
        ULONG ctl = RegRead(R_DSI_CMD_DMA_CTRL);
        RegWrite(R_DSI_CMD_DMA_CTRL, ctl | 0x10000000UL | 0x04000000UL);
    }

    RegWrite(R_DSI_DMA_BASE, (ULONG)pa.LowPart);
    RegWrite(R_DSI_DMA_LEN, len);
    KeMemoryBarrier();
    RegWrite(R_DSI_TRIG_DMA, 1);

    (void)WaitIdle(100000, &stAfter, NULL);
    io->StatusAfter = stAfter;

    KeStallExecutionProcessor(2000);
    MmFreeContiguousMemory(buf);
    return STATUS_SUCCESS;
}

static NTSTATUS DispatchCreateClose(PDEVICE_OBJECT devObj, PIRP irp)
{
    UNREFERENCED_PARAMETER(devObj);
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS DispatchDeviceControl(PDEVICE_OBJECT devObj, PIRP irp)
{
    PIO_STACK_LOCATION stack;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG code, inLen, outLen;
    PVOID buffer;

    UNREFERENCED_PARAMETER(devObj);

    stack  = IoGetCurrentIrpStackLocation(irp);
    code   = stack->Parameters.DeviceIoControl.IoControlCode;
    inLen  = stack->Parameters.DeviceIoControl.InputBufferLength;
    outLen = stack->Parameters.DeviceIoControl.OutputBufferLength;
    buffer = irp->AssociatedIrp.SystemBuffer;
    irp->IoStatus.Information = 0;

    if (buffer == NULL) {
        irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
        IoCompleteRequest(irp, IO_NO_INCREMENT);
        return STATUS_INVALID_PARAMETER;
    }

    switch (code) {
    case IOCTL_LGV_PROBE:
        if (outLen >= sizeof(LGV_PROBE)) {
            status = DoProbe((LGV_PROBE *)buffer);
            if (NT_SUCCESS(status)) irp->IoStatus.Information = sizeof(LGV_PROBE);
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
        break;

    case IOCTL_LGV_SETBASE:
        if (inLen >= sizeof(LGV_SETBASE) && outLen >= sizeof(LGV_SETBASE)) {
            status = DoSetBase((LGV_SETBASE *)buffer);
            if (NT_SUCCESS(status)) irp->IoStatus.Information = sizeof(LGV_SETBASE);
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
        break;

    case IOCTL_LGV_READBLK:
        if (inLen >= 8 && outLen >= 12) {
            status = DoReadBlk((LGV_READBLK *)buffer, outLen);
            if (NT_SUCCESS(status)) {
                irp->IoStatus.Information = 8 + ((LGV_READBLK *)buffer)->Count * 4;
            }
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
        break;

    case IOCTL_LGV_SEND:
        if (inLen >= sizeof(LGV_SEND) && outLen >= sizeof(LGV_SEND)) {
            status = DoSend((LGV_SEND *)buffer);
            if (NT_SUCCESS(status)) irp->IoStatus.Information = sizeof(LGV_SEND);
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
        break;

    case IOCTL_LGV_WRITEREG:
        if (inLen >= 8 && outLen >= sizeof(LGV_WRITEREG)) {
            LGV_WRITEREG *wr = (LGV_WRITEREG *)buffer;
            volatile ULONG *reg;
            if (g_Base == NULL) {
                status = STATUS_INVALID_DEVICE_STATE;
            } else if (wr->Offset >= (ULONG)g_Window || (wr->Offset & 3)) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                reg = (volatile ULONG *)((PUCHAR)g_Base + wr->Offset);
                *reg = wr->Value;
                KeMemoryBarrier();
                KeStallExecutionProcessor(20);
                wr->ReadBack = *reg;
                irp->IoStatus.Information = sizeof(LGV_WRITEREG);
                status = STATUS_SUCCESS;
            }
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
        break;

    case IOCTL_LGV_VER:
        if (outLen >= 4) {
            *(ULONG *)buffer = LGV_DRV_VERSION;
            irp->IoStatus.Information = 4;
            status = STATUS_SUCCESS;
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
        break;

    default:
        break;
    }

    irp->IoStatus.Status = status;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static VOID DriverUnload(PDRIVER_OBJECT drvObj)
{
    UNICODE_STRING symlink;

    UNREFERENCED_PARAMETER(drvObj);

    UnmapWindow();

    RtlInitUnicodeString(&symlink, LGV_SYMLINK_NAME);
    IoDeleteSymbolicLink(&symlink);

    if (g_DeviceObject) {
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = NULL;
    }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drvObj, PUNICODE_STRING registryPath)
{
    NTSTATUS status;
    UNICODE_STRING devName;
    UNICODE_STRING symlink;
    PDEVICE_OBJECT devObj = NULL;

    UNREFERENCED_PARAMETER(registryPath);

    drvObj->DriverUnload = DriverUnload;
    drvObj->MajorFunction[IRP_MJ_CREATE]         = DispatchCreateClose;
    drvObj->MajorFunction[IRP_MJ_CLOSE]          = DispatchCreateClose;
    drvObj->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchDeviceControl;

    RtlInitUnicodeString(&devName, LGV_DEVICE_NAME);
    status = IoCreateDevice(drvObj, 0, &devName,
                            FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN,
                            FALSE, &devObj);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlInitUnicodeString(&symlink, LGV_SYMLINK_NAME);
    status = IoCreateSymbolicLink(&symlink, &devName);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(devObj);
        return status;
    }

    devObj->Flags &= ~DO_DEVICE_INITIALIZING;
    g_DeviceObject = devObj;
    return STATUS_SUCCESS;
}
