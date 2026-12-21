# User guide

For owners of a Xiaomi Pad 8 Pro (piano) who want a boot menu in front of
Android. Simple steps; the details are in [DETAILS.md](DETAILS.md).

## What you get

When the tablet starts, after the Mi logo:

| You do | The tablet |
| --- | --- |
| nothing | shows **Visor**, the boot menu, and starts Android after 5 seconds |
| hold **volume down** | goes to fastboot |
| hold **volume up** | goes to recovery |
| plug in a charger while it is off | shows Android's charging screen |

In Visor: volume keys move, power picks.

Android, your data and Xiaomi's own files stay as they are. Only the boot
partition gets a small extra piece, and a 512 MB partition named `esp` holds
Visor.

## Before you start

- The bootloader is unlocked.
- You have one of our recoveries: TWRP, OrangeFox, YARP or Skyward for piano.
  They come with the UEFI inside.
- Back up anything you care about.
- If SunUEFI or piano-multiboot is installed, remove it first (restore stock
  boot with that tool). Ours refuses to install over them, so nothing breaks.

## Install

1. Boot into recovery (hold volume up while starting).
2. Decrypt data if the recovery asks.
3. Install the UEFI: in Skyward, from its Multiboot page; in any of them,
   run `piano-multiboot install` in the terminal, or flash
   `piano-uefi-installer.zip`.
4. Reboot. Visor shows up after the Mi logo.

The installer keeps a copy of your original boot images on the ESP, where a
data wipe cannot reach them.

## Flashing a ROM

Flash the ROM zip in one of our recoveries as usual. Right after it, the
recovery puts the UEFI back on its own ("UEFI kept"). Nothing else to do.

This needs the UEFI on the other slot, which is the case if it was installed
before. In another recovery, flash `piano-uefi-installer.zip` again after the
ROM.

## Start another system once

To boot Linux (or anything in Visor's list) on the next start only:

- In recovery: `piano-multiboot next "Fedora Linux"` (`next -` cancels).
- On Android with root, or on Linux: `sh visor-next "Fedora Linux" --reboot`.

The start after that is back to normal.

## The menu

- **Default:** `piano-multiboot default "Fedora Linux"` in recovery.
- **Remember the last one:** on by default; Visor starts with what you booted
  last time.
- **Hide an entry:** `piano-multiboot hide "Windows Boot Manager"`;
  `show` puts it back. Android cannot be hidden.
- **Shorter name:** `piano-multiboot rename "Fedora Linux 41 (Workstation
  Edition)" "Fedora"`; `rename "Fedora Linux 41 (Workstation Edition)"`
  with no new name undoes it.

`visor-next` has the same as `--hide`, `--show`, `--rename`, `--names`.
All of them are lines in `\EFI\visor\boot.conf` on the ESP, which you can
also edit by hand. Reinstalling the UEFI keeps your hide and rename lines.

## Uninstall

In recovery: `piano-multiboot uninstall` (or flash
`piano-uefi-uninstall.zip`). Boot is put back exactly as the ROM had it, from
the copy on the ESP. The ESP stays.

`piano-multiboot uninstall-full` (or `piano-uefi-uninstall-clean.zip`) also
deletes the ESP and gives its space back to your data, if this installer
made it.

## If something goes wrong

| Problem | Do this |
| --- | --- |
| Visor does not show up | Hold volume up at the Mi logo, then `piano-multiboot status`. If a slot shows no selector, run `piano-multiboot install`. |
| A system will not start from Visor | Pick Android, or hold volume up for recovery. |
| After a ROM flash in another recovery, no Visor | Flash `piano-uefi-installer.zip` again. |
| You want stock back | `piano-multiboot uninstall` in recovery. |
| Nothing works | Hold volume down at the Mi logo for fastboot, then flash the stock `boot.img` from your ROM. |

Volume down (fastboot) and volume up (recovery) work before anything of ours
runs a screen, so there is always a way out.
