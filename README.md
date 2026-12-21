# UEFI for the Xiaomi Pad 8 Pro (piano)

UEFI and the Visor boot menu, loaded from the boot image. Nothing Xiaomi ships is replaced.

> Work in progress. Unlocked bootloader and a way back (fastboot, recovery) needed.

```
ABL ──► boot.img (kernel + selector + UEFI)
          ├─ nothing held   UEFI ──► Visor ──► Android, Linux, …
          ├─ volume down    fastboot
          └─ volume up      recovery
```

> Status: worked on the HyperOS 4.0.0.44 firmware. Being retested on 4.0.5 and the current ROM.

## Install

New here? Start with the [user guide](docs/GUIDE.md).

Run **UEFI Builder (piano)** in Actions, then flash in OrangeFox or TWRP:

| Zip | Does |
| --- | --- |
| `installer` | Installs UEFI and Visor (decrypt data first) |
| `uninstall` | Restores boot, keeps the ESP |
| `uninstall-clean` | Restores boot, gives the ESP back to data |

Back up data first. The installer refuses a boot image that SunUEFI or
piano-multiboot changed: restore stock boot with that tool first.

The installer also keeps each stock boot image, as the ROM signed it, on the
ESP (`piano/stock`), where a data wipe cannot reach it. `uninstall` puts it
back while it still holds the Android installed; otherwise it rebuilds a
plain boot image from the patched one.

A ROM update writes a plain boot image and so takes the UEFI out of the
updated slot. Our recoveries (TWRP, YARP, OrangeFox, Skyward) put it back
right after they flash a ROM zip, from the other slot. Elsewhere, flash the
installer again.

To start another system once, on the next boot only, write its title to
`\EFI\visor\oneshot` on the ESP: `sh tools/visor-next "Fedora" --reboot`
as root on Android, Linux or in recovery. Visor deletes the file and starts
that entry without the menu; the boot after is as usual.

To leave an entry out of Visor's menu or give it a shorter name:
`sh tools/visor-next --hide "Windows Boot Manager"`, `--show TITLE`,
`--rename TITLE NEW`, `--names` to list them. They are `hide=` and
`rename=` lines in `boot.conf`, and reinstalling the UEFI keeps them.

UEFI variables do not survive a restart on this tablet, so Visor also keeps
its own settings (the entry booted last, the theme in `cycle` mode) as files
in `\EFI\visor\state`. With `remember_last=1` (the default here) it starts
with the system booted last time.

Between the Mi logo and Visor the screen stays dark: the Mu-Silicium logo
and its "[Volume Up] Boot Manager" line are left out
(`uefi/patches/quiet-boot.patch`).

Details: [docs/DETAILS.md](docs/DETAILS.md)
