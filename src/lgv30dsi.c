/*
 * lgv30dsi.sys -- LG V30 (joan / MSM8998) DSI backlight helper, stage 1 probe
 *
 * Legacy WDM driver (no KMDF, no INF).
 * Step 1: read-only access to the DSI0 controller registers so we can verify
 *         the base address and that the controller is alive.
 * Step 2 (IOCTL_SEND, gated by magic value): push a DCS 0x51 long-write
 *         packet through the DSI CMD DMA path.
 *
 * Register map / packet layout taken from the LineageOS msm8998 kernel
 * (drivers/gpu/drm/msm/dsi): dsi.xml.h + dsi_host.c (dsi_cmd_dma_add,
 * msm_dsi_host_cmd_xfer_commit).
 */

#include <ntddk.h>

#define DSI_PHYS_BASE       0x0C994000UL   /* MDSS 0x0C900000 + DSI0 offset 0x94000 */
#define DSI_MAP_SIZE        0x1000

#define R_DSI_CTRL          0x000
#define R_DSI_STATUS0       0x004
#define R_DSI_FIFO_STATUS   0x008
#define R_DSI_CMD_DMA_CTRL  0x038
#define R_DSI_DMA_BASE      0x044
#define R_DSI_DMA_LEN       0x048
#define R_DSI_TRIG_DMA      0x08C
#define R_DSI_CLK_CTRL      0x118
#define R_DSI_VERSION       0x1F0

#define DSI_STATUS_BUSY     0x00000007UL   /* engine | dma | mdp */

#define LGV_DEVICE_NAME     L"\\Device\\Lgv30Dsi"
#define LGV_SYMLINK_NAME    L"\\DosDevices\\Lgv30Dsi"

#define LGV_MAGIC_SEND      0x4231314BUL   /* 'K11B' */

#define IOCTL_LGV_PROBE     CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_LGV_READREG   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_LGV_SEND      CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)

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

typedef struct _LGV_READREG {
    ULONG Offset;
    ULONG Value;
} LGV_READREG;

typedef struct _LGV_SEND {
    ULONG Magic;
    ULONG Brightness;     /* 0..100 in, clamped */
    ULONG Level;          /* 0..1023 out */
    ULONG Phys;
    ULONG Length;
    ULONG StatusBefore;
    ULONG StatusAfter;
    ULONG IdleWaitedUs;
} LGV_SEND;

static PVOID   g_Base = NULL;
static BOOLEAN g_Mapped = FALSE;
static PDEVICE_OBJECT g_DeviceObject = NULL;

static ULONG RegRead(ULONG off)
{
    return READ_REGISTER_ULONG((PULONG)((PUCHAR)g_Base + off));
}

static void RegWrite(ULONG off, ULONG val)
{
    WRITE_REGISTER_ULONG((PULONG)((PUCHAR)g_Base + off), val);
}

