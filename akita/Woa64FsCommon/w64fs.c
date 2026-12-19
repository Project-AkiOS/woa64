/*
 * w64fs: the read-only file system driver core (see w64fs.h).
 *
 * One FCB per file object: the core keeps no table of open files. Nothing on the volume ever changes under it, so two
 * opens of one file never need to agree on anything; each FCB has its own section object pointers, so a file can be
 * mapped (its pages are read through paging reads). The cache manager is not used: every read, cached or not, is
 * answered from the volume, through the reader. The reader is not reentrant: every call into it holds the volume's
 * lock (a guarded mutex: paging reads arrive at APC_LEVEL), and the reads it asks for are sent to the volume's device
 * as IRPs of the core's own that complete into an event.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "w64fs.h"
#include <ntdddisk.h>

#define W64FS_TAG           'sF46'
#define BOUNCE_BYTES        0x10000u
#define PATH_BYTES          2048u       /* a path in UTF-8, after links are put in */
#define DEPTH_MOST          64u
#define LINKS_MOST          8u
#define LINK_MOST           1024u
#define LIST_MOST           (16u * 1024 * 1024)
#define DIR_OUT_MOST        (1024u * 1024)
#define NODE_FCB            0x7746

typedef struct _VCB {
    PDEVICE_OBJECT  Self, Target;
    PVPB            Vpb;
    KGUARDED_MUTEX  Lock;
    UCHAR           *Bounce;
    ULONG           SectorSize;
    ULONG64         Bytes;
    ULONG64         RootIno;
    W64FS_VOLINFO   Info;
    void            *State;
} VCB;

/* one name of a directory listing: packed one after another, each Size bytes (8-aligned) */
typedef struct _LENT {
    ULONG64 Ino;
    ULONG   Type;
    USHORT  NameBytes;
    USHORT  Size;
    WCHAR   Name[1];
} LENT;

typedef struct _FCB {
    FSRTL_COMMON_FCB_HEADER Header;     /* first: FsContext points here */
    SECTION_OBJECT_POINTERS Sop;
    ERESOURCE       Resource, Paging;
    VCB             *Vcb;
    BOOLEAN         IsVolume, IsRoot, Listed, HasPattern;
    W64FS_STAT      St;
    UNICODE_STRING  Path;               /* as opened, from the volume's root: "\a\b" */
    UCHAR           *List;
    ULONG           ListBytes, ListUsed, ListPos;
    UNICODE_STRING  Pattern;            /* upper case */
} FCB;

static const W64FS_OPS *gOps;
static PDRIVER_OBJECT gDriver;
static PDEVICE_OBJECT gFsDevice;
static LONG gTraceLeft = 24;

#define TRACE(t, a, b) do { if (gOps->Trace != NULL && InterlockedDecrement(&gTraceLeft) >= 0) \
                                gOps->Trace((ULONG)(t), (ULONG64)(a), (ULONG64)(b)); } while (0)
#define TAG4(a, b, c, d) ((ULONG)(a) | ((ULONG)(b) << 8) | ((ULONG)(c) << 16) | ((ULONG)(d) << 24))

/* ---- the volume's device ---- */

