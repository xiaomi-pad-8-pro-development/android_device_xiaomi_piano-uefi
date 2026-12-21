#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Tests tools/visor-next on a fake ESP folder (VISOR_ESP). No root, no device.
cd "$(dirname "$0")/.." || exit 1
T=$(mktemp -d) || exit 1
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/EFI/visor" "$T/loader/entries"
cp tools/esp/boot.conf "$T/EFI/visor/"
printf 'hide=Old Thing' >>"$T/EFI/visor/boot.conf"	# no newline at the end
printf 'title   Fedora Linux\nlinux /vmlinuz\n' >"$T/loader/entries/fedora.conf"
conf=$T/EFI/visor/boot.conf
pass=0 fail=0
v() { VISOR_ESP=$T sh tools/visor-next "$@"; }
chk() {
	if eval "$2"; then pass=$((pass + 1)); echo "ok   $1"
	else fail=$((fail + 1)); echo "FAIL $1"; fi
}

v --hide "Windows Boot Manager" >/dev/null
chk "hide adds a line" 'grep -qx "hide=Windows Boot Manager" "$conf"'
chk "last line without newline kept" 'grep -qx "hide=Old Thing" "$conf"'
v --hide "Windows Boot Manager" >/dev/null
chk "hide twice gives one line" '[ "$(grep -cx "hide=Windows Boot Manager" "$conf")" = 1 ]'
chk "commented example untouched" 'grep -qx "#hide=Windows Boot Manager" "$conf"'
v --show "Windows Boot Manager" >/dev/null
chk "show removes it" '! grep -qx "hide=Windows Boot Manager" "$conf"'
v --rename "Fedora 41 [x]*" "Fedora" >/dev/null
chk "rename, title with glob characters" 'grep -qxF "rename=Fedora 41 [x]* => Fedora" "$conf"'
v --rename "Fedora 41 [x]*" "Fed" >/dev/null
chk "rename again replaces" '[ "$(grep -c "^rename=" "$conf")" = 1 ] && grep -qxF "rename=Fedora 41 [x]* => Fed" "$conf"'
v --hide "Fedora" >/dev/null
v --rename "Fedora 41 [x]*" >/dev/null
chk "undo rename keeps other lines" '! grep -q "^rename=" "$conf" && grep -qx "hide=Fedora" "$conf"'
chk "Android cannot be hidden" '! v --hide Android 2>/dev/null && ! grep -qx "hide=Android" "$conf"'
chk "a title with => is refused" '! v --rename "a=>b" c 2>/dev/null'
chk "--names lists the rules" '[ "$(v --names)" = "$(printf "hide=Old Thing\nhide=Fedora")" ]'
chk "rest of boot.conf unchanged" '[ "$(grep -v -e "^hide=" -e "^rename=" "$conf")" = "$(grep -v -e "^hide=" -e "^rename=" tools/esp/boot.conf)" ]'
v "Fedora Linux" >/dev/null
chk "one-shot file written" '[ "$(cat "$T/EFI/visor/oneshot")" = "Fedora Linux" ]'
v --cancel >/dev/null
chk "one-shot cancelled" '[ ! -e "$T/EFI/visor/oneshot" ]'
chk "--list finds entries" 'v --list | grep -qx "Fedora Linux"'

echo "$pass passed, $fail failed"
[ "$fail" = 0 ]
