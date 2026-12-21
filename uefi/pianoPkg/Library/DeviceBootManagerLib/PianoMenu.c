/** @file
  Piano UEFI tools: a large-text menu for the "firmware settings" button of
  Visor, which sets EFI_OS_INDICATIONS_BOOT_TO_FW_UI and restarts. Volume
  keys move, power selects. Recovery and fastboot are reached the way the
  selector does it for the volume keys: the restart reason goes into the
  PMIC SDAM cell that ABL reads, then the tablet restarts.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/IoLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Guid/GlobalVariable.h>
#include <Protocol/GraphicsOutput.h>

#include "Piano.h"

typedef UINT8 u8;

/* 5x7 font. */
static const u8 letters[26][7] = {
	{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, /* A */
	{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, /* B */
	{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, /* C */
	{0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}, /* D */
	{0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, /* E */
	{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, /* F */
	{0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, /* G */
	{0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, /* H */
	{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, /* I */
	{0x07,0x02,0x02,0x02,0x02,0x12,0x0C}, /* J */
	{0x11,0x12,0x14,0x18,0x14,0x12,0x11}, /* K */
	{0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, /* L */
	{0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, /* M */
	{0x11,0x11,0x19,0x15,0x13,0x11,0x11}, /* N */
	{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, /* O */
	{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, /* P */
	{0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, /* Q */
	{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, /* R */
	{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, /* S */
	{0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, /* T */
	{0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, /* U */
	{0x11,0x11,0x11,0x11,0x11,0x0A,0x04}, /* V */
	{0x11,0x11,0x11,0x15,0x15,0x15,0x0A}, /* W */
	{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, /* X */
	{0x11,0x11,0x0A,0x04,0x04,0x04,0x04}, /* Y */
	{0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}, /* Z */
};

static const u8 digits[10][7] = {
	{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},
	{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
	{0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},
	{0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
	{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},
	{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
	{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E},
	{0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
	{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},
	{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
};

static const u8 sym_space[7] = {0};
static const u8 sym_dot[7]   = {0,0,0,0,0,0x0C,0x0C};
static const u8 sym_colon[7] = {0,0x0C,0x0C,0,0x0C,0x0C,0};
static const u8 sym_dash[7]  = {0,0,0,0x1F,0,0,0};
static const u8 sym_slash[7] = {0x01,0x01,0x02,0x04,0x08,0x10,0x10};
static const u8 sym_lpar[7]  = {0x02,0x04,0x08,0x08,0x08,0x04,0x02};
static const u8 sym_rpar[7]  = {0x08,0x04,0x02,0x02,0x02,0x04,0x08};
static const u8 sym_gt[7]    = {0x08,0x04,0x02,0x01,0x02,0x04,0x08};

STATIC CONST u8 *font_glyph (CHAR8 c)
{
	if (c >= 'a' && c <= 'z')
		c = (char)(c - 'a' + 'A');
	if (c >= 'A' && c <= 'Z')
		return letters[c - 'A'];
	if (c >= '0' && c <= '9')
		return digits[c - '0'];
	switch (c) {
	case ' ': return sym_space;
	case '.': return sym_dot;
	case ':': return sym_colon;
	case '-': return sym_dash;
	case '/': return sym_slash;
	case '(': return sym_lpar;
	case ')': return sym_rpar;
	case '>': return sym_gt;
	}
	return 0;
}

#define C_BG      0x0D1117
#define C_PANEL   0x1A1F2B
#define C_BORDER  0x5CC8BE
#define C_TEXT    0xF0F0F0
#define C_DIM     0x8A93A3

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL *mGop;
STATIC UINTN                         mDiv = 1;  /* panel pixels per GOP pixel */

/* Coordinates below are for the 3200x2136 panel. */
#define P(v)  ((v) / mDiv)

STATIC
VOID
Fill (UINTN X, UINTN Y, UINTN W, UINTN H, UINT32 Color)
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL Pixel;

  Pixel.Blue     = Color & 0xFF;
  Pixel.Green    = (Color >> 8) & 0xFF;
  Pixel.Red      = (Color >> 16) & 0xFF;
  Pixel.Reserved = 0;
  mGop->Blt (mGop, &Pixel, EfiBltVideoFill, 0, 0, P (X), P (Y), MAX (P (W), 1), MAX (P (H), 1), 0);
}

STATIC
VOID
Text (UINTN X, UINTN Y, UINTN S, UINT32 Color, CONST CHAR8 *Str)
{
  for (; *Str; Str++, X += 6 * S) {
    CONST u8 *G = font_glyph (*Str);

    if (G == NULL) {
      continue;
    }
    for (UINTN R = 0; R < 7; R++) {
      for (UINTN C = 0; C < 5; C++) {
        if (G[R] & (0x10 >> C)) {
          Fill (X + C * S, Y + R * S, S, S, Color);
        }
      }
    }
  }
}

//
// The restart reason, written through the SPMI arbiter (v7, EE0) like the
// selector's keys.c: SID 0 SDAM (PPID 0x071), byte 0x48, bits 1-7, bit 0
// kept. Values as the kernel's qcom-reboot-reason driver writes them.
//
#define ARB_CORE           0x0C400000
#define ARB_CNFG           0x0C42D000
#define ARB_OBSV           0x0C440000
#define ARB_CHNLS          0x0C500000
#define PPID_SDAM          0x071
#define REASON_RECOVERY    0x01
#define REASON_BOOTLOADER  0x02

STATIC
BOOLEAN
SpmiApid (
  IN  UINT16  Ppid,
  OUT UINT16  *Apid
  )
{
  UINT32  Version = MmioRead32 (ARB_CORE);
  UINT32  Count   = MmioRead32 (ARB_CORE + 4) & 0x7FF;

  if ((Version < 0x70000000) || (Version >= 0x80000000) || (Count == 0) || (Count > 1024)) {
    return FALSE;
  }

  for (UINT32 Index = 0; Index < Count; Index++) {
    UINT32  Map = MmioRead32 (ARB_CORE + 0x2000 + 4 * Index);

    if ((Map != 0) && (((Map >> 8) & 0xFFF) == Ppid) && ((MmioRead32 (ARB_CNFG + 4 * Index) & 7) == 0)) {
      *Apid = (UINT16)Index;
      return TRUE;
    }
  }

  return FALSE;
}

/* Wait up to 1 ms for a channel command; TRUE when it finished cleanly. */
STATIC
BOOLEAN
SpmiDone (
  IN UINTN  Channel
  )
{
  for (UINTN Us = 0; Us < 1000; Us++) {
    UINT32  Status = MmioRead32 (Channel + 0x08);

    if (Status & 1) {
      return (Status & 0xE) == 0;
    }

    gBS->Stall (1);
  }

  return FALSE;
}

STATIC
BOOLEAN
SetRestartReason (
  IN UINT8  Reason
  )
{
  UINT16  Apid;
  UINTN   Channel;
  UINT8   Old;

  if (!SpmiApid (PPID_SDAM, &Apid)) {
    return FALSE;
  }

  Channel = ARB_OBSV + 0x20 * (UINTN)Apid;
  MmioWrite32 (Channel, (1U << 27) | (0x48 << 4));      // EXT_READL, 1 byte
  if (!SpmiDone (Channel)) {
    return FALSE;
  }

  Old     = (UINT8)MmioRead32 (Channel + 0x18);
  Channel = ARB_CHNLS + 0x1000 * (UINTN)Apid;
  MmioWrite32 (Channel + 0x10, (UINT8)((Old & 1) | (Reason << 1)));
  MmioWrite32 (Channel, (0U << 27) | (0x48 << 4));      // EXT_WRITEL, 1 byte
  return SpmiDone (Channel);
}

#define ITEMS  5
#define ITEM_RECOVERY  0
#define ITEM_FASTBOOT  1
#define ITEM_REBOOT    2
#define ITEM_OFF       3
#define ITEM_BACK      4

STATIC CONST CHAR8 *mTitle[ITEMS] = { "Recovery", "Fastboot", "Reboot", "Shut down", "Back" };
STATIC CONST CHAR8 *mNote[ITEMS]  = {
  "Restart into recovery",
  "Restart into the bootloader (fastboot)",
  "Restart the tablet",
  "Turn the tablet off",
  "Return to the boot menu",
};

STATIC
VOID
DrawItem (UINTN Index, BOOLEAN Selected)
{
  UINTN W = 3200;
  UINTN Y = 440 + Index * 270;

  Fill (120, Y, W - 240, 250, Selected ? C_BORDER : C_PANEL);
  Fill (128, Y + 8, W - 256, 234, C_PANEL);
  Text (220, Y + 45, 10, C_TEXT, mTitle[Index]);
  Text (220, Y + 150, 6, C_DIM, mNote[Index]);
}

BOOLEAN
PianoToolsRequested (VOID)
{
  UINT64      OsIndications;
  UINTN       Size;
  UINT32      Attributes;
  EFI_STATUS  Status;

  Size   = sizeof (OsIndications);
  Status = gRT->GetVariable (EFI_OS_INDICATIONS_VARIABLE_NAME, &gEfiGlobalVariableGuid, &Attributes, &Size, &OsIndications);
  if (EFI_ERROR (Status) || (Size != sizeof (OsIndications)) ||
      !(OsIndications & EFI_OS_INDICATIONS_BOOT_TO_FW_UI))
  {
    return FALSE;
  }

  // Once only: clear the request before the menu shows.
  OsIndications &= ~(UINT64)EFI_OS_INDICATIONS_BOOT_TO_FW_UI;
  if (OsIndications == 0) {
    gRT->SetVariable (EFI_OS_INDICATIONS_VARIABLE_NAME, &gEfiGlobalVariableGuid, 0, 0, NULL);
  } else {
    gRT->SetVariable (EFI_OS_INDICATIONS_VARIABLE_NAME, &gEfiGlobalVariableGuid, Attributes, Size, &OsIndications);
  }

  return TRUE;
}

VOID
PianoToolsRun (VOID)
{
  EFI_STATUS    Status;
  EFI_INPUT_KEY Key;
  UINTN         Sel = ITEM_BACK, Event;

  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mGop);
  if (EFI_ERROR (Status)) {
    return;
  }

  mDiv = MAX (3200 / mGop->Mode->Info->HorizontalResolution, 1);

  UINTN W = 3200;
  UINTN H = 2136;

  gST->ConOut->EnableCursor (gST->ConOut, FALSE);
  Fill (0, 0, W, H, C_BG);
  Text (120, 130, 14, C_TEXT, "PIANO UEFI");
  Fill (120, 300, W - 240, 4, C_PANEL);
  for (UINTN I = 0; I < ITEMS; I++) {
    DrawItem (I, I == Sel);
  }
  Fill (120, 1840, W - 240, 4, C_PANEL);
  Text (120, 1910, 7, C_DIM, "Volume keys to move - Power to select");

  for (;;) {
    gBS->WaitForEvent (1, &gST->ConIn->WaitForKey, &Event);
    if (EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
      continue;
    }
    if (Key.ScanCode == SCAN_UP || Key.ScanCode == SCAN_DOWN ||
        Key.ScanCode == SCAN_LEFT || Key.ScanCode == SCAN_RIGHT) {
      BOOLEAN Down = Key.ScanCode == SCAN_DOWN || Key.ScanCode == SCAN_RIGHT;
      UINTN   Next = (Sel + (Down ? 1 : ITEMS - 1)) % ITEMS;

      DrawItem (Sel, FALSE);
      DrawItem (Next, TRUE);
      Sel = Next;
      continue;
    }
    if (Key.UnicodeChar != CHAR_CARRIAGE_RETURN) {
      continue;
    }

    if (Sel == ITEM_BACK) {
      break;
    }
    if (Sel == ITEM_OFF) {
      gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
    }
    // A reason that cannot be written would make this a plain restart:
    // stay in the menu instead.
    if ((Sel == ITEM_RECOVERY) && !SetRestartReason (REASON_RECOVERY)) {
      continue;
    }
    if ((Sel == ITEM_FASTBOOT) && !SetRestartReason (REASON_BOOTLOADER)) {
      continue;
    }
    gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  }

  Fill (0, 0, W, H, 0);
  gST->ConOut->ClearScreen (gST->ConOut);
  gST->ConOut->EnableCursor (gST->ConOut, TRUE);
}
