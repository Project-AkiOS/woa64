/*
 * Woa64AndroidVol: Android's partitions on the Pixel 8a (akita) as read-only disks of Windows, for the read-only file
 * system drivers (Woa64Ext4, Woa64F2fs) to mount. A system-start service, no PnP device.
 *
 * At start it loads the two file system drivers (so both are registered before any of its disks can be opened: a disk
 * opened first would be taken by RAW), then finds the disk that holds Android's GPT partitions (on this phone the UFS
 * unit Windows runs from) and makes one disk device for each partition of a list -- persist, efs, efs_backup,
 * modem_userdata, metadata (f2fs), modem_a, modem_b (ext4) -- and one for each logical partition in Android's
 * "super" (system_a, vendor_a, product_a, ...: the liblp metadata, slot 0, linear extents on super only). Each is
 *
 *     \Device\Woa64Android_<name>, with the link \DosDevices\Android_<name>
 *
 * so a path such as \??\Android_vendor_a\firmware\mali_csffw-r54p2.bin (\\?\Android_vendor_a\... in Win32) reads a
 * file of Android's vendor partition. Reads are passed to the disk below at the partition's offset (split where a
 * logical partition's extents end); every write is refused (STATUS_MEDIA_WRITE_PROTECTED), so nothing of Android's is
 * ever changed through these disks.
 *
 * Access: the partitions with this phone's own data (persist, efs, efs_backup, modem_userdata, metadata) are for
 * SYSTEM and administrators only; the rest (Android's images and the modem's firmware) are readable by everyone. The
 * disk devices are FILE_DEVICE_SECURE_OPEN, so the same holds for every file on them. userdata is not made a disk:
 * it is encrypted below its file system.
 *
 * Parameters\MonitorTrace = 1: what it found is traced to the EL2 bring-up monitor (HVC #0x415A). Never set it
 * without that monitor. Parameters\SelfTest = 1 (testing): once the disks are made, the file system drivers are tried
 * the way other drivers and programs use them (SelfTest below; traces VT..), read only.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <ntifs.h>
#include <ntdddisk.h>
#include <mountdev.h>
#include <wdmsec.h>

#define AV_TAG                  'vA46'
#define DISKS_MOST              16u
#define LAYOUT_ENTRIES          128u
#define BOUNCE_BYTES            0x10000u
#define LP_GEOMETRY_AT          0x1000u
#define LP_GEOMETRY_MAGIC       0x616c4467u
#define LP_HEADER_MAGIC         0x414c5030u
#define LP_METADATA_AT          0x3000u
#define LP_METADATA_MOST        0x40000u
#define LP_PART_ENTRY           52u
#define LP_EXTENT_ENTRY         24u
#define RUNS_MOST               32u
#define VOLS_MOST               48u
#define NAME_MOST               36u
#define SCAN_TRIES              120u        /* every 500 ms: a minute for the disk to come */

/* {6c1e4f0a-2b7d-4c39-9a51-8e0d3f6b72c4}: the class of these disk devices (IoCreateDeviceSecure wants one) */
static const GUID gClass = { 0x6c1e4f0a, 0x2b7d, 0x4c39, { 0x9a, 0x51, 0x8e, 0x0d, 0x3f, 0x6b, 0x72, 0xc4 } };

typedef struct _RUN {
    ULONG64 PartStart, Disk, Bytes;
} RUN;

typedef struct _VOL {
    ULONG64 Bytes;
    ULONG   RunCount;
    RUN     Runs[RUNS_MOST];
    UNICODE_STRING DeviceName;
    WCHAR   DeviceBuffer[64];
} VOL;

static PDRIVER_OBJECT gDriver;
static PDEVICE_OBJECT gLower;               /* the whole disk (its stack's top) */
static PFILE_OBJECT gLowerFile;
static ULONG gSector = 4096, gVolCount;
static HANDLE gDisk;                        /* (for the scan only) */
static UCHAR *gBounce;

/* the partitions of the GPT made disks, and whether everyone may read them */
static const struct {
    PCWSTR Name;
    BOOLEAN Open;
} gGptParts[] = {
    { L"persist", FALSE }, { L"efs", FALSE }, { L"efs_backup", FALSE }, { L"modem_userdata", FALSE },
    { L"metadata", FALSE }, { L"modem_a", TRUE }, { L"modem_b", TRUE },
};

extern void Woa64AndroidVolHvcTrace(ULONG Tag, ULONG64 A, ULONG64 B);
static BOOLEAN gTrace;
static LONG gTraceLeft = 64;
static BOOLEAN gSelfTest;
#define TAG4(s) ((ULONG)(s)[0] | ((ULONG)(s)[1] << 8) | ((ULONG)(s)[2] << 16) | ((ULONG)(s)[3] << 24))
#define TRACE(t, a, b) do { if (gTrace && InterlockedDecrement(&gTraceLeft) >= 0) \
                                Woa64AndroidVolHvcTrace(TAG4(t), (ULONG64)(a), (ULONG64)(b)); } while (0)
#define PACK(hi, lo) (((ULONG64)(ULONG)(hi) << 32) | (ULONG)(lo))

static ULONG Le32(const UCHAR *P)
{
    return (ULONG)P[0] | ((ULONG)P[1] << 8) | ((ULONG)P[2] << 16) | ((ULONG)P[3] << 24);
}

