/** @file
  Keeps non-volatile UEFI variables across restarts in files on the ESP.

  The variable store here lives in RAM (PcdEmuVariableNvModeEnable), so
  BootOrder, the shell's bcfg, systemd-boot's LoaderEntry* and every other
  "non-volatile" variable was gone after a restart. This driver:

  - once the partition named "esp" is mounted, sets the variables saved in
    \EFI\piano\nvram-a.bin or nvram-b.bin (the newer valid one);
  - from then on, after each change of a non-volatile variable, writes all
    of them to the other file, reads it back, and only then counts it as
    the current one, so a cut in power leaves the previous file intact;
  - stops at ExitBootServices: an operating system's own runtime changes
    are not kept (the files cannot be written from there).

  Authenticated variables (Secure Boot keys) are left out.

  File: 32-byte header, then entries.
    header  "PIANO-NVRAM-1" (16 bytes, zero padded), UINT64 sequence,
            UINT32 total size, UINT32 CRC32 of the file with this field 0
    entry   EFI_GUID, UINT32 attributes, UINT32 name bytes (with the NUL),
            UINT32 data bytes, name (UTF-16), data

  Copyright (c) 2026, MUHAMMAD ALIF DANIEL BIN MOHD HAIRUL HEZZELIN.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/FileInfo.h>
#include <Guid/EventGroup.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FileHandleLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/SimpleFileSystem.h>

#define NV_MAGIC        "PIANO-NVRAM-1"
#define NV_HEADER       32
#define NV_ENTRY        28
#define NV_LIMIT        SIZE_64KB
#define NV_NAME_MAX     1024
#define NV_DIR          L"\\EFI\\piano"
// UEFI 2.8 value; Mu's MdePkg leaves the name out.
#ifndef EFI_VARIABLE_ENHANCED_AUTHENTICATED_ACCESS
#define EFI_VARIABLE_ENHANCED_AUTHENTICATED_ACCESS  0x00000080
#endif
#define NV_SKIP_ATTRS   (EFI_VARIABLE_AUTHENTICATED_WRITE_ACCESS | \
                         EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS | \
                         EFI_VARIABLE_ENHANCED_AUTHENTICATED_ACCESS)

STATIC CONST CHAR16  *mFiles[2] = { L"\\EFI\\piano\\nvram-a.bin", L"\\EFI\\piano\\nvram-b.bin" };

// The last restore and save, as text in a volatile variable that the
// debug fastboot returns for "getvar:nvram-restore" and "getvar:nvram-save":
// RELEASE builds print nothing.
STATIC EFI_GUID  mNoteGuid = {
  0x7C1E5A93, 0x2B64, 0x4D8F, { 0xA0, 0xE7, 0x93, 0xF4, 0xC1, 0x6B, 0x8D, 0x25 }
};
STATIC CHAR8  mRestoreNote[60] = "restore: no ESP yet";
STATIC CHAR8  mSaveNote[60]    = "save: none";

STATIC EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *mFs;
STATIC EFI_SET_VARIABLE                 mSetVariable;   // the store's own
STATIC EFI_EVENT                        mFsEvent, mSaveEvent, mExitEvent;

STATIC
VOID
Note (
  VOID
  )
{
  mSetVariable (L"PianoVarFileRestore", &mNoteGuid, EFI_VARIABLE_BOOTSERVICE_ACCESS, AsciiStrLen (mRestoreNote), mRestoreNote);
  mSetVariable (L"PianoVarFileSave", &mNoteGuid, EFI_VARIABLE_BOOTSERVICE_ACCESS, AsciiStrLen (mSaveNote), mSaveNote);
}
STATIC VOID                             *mFsRegistration;
STATIC UINT64                           mSequence;      // of the current file
STATIC UINTN                            mCurrent;       // its index, if mSequence
STATIC BOOLEAN                          mStarted, mExited, mBusy, mDirty;

STATIC
UINT32
Get32 (
  IN CONST UINT8  *P
  )
{
  UINT32  V;

  CopyMem (&V, P, sizeof (V));
  return V;
}

STATIC
VOID
Put32 (
  OUT UINT8   *P,
  IN  UINT32  V
  )
{
  CopyMem (P, &V, sizeof (V));
}

STATIC
UINT32
Crc (
  IN UINT8  *Data,
  IN UINTN  Size
  )
{
  UINT32  Saved, Value = 0;

  Saved = Get32 (Data + 28);
  Put32 (Data + 28, 0);
  gBS->CalculateCrc32 (Data, Size, &Value);
  Put32 (Data + 28, Saved);
  return Value;
}

// The whole file checks out: header, CRC, and every entry in bounds with a
// NUL-terminated name. Nothing is set from a file that fails any of this.
STATIC
BOOLEAN
Valid (
  IN UINT8  *Data,
  IN UINTN  Size
  )
{
  UINTN  At;

  if ((Size < NV_HEADER) || (Size > NV_LIMIT) ||
      (CompareMem (Data, NV_MAGIC, sizeof (NV_MAGIC)) != 0) ||
      (Get32 (Data + 24) != Size) || (Crc (Data, Size) != Get32 (Data + 28)))
  {
    return FALSE;
  }

  for (At = NV_HEADER; At < Size; ) {
    UINT32  Attr, Name, Bytes;

    if (Size - At < NV_ENTRY) {
      return FALSE;
    }

    Attr  = Get32 (Data + At + 16);
    Name  = Get32 (Data + At + 20);
    Bytes = Get32 (Data + At + 24);
    if (!(Attr & EFI_VARIABLE_NON_VOLATILE) || (Attr & NV_SKIP_ATTRS) ||
        (Name < 4) || (Name > NV_NAME_MAX) || (Name & 1) ||
        (Name > Size - At - NV_ENTRY) || (Bytes > Size - At - NV_ENTRY - Name) ||
        (Data[At + NV_ENTRY + Name - 1] != 0) || (Data[At + NV_ENTRY + Name - 2] != 0))
    {
      return FALSE;
    }

    At += NV_ENTRY + Name + Bytes;
  }

  return At == Size;
}

STATIC
EFI_STATUS
ReadFile (
  IN  UINTN  Index,
  OUT UINT8  **Data,
  OUT UINTN  *Size
  )
{
  EFI_FILE_PROTOCOL  *Root = NULL, *File = NULL;
  EFI_FILE_INFO      *Info;
  UINTN              InfoSize;
  EFI_STATUS         Status;

  *Data = NULL;
  *Size = 0;
  Status = mFs->OpenVolume (mFs, &Root);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Root->Open (Root, &File, (CHAR16 *)mFiles[Index], EFI_FILE_MODE_READ, 0);
  Root->Close (Root);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Info = FileHandleGetInfo (File);
  InfoSize = Info ? (UINTN)Info->FileSize : 0;
  if ((Info == NULL) || (Info->Attribute & EFI_FILE_DIRECTORY) ||
      (InfoSize < NV_HEADER) || (InfoSize > NV_LIMIT))
  {
    Status = EFI_VOLUME_CORRUPTED;
  } else {
    *Data = AllocatePool (InfoSize);
    if (*Data == NULL) {
      Status = EFI_OUT_OF_RESOURCES;
    } else {
      *Size  = InfoSize;
      Status = File->Read (File, Size, *Data);
      if (!EFI_ERROR (Status) && ((*Size != InfoSize) || !Valid (*Data, *Size))) {
        Status = EFI_VOLUME_CORRUPTED;
      }
    }
  }

  if (Info != NULL) {
    FreePool (Info);
  }

  File->Close (File);
  if (EFI_ERROR (Status) && (*Data != NULL)) {
    FreePool (*Data);
    *Data = NULL;
  }

  return Status;
}

// All non-volatile, non-authenticated variables, as one file image.
STATIC
EFI_STATUS
Collect (
  OUT UINT8  *Data,
  OUT UINTN  *Size
  )
{
  CHAR16      *Name;
  EFI_GUID    Guid;
  UINTN       At = NV_HEADER, NameSize;
  EFI_STATUS  Status;

  Name = AllocateZeroPool (NV_NAME_MAX);
  if (Name == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  ZeroMem (&Guid, sizeof (Guid));
  for ( ; ; ) {
    UINT32  Attr  = 0;
    UINTN   Bytes = 0, Length;

    NameSize = NV_NAME_MAX;
    Status   = gRT->GetNextVariableName (&NameSize, Name, &Guid);
    if (Status == EFI_NOT_FOUND) {
      Status = EFI_SUCCESS;
      break;
    }

    if (EFI_ERROR (Status)) {
      break;      // EFI_BUFFER_TOO_SMALL included: a name over 1 KiB
    }

    Status = gRT->GetVariable (Name, &Guid, &Attr, &Bytes, NULL);
    if ((Status != EFI_BUFFER_TOO_SMALL) && (Status != EFI_SUCCESS)) {
      break;
    }

    if (!(Attr & EFI_VARIABLE_NON_VOLATILE) || (Attr & NV_SKIP_ATTRS)) {
      continue;
    }

    Length = StrSize (Name);
    if ((At + NV_ENTRY > NV_LIMIT) || (Length > NV_LIMIT - At - NV_ENTRY) ||
        (Bytes > NV_LIMIT - At - NV_ENTRY - Length))
    {
      Status = EFI_OUT_OF_RESOURCES;
      break;
    }

    CopyMem (Data + At, &Guid, sizeof (Guid));
    Put32 (Data + At + 16, Attr);
    Put32 (Data + At + 20, (UINT32)Length);
    Put32 (Data + At + 24, (UINT32)Bytes);
    CopyMem (Data + At + NV_ENTRY, Name, Length);
    Status = gRT->GetVariable (Name, &Guid, &Attr, &Bytes, Data + At + NV_ENTRY + Length);
    if (EFI_ERROR (Status)) {
      break;
    }

    At += NV_ENTRY + Length + Bytes;
  }

  FreePool (Name);
  *Size = At;
  return Status;
}

STATIC
EFI_STATUS
WriteFile (
  IN UINTN  Index,
  IN UINT8  *Data,
  IN UINTN  Size
  )
{
  EFI_FILE_PROTOCOL  *Root = NULL, *Dir = NULL, *File = NULL;
  UINTN              Written = Size;
  EFI_STATUS         Status;

  Status = mFs->OpenVolume (mFs, &Root);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Root->Open (
                   Root,
                   &Dir,
                   NV_DIR,
                   EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                   EFI_FILE_DIRECTORY
                   );
  if (!EFI_ERROR (Status)) {
    Dir->Close (Dir);

    // Start from a new, empty file: an older, longer one must not leave a
    // tail. Delete closes the handle whatever it returns.
    if (!EFI_ERROR (Root->Open (Root, &File, (CHAR16 *)mFiles[Index], EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
      File->Delete (File);
      File = NULL;
    }

    Status = Root->Open (
                     Root,
                     &File,
                     (CHAR16 *)mFiles[Index],
                     EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                     0
                     );
  }

  Root->Close (Root);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = File->Write (File, &Written, Data);
  if (!EFI_ERROR (Status) && (Written != Size)) {
    Status = EFI_DEVICE_ERROR;
  }

  if (!EFI_ERROR (Status)) {
    Status = File->Flush (File);
  }

  File->Close (File);
  return Status;
}

STATIC
VOID
Save (
  VOID
  )
{
  UINT8       *Data, *Check;
  UINTN       Size = 0, CheckSize;
  UINTN       Target;
  EFI_STATUS  Status;

  if (!mStarted || mExited || mBusy || !mDirty) {
    return;
  }

  mBusy  = TRUE;
  mDirty = FALSE;
  Data   = AllocateZeroPool (NV_LIMIT);
  Status = Data ? Collect (Data, &Size) : EFI_OUT_OF_RESOURCES;
  if (!EFI_ERROR (Status)) {
    CopyMem (Data, NV_MAGIC, sizeof (NV_MAGIC));
    CopyMem (Data + 16, &(UINT64){ mSequence + 1 }, sizeof (UINT64));
    Put32 (Data + 24, (UINT32)Size);
    Put32 (Data + 28, Crc (Data, Size));

    // Never overwrite the current file.
    Target = (mSequence != 0) ? (mCurrent ^ 1) : 0;
    Status = WriteFile (Target, Data, Size);
    if (!EFI_ERROR (Status)) {
      Status = ReadFile (Target, &Check, &CheckSize);
      if (!EFI_ERROR (Status)) {
        if ((CheckSize != Size) || (CompareMem (Check, Data, Size) != 0)) {
          Status = EFI_CRC_ERROR;
        }

        FreePool (Check);
      }
    }

    if (!EFI_ERROR (Status)) {
      mSequence++;
      mCurrent = Target;
    }
  }

  if (EFI_ERROR (Status)) {
    mDirty = TRUE;    // try again with the next change
    DEBUG ((DEBUG_WARN, "PianoVarFile: save failed: %r\n", Status));
  }

  AsciiSPrint (mSaveNote, sizeof (mSaveNote), "save %r, %u bytes, seq %lu", Status, Size, mSequence);
  Note ();

  if (Data != NULL) {
    FreePool (Data);
  }

  mBusy = FALSE;
}

STATIC
VOID
EFIAPI
OnSave (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  Save ();
}

STATIC
EFI_TPL
CurrentTpl (
  VOID
  )
{
  EFI_TPL  Tpl = gBS->RaiseTPL (TPL_HIGH_LEVEL);

  gBS->RestoreTPL (Tpl);
  return Tpl;
}

// Wraps the store's SetVariable while boot services run. A change to a
// non-volatile variable (or a deletion, size 0) is saved at once when the
// caller is an application (Visor), so it is on the ESP before the restart
// that usually follows; from a driver it is saved by an event once the
// caller's TPL drops to TPL_CALLBACK, where the file system may be used.
STATIC
EFI_STATUS
EFIAPI
SetVariableHook (
  IN CHAR16    *VariableName,
  IN EFI_GUID  *VendorGuid,
  IN UINT32    Attributes,
  IN UINTN     DataSize,
  IN VOID      *Data
  )
{
  EFI_STATUS  Status;

  Status = mSetVariable (VariableName, VendorGuid, Attributes, DataSize, Data);
  if (!EFI_ERROR (Status) && !mExited &&
      ((Attributes & EFI_VARIABLE_NON_VOLATILE) || (DataSize == 0)) &&
      !(Attributes & NV_SKIP_ATTRS))
  {
    mDirty = TRUE;
    if (CurrentTpl () == TPL_APPLICATION) {
      Save ();
    } else {
      gBS->SignalEvent (mSaveEvent);
    }
  }

  return Status;
}

STATIC
VOID
Hook (
  IN BOOLEAN  On
  )
{
  EFI_TPL  Tpl = gBS->RaiseTPL (TPL_HIGH_LEVEL);

  gRT->SetVariable = On ? SetVariableHook : mSetVariable;
  gRT->Hdr.CRC32   = 0;
  gBS->CalculateCrc32 (gRT, gRT->Hdr.HeaderSize, &gRT->Hdr.CRC32);
  gBS->RestoreTPL (Tpl);
}

// The runtime table must point at the store itself before the operating
// system takes over: this driver's code is boot-services memory.
STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mStarted && !mExited) {
    gRT->SetVariable = mSetVariable;
    gRT->Hdr.CRC32   = 0;
    gBS->CalculateCrc32 (gRT, gRT->Hdr.HeaderSize, &gRT->Hdr.CRC32);
  }

  mExited = TRUE;
}

STATIC
VOID
Restore (
  IN UINT8  *Data,
  IN UINTN  Size
  )
{
  UINTN  At, Count = 0, Failed = 0;

  for (At = NV_HEADER; At < Size; ) {
    EFI_GUID  Guid;
    UINT32    Attr  = Get32 (Data + At + 16);
    UINT32    Name  = Get32 (Data + At + 20);
    UINT32    Bytes = Get32 (Data + At + 24);
    CHAR16    *Copy;

    CopyMem (&Guid, Data + At, sizeof (Guid));
    Copy = AllocateCopyPool (Name, Data + At + NV_ENTRY);   // aligned for CHAR16
    if ((Copy == NULL) ||
        EFI_ERROR (mSetVariable (Copy, &Guid, Attr, Bytes, Data + At + NV_ENTRY + Name)))
    {
      Failed++;
    } else {
      Count++;
    }

    if (Copy != NULL) {
      FreePool (Copy);
    }

    At += NV_ENTRY + Name + Bytes;
  }

  DEBUG ((DEBUG_INFO, "PianoVarFile: %u variables set, %u failed\n", Count, Failed));
  AsciiSPrint (mRestoreNote, sizeof (mRestoreNote), "restore %u set, %u failed", Count, Failed);
}

// The one GPT partition named "esp" with a file system on it.
STATIC
EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *
FindEsp (
  VOID
  )
{
  EFI_HANDLE                       *Handles = NULL;
  UINTN                            Count    = 0, Index, Found = 0;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs      = NULL;

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles))) {
    return NULL;
  }

  for (Index = 0; Index < Count; Index++) {
    EFI_PARTITION_INFO_PROTOCOL      *Part;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *This;

    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiPartitionInfoProtocolGuid, (VOID **)&Part)) ||
        (Part->Type != PARTITION_TYPE_GPT) ||
        (StrnCmp (Part->Info.Gpt.PartitionName, L"esp", 36) != 0) ||
        EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&This)))
    {
      continue;
    }

    Fs = This;
    Found++;
  }

  FreePool (Handles);
  return (Found == 1) ? Fs : NULL;    // two "esp": do not guess
}

STATIC
VOID
EFIAPI
OnFileSystem (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT8       *Data[2] = { NULL, NULL };
  UINTN       Size[2]  = { 0, 0 };
  UINTN       Index;
  UINT64      Seq[2] = { 0, 0 };
  INTN        Best   = -1;

  if (mStarted || mExited) {
    return;
  }

  mFs = FindEsp ();
  if (mFs == NULL) {
    return;     // not yet: wait for the next file system
  }

  for (Index = 0; Index < 2; Index++) {
    if (!EFI_ERROR (ReadFile (Index, &Data[Index], &Size[Index]))) {
      CopyMem (&Seq[Index], Data[Index] + 16, sizeof (UINT64));
      if ((Best < 0) || (Seq[Index] > Seq[Best])) {
        Best = (INTN)Index;
      }
    }
  }

  AsciiSPrint (mRestoreNote, sizeof (mRestoreNote), "restore: no valid file");
  if (Best >= 0) {
    Restore (Data[Best], Size[Best]);
    mSequence = Seq[Best];
    mCurrent  = (UINTN)Best;
  }

  for (Index = 0; Index < 2; Index++) {
    if (Data[Index] != NULL) {
      FreePool (Data[Index]);
    }
  }

  mStarted = TRUE;
  gBS->CloseEvent (mFsEvent);
  Note ();
  Hook (TRUE);
  DEBUG ((DEBUG_INFO, "PianoVarFile: on the ESP, sequence %lu\n", mSequence));
}

EFI_STATUS
EFIAPI
PianoVarFileInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  mSetVariable = gRT->SetVariable;

  Status = gBS->CreateEvent (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnSave, NULL, &mSaveEvent);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  OnExitBootServices,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &mExitEvent
                  );
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (mSaveEvent);
    return Status;
  }

  // Runs for every file system that appears, and once now for those
  // already there.
  mFsEvent = EfiCreateProtocolNotifyEvent (
               &gEfiSimpleFileSystemProtocolGuid,
               TPL_CALLBACK,
               OnFileSystem,
               NULL,
               &mFsRegistration
               );
  return (mFsEvent != NULL) ? EFI_SUCCESS : EFI_OUT_OF_RESOURCES;
}
