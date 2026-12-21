#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# Every check that runs without a tablet, in one go:
#
#   sh tools/test-all.sh
#
# Steps whose tools are missing are reported as skipped, not passed. The
# ESP tests run on Linux and need root for the ownership receipt; they use
# sudo -n when it needs no password, else only the parts that run as a
# user. LLVM_DIR=DIR names a clang + ld.lld for the selector build.
# Exit status is 0 only when nothing failed.
cd "$(dirname "$0")/.." || exit 1

ok=0 failed=0 skipped=0 failed_names=
out=$(mktemp -d) || exit 1
trap 'rm -rf "$out"' EXIT

step() {	# name command...
	name=$1; shift
	if "$@" >"$out/log" 2>&1; then
		ok=$((ok + 1)); echo "ok    $name"
	else
		failed=$((failed + 1)); failed_names="$failed_names
  $name"
		echo "FAIL  $name"; sed 's/^/      /' "$out/log" | tail -n 20
	fi
}
skip() { skipped=$((skipped + 1)); echo "skip  $1 ($2)"; }
have() { command -v "$1" >/dev/null 2>&1; }

# Shell scripts parse.
for f in tools/inject/update-binary tools/inject/reclaim.sh tools/inject/make-zip.sh \
	tools/visor-next tools/esp/make-esp.sh tools/setup-deps.sh tools/restore.sh \
	tools/test-visor-next.sh; do
	[ -f "$f" ] && step "sh -n $f" sh -n "$f"
done

# Host C tools build cleanly.
if have cc; then
	step "piano-inject builds (-Wall -Wextra -Werror)" \
		cc -O2 -Wall -Wextra -Werror -o "$out/piano-inject" tools/inject/piano-inject.c
	if [ "$(uname -s)" = Linux ]; then
		step "piano-esp builds (-Wall -Wextra -Werror)" \
			cc -O2 -Wall -Wextra -Werror -o "$out/piano-esp" tools/inject/piano-esp.c
	else
		skip "piano-esp build" "Linux only"
	fi
	san=
	cc -fsanitize=address,undefined -x c -o "$out/s" - <<-EOF 2>/dev/null && san="-fsanitize=address,undefined"
	int main(void) { return 0; }
	EOF
	step "charger test builds${san:+ (with sanitizers)}" \
		cc -O1 -g -Wall -Wextra -Werror $san -o "$out/test-charger" \
		selector/test-charger.c selector/charger.c
	[ -x "$out/test-charger" ] && step "charger: device tree and bootconfig" "$out/test-charger"
else
	skip "host C builds" "no cc"
fi

# The selector: freestanding AArch64, no absolute relocations (the Makefile checks).
llvm=
for d in ${LLVM_DIR:-} /usr/bin /opt/homebrew/opt/llvm/bin /usr/lib/llvm-*/bin; do
	[ -x "$d/clang" ] && [ -x "$d/ld.lld" ] && { llvm=$d; break; }
done
if [ -n "$llvm" ]; then
	step "selector builds for AArch64" make -s -C selector LLVM="$llvm" LLD="$llvm" OUT="$out/sel"
else
	skip "selector build" "no clang + ld.lld"
fi

# Visor tool.
step "visor-next on a fake ESP" sh tools/test-visor-next.sh

# ESP and GPT tool.
if [ "$(uname -s)" != Linux ]; then
	skip "piano-esp tests" "Linux only"
elif have python3 && have gcc; then
	if [ "$(id -u)" = 0 ]; then
		step "piano-esp: GPT and reclaim" python3 tools/inject/test-esp.py
	elif have sudo && sudo -n true 2>/dev/null; then
		step "piano-esp: GPT and reclaim (sudo)" sudo -n python3 tools/inject/test-esp.py
	else
		step "piano-esp: GPT" python3 tools/inject/test-esp.py GPTTests
		skip "piano-esp: reclaim" "needs root for the receipt owner check"
	fi
else
	skip "piano-esp tests" "no python3 or gcc"
fi

# Our Visor patches apply, in make-esp.sh's order, to the pinned Visor.
if [ -d deps/visor/.git ] || have git; then
	v=$out/visor
	url=$(sed -n 's/^VISOR_URL=//p' tools/esp/make-esp.sh)
	commit=$(sed -n 's/^VISOR_COMMIT=\([0-9a-f]*\).*/\1/p' tools/esp/make-esp.sh)
	patches=$(sed -n 's/^for p in \(visor-[a-z -]*\); do$/\1/p' tools/esp/make-esp.sh)
	apply_visor() {
		if [ -d deps/visor/.git ]; then git clone -q deps/visor "$v"
		else git clone -q "$url" "$v"; fi || return 1
		git -C "$v" checkout -q "$commit" || return 1
		for p in $patches; do
			git -C "$v" apply "$PWD/tools/esp/$p.patch" || { echo "$p does not apply"; return 1; }
		done
	}
	[ -n "$patches" ] && step "Visor patches apply ($(echo $patches | wc -w | tr -d ' '))" apply_visor
else
	skip "Visor patches" "no git"
fi

# Built ZIPs, when there are some.
if [ -f dist/piano-uefi-installer.zip ] && have python3; then
	step "recovery ZIPs" python3 tools/inject/verify-zips.py dist/piano-uefi
else
	skip "recovery ZIPs" "none in dist/"
fi

echo
echo "$ok passed, $failed failed, $skipped skipped"
[ "$failed" = 0 ] || { echo "Failed:$failed_names"; exit 1; }