static ULONG64 Le64(const UCHAR *P)
{
    return (ULONG64)Le32(P) | ((ULONG64)Le32(P + 4) << 32);
}

/* ---- the disks ---- */

static NTSTATUS Complete(PIRP Irp, NTSTATUS Status, ULONG_PTR Information)
{
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = Information;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
}

static IO_COMPLETION_ROUTINE PieceDone;
static NTSTATUS PieceDone(PDEVICE_OBJECT Dev, PIRP Piece, PVOID Context)
{
    PIRP Master = (PIRP)Context;

    UNREFERENCED_PARAMETER(Dev);
    if (!NT_SUCCESS(Piece->IoStatus.Status)) {
        Master->IoStatus.Status = Piece->IoStatus.Status;
        Master->IoStatus.Information = 0;
    }
    return STATUS_SUCCESS;                  /* the I/O manager frees the piece (and its MDL), then the master */
}

static NTSTATUS VolRead(VOL *V, PIRP Irp, PIO_STACK_LOCATION Sp)
{
    LONGLONG Off = Sp->Parameters.Read.ByteOffset.QuadPart;
    ULONG Length = Sp->Parameters.Read.Length, r, Pieces = 0;
    ULONG64 At, Left;
    UCHAR *Va;

    if (Off < 0 || ((ULONG64)Off & (gSector - 1)) != 0 || (Length & (gSector - 1)) != 0 ||
        (ULONG64)Off > V->Bytes || Length > V->Bytes - (ULONG64)Off) {
        return Complete(Irp, STATUS_INVALID_PARAMETER, 0);
    }
    if (Length == 0) {
        return Complete(Irp, STATUS_SUCCESS, 0);
    }
    if (Irp->MdlAddress == NULL) {
        return Complete(Irp, STATUS_INVALID_PARAMETER, 0);
    }
    for (r = 0; r < V->RunCount; r++) {
        if ((ULONG64)Off >= V->Runs[r].PartStart && (ULONG64)Off - V->Runs[r].PartStart < V->Runs[r].Bytes) {
            break;
        }
    }
    if (r == V->RunCount) {
        return Complete(Irp, STATUS_INVALID_PARAMETER, 0);
    }
    if ((ULONG64)Off + Length <= V->Runs[r].PartStart + V->Runs[r].Bytes) {
        /* within one run: the IRP itself goes down, at the disk's offset */
        PIO_STACK_LOCATION Next;

        IoCopyCurrentIrpStackLocationToNext(Irp);
        Next = IoGetNextIrpStackLocation(Irp);
        Next->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)(V->Runs[r].Disk + ((ULONG64)Off - V->Runs[r].PartStart));
        Next->FileObject = gLowerFile;
        return IoCallDriver(gLower, Irp);
    }
    /* across runs: one associated IRP for each piece, each with a part of the MDL */
    for (At = (ULONG64)Off, Left = Length; Left != 0 && r < V->RunCount; r++) {
        ULONG64 Take = min(Left, V->Runs[r].PartStart + V->Runs[r].Bytes - At);

        Pieces++;
        At += Take;
        Left -= Take;
    }
    if (Left != 0) {
        return Complete(Irp, STATUS_INVALID_PARAMETER, 0);
    }
    Irp->AssociatedIrp.IrpCount = (LONG)Pieces;
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = Length;
    IoMarkIrpPending(Irp);
    Va = (UCHAR *)MmGetMdlVirtualAddress(Irp->MdlAddress);
    for (r = 0; r < V->RunCount; r++) {
        if ((ULONG64)Off >= V->Runs[r].PartStart && (ULONG64)Off - V->Runs[r].PartStart < V->Runs[r].Bytes) {
            break;
        }
    }
    for (At = (ULONG64)Off, Left = Length; Left != 0; r++) {
        ULONG Take = (ULONG)min(Left, V->Runs[r].PartStart + V->Runs[r].Bytes - At);
        PIRP Piece = IoMakeAssociatedIrp(Irp, gLower->StackSize);
        PMDL Mdl = IoAllocateMdl(Va + (At - (ULONG64)Off), Take, FALSE, FALSE, NULL);
        PIO_STACK_LOCATION Next;

        if (Piece == NULL || Mdl == NULL) {
            /* (the ones not sent count down here: the master completes once all are accounted for) */
            if (Piece != NULL) {
                IoFreeIrp(Piece);
            }
            if (Mdl != NULL) {
                IoFreeMdl(Mdl);
            }
            Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
            Irp->IoStatus.Information = 0;
            if (InterlockedDecrement(&Irp->AssociatedIrp.IrpCount) == 0) {
                IoCompleteRequest(Irp, IO_NO_INCREMENT);
            }
        } else {
            IoBuildPartialMdl(Irp->MdlAddress, Mdl, Va + (At - (ULONG64)Off), Take);
            Piece->MdlAddress = Mdl;
            Next = IoGetNextIrpStackLocation(Piece);
            Next->MajorFunction = IRP_MJ_READ;
            Next->Parameters.Read.Length = Take;
            Next->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)(V->Runs[r].Disk + (At - V->Runs[r].PartStart));
            Next->FileObject = gLowerFile;
            IoSetCompletionRoutine(Piece, PieceDone, Irp, TRUE, TRUE, TRUE);
            (void)IoCallDriver(gLower, Piece);
        }
        At += Take;
        Left -= Take;
    }
    return STATUS_PENDING;
}