static NTSTATUS EnsureMapped(void)
{
    PHYSICAL_ADDRESS pa;

    if (g_Mapped) {
        return STATUS_SUCCESS;
    }

    pa.QuadPart = (LONGLONG)DSI_PHYS_BASE;
    g_Base = MmMapIoSpaceEx(pa, DSI_MAP_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (g_Base == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    g_Mapped = TRUE;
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

static NTSTATUS DoProbe(LGV_PROBE *out)
{
    NTSTATUS st = EnsureMapped();

    if (!NT_SUCCESS(st)) {
        return st;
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
    out->PhysBase    = DSI_PHYS_BASE;
    return STATUS_SUCCESS;
}

static NTSTATUS DoSend(LGV_SEND *io)
{
    PHYSICAL_ADDRESS low, high, bound, pa;
    PUCHAR buf = NULL;
    ULONG level;
    ULONG len = 8;
    ULONG stBefore = 0, stAfter = 0, waited = 0;
    BOOLEAN idle;
    NTSTATUS status = STATUS_SUCCESS;

    if (io->Magic != LGV_MAGIC_SEND) {
        return STATUS_INVALID_PARAMETER;
    }
    status = EnsureMapped();
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (io->Brightness > 100) io->Brightness = 100;
    level = (io->Brightness * 1023UL) / 100UL;
    io->Level = level;

    low.QuadPart   = 0;
    high.QuadPart  = 0xFFFFFFFFLL;   /* DSI_DMA_BASE is 32-bit */
    bound.QuadPart = 0;

    buf = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(256, low, high, bound, MmNonCached);
    if (buf == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* MSM command format: DT, WC low, WC high, flags(last|long), payload... */
    buf[0] = 0x39;                       /* DCS long write */
    buf[1] = 0x02;                       /* word count = 2 */
    buf[2] = 0x00;
    buf[3] = 0xC0;                       /* last packet | long packet */
    buf[4] = 0x51;                       /* DCS set display brightness */
    buf[5] = (UCHAR)(level & 0xFF);
    buf[6] = (UCHAR)((level >> 8) & 0x03);
    buf[7] = 0xFF;                       /* pad */
    KeMemoryBarrier();

    pa = MmGetPhysicalAddress(buf);
    io->Phys = (ULONG)pa.LowPart;
    io->Length = len;

    if (pa.HighPart != 0) {
        MmFreeContiguousMemory(buf);
        return STATUS_UNSUCCESSFUL;
    }

    idle = WaitIdle(200000, &stBefore, &waited);
    io->StatusBefore = stBefore;
    io->IdleWaitedUs = waited;
    if (!idle) {
        MmFreeContiguousMemory(buf);
        return STATUS_DEVICE_BUSY;
    }

    RegWrite(R_DSI_DMA_BASE, (ULONG)pa.LowPart);
    RegWrite(R_DSI_DMA_LEN, len);
    KeMemoryBarrier();
    RegWrite(R_DSI_TRIG_DMA, 1);

    (void)WaitIdle(200000, &stAfter, NULL);
    io->StatusAfter = stAfter;

    KeStallExecutionProcessor(2000);      /* let the DMA drain before freeing */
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
    ULONG code;
    ULONG inLen;
    ULONG outLen;
    PVOID buffer;

    UNREFERENCED_PARAMETER(devObj);

    stack   = IoGetCurrentIrpStackLocation(irp);
    code    = stack->Parameters.DeviceIoControl.IoControlCode;
    inLen   = stack->Parameters.DeviceIoControl.InputBufferLength;
    outLen  = stack->Parameters.DeviceIoControl.OutputBufferLength;
    buffer  = irp->AssociatedIrp.SystemBuffer;
    irp->IoStatus.Information = 0;

    switch (code) {
    case IOCTL_LGV_PROBE:
        if (buffer != NULL && outLen >= sizeof(LGV_PROBE)) {
            status = DoProbe((LGV_PROBE *)buffer);
            if (NT_SUCCESS(status)) {
                irp->IoStatus.Information = sizeof(LGV_PROBE);
            }
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
        break;

    case IOCTL_LGV_READREG:
        if (buffer != NULL && inLen >= sizeof(LGV_READREG) && outLen >= sizeof(LGV_READREG)) {
            LGV_READREG *rr = (LGV_READREG *)buffer;
            status = EnsureMapped();
            if (NT_SUCCESS(status) && rr->Offset <= (DSI_MAP_SIZE - 4)) {
                rr->Value = RegRead(rr->Offset);
                irp->IoStatus.Information = sizeof(LGV_READREG);
            } else if (NT_SUCCESS(status)) {
                status = STATUS_INVALID_PARAMETER;
            }
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
        break;

    case IOCTL_LGV_SEND:
        if (buffer != NULL && inLen >= sizeof(LGV_SEND) && outLen >= sizeof(LGV_SEND)) {
            status = DoSend((LGV_SEND *)buffer);
            if (NT_SUCCESS(status)) {
                irp->IoStatus.Information = sizeof(LGV_SEND);
            }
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

    if (g_Mapped && g_Base) {
        MmUnmapIoSpace(g_Base, DSI_MAP_SIZE);
        g_Base = NULL;
        g_Mapped = FALSE;
    }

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