static IO_COMPLETION_ROUTINE DevDone;
static NTSTATUS DevDone(PDEVICE_OBJECT Dev, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(Dev);
    UNREFERENCED_PARAMETER(Irp);
    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* Length bytes (whole sectors) at Offset into the bounce buffer */
static NTSTATUS DevRead(VCB *Vcb, ULONG64 Offset, ULONG Length)
{
    IO_STATUS_BLOCK Io;
    LARGE_INTEGER At;
    KEVENT Event;
    NTSTATUS Status;
    PIRP Irp;

    KeInitializeEvent(&Event, NotificationEvent, FALSE);
    At.QuadPart = (LONGLONG)Offset;
    Irp = IoBuildAsynchronousFsdRequest(IRP_MJ_READ, Vcb->Target, Vcb->Bounce, Length, &At, &Io);
    if (Irp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    IoGetNextIrpStackLocation(Irp)->Flags |= SL_OVERRIDE_VERIFY_VOLUME;
    IoSetCompletionRoutine(Irp, DevDone, &Event, TRUE, TRUE, TRUE);
    (void)IoCallDriver(Vcb->Target, Irp);
    (void)KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
    Status = Irp->IoStatus.Status;
    if (NT_SUCCESS(Status) && Irp->IoStatus.Information != Length) {
        Status = STATUS_END_OF_FILE;
    }
    if (Irp->MdlAddress != NULL) {
        MmUnlockPages(Irp->MdlAddress);
        IoFreeMdl(Irp->MdlAddress);
    }
    IoFreeIrp(Irp);
    return Status;
}

/* the reader's read (W64FS_READ_FN): any offset and length, through the bounce buffer; the volume's lock held */
static int CoreRead(void *Ctx, ULONG64 Offset, void *Buffer, ULONG Length)
{
    VCB *Vcb = (VCB *)Ctx;
    UCHAR *Dst = (UCHAR *)Buffer;

    if (Offset > Vcb->Bytes || Length > Vcb->Bytes - Offset) {
        return -1;
    }
    while (Length != 0) {
        ULONG64 Start = Offset & ~(ULONG64)(Vcb->SectorSize - 1);
        ULONG Within = (ULONG)(Offset - Start), Span = Within + Length, Chunk;

        if (Span > BOUNCE_BYTES) {
            Span = BOUNCE_BYTES;
        }
        Span = (Span + Vcb->SectorSize - 1) & ~(Vcb->SectorSize - 1);
        if (Start + Span > Vcb->Bytes) {
            Span = (ULONG)(Vcb->Bytes - Start);
        }
        if (!NT_SUCCESS(DevRead(Vcb, Start, Span))) {
            return -1;
        }
        Chunk = Span - Within;
        if (Chunk > Length) {
            Chunk = Length;
        }
        RtlCopyMemory(Dst, Vcb->Bounce + Within, Chunk);
        Dst += Chunk;
        Offset += Chunk;
        Length -= Chunk;
    }
    return 0;
}

/* a device I/O control of the target's, synchronously (PASSIVE_LEVEL) */
static NTSTATUS DevIoctl(PDEVICE_OBJECT Target, ULONG Code, PVOID Out, ULONG OutBytes)
{
    IO_STATUS_BLOCK Io;
    KEVENT Event;
    NTSTATUS Status;
    PIRP Irp;

    KeInitializeEvent(&Event, NotificationEvent, FALSE);
    Irp = IoBuildDeviceIoControlRequest(Code, Target, NULL, 0, Out, OutBytes, FALSE, &Event, &Io);
    if (Irp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    IoGetNextIrpStackLocation(Irp)->Flags |= SL_OVERRIDE_VERIFY_VOLUME;
    Status = IoCallDriver(Target, Irp);
    if (Status == STATUS_PENDING) {
        (void)KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
        Status = Io.Status;
    }
    return Status;
}

/* ---- names and paths ---- */

typedef struct _MATCH {
    const UCHAR *Name;
    ULONG   Len;
    ULONG64 Exact, Folded;
} MATCH;

static UCHAR Fold(UCHAR c)
{
    return (c >= 'a' && c <= 'z') ? (UCHAR)(c - 32) : c;
}

static int MatchFn(void *Ctx, const UCHAR *Name, ULONG NameLen, ULONG64 Ino, ULONG Type)
{
    MATCH *M = (MATCH *)Ctx;
    ULONG i;

    UNREFERENCED_PARAMETER(Type);
    if (NameLen != M->Len) {
        return 0;
    }
    for (i = 0; i < NameLen && Name[i] == M->Name[i]; i++) {
    }
    if (i == NameLen) {
        M->Exact = Ino;
        return 1;
    }
    if (M->Folded == 0) {
        for (i = 0; i < NameLen && Fold(Name[i]) == Fold(M->Name[i]); i++) {
        }
        if (i == NameLen) {
            M->Folded = Ino;
        }
    }
    return 0;
}

/* a name in the directory Dir: its inode (exactly as given, else ignoring ASCII case); the lock held */
static NTSTATUS Lookup(VCB *Vcb, const W64FS_STAT *Dir, const UCHAR *Name, ULONG Len, ULONG64 *Ino)
{
    MATCH M;
    NTSTATUS Status;

    M.Name = Name;
    M.Len = Len;
    M.Exact = M.Folded = 0;
    Status = gOps->ReadDir(Vcb->State, Dir, MatchFn, &M);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    *Ino = M.Exact != 0 ? M.Exact : M.Folded;
    return *Ino != 0 ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND;
}

/*
 * Path (UTF-8, '/' between names, in a buffer of PATH_BYTES that is rewritten as links are followed) from the root:
 * the file it names. A link as the last name is followed unless FollowLast is FALSE. The lock held.
 */
static NTSTATUS Resolve(VCB *Vcb, char *Path, BOOLEAN FollowLast, W64FS_STAT *Out, char *Scratch)
{
    ULONG64 Stack[DEPTH_MOST];
    ULONG Depth = 0, Links = 0, Steps = 0;
    W64FS_STAT Cur, Child;
    char *p = Path;
    NTSTATUS Status;

    Status = gOps->Stat(Vcb->State, Vcb->RootIno, &Cur);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Stack[0] = Vcb->RootIno;
    while (Steps++ < 256) {
        char *Name, *Next;
        ULONG Len;
        ULONG64 Ino;
        BOOLEAN Last;

        while (*p == '/') {
            p++;
        }
        if (*p == 0) {
            break;
        }
        Name = p;
        while (*p != 0 && *p != '/') {
            p++;
        }
        Len = (ULONG)(p - Name);
        Next = p;
        while (*Next == '/') {
            Next++;
        }
        Last = *Next == 0;
        if (Len == 1 && Name[0] == '.') {
            continue;
        }
        if (Len == 2 && Name[0] == '.' && Name[1] == '.') {
            if (Depth > 0) {
                Depth--;
            }
            Status = gOps->Stat(Vcb->State, Stack[Depth], &Cur);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            continue;
        }
        if (Cur.Type != W64FS_TYPE_DIR) {
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }
        Status = Lookup(Vcb, &Cur, (const UCHAR *)Name, Len, &Ino);
        if (Status == STATUS_OBJECT_NAME_NOT_FOUND && !Last) {
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        Status = gOps->Stat(Vcb->State, Ino, &Child);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        if (Child.Type == W64FS_TYPE_LINK && (!Last || FollowLast)) {
            ULONG Got = 0, RestLen = (ULONG)strlen(Next);

            if (++Links > LINKS_MOST || Child.Size == 0 || Child.Size >= LINK_MOST) {
                return STATUS_OBJECT_PATH_NOT_FOUND;
            }
            Status = gOps->Read(Vcb->State, &Child, 0, Scratch, (ULONG)Child.Size, &Got);
            if (!NT_SUCCESS(Status) || Got != Child.Size || Got + 1 + RestLen + 1 > PATH_BYTES) {
                return STATUS_OBJECT_PATH_NOT_FOUND;
            }
            Scratch[Got] = '/';
            RtlCopyMemory(Scratch + Got + 1, Next, RestLen + 1);
            RtlCopyMemory(Path, Scratch, Got + 1 + RestLen + 1);
            p = Path;
            if (Path[0] == '/') {                   /* absolute: from the volume's root */
                Depth = 0;
                Status = gOps->Stat(Vcb->State, Vcb->RootIno, &Cur);
                if (!NT_SUCCESS(Status)) {
                    return Status;
                }
            }
            continue;                               /* (relative: from the link's directory, Cur) */
        }
        if (Depth + 1 >= DEPTH_MOST) {
            return STATUS_OBJECT_NAME_INVALID;
        }
        Stack[++Depth] = Ino;
        Cur = Child;
        p = Next;
    }
    if (*p != 0) {
        return STATUS_OBJECT_NAME_INVALID;
    }
    *Out = Cur;
    return STATUS_SUCCESS;
}

/* ---- FCBs ---- */

static FCB *FcbNew(VCB *Vcb, const W64FS_STAT *St, const UNICODE_STRING *Path)
{
    FCB *Fcb = (FCB *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(FCB), W64FS_TAG);

    if (Fcb == NULL) {
        return NULL;
    }
    RtlZeroMemory(Fcb, sizeof(*Fcb));
    Fcb->Path.Buffer = (PWCH)ExAllocatePool2 (POOL_FLAG_PAGED, Path->Length + sizeof(WCHAR), W64FS_TAG);
    if (Fcb->Path.Buffer == NULL) {
        ExFreePoolWithTag(Fcb, W64FS_TAG);
        return NULL;
    }
    RtlCopyMemory(Fcb->Path.Buffer, Path->Buffer, Path->Length);
    Fcb->Path.Length = Path->Length;
    Fcb->Path.MaximumLength = Path->Length + sizeof(WCHAR);
    ExInitializeResourceLite(&Fcb->Resource);
    ExInitializeResourceLite(&Fcb->Paging);
    Fcb->Vcb = Vcb;
    if (St != NULL) {
        Fcb->St = *St;
    }
    Fcb->Header.NodeTypeCode = NODE_FCB;
    Fcb->Header.NodeByteSize = (CSHORT)sizeof(FCB);
    Fcb->Header.IsFastIoPossible = FastIoIsNotPossible;
    Fcb->Header.Resource = &Fcb->Resource;
    Fcb->Header.PagingIoResource = &Fcb->Paging;
    Fcb->Header.FileSize.QuadPart = (LONGLONG)Fcb->St.Size;
    Fcb->Header.ValidDataLength.QuadPart = (LONGLONG)Fcb->St.Size;
    Fcb->Header.AllocationSize.QuadPart = (LONGLONG)((Fcb->St.Size + 4095) & ~4095ULL);
    return Fcb;
}

static void FcbFree(FCB *Fcb)
{
    ExDeleteResourceLite(&Fcb->Resource);
    ExDeleteResourceLite(&Fcb->Paging);
    if (Fcb->Path.Buffer != NULL) {
        ExFreePoolWithTag(Fcb->Path.Buffer, W64FS_TAG);
    }
    if (Fcb->List != NULL) {
        ExFreePoolWithTag(Fcb->List, W64FS_TAG);
    }
    if (Fcb->Pattern.Buffer != NULL) {
        ExFreePoolWithTag(Fcb->Pattern.Buffer, W64FS_TAG);
    }
    ExFreePoolWithTag(Fcb, W64FS_TAG);
}

/* ---- create ---- */

static BOOLEAN EndsWith(const UNICODE_STRING *S, PCWSTR Tail)
{
    USHORT n = (USHORT)(wcslen(Tail) * sizeof(WCHAR));

    return S->Length >= n && RtlCompareMemory((UCHAR *)S->Buffer + S->Length - n, Tail, n) == n;
}

static NTSTATUS Create(VCB *Vcb, PIRP Irp, PIO_STACK_LOCATION Sp)
{
    PFILE_OBJECT Fo = Sp->FileObject, Rel = Fo->RelatedFileObject;
    FCB *RelFcb = Rel != NULL ? (FCB *)Rel->FsContext2 : NULL, *Fcb;
    ULONG Options = Sp->Parameters.Create.Options, Disp = Options >> 24;
    ACCESS_MASK Access = Sp->Parameters.Create.SecurityContext->DesiredAccess;
    UNICODE_STRING Name = Fo->FileName, Full;
    BOOLEAN WantDir = FALSE;
    W64FS_STAT St;
    char *Path = NULL, *Scratch = NULL;
    ULONG Utf8 = 0, Base;
    NTSTATUS Status;

    if (Access & (FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC |
                  WRITE_OWNER)) {
        return STATUS_MEDIA_WRITE_PROTECTED;
    }
    if ((Options & FILE_DELETE_ON_CLOSE) || (Sp->Flags & SL_OPEN_TARGET_DIRECTORY)) {
        return STATUS_MEDIA_WRITE_PROTECTED;
    }
    if (Options & FILE_OPEN_BY_FILE_ID) {
        return STATUS_NOT_IMPLEMENTED;
    }
    if (Rel != NULL && RelFcb == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* the volume itself */
    if (Name.Length == 0 && (RelFcb == NULL || RelFcb->IsVolume)) {
        UNICODE_STRING None = { 0, 0, NULL };

        if (Options & FILE_DIRECTORY_FILE) {
            return STATUS_NOT_A_DIRECTORY;
        }
        Fcb = FcbNew(Vcb, NULL, &None);
        if (Fcb == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Fcb->IsVolume = TRUE;
        Fcb->St.Size = Vcb->Bytes;
        Fo->FsContext = Fo->FsContext2 = Fcb;
        Fo->SectionObjectPointer = &Fcb->Sop;
        Fo->Vpb = Vcb->Vpb;
        Irp->IoStatus.Information = FILE_OPENED;
        return STATUS_SUCCESS;
    }
    if (EndsWith(&Name, L"::$DATA")) {
        Name.Length -= 7 * sizeof(WCHAR);
    }
    if (wcsnlen(Name.Buffer, Name.Length / sizeof(WCHAR)) < Name.Length / sizeof(WCHAR)) {
        return STATUS_OBJECT_NAME_INVALID;
    }
    {
        USHORT i;

        for (i = 0; i < Name.Length / sizeof(WCHAR); i++) {
            if (Name.Buffer[i] == L':') {
                return STATUS_OBJECT_NAME_NOT_FOUND;   /* no named streams */
            }
        }
    }
    if (RelFcb != NULL && Name.Length != 0 && Name.Buffer[0] == L'\\') {
        return STATUS_OBJECT_NAME_INVALID;
    }
    /* the whole path from the root, in UTF-16 then UTF-8 */
    Base = RelFcb != NULL ? RelFcb->Path.Length : 0;
    Full.MaximumLength = (USHORT)min(0xfff0u, Base + sizeof(WCHAR) + Name.Length + sizeof(WCHAR));
    Full.Buffer = (PWCH)ExAllocatePool2 (POOL_FLAG_PAGED, Full.MaximumLength, W64FS_TAG);
    Path = (char *)ExAllocatePool2 (POOL_FLAG_PAGED, 2 * PATH_BYTES, W64FS_TAG);
    if (Full.Buffer == NULL || Path == NULL) {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto Done;
    }
    Scratch = Path + PATH_BYTES;
    Full.Length = 0;
    if (RelFcb != NULL) {
        (void)RtlAppendUnicodeStringToString(&Full, &RelFcb->Path);
    }
    if ((Full.Length == 0 && (Name.Length == 0 || Name.Buffer[0] != L'\\')) ||
        (Name.Length != 0 &&                /* (an empty name relative to a file reopens that file) */ Full.Buffer[Full.Length / sizeof(WCHAR) - 1] != L'\\' && Name.Buffer[0] != L'\\')) {
        (void)RtlAppendUnicodeToString(&Full, L"\\");
    }
    if (Base + sizeof(WCHAR) + Name.Length > Full.MaximumLength) {
        Status = STATUS_OBJECT_NAME_INVALID;
        goto Done;
    }
    (void)RtlAppendUnicodeStringToString(&Full, &Name);
    if (Full.Length > sizeof(WCHAR) && Full.Buffer[Full.Length / sizeof(WCHAR) - 1] == L'\\') {
        WantDir = TRUE;
        Full.Length -= sizeof(WCHAR);
    }
    Status = RtlUnicodeToUTF8N(Path, PATH_BYTES - 1, &Utf8, Full.Buffer, Full.Length);
    if (!NT_SUCCESS(Status)) {
        Status = STATUS_OBJECT_NAME_INVALID;
        goto Done;
    }
    Path[Utf8] = 0;
    {
        ULONG i;

        for (i = 0; i < Utf8; i++) {
            if (Path[i] == '\\') {
                Path[i] = '/';
            }
        }
    }
    KeAcquireGuardedMutex(&Vcb->Lock);
    Status = Resolve(Vcb, Path, (Options & FILE_OPEN_REPARSE_POINT) == 0, &St, Scratch);
    KeReleaseGuardedMutex(&Vcb->Lock);
    if (!NT_SUCCESS(Status)) {
        if (Status == STATUS_OBJECT_NAME_NOT_FOUND && Disp != FILE_OPEN && Disp != FILE_OVERWRITE) {
            Status = STATUS_MEDIA_WRITE_PROTECTED;     /* it would be created */
        }
        goto Done;
    }
    if (Disp == FILE_CREATE) {
        Status = STATUS_OBJECT_NAME_COLLISION;
        goto Done;
    }
    if (Disp != FILE_OPEN && Disp != FILE_OPEN_IF) {
        Status = STATUS_MEDIA_WRITE_PROTECTED;         /* supersede, overwrite */
        goto Done;
    }
    if (St.Type == W64FS_TYPE_DIR && (Options & FILE_NON_DIRECTORY_FILE)) {
        Status = STATUS_FILE_IS_A_DIRECTORY;
        goto Done;
    }
    if (St.Type != W64FS_TYPE_DIR && ((Options & FILE_DIRECTORY_FILE) || WantDir)) {
        Status = WantDir && !(Options & FILE_DIRECTORY_FILE) ? STATUS_OBJECT_NAME_INVALID : STATUS_NOT_A_DIRECTORY;
        goto Done;
    }
    Fcb = FcbNew(Vcb, &St, &Full);
    if (Fcb == NULL) {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto Done;
    }
    Fcb->IsRoot = St.Ino == Vcb->RootIno;
    Fo->FsContext = Fo->FsContext2 = Fcb;
    Fo->SectionObjectPointer = &Fcb->Sop;
    Fo->Vpb = Vcb->Vpb;
    Irp->IoStatus.Information = FILE_OPENED;
    Status = STATUS_SUCCESS;
Done:
    if (!NT_SUCCESS(Status)) {
        TRACE(TAG4('F', 'O', 'P', 'N'), (ULONG)Status, Utf8);
    }
    if (Full.Buffer != NULL) {
        ExFreePoolWithTag(Full.Buffer, W64FS_TAG);
    }
    if (Path != NULL) {
        RtlSecureZeroMemory(Path, 2 * PATH_BYTES);
        ExFreePoolWithTag(Path, W64FS_TAG);
    }
    return Status;
}

/* ---- read ---- */

static NTSTATUS Read(VCB *Vcb, PIRP Irp, PIO_STACK_LOCATION Sp)
{
    PFILE_OBJECT Fo = Sp->FileObject;
    FCB *Fcb = (FCB *)Fo->FsContext2;
    BOOLEAN Paging = (Irp->Flags & IRP_PAGING_IO) != 0;
    LARGE_INTEGER Off = Sp->Parameters.Read.ByteOffset;
    ULONG Length = Sp->Parameters.Read.Length, Want, Done = 0;
    UCHAR *Buffer, *Temp = NULL;
    NTSTATUS Status = STATUS_SUCCESS;

    if (Fcb == NULL || (Sp->MinorFunction & (IRP_MN_MDL | IRP_MN_COMPLETE)) != 0) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    if (Fcb->St.Type == W64FS_TYPE_DIR && !Fcb->IsVolume) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    if (Off.LowPart == FILE_USE_FILE_POINTER_POSITION && Off.HighPart == -1) {
        Off = Fo->CurrentByteOffset;
    }
    if (Off.QuadPart < 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Length == 0) {
        return STATUS_SUCCESS;
    }
    if ((ULONG64)Off.QuadPart >= Fcb->St.Size) {
        if (!Paging) {
            return STATUS_END_OF_FILE;
        }
        Want = 0;
    } else {
        Want = (ULONG)min((ULONG64)Length, Fcb->St.Size - (ULONG64)Off.QuadPart);
    }
    if (Irp->MdlAddress != NULL) {
        Buffer = (UCHAR *)MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
        if (Buffer == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    } else {
        Buffer = NULL;                              /* the caller's own buffer: through a buffer of ours */
        Temp = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, BOUNCE_BYTES, W64FS_TAG);
        if (Temp == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    while (Done < Want && NT_SUCCESS(Status)) {
        ULONG Chunk = Buffer != NULL ? Want - Done : min(Want - Done, BOUNCE_BYTES), Got = 0;
        UCHAR *Dst = Buffer != NULL ? Buffer + Done : Temp;

        KeAcquireGuardedMutex(&Vcb->Lock);
        if (Fcb->IsVolume) {
            Status = CoreRead(Vcb, (ULONG64)Off.QuadPart + Done, Dst, Chunk) == 0 ? STATUS_SUCCESS : STATUS_DEVICE_DATA_ERROR;
            Got = Chunk;
        } else {
            Status = gOps->Read(Vcb->State, &Fcb->St, (ULONG64)Off.QuadPart + Done, Dst, Chunk, &Got);
        }
        KeReleaseGuardedMutex(&Vcb->Lock);
        if (NT_SUCCESS(Status) && Buffer == NULL) {
            __try {
                if (Irp->RequestorMode != KernelMode) {
                    ProbeForWrite((UCHAR *)Irp->UserBuffer + Done, Got, 1);
                }
                RtlCopyMemory((UCHAR *)Irp->UserBuffer + Done, Temp, Got);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                Status = GetExceptionCode();
            }
        }
        if (NT_SUCCESS(Status) && Got == 0) {
            break;                                  /* (the file's end came early) */
        }
        Done += Got;
    }
    if (Temp != NULL) {
        RtlSecureZeroMemory(Temp, BOUNCE_BYTES);
        ExFreePoolWithTag(Temp, W64FS_TAG);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (Paging) {                                   /* a page past the file's end reads as zeros */
        if (Done < Length && Buffer != NULL) {
            RtlZeroMemory(Buffer + Done, Length - Done);
        }
        Done = Length;
    } else if (Fo->Flags & FO_SYNCHRONOUS_IO) {
        Fo->CurrentByteOffset.QuadPart = Off.QuadPart + Done;
    }
    Irp->IoStatus.Information = Done;
    return STATUS_SUCCESS;
}

/* ---- information ---- */

static LARGE_INTEGER NtTime(LONG64 Sec, ULONG Nsec)
{
    LARGE_INTEGER T;

    T.QuadPart = (Sec + 11644473600LL) * 10000000LL + Nsec / 100;
    if (T.QuadPart < 0) {
        T.QuadPart = 0;
    }
    return T;
}

static ULONG Attributes(const W64FS_STAT *St)
{
    return St->Type == W64FS_TYPE_DIR ? FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_READONLY;
}

static void BasicOf(const W64FS_STAT *St, FILE_BASIC_INFORMATION *B)
{
    B->CreationTime = NtTime(St->CtimeSec, 0);
    B->LastAccessTime = NtTime(St->AtimeSec, 0);
    B->LastWriteTime = NtTime(St->MtimeSec, St->MtimeNsec);
    B->ChangeTime = B->LastWriteTime;
    B->FileAttributes = Attributes(St);
}

static void StandardOf(const W64FS_STAT *St, FILE_STANDARD_INFORMATION *S)
{
    S->AllocationSize.QuadPart = (LONGLONG)((St->Size + 4095) & ~4095ULL);
    S->EndOfFile.QuadPart = (LONGLONG)St->Size;
    S->NumberOfLinks = St->Links != 0 ? St->Links : 1;
    S->DeletePending = FALSE;
    S->Directory = St->Type == W64FS_TYPE_DIR;
}

/* the name (from the root) into Name, as much as fits in Room bytes from its FileName; overflow if cut */
static NTSTATUS NameOf(const FCB *Fcb, FILE_NAME_INFORMATION *Name, ULONG Room, ULONG *Used)
{
    ULONG Want = Fcb->Path.Length != 0 ? Fcb->Path.Length : sizeof(WCHAR), Copy = min(Want, Room);

    Name->FileNameLength = Want;
    if (Fcb->Path.Length != 0) {
        RtlCopyMemory(Name->FileName, Fcb->Path.Buffer, Copy);
    } else if (Copy != 0) {
        Name->FileName[0] = L'\\';
    }
    *Used = Copy;
    return Copy < Want ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

static NTSTATUS QueryInfo(PIRP Irp, PIO_STACK_LOCATION Sp)
{
    FCB *Fcb = (FCB *)Sp->FileObject->FsContext2;
    UCHAR *Out = (UCHAR *)Irp->AssociatedIrp.SystemBuffer;
    ULONG Room = Sp->Parameters.QueryFile.Length, Used = 0;
    NTSTATUS Status = STATUS_SUCCESS;

    if (Fcb == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    switch ((ULONG)Sp->Parameters.QueryFile.FileInformationClass) {
    case FileBasicInformation:
        if (Room < sizeof(FILE_BASIC_INFORMATION)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        BasicOf(&Fcb->St, (FILE_BASIC_INFORMATION *)Out);
        Used = sizeof(FILE_BASIC_INFORMATION);
        break;
    case FileStandardInformation:
        if (Room < sizeof(FILE_STANDARD_INFORMATION)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        StandardOf(&Fcb->St, (FILE_STANDARD_INFORMATION *)Out);
        Used = sizeof(FILE_STANDARD_INFORMATION);
        break;
    case FileInternalInformation:
        if (Room < sizeof(FILE_INTERNAL_INFORMATION)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        ((FILE_INTERNAL_INFORMATION *)Out)->IndexNumber.QuadPart = (LONGLONG)Fcb->St.Ino;
        Used = sizeof(FILE_INTERNAL_INFORMATION);
        break;
    case FileEaInformation:
        if (Room < sizeof(FILE_EA_INFORMATION)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        ((FILE_EA_INFORMATION *)Out)->EaSize = 0;
        Used = sizeof(FILE_EA_INFORMATION);
        break;
    case FilePositionInformation:
        if (Room < sizeof(FILE_POSITION_INFORMATION)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        ((FILE_POSITION_INFORMATION *)Out)->CurrentByteOffset = Sp->FileObject->CurrentByteOffset;
        Used = sizeof(FILE_POSITION_INFORMATION);
        break;
    case FileNameInformation:
    case FileNormalizedNameInformation:
        if (Room < (ULONG)FIELD_OFFSET(FILE_NAME_INFORMATION, FileName)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        Status = NameOf(Fcb, (FILE_NAME_INFORMATION *)Out, Room - FIELD_OFFSET(FILE_NAME_INFORMATION, FileName), &Used);
        Used += FIELD_OFFSET(FILE_NAME_INFORMATION, FileName);
        break;
    case FileNetworkOpenInformation:
    {
        FILE_NETWORK_OPEN_INFORMATION *N = (FILE_NETWORK_OPEN_INFORMATION *)Out;
        FILE_BASIC_INFORMATION B;
        FILE_STANDARD_INFORMATION S;

        if (Room < sizeof(*N)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        BasicOf(&Fcb->St, &B);
        StandardOf(&Fcb->St, &S);
        N->CreationTime = B.CreationTime;
        N->LastAccessTime = B.LastAccessTime;
        N->LastWriteTime = B.LastWriteTime;
        N->ChangeTime = B.ChangeTime;
        N->AllocationSize = S.AllocationSize;
        N->EndOfFile = S.EndOfFile;
        N->FileAttributes = B.FileAttributes;
        Used = sizeof(*N);
        break;
    }
    case FileAttributeTagInformation:
        if (Room < sizeof(FILE_ATTRIBUTE_TAG_INFORMATION)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        ((FILE_ATTRIBUTE_TAG_INFORMATION *)Out)->FileAttributes = Attributes(&Fcb->St);
        ((FILE_ATTRIBUTE_TAG_INFORMATION *)Out)->ReparseTag = 0;
        Used = sizeof(FILE_ATTRIBUTE_TAG_INFORMATION);
        break;
    case FileStreamInformation:
    {
        FILE_STREAM_INFORMATION *S = (FILE_STREAM_INFORMATION *)Out;
        static const WCHAR Data[] = L"::$DATA";

        if (Fcb->St.Type == W64FS_TYPE_DIR) {
            Used = 0;                               /* no streams */
            break;
        }
        if (Room < FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamName) + sizeof(Data) - sizeof(WCHAR)) {
            return STATUS_BUFFER_OVERFLOW;
        }
        S->NextEntryOffset = 0;
        S->StreamNameLength = sizeof(Data) - sizeof(WCHAR);
        S->StreamSize.QuadPart = (LONGLONG)Fcb->St.Size;
        S->StreamAllocationSize.QuadPart = (LONGLONG)((Fcb->St.Size + 4095) & ~4095ULL);
        RtlCopyMemory(S->StreamName, Data, sizeof(Data) - sizeof(WCHAR));
        Used = FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamName) + sizeof(Data) - sizeof(WCHAR);
        break;
    }
    case FileAllInformation:
    {
        FILE_ALL_INFORMATION *A = (FILE_ALL_INFORMATION *)Out;
        ULONG Fixed = FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName), Name = 0;

        if (Room < Fixed) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        RtlZeroMemory(A, Fixed);
        BasicOf(&Fcb->St, &A->BasicInformation);
        StandardOf(&Fcb->St, &A->StandardInformation);
        A->InternalInformation.IndexNumber.QuadPart = (LONGLONG)Fcb->St.Ino;
        A->AccessInformation.AccessFlags = FILE_GENERIC_READ;
        A->PositionInformation.CurrentByteOffset = Sp->FileObject->CurrentByteOffset;
        A->ModeInformation.Mode = Sp->FileObject->Flags & FO_SYNCHRONOUS_IO ? FILE_SYNCHRONOUS_IO_NONALERT : 0;
        A->AlignmentInformation.AlignmentRequirement = FILE_BYTE_ALIGNMENT;
        Status = NameOf(Fcb, &A->NameInformation, Room - Fixed, &Name);
        Used = Fixed + Name;
        break;
    }
    default:
        return STATUS_INVALID_PARAMETER;
    }
    Irp->IoStatus.Information = Used;
    return Status;
}

static NTSTATUS QueryVolume(VCB *Vcb, PIRP Irp, PIO_STACK_LOCATION Sp)
{
    UCHAR *Out = (UCHAR *)Irp->AssociatedIrp.SystemBuffer;
    ULONG Room = Sp->Parameters.QueryVolume.Length, Used, Unit = Vcb->Info.BlockSize ? Vcb->Info.BlockSize : 4096;
    ULONG PerUnit = Unit >= Vcb->SectorSize ? Unit / Vcb->SectorSize : 1;
    NTSTATUS Status = STATUS_SUCCESS;

    switch ((ULONG)Sp->Parameters.QueryVolume.FsInformationClass) {
    case FileFsVolumeInformation:
    {
        FILE_FS_VOLUME_INFORMATION *V = (FILE_FS_VOLUME_INFORMATION *)Out;
        ULONG Fixed = FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
        ULONG Label = (ULONG)wcsnlen(Vcb->Info.Label, 32) * sizeof(WCHAR), Copy;

        if (Room < Fixed) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        V->VolumeCreationTime.QuadPart = 0;
        V->VolumeSerialNumber = Vcb->Info.Serial;
        V->VolumeLabelLength = Label;
        V->SupportsObjects = FALSE;
        Copy = min(Label, Room - Fixed);
        RtlCopyMemory(V->VolumeLabel, Vcb->Info.Label, Copy);
        Used = Fixed + Copy;
        if (Copy < Label) {
            Status = STATUS_BUFFER_OVERFLOW;
        }
        break;
    }
    case FileFsSizeInformation:
    {
        FILE_FS_SIZE_INFORMATION *S = (FILE_FS_SIZE_INFORMATION *)Out;

        if (Room < sizeof(*S)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        S->TotalAllocationUnits.QuadPart = (LONGLONG)(Vcb->Info.TotalBytes / Unit);
        S->AvailableAllocationUnits.QuadPart = (LONGLONG)(Vcb->Info.FreeBytes / Unit);
        S->SectorsPerAllocationUnit = PerUnit;
        S->BytesPerSector = Vcb->SectorSize;
        Used = sizeof(*S);
        break;
    }
    case FileFsFullSizeInformation:
    {
        FILE_FS_FULL_SIZE_INFORMATION *S = (FILE_FS_FULL_SIZE_INFORMATION *)Out;

        if (Room < sizeof(*S)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        S->TotalAllocationUnits.QuadPart = (LONGLONG)(Vcb->Info.TotalBytes / Unit);
        S->CallerAvailableAllocationUnits.QuadPart = (LONGLONG)(Vcb->Info.FreeBytes / Unit);
        S->ActualAvailableAllocationUnits.QuadPart = S->CallerAvailableAllocationUnits.QuadPart;
        S->SectorsPerAllocationUnit = PerUnit;
        S->BytesPerSector = Vcb->SectorSize;
        Used = sizeof(*S);
        break;
    }
    case FileFsDeviceInformation:
    {
        FILE_FS_DEVICE_INFORMATION *D = (FILE_FS_DEVICE_INFORMATION *)Out;

        if (Room < sizeof(*D)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        D->DeviceType = FILE_DEVICE_DISK;
        D->Characteristics = FILE_READ_ONLY_DEVICE;
        Used = sizeof(*D);
        break;
    }
    case FileFsAttributeInformation:
    {
        FILE_FS_ATTRIBUTE_INFORMATION *A = (FILE_FS_ATTRIBUTE_INFORMATION *)Out;
        ULONG Fixed = FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);
        ULONG Name = (ULONG)wcslen(gOps->FsName) * sizeof(WCHAR), Copy;

        if (Room < Fixed) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        A->FileSystemAttributes = FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK |
                                  FILE_READ_ONLY_VOLUME;
        A->MaximumComponentNameLength = 255;
        A->FileSystemNameLength = Name;
        Copy = min(Name, Room - Fixed);
        RtlCopyMemory(A->FileSystemName, gOps->FsName, Copy);
        Used = Fixed + Copy;
        if (Copy < Name) {
            Status = STATUS_BUFFER_OVERFLOW;
        }
        break;
    }
    default:
        return STATUS_INVALID_PARAMETER;
    }
    Irp->IoStatus.Information = Used;
    return Status;
}

/* ---- directories ---- */

typedef struct _COLLECT {
    FCB      *Fcb;
    NTSTATUS Status;
} COLLECT;

static int CollectFn(void *Ctx, const UCHAR *Name, ULONG NameLen, ULONG64 Ino, ULONG Type)
{
    COLLECT *C = (COLLECT *)Ctx;
    FCB *Fcb = C->Fcb;
    ULONG Chars = 0, Size;
    LENT *E;

    if (Fcb->IsRoot && ((NameLen == 1 && Name[0] == '.') || (NameLen == 2 && Name[0] == '.' && Name[1] == '.'))) {
        return 0;                                   /* the root lists neither "." nor ".." (as NTFS) */
    }
    if (NameLen == 0 || NameLen > 255 ||
        (!NT_SUCCESS(RtlUTF8ToUnicodeN(NULL, 0, &Chars, (PCCH)Name, NameLen)) && Chars == 0)) {
        return 0;
    }
    Size = (FIELD_OFFSET(LENT, Name) + Chars + 7) & ~7u;
    if (Fcb->ListUsed + Size > Fcb->ListBytes) {
        ULONG Bytes = Fcb->ListBytes != 0 ? Fcb->ListBytes * 2 : 0x2000;
        UCHAR *New;

        if (Bytes > LIST_MOST) {
            C->Status = STATUS_INSUFFICIENT_RESOURCES;
            return 1;
        }
        New = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, Bytes, W64FS_TAG);
        if (New == NULL) {
            C->Status = STATUS_INSUFFICIENT_RESOURCES;
            return 1;
        }
        if (Fcb->List != NULL) {
            RtlCopyMemory(New, Fcb->List, Fcb->ListUsed);
            ExFreePoolWithTag(Fcb->List, W64FS_TAG);
        }
        Fcb->List = New;
        Fcb->ListBytes = Bytes;
    }
    E = (LENT *)(Fcb->List + Fcb->ListUsed);
    E->Ino = Ino;
    E->Type = Type;
    E->Size = (USHORT)Size;
    (void)RtlUTF8ToUnicodeN(E->Name, Chars, &Chars, (PCCH)Name, NameLen);
    E->NameBytes = (USHORT)Chars;
    Fcb->ListUsed += Size;
    return 0;
}

/* one entry of a listing of class Class at Out (Room bytes): its size, 0 if not even its fixed part fits */
static ULONG DirEntry(ULONG Class, UCHAR *Out, ULONG Room, const LENT *E, const W64FS_STAT *St, BOOLEAN *Cut)
{
    ULONG NameOff, Fixed, Copy;
    FILE_BASIC_INFORMATION B;
    FILE_STANDARD_INFORMATION S;

    switch (Class) {
    case FileDirectoryInformation:     NameOff = FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName); break;
    case FileFullDirectoryInformation: NameOff = FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileName); break;
    case FileBothDirectoryInformation: NameOff = FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileName); break;
    case FileNamesInformation:         NameOff = FIELD_OFFSET(FILE_NAMES_INFORMATION, FileName); break;
    case FileIdBothDirectoryInformation: NameOff = FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName); break;
    case FileIdFullDirectoryInformation: NameOff = FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileName); break;
    default: return 0;
    }
    Fixed = NameOff;
    if (Room < Fixed) {
        return 0;
    }
    RtlZeroMemory(Out, Fixed);
    BasicOf(St, &B);
    StandardOf(St, &S);
    Copy = min((ULONG)E->NameBytes, Room - Fixed);
    *Cut = Copy < E->NameBytes;
    /* every class but names starts as FILE_DIRECTORY_INFORMATION does */
    if (Class != FileNamesInformation) {
        FILE_DIRECTORY_INFORMATION *D = (FILE_DIRECTORY_INFORMATION *)Out;

        D->FileIndex = 0;
        D->CreationTime = B.CreationTime;
        D->LastAccessTime = B.LastAccessTime;
        D->LastWriteTime = B.LastWriteTime;
        D->ChangeTime = B.ChangeTime;
        D->EndOfFile = S.EndOfFile;
        D->AllocationSize = S.AllocationSize;
        D->FileAttributes = B.FileAttributes;
        D->FileNameLength = E->NameBytes;
    } else {
        ((FILE_NAMES_INFORMATION *)Out)->FileNameLength = E->NameBytes;
    }
    if (Class == FileIdBothDirectoryInformation) {
        ((FILE_ID_BOTH_DIR_INFORMATION *)Out)->FileId.QuadPart = (LONGLONG)E->Ino;
    } else if (Class == FileIdFullDirectoryInformation) {
        ((FILE_ID_FULL_DIR_INFORMATION *)Out)->FileId.QuadPart = (LONGLONG)E->Ino;
    }
    RtlCopyMemory(Out + NameOff, E->Name, Copy);
    return Fixed + Copy;
}

static NTSTATUS QueryDirectory(VCB *Vcb, PIRP Irp, PIO_STACK_LOCATION Sp)
{
    FCB *Fcb = (FCB *)Sp->FileObject->FsContext2;
    PUNICODE_STRING Want = Sp->Parameters.QueryDirectory.FileName;
    ULONG Class = (ULONG)Sp->Parameters.QueryDirectory.FileInformationClass;
    ULONG Room = min(Sp->Parameters.QueryDirectory.Length, DIR_OUT_MOST), Used = 0, Last = 0, Count = 0;
    BOOLEAN Single = (Sp->Flags & SL_RETURN_SINGLE_ENTRY) != 0, First = !Fcb->Listed, Wild, Overflow = FALSE;
    UCHAR *Out, *Temp;
    NTSTATUS Status = STATUS_SUCCESS;

    if (Fcb == NULL || Fcb->IsVolume || Fcb->St.Type != W64FS_TYPE_DIR) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Class != FileDirectoryInformation && Class != FileFullDirectoryInformation && Class != FileBothDirectoryInformation &&
        Class != FileNamesInformation && Class != FileIdBothDirectoryInformation &&
        Class != FileIdFullDirectoryInformation) {
        return STATUS_INVALID_INFO_CLASS;
    }
    if (!Fcb->Listed || (Sp->Flags & SL_RESTART_SCAN)) {
        if (!Fcb->Listed) {
            COLLECT C;

            C.Fcb = Fcb;
            C.Status = STATUS_SUCCESS;
            KeAcquireGuardedMutex(&Vcb->Lock);
            Status = gOps->ReadDir(Vcb->State, &Fcb->St, CollectFn, &C);
            KeReleaseGuardedMutex(&Vcb->Lock);
            if (NT_SUCCESS(Status)) {
                Status = C.Status;
            }
            if (!NT_SUCCESS(Status)) {
                Fcb->ListUsed = 0;
                return Status;
            }
            Fcb->Listed = TRUE;
        }
        Fcb->ListPos = 0;
    }
    if ((!Fcb->HasPattern || (Sp->Flags & SL_RESTART_SCAN)) && Want != NULL && Want->Length != 0) {
        if (Fcb->Pattern.Buffer != NULL) {
            ExFreePoolWithTag(Fcb->Pattern.Buffer, W64FS_TAG);
            RtlZeroMemory(&Fcb->Pattern, sizeof(Fcb->Pattern));
        }
        Fcb->Pattern.Buffer = (PWCH)ExAllocatePool2 (POOL_FLAG_PAGED, Want->Length, W64FS_TAG);
        if (Fcb->Pattern.Buffer == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Fcb->Pattern.MaximumLength = Want->Length;
        (void)RtlUpcaseUnicodeString(&Fcb->Pattern, Want, FALSE);
    }
    Fcb->HasPattern = TRUE;
    Wild = Fcb->Pattern.Length == 0 || (Fcb->Pattern.Length == sizeof(WCHAR) && Fcb->Pattern.Buffer[0] == L'*');
    Temp = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, max(Room, 64u), W64FS_TAG);
    if (Temp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    while (Fcb->ListPos < Fcb->ListUsed) {
        const LENT *E = (const LENT *)(Fcb->List + Fcb->ListPos);
        UNICODE_STRING Name;
        W64FS_STAT St;
        ULONG At = (Used + 7) & ~7u, Size;
        BOOLEAN Cut = FALSE;

        Name.Buffer = (PWCH)E->Name;
        Name.Length = Name.MaximumLength = E->NameBytes;
        if (!Wild && !FsRtlIsNameInExpression(&Fcb->Pattern, &Name, TRUE, NULL)) {
            Fcb->ListPos += E->Size;
            continue;
        }
        RtlZeroMemory(&St, sizeof(St));
        St.Type = E->Type;
        KeAcquireGuardedMutex(&Vcb->Lock);
        (void)gOps->Stat(Vcb->State, E->Ino, &St);  /* (not stat'able: listed with its name alone) */
        KeReleaseGuardedMutex(&Vcb->Lock);
        if (At > Room) {
            break;
        }
        Size = DirEntry(Class, Temp + At, Room - At, E, &St, &Cut);
        if (Size == 0 || Cut) {
            if (Count == 0) {
                if (Size == 0) {
                    Status = STATUS_BUFFER_TOO_SMALL;
                } else {
                    Used = Size;                    /* the first entry, its name cut: overflow, and not taken */
                    Overflow = TRUE;
                }
            }
            break;
        }
        if (Count != 0) {
            *(ULONG *)(Temp + Last) = At - Last;    /* NextEntryOffset of the one before */
        }
        Last = At;
        Used = At + Size;
        Count++;
        Fcb->ListPos += E->Size;
        if (Single) {
            break;
        }
    }
    if (NT_SUCCESS(Status) && Count == 0 && !Overflow) {
        Status = First && !Wild ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
        Used = 0;
    } else if (Overflow) {
        Status = STATUS_BUFFER_OVERFLOW;
    }
    if (Used != 0) {
        Out = Irp->MdlAddress != NULL ?
              (UCHAR *)MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute) : NULL;
        if (Out != NULL) {
            RtlCopyMemory(Out, Temp, Used);
        } else {
            __try {
                if (Irp->RequestorMode != KernelMode) {
                    ProbeForWrite(Irp->UserBuffer, Used, sizeof(ULONG));
                }
                RtlCopyMemory(Irp->UserBuffer, Temp, Used);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                Status = GetExceptionCode();
                Used = 0;
            }
        }
    }
    ExFreePoolWithTag(Temp, W64FS_TAG);
    Irp->IoStatus.Information = Used;
    return Status;
}

/* ---- mount, file system controls ---- */

static NTSTATUS Mount(PIO_STACK_LOCATION Sp)
{
    PDEVICE_OBJECT Target = Sp->Parameters.MountVolume.DeviceObject, Vdo = NULL;
    PVPB Vpb = Sp->Parameters.MountVolume.Vpb;
    GET_LENGTH_INFORMATION Length;
    DISK_GEOMETRY Geometry;
    ULONG Sector = 512, Label;
    VCB *Vcb;
    NTSTATUS Status;

    Status = DevIoctl(Target, IOCTL_DISK_GET_LENGTH_INFO, &Length, sizeof(Length));
    if (!NT_SUCCESS(Status) || Length.Length.QuadPart < 0x10000) {
        return STATUS_UNRECOGNIZED_VOLUME;
    }
    if (NT_SUCCESS(DevIoctl(Target, IOCTL_DISK_GET_DRIVE_GEOMETRY, &Geometry, sizeof(Geometry))) &&
        Geometry.BytesPerSector >= 512 && Geometry.BytesPerSector <= 4096 &&
        (Geometry.BytesPerSector & (Geometry.BytesPerSector - 1)) == 0) {
        Sector = Geometry.BytesPerSector;
    }
    Status = IoCreateDevice(gDriver, sizeof(VCB), NULL, FILE_DEVICE_DISK_FILE_SYSTEM, 0, FALSE, &Vdo);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Vcb = (VCB *)Vdo->DeviceExtension;
    RtlZeroMemory(Vcb, sizeof(*Vcb));
    Vcb->Self = Vdo;
    Vcb->Target = Target;
    Vcb->Vpb = Vpb;
    Vcb->SectorSize = Sector;
    Vcb->Bytes = (ULONG64)Length.Length.QuadPart & ~(ULONG64)(Sector - 1);
    KeInitializeGuardedMutex(&Vcb->Lock);
    Vcb->Bounce = (UCHAR *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, BOUNCE_BYTES, W64FS_TAG);
    Vcb->State = ExAllocatePool2 (POOL_FLAG_NON_PAGED, gOps->StateBytes, W64FS_TAG);
    if (Vcb->Bounce == NULL || Vcb->State == NULL) {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto Fail;
    }
    RtlZeroMemory(Vcb->State, gOps->StateBytes);
    KeAcquireGuardedMutex(&Vcb->Lock);
    Status = gOps->Mount(Vcb->State, CoreRead, Vcb, Vcb->Bytes, &Vcb->Info);
    if (NT_SUCCESS(Status)) {
        Vcb->RootIno = gOps->Root(Vcb->State);
    }
    KeReleaseGuardedMutex(&Vcb->Lock);
    TRACE(TAG4('F', 'M', 'N', 'T'), (ULONG)Status, Vcb->Bytes);
    if (!NT_SUCCESS(Status)) {
        Status = STATUS_UNRECOGNIZED_VOLUME;
        goto Fail;
    }
    Vdo->StackSize = (CCHAR)(Target->StackSize + 1);
    Vdo->SectorSize = (USHORT)Sector;
    Vdo->Flags |= DO_DIRECT_IO;
    Vpb->DeviceObject = Vdo;
    Vpb->SerialNumber = Vcb->Info.Serial;
    Label = (ULONG)wcsnlen(Vcb->Info.Label, 32);
    RtlCopyMemory(Vpb->VolumeLabel, Vcb->Info.Label, Label * sizeof(WCHAR));
    Vpb->VolumeLabelLength = (USHORT)(Label * sizeof(WCHAR));
    Vdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
Fail:
    if (Vcb->Bounce != NULL) {
        ExFreePoolWithTag(Vcb->Bounce, W64FS_TAG);
    }
    if (Vcb->State != NULL) {
        ExFreePoolWithTag(Vcb->State, W64FS_TAG);
    }
    IoDeleteDevice(Vdo);
    return Status;
}

static NTSTATUS FsControl(VCB *Vcb, PIO_STACK_LOCATION Sp)
{
    switch (Sp->MinorFunction) {
    case IRP_MN_VERIFY_VOLUME:
        if (Vcb != NULL && Vcb->Vpb->RealDevice != NULL) {
            Vcb->Vpb->RealDevice->Flags &= ~DO_VERIFY_VOLUME;
        }
        return STATUS_SUCCESS;                      /* the media never changes */
    case IRP_MN_USER_FS_REQUEST:
    case IRP_MN_KERNEL_CALL:
        switch (Sp->Parameters.FileSystemControl.FsControlCode) {
        case FSCTL_IS_VOLUME_MOUNTED:
        case FSCTL_IS_PATHNAME_VALID:
            return STATUS_SUCCESS;
        case FSCTL_LOCK_VOLUME:
        case FSCTL_UNLOCK_VOLUME:
        case FSCTL_DISMOUNT_VOLUME:
            return STATUS_ACCESS_DENIED;            /* read only and never taken apart */
        default:
            return STATUS_INVALID_DEVICE_REQUEST;
        }
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}

/* ---- dispatch ---- */

static DRIVER_DISPATCH Dispatch;
static NTSTATUS Dispatch(PDEVICE_OBJECT Dev, PIRP Irp)
{
    PIO_STACK_LOCATION Sp = IoGetCurrentIrpStackLocation(Irp);
    VCB *Vcb = Dev == gFsDevice ? NULL : (VCB *)Dev->DeviceExtension;
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    BOOLEAN TopLevel = IoGetTopLevelIrp() == NULL;

    Irp->IoStatus.Information = 0;
    if (Vcb != NULL && (Sp->MajorFunction == IRP_MJ_DEVICE_CONTROL || Sp->MajorFunction == IRP_MJ_INTERNAL_DEVICE_CONTROL)) {
        IoSkipCurrentIrpStackLocation(Irp);         /* the volume's device answers */
        return IoCallDriver(Vcb->Target, Irp);
    }
    FsRtlEnterFileSystem();
    if (TopLevel) {
        IoSetTopLevelIrp(Irp);
    }
    switch (Sp->MajorFunction) {
    case IRP_MJ_CREATE:
        if (Vcb == NULL) {
            Sp->FileObject->FsContext = Sp->FileObject->FsContext2 = NULL;  /* the file system's device */
            Irp->IoStatus.Information = FILE_OPENED;
            Status = STATUS_SUCCESS;
        } else {
            Status = Create(Vcb, Irp, Sp);
        }
        break;
    case IRP_MJ_CLEANUP:
        Sp->FileObject->Flags |= FO_CLEANUP_COMPLETE;
        Status = STATUS_SUCCESS;
        break;
    case IRP_MJ_CLOSE:
        if (Sp->FileObject->FsContext2 != NULL && Vcb != NULL) {
            FcbFree((FCB *)Sp->FileObject->FsContext2);
            Sp->FileObject->FsContext = Sp->FileObject->FsContext2 = NULL;
        }
        Status = STATUS_SUCCESS;
        break;
    case IRP_MJ_READ:
        if (Vcb != NULL) {
            Status = Read(Vcb, Irp, Sp);
        }
        break;
    case IRP_MJ_QUERY_INFORMATION:
        if (Vcb != NULL) {
            Status = QueryInfo(Irp, Sp);
        }
        break;
    case IRP_MJ_SET_INFORMATION:
        if (Vcb != NULL && Sp->Parameters.SetFile.FileInformationClass == FilePositionInformation &&
            Sp->Parameters.SetFile.Length >= sizeof(FILE_POSITION_INFORMATION)) {
            Sp->FileObject->CurrentByteOffset =
                ((FILE_POSITION_INFORMATION *)Irp->AssociatedIrp.SystemBuffer)->CurrentByteOffset;
            Status = STATUS_SUCCESS;
        } else {
            Status = STATUS_MEDIA_WRITE_PROTECTED;
        }
        break;
    case IRP_MJ_QUERY_VOLUME_INFORMATION:
        if (Vcb != NULL) {
            Status = QueryVolume(Vcb, Irp, Sp);
        }
        break;
    case IRP_MJ_DIRECTORY_CONTROL:
        if (Vcb != NULL && Sp->MinorFunction == IRP_MN_QUERY_DIRECTORY) {
            Status = QueryDirectory(Vcb, Irp, Sp);
        }
        break;
    case IRP_MJ_FILE_SYSTEM_CONTROL:
        if (Vcb == NULL && Sp->MinorFunction == IRP_MN_MOUNT_VOLUME) {
            Status = Mount(Sp);
        } else {
            Status = FsControl(Vcb, Sp);
        }
        break;
    case IRP_MJ_FLUSH_BUFFERS:
    case IRP_MJ_SHUTDOWN:
        Status = STATUS_SUCCESS;
        break;
    case IRP_MJ_WRITE:
    case IRP_MJ_SET_EA:
    case IRP_MJ_SET_VOLUME_INFORMATION:
    case IRP_MJ_SET_SECURITY:
    case IRP_MJ_SET_QUOTA:
        Status = STATUS_MEDIA_WRITE_PROTECTED;
        break;
    case IRP_MJ_QUERY_EA:
        Status = STATUS_NO_EAS_ON_FILE;
        break;
    default:
        break;
    }
    if (TopLevel) {
        IoSetTopLevelIrp(NULL);
    }
    FsRtlExitFileSystem();
    Irp->IoStatus.Status = Status;
    IoCompleteRequest(Irp, IO_DISK_INCREMENT);
    return Status;
}

NTSTATUS W64fsDriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath, const W64FS_OPS *Ops)
{
    UNICODE_STRING Name;
    NTSTATUS Status;
    ULONG i;

    UNREFERENCED_PARAMETER(RegistryPath);
    gOps = Ops;
    gDriver = DriverObject;
    for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) {
        DriverObject->MajorFunction[i] = Dispatch;
    }
    RtlInitUnicodeString(&Name, Ops->DeviceName);
    Status = IoCreateDevice(DriverObject, 0, &Name, FILE_DEVICE_DISK_FILE_SYSTEM, 0, FALSE, &gFsDevice);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    gFsDevice->Flags &= ~DO_DEVICE_INITIALIZING;
    IoRegisterFileSystem(gFsDevice);                /* (never unloaded: no DriverUnload) */
    TRACE(TAG4('F', 'R', 'E', 'G'), 0, 0);
    return STATUS_SUCCESS;
}