static NTSTATUS VolIoctl(VOL *V, PIRP Irp, PIO_STACK_LOCATION Sp)
{
    PVOID Out = Irp->AssociatedIrp.SystemBuffer;
    ULONG Room = Sp->Parameters.DeviceIoControl.OutputBufferLength;

    switch (Sp->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_DISK_GET_LENGTH_INFO:
        if (Room < sizeof(GET_LENGTH_INFORMATION)) {
            return Complete(Irp, STATUS_BUFFER_TOO_SMALL, 0);
        }
        ((GET_LENGTH_INFORMATION *)Out)->Length.QuadPart = (LONGLONG)V->Bytes;
        return Complete(Irp, STATUS_SUCCESS, sizeof(GET_LENGTH_INFORMATION));
    case IOCTL_DISK_GET_DRIVE_GEOMETRY:
    case IOCTL_DISK_GET_DRIVE_GEOMETRY_EX:
    {
        BOOLEAN Ex = Sp->Parameters.DeviceIoControl.IoControlCode == IOCTL_DISK_GET_DRIVE_GEOMETRY_EX;
        ULONG Need = Ex ? (ULONG)FIELD_OFFSET(DISK_GEOMETRY_EX, Data) : (ULONG)sizeof(DISK_GEOMETRY);
        DISK_GEOMETRY *G = (DISK_GEOMETRY *)Out;

        if (Room < Need) {
            return Complete(Irp, STATUS_BUFFER_TOO_SMALL, 0);
        }
        RtlZeroMemory(Out, Need);
        G->Cylinders.QuadPart = (LONGLONG)(V->Bytes / gSector);
        G->MediaType = FixedMedia;
        G->TracksPerCylinder = 1;
        G->SectorsPerTrack = 1;
        G->BytesPerSector = gSector;
        if (Ex) {
            ((DISK_GEOMETRY_EX *)Out)->DiskSize.QuadPart = (LONGLONG)V->Bytes;
        }
        return Complete(Irp, STATUS_SUCCESS, Need);
    }
    case IOCTL_DISK_GET_PARTITION_INFO_EX:
    {
        PARTITION_INFORMATION_EX *P = (PARTITION_INFORMATION_EX *)Out;

        if (Room < sizeof(*P)) {
            return Complete(Irp, STATUS_BUFFER_TOO_SMALL, 0);
        }
        RtlZeroMemory(P, sizeof(*P));
        P->PartitionStyle = PARTITION_STYLE_RAW;
        P->PartitionLength.QuadPart = (LONGLONG)V->Bytes;
        return Complete(Irp, STATUS_SUCCESS, sizeof(*P));
    }
    case IOCTL_DISK_GET_PARTITION_INFO:
    {
        PARTITION_INFORMATION *P = (PARTITION_INFORMATION *)Out;

        if (Room < sizeof(*P)) {
            return Complete(Irp, STATUS_BUFFER_TOO_SMALL, 0);
        }
        RtlZeroMemory(P, sizeof(*P));
        P->PartitionLength.QuadPart = (LONGLONG)V->Bytes;
        P->PartitionType = 0x83;            /* Linux */
        P->RecognizedPartition = TRUE;
        return Complete(Irp, STATUS_SUCCESS, sizeof(*P));
    }
    case IOCTL_DISK_IS_WRITABLE:
        return Complete(Irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
    case IOCTL_DISK_CHECK_VERIFY:
    case IOCTL_STORAGE_CHECK_VERIFY:
    case IOCTL_STORAGE_CHECK_VERIFY2:
        if (Room >= sizeof(ULONG)) {
            *(ULONG *)Out = 0;              /* the media change count */
            return Complete(Irp, STATUS_SUCCESS, sizeof(ULONG));
        }
        return Complete(Irp, STATUS_SUCCESS, 0);
    case IOCTL_DISK_MEDIA_REMOVAL:
    case IOCTL_STORAGE_MEDIA_REMOVAL:
        return Complete(Irp, STATUS_SUCCESS, 0);
    case IOCTL_MOUNTDEV_QUERY_DEVICE_NAME:
    {
        MOUNTDEV_NAME *N = (MOUNTDEV_NAME *)Out;
        ULONG Need = (ULONG)FIELD_OFFSET(MOUNTDEV_NAME, Name) + V->DeviceName.Length;

        if (Room < sizeof(MOUNTDEV_NAME)) {
            return Complete(Irp, STATUS_BUFFER_TOO_SMALL, 0);
        }
        N->NameLength = V->DeviceName.Length;
        if (Room < Need) {
            return Complete(Irp, STATUS_BUFFER_OVERFLOW, sizeof(MOUNTDEV_NAME));
        }
        RtlCopyMemory(N->Name, V->DeviceName.Buffer, V->DeviceName.Length);
        return Complete(Irp, STATUS_SUCCESS, Need);
    }
    default:
        return Complete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

static DRIVER_DISPATCH Dispatch;
static NTSTATUS Dispatch(PDEVICE_OBJECT Dev, PIRP Irp)
{
    PIO_STACK_LOCATION Sp = IoGetCurrentIrpStackLocation(Irp);
    VOL *V = (VOL *)Dev->DeviceExtension;

    switch (Sp->MajorFunction) {
    case IRP_MJ_CREATE:
    case IRP_MJ_CLEANUP:
    case IRP_MJ_CLOSE:
    case IRP_MJ_FLUSH_BUFFERS:
        return Complete(Irp, STATUS_SUCCESS, 0);
    case IRP_MJ_READ:
        return VolRead(V, Irp, Sp);
    case IRP_MJ_WRITE:
        return Complete(Irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
    case IRP_MJ_DEVICE_CONTROL:
        return VolIoctl(V, Irp, Sp);
    default:
        return Complete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

/* the disk device \Device\Woa64Android_<Name> over Runs, and its link */
static VOID VolMake(PCWSTR Name, BOOLEAN Open, const RUN *Runs, ULONG RunCount)
{
    static const UNICODE_STRING SddlOpen = RTL_CONSTANT_STRING(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;WD)");
    UNICODE_STRING Link;
    WCHAR LinkBuffer[64];
    PDEVICE_OBJECT Dev;
    VOL *V;
    NTSTATUS Status;
    ULONG i;

    if (gVolCount == VOLS_MOST || RunCount == 0 || RunCount > RUNS_MOST) {
        return;
    }
    Link.Buffer = LinkBuffer;
    Link.Length = 0;
    Link.MaximumLength = sizeof(LinkBuffer);
    {
        UNICODE_STRING DevName;
        WCHAR DevBuffer[64];

        DevName.Buffer = DevBuffer;
        DevName.Length = 0;
        DevName.MaximumLength = sizeof(DevBuffer);
        (void)RtlAppendUnicodeToString(&DevName, L"\\Device\\Woa64Android_");
        if (!NT_SUCCESS(RtlAppendUnicodeToString(&DevName, Name))) {
            return;
        }
        Status = IoCreateDeviceSecure(gDriver, sizeof(VOL), &DevName, FILE_DEVICE_DISK,
                                      FILE_DEVICE_SECURE_OPEN | FILE_READ_ONLY_DEVICE, FALSE,
                                      Open ? &SddlOpen : &SDDL_DEVOBJ_SYS_ALL_ADM_ALL, &gClass, &Dev);
        if (!NT_SUCCESS(Status)) {
            TRACE("VDVX", (ULONG)Status, gVolCount);
            return;
        }
        V = (VOL *)Dev->DeviceExtension;
        RtlZeroMemory(V, sizeof(*V));
        RtlCopyMemory(V->DeviceBuffer, DevBuffer, DevName.Length);
        V->DeviceName.Buffer = V->DeviceBuffer;
        V->DeviceName.Length = DevName.Length;
        V->DeviceName.MaximumLength = sizeof(V->DeviceBuffer);
    }
    for (i = 0; i < RunCount; i++) {
        V->Runs[i] = Runs[i];
        V->Bytes += Runs[i].Bytes;
    }
    V->RunCount = RunCount;
    Dev->StackSize = (CCHAR)(gLower->StackSize + 1);
    Dev->AlignmentRequirement = gLower->AlignmentRequirement;
    Dev->SectorSize = (USHORT)gSector;
    Dev->Flags |= DO_DIRECT_IO;
    Dev->Flags &= ~DO_DEVICE_INITIALIZING;
    (void)RtlAppendUnicodeToString(&Link, L"\\DosDevices\\Android_");
    (void)RtlAppendUnicodeToString(&Link, Name);
    (void)IoCreateSymbolicLink(&Link, &V->DeviceName);
    gVolCount++;
}

/* ---- finding Android's partitions ---- */

static BOOLEAN DiskRead(ULONG64 Offset, UCHAR *Dst, ULONG Length)
{
    while (Length != 0) {
        ULONG64 Start = Offset & ~(ULONG64)(gSector - 1);
        ULONG Within = (ULONG)(Offset - Start), Span = Within + Length, Chunk;
        IO_STATUS_BLOCK Io;
        LARGE_INTEGER At;

        if (Span > BOUNCE_BYTES) {
            Span = BOUNCE_BYTES;
        }
        Span = (Span + gSector - 1) & ~(gSector - 1);
        At.QuadPart = (LONGLONG)Start;
        if (!NT_SUCCESS(ZwReadFile(gDisk, NULL, NULL, NULL, &Io, gBounce, Span, &At, NULL)) || Io.Information != Span) {
            return FALSE;
        }
        Chunk = min(Span - Within, Length);
        RtlCopyMemory(Dst, gBounce + Within, Chunk);
        Dst += Chunk;
        Offset += Chunk;
        Length -= Chunk;
    }
    return TRUE;
}

/* every logical partition in super's metadata slot 0 with linear extents on super: a disk each. 0 or a line. */
static ULONG LpAll(ULONG64 SuperOffset, ULONG64 SuperBytes)
{
    UCHAR Geo[64], *Meta;
    ULONG MetaMost, HeaderSize, TablesSize, PartOff, PartNum, PartSize, ExtOff, ExtNum, ExtSize, i, Line = 0, Made = 0;

    if (!DiskRead(SuperOffset + LP_GEOMETRY_AT, Geo, sizeof(Geo)) || Le32(Geo) != LP_GEOMETRY_MAGIC) {
        return __LINE__;
    }
    MetaMost = Le32(Geo + 40);
    if (MetaMost < 256 || MetaMost > LP_METADATA_MOST) {
        return __LINE__;
    }
    Meta = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, MetaMost, AV_TAG);
    if (Meta == NULL) {
        return __LINE__;
    }
    if (!DiskRead(SuperOffset + LP_METADATA_AT, Meta, MetaMost) || Le32(Meta) != LP_HEADER_MAGIC) {
        Line = __LINE__;
        goto Done;
    }
    HeaderSize = Le32(Meta + 8);
    TablesSize = Le32(Meta + 44);
    PartOff = Le32(Meta + 80);
    PartNum = Le32(Meta + 84);
    PartSize = Le32(Meta + 88);
    ExtOff = Le32(Meta + 92);
    ExtNum = Le32(Meta + 96);
    ExtSize = Le32(Meta + 100);
    if (HeaderSize < 128 || HeaderSize > MetaMost || TablesSize > MetaMost - HeaderSize || PartSize < LP_PART_ENTRY ||
        ExtSize < LP_EXTENT_ENTRY || (ULONG64)PartOff + (ULONG64)PartNum * PartSize > TablesSize ||
        (ULONG64)ExtOff + (ULONG64)ExtNum * ExtSize > TablesSize) {
        Line = __LINE__;
        goto Done;
    }
    for (i = 0; i < PartNum; i++) {
        const UCHAR *P = Meta + HeaderSize + PartOff + i * PartSize;
        ULONG First = Le32(P + 40), Count = Le32(P + 44), n, k;
        WCHAR Name[NAME_MOST + 1];
        RUN Runs[RUNS_MOST];
        ULONG64 At = 0;
        BOOLEAN Good = TRUE;

        for (k = 0; k < NAME_MOST && P[k] != 0; k++) {
            UCHAR c = P[k];

            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
                Good = FALSE;
            }
            Name[k] = c;
        }
        Name[k] = 0;
        if (!Good || k == 0 || Count == 0 || Count > RUNS_MOST || (ULONG64)First + Count > ExtNum) {
            continue;                       /* (an empty slot's partition: no extents) */
        }
        for (n = 0; n < Count && Good; n++) {
            const UCHAR *E = Meta + HeaderSize + ExtOff + (First + n) * ExtSize;
            ULONG64 Sectors = Le64(E), Target = Le64(E + 12);

            if (Le32(E + 8) != 0 || Le32(E + 20) != 0 || Sectors == 0 || Target + Sectors > SuperBytes / 512 ||
                ((Target * 512) & (gSector - 1)) != 0 || ((Sectors * 512) & (gSector - 1)) != 0) {
                Good = FALSE;               /* not linear, not on super, not inside it or not whole sectors */
                break;
            }
            Runs[n].PartStart = At;
            Runs[n].Disk = SuperOffset + Target * 512;
            Runs[n].Bytes = Sectors * 512;
            At += Sectors * 512;
        }
        if (Good) {
            VolMake(Name, TRUE, Runs, Count);
            Made++;
        }
    }
    TRACE("VLPS", PartNum, Made);
Done:
    ExFreePoolWithTag(Meta, AV_TAG);
    return Line;
}

static BOOLEAN GptNameIs(const WCHAR *Name, PCWSTR Want)
{
    ULONG i;

    for (i = 0; i < 36; i++) {
        if (Name[i] != Want[i]) {
            return FALSE;
        }
        if (Want[i] == 0) {
            return TRUE;
        }
    }
    return FALSE;
}

/* one try: the disk with "super" in its GPT, and every disk of ours on it. TRUE: done (found or not to be found) */
static BOOLEAN Scan(VOID)
{
    const ULONG Bytes = (ULONG)FIELD_OFFSET(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry) +
                        LAYOUT_ENTRIES * (ULONG)sizeof(PARTITION_INFORMATION_EX);
    DRIVE_LAYOUT_INFORMATION_EX *Layout = (DRIVE_LAYOUT_INFORMATION_EX *)ExAllocatePool2 (POOL_FLAG_PAGED, Bytes, AV_TAG);
    BOOLEAN Done = FALSE;
    ULONG Disk, i, g;

    if (Layout == NULL) {
        return FALSE;
    }
    for (Disk = 0; Disk < DISKS_MOST && !Done; Disk++) {
        WCHAR Buffer[48], Digits[8];
        UNICODE_STRING Path, Number;
        OBJECT_ATTRIBUTES Oa;
        IO_STATUS_BLOCK Io;
        DISK_GEOMETRY Geometry;
        ULONG64 SuperOffset = 0, SuperBytes = 0;
        ULONG Count;

        Path.Buffer = Buffer;
        Path.Length = 0;
        Path.MaximumLength = sizeof(Buffer);
        Number.Buffer = Digits;
        Number.Length = 0;
        Number.MaximumLength = sizeof(Digits);
        (void)RtlIntegerToUnicodeString(Disk, 10, &Number);
        (void)RtlAppendUnicodeToString(&Path, L"\\Device\\Harddisk");
        (void)RtlAppendUnicodeStringToString(&Path, &Number);
        (void)RtlAppendUnicodeToString(&Path, L"\\Partition0");
        InitializeObjectAttributes(&Oa, &Path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        if (!NT_SUCCESS(ZwCreateFile(&gDisk, GENERIC_READ | SYNCHRONIZE, &Oa, &Io, NULL, 0,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                     FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0))) {
            gDisk = NULL;
            continue;
        }
        RtlZeroMemory(Layout, Bytes);
        if (!NT_SUCCESS(ZwDeviceIoControlFile(gDisk, NULL, NULL, NULL, &Io, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0,
                                              Layout, Bytes)) || Layout->PartitionStyle != PARTITION_STYLE_GPT) {
            ZwClose(gDisk);
            gDisk = NULL;
            continue;
        }
        Count = min(Layout->PartitionCount, LAYOUT_ENTRIES);
        for (i = 0; i < Count; i++) {
            if (GptNameIs(Layout->PartitionEntry[i].Gpt.Name, L"super")) {
                SuperOffset = (ULONG64)Layout->PartitionEntry[i].StartingOffset.QuadPart;
                SuperBytes = (ULONG64)Layout->PartitionEntry[i].PartitionLength.QuadPart;
            }
        }
        if (SuperBytes == 0) {
            ZwClose(gDisk);
            gDisk = NULL;
            continue;
        }
        /* Android's disk: the sector size, the disk's own device for the reads, then the disks of ours */
        if (NT_SUCCESS(ZwDeviceIoControlFile(gDisk, NULL, NULL, NULL, &Io, IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0,
                                             &Geometry, sizeof(Geometry))) &&
            Geometry.BytesPerSector >= 512 && Geometry.BytesPerSector <= 4096 &&
            (Geometry.BytesPerSector & (Geometry.BytesPerSector - 1)) == 0) {
            gSector = Geometry.BytesPerSector;
        }
        Done = TRUE;
        if (!NT_SUCCESS(IoGetDeviceObjectPointer(&Path, FILE_READ_DATA, &gLowerFile, &gLower))) {
            TRACE("VDSX", Disk, 0);
            ZwClose(gDisk);
            gDisk = NULL;
            break;
        }
        TRACE("VDSK", PACK(Disk, gSector), SuperOffset);
        for (i = 0; i < Count; i++) {
            const PARTITION_INFORMATION_EX *E = &Layout->PartitionEntry[i];

            for (g = 0; g < RTL_NUMBER_OF(gGptParts); g++) {
                if (GptNameIs(E->Gpt.Name, gGptParts[g].Name) && E->PartitionLength.QuadPart > 0 &&
                    ((ULONG64)E->StartingOffset.QuadPart & (gSector - 1)) == 0) {
                    RUN Run;

                    Run.PartStart = 0;
                    Run.Disk = (ULONG64)E->StartingOffset.QuadPart;
                    Run.Bytes = (ULONG64)E->PartitionLength.QuadPart & ~(ULONG64)(gSector - 1);
                    VolMake(gGptParts[g].Name, gGptParts[g].Open, &Run, 1);
                }
            }
        }
        i = LpAll(SuperOffset, SuperBytes);
        if (i != 0) {
            TRACE("VLPX", i, 0);
        }
        ZwClose(gDisk);
        gDisk = NULL;
    }
    ExFreePoolWithTag(Layout, AV_TAG);
    return Done;
}

static VOID LoadFs(PCWSTR Service)
{
    UNICODE_STRING Key;
    WCHAR Buffer[128];
    NTSTATUS Status;

    Key.Buffer = Buffer;
    Key.Length = 0;
    Key.MaximumLength = sizeof(Buffer);
    (void)RtlAppendUnicodeToString(&Key, L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\");
    (void)RtlAppendUnicodeToString(&Key, Service);
    Status = ZwLoadDriver(&Key);
    TRACE("VLDR", Service[5], (ULONG)Status);   /* ('E' / 'F'; 0, or c000010e: already loaded) */
}


/* ---- the self-test (Parameters\SelfTest = 1): each of the file system drivers' paths once, nothing written ---- */

static NTSTATUS StOpen(PHANDLE File, HANDLE Root, PCWSTR Path, ACCESS_MASK Access, ULONG Options)
{
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;

    RtlInitUnicodeString(&Name, Path);
    InitializeObjectAttributes(&Oa, &Name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, Root, NULL);
    return ZwCreateFile(File, Access | SYNCHRONIZE, &Oa, &Io, NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                        Options | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
}

/* a directory's entries (Mask: NULL all), one query after another as dir does; *Dirs those that are directories */
static NTSTATUS StList(HANDLE Dir, PCWSTR Mask, ULONG *Count, ULONG *Dirs, UCHAR *Buffer, ULONG Bytes)
{
    UNICODE_STRING M;
    IO_STATUS_BLOCK Io;
    NTSTATUS Status;
    BOOLEAN First = TRUE;

    *Count = 0;
    *Dirs = 0;
    if (Mask != NULL) {
        RtlInitUnicodeString(&M, Mask);
    }
    for (;;) {
        FILE_DIRECTORY_INFORMATION *E = (FILE_DIRECTORY_INFORMATION *)Buffer;

        Status = ZwQueryDirectoryFile(Dir, NULL, NULL, NULL, &Io, Buffer, Bytes, FileDirectoryInformation, FALSE,
                                      Mask != NULL ? &M : NULL, First);
        First = FALSE;
        if (Status == STATUS_NO_MORE_FILES) {
            return STATUS_SUCCESS;
        }
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        for (;;) {
            (*Count)++;
            *Dirs += (E->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (E->NextEntryOffset == 0) {
                break;
            }
            E = (FILE_DIRECTORY_INFORMATION *)((UCHAR *)E + E->NextEntryOffset);
        }
        if (*Count > 100000) {
            return STATUS_BUFFER_OVERFLOW;              /* (a driver that never says "no more") */
        }
    }
}

static VOID SelfTest(VOID)
{
    const ULONG Bytes = 0x4000;
    UCHAR *Buffer = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, Bytes, AV_TAG);
    HANDLE Dir, File, Again, Section;
    IO_STATUS_BLOCK Io;
    NTSTATUS Status, S2;
    ULONG Count, Dirs, Count2, Dirs2;

    if (Buffer == NULL) {
        return;
    }

    /* ext4 (vendor_a): its root listed whole, then with a mask; the attributes and sizes of the volume */
    Status = StOpen(&Dir, NULL, L"\\??\\Android_vendor_a\\", FILE_LIST_DIRECTORY, FILE_DIRECTORY_FILE);
    if (NT_SUCCESS(Status)) {
        Status = StList(Dir, NULL, &Count, &Dirs, Buffer, Bytes);
        TRACE("VT01", Status, PACK(Count, Dirs));                     /* root: status, entries / directories */
        Status = StList(Dir, L"FIRM*", &Count2, &Dirs2, Buffer, Bytes);
        TRACE("VT02", Status, PACK(Count2, Dirs2));                   /* "FIRM*": 1 / 1 expected */
        Status = ZwQueryVolumeInformationFile(Dir, &Io, Buffer, Bytes, FileFsSizeInformation);
        S2 = Status;
        if (NT_SUCCESS(Status)) {
            FILE_FS_SIZE_INFORMATION *Z = (FILE_FS_SIZE_INFORMATION *)Buffer;

            TRACE("VT03", PACK(Z->BytesPerSector, Z->SectorsPerAllocationUnit), Z->TotalAllocationUnits.QuadPart);
        }
        Status = ZwQueryVolumeInformationFile(Dir, &Io, Buffer, Bytes, FileFsAttributeInformation);
        if (NT_SUCCESS(Status)) {
            FILE_FS_ATTRIBUTE_INFORMATION *A = (FILE_FS_ATTRIBUTE_INFORMATION *)Buffer;

            TRACE("VT04", A->FileSystemAttributes, PACK(A->FileSystemNameLength, A->FileSystemName[0]));
        } else {
            TRACE("VT04", 0, PACK(Status, S2));
        }
        ZwClose(Dir);
    } else {
        TRACE("VT01", Status, 0xffffffffULL);
    }

    /* a file: opened (other case), reopened through its handle with an empty name, read, mapped as a section */
    Status = StOpen(&File, NULL, L"\\??\\Android_vendor_a\\FIRMWARE\\mali_csffw-r54p2.bin",
                    FILE_READ_DATA | FILE_READ_ATTRIBUTES, FILE_NON_DIRECTORY_FILE);
    TRACE("VT05", Status, 0);
    if (NT_SUCCESS(Status)) {
        FILE_STANDARD_INFORMATION Std;
        ULONG64 Read = 0, Mapped = 0;
        LARGE_INTEGER At;

        Status = StOpen(&Again, File, L"", FILE_READ_DATA, FILE_NON_DIRECTORY_FILE);
        S2 = ZwQueryInformationFile(File, &Io, &Std, sizeof(Std), FileStandardInformation);
        TRACE("VT06", PACK(Status, S2), NT_SUCCESS(S2) ? Std.EndOfFile.QuadPart : 0);   /* reopen, size */
        if (NT_SUCCESS(Status)) {
            ZwClose(Again);
        }
        At.QuadPart = 0;
        Status = ZwReadFile(File, NULL, NULL, NULL, &Io, &Read, sizeof(Read), &At, NULL);
        S2 = ZwCreateSection(&Section, SECTION_MAP_READ | SECTION_QUERY, NULL, NULL, PAGE_READONLY, SEC_COMMIT, File);
        if (NT_SUCCESS(S2)) {
            PVOID View = NULL;
            SIZE_T ViewBytes = 0;

            S2 = ZwMapViewOfSection(Section, ZwCurrentProcess(), &View, 0, 0, NULL, &ViewBytes, ViewUnmap, 0,
                                    PAGE_READONLY);
            if (NT_SUCCESS(S2)) {
                __try {
                    Mapped = *(volatile ULONG64 *)View;
                    if (ViewBytes > 0x10000) {                      /* a page further in: a second paging read */
                        volatile ULONG64 Far = *(volatile ULONG64 *)((UCHAR *)View + 0x10000);

                        (void)Far;
                    }
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    S2 = GetExceptionCode();
                }
                (void)ZwUnmapViewOfSection(ZwCurrentProcess(), View);
            }
            ZwClose(Section);
        }
        TRACE("VT07", PACK(Status, S2), Read);                         /* read / map status, the first 8 bytes read */
        TRACE("VT08", Mapped == Read, Mapped);                         /* the same bytes through the mapping */
        ZwClose(File);
    }

    /* refused: writing, and creating */
    Status = StOpen(&File, NULL, L"\\??\\Android_vendor_a\\firmware\\mali_csffw-r54p2.bin", FILE_WRITE_DATA,
                    FILE_NON_DIRECTORY_FILE);
    if (NT_SUCCESS(Status)) {
        ZwClose(File);
    }
    {
        UNICODE_STRING Name;
        OBJECT_ATTRIBUTES Oa;

        RtlInitUnicodeString(&Name, L"\\??\\Android_vendor_a\\woa64-selftest.txt");
        InitializeObjectAttributes(&Oa, &Name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        S2 = ZwCreateFile(&File, FILE_WRITE_DATA | SYNCHRONIZE, &Oa, &Io, NULL, 0, 0, FILE_CREATE,
                          FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
        if (NT_SUCCESS(S2)) {
            ZwClose(File);
        }
    }
    TRACE("VT09", Status, S2);                                         /* both c00000a2 expected */

    /* a symbolic link inside ext4 (system_a: /bin -> /system/bin), and a deeper directory listed */
    Status = StOpen(&Dir, NULL, L"\\??\\Android_system_a\\system\\bin", FILE_LIST_DIRECTORY, FILE_DIRECTORY_FILE);
    Count = Dirs = 0;
    if (NT_SUCCESS(Status)) {
        Status = StList(Dir, NULL, &Count, &Dirs, Buffer, Bytes);
        ZwClose(Dir);
    }
    S2 = StOpen(&Dir, NULL, L"\\??\\Android_system_a\\bin", FILE_LIST_DIRECTORY, FILE_DIRECTORY_FILE);
    Count2 = Dirs2 = 0;
    if (NT_SUCCESS(S2)) {
        S2 = StList(Dir, NULL, &Count2, &Dirs2, Buffer, Bytes);
        ZwClose(Dir);
    }
    TRACE("VT10", PACK(Status, S2), PACK(Count, Count2));             /* /system/bin and /bin: the same count */

    /* f2fs (efs): its root listed (counts only: this phone's own data), and its volume's attributes */
    Status = StOpen(&Dir, NULL, L"\\??\\Android_efs\\", FILE_LIST_DIRECTORY, FILE_DIRECTORY_FILE);
    Count = Dirs = 0;
    S2 = STATUS_UNSUCCESSFUL;
    if (NT_SUCCESS(Status)) {
        Status = StList(Dir, NULL, &Count, &Dirs, Buffer, Bytes);
        S2 = ZwQueryVolumeInformationFile(Dir, &Io, Buffer, Bytes, FileFsAttributeInformation);
        ZwClose(Dir);
    }
    TRACE("VT11", PACK(Status, S2), PACK(Count, Dirs));
    TRACE("VT12", NT_SUCCESS(S2) ? ((FILE_FS_ATTRIBUTE_INFORMATION *)Buffer)->FileSystemAttributes : 0,
          NT_SUCCESS(S2) ? ((FILE_FS_ATTRIBUTE_INFORMATION *)Buffer)->FileSystemName[0] : 0);

    ExFreePoolWithTag(Buffer, AV_TAG);
}

static KSTART_ROUTINE Worker;
static VOID Worker(PVOID Context)
{
    LARGE_INTEGER Wait;
    ULONG Try;

    UNREFERENCED_PARAMETER(Context);
    LoadFs(L"Woa64Ext4");
    LoadFs(L"Woa64F2fs");
    gBounce = (UCHAR *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, BOUNCE_BYTES, AV_TAG);
    for (Try = 0; gBounce != NULL && Try < SCAN_TRIES; Try++) {
        if (Scan()) {
            break;
        }
        Wait.QuadPart = -500 * 10000LL;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &Wait);
    }
    if (gBounce != NULL) {
        ExFreePoolWithTag(gBounce, AV_TAG);
        gBounce = NULL;
    }
    TRACE("VEND", gVolCount, Try);
    if (gSelfTest && gVolCount != 0) {
        SelfTest();
        TRACE("VTND", 0, 0);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static ULONG ParameterOf(PUNICODE_STRING RegistryPath, PCWSTR Value)
{
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    KEY_VALUE_PARTIAL_INFORMATION *V = (KEY_VALUE_PARTIAL_INFORMATION *)Buffer;
    UNICODE_STRING Name, Sub;
    OBJECT_ATTRIBUTES Oa;
    HANDLE Service, Key;
    ULONG Result = 0, Got;

    InitializeObjectAttributes(&Oa, RegistryPath, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&Service, KEY_READ, &Oa))) {
        return 0;
    }
    RtlInitUnicodeString(&Sub, L"Parameters");
    InitializeObjectAttributes(&Oa, &Sub, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, Service, NULL);
    if (NT_SUCCESS(ZwOpenKey(&Key, KEY_READ, &Oa))) {
        RtlInitUnicodeString(&Name, Value);
        if (NT_SUCCESS(ZwQueryValueKey(Key, &Name, KeyValuePartialInformation, V, sizeof(Buffer), &Got)) &&
            V->Type == REG_DWORD && V->DataLength == sizeof(ULONG)) {
            Result = *(ULONG *)V->Data;
        }
        ZwClose(Key);
    }
    ZwClose(Service);
    return Result;
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    HANDLE Thread;
    NTSTATUS Status;
    ULONG i;

    gDriver = DriverObject;
    gTrace = ParameterOf(RegistryPath, L"MonitorTrace") == 1;
    gSelfTest = ParameterOf(RegistryPath, L"SelfTest") == 1;
    for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) {
        DriverObject->MajorFunction[i] = Dispatch;
    }
    /* the scan in a thread of its own: the disk may not be up yet, and the file system drivers are loaded first */
    Status = PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, NULL, NULL, NULL, Worker, NULL);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    ZwClose(Thread);
    TRACE("VDRV", 0, 0);
    return STATUS_SUCCESS;                  /* (never unloaded: its disks may be mounted) */
}
