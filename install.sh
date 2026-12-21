#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
#
# Build and install the 4" 480x800 2-lane DSI overlay and AXS15260 touchscreen
# driver on Orange Pi Zero 3W (Allwinner A733 / sun60iw2).
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
KREL="$(uname -r)"
KDIR="${KDIR:-/lib/modules/${KREL}/build}"
OVERLAY_DIR="/boot/overlay-user"
OVERLAY_NAME="dsi-4inch-480x800"
DTBO="${OVERLAY_NAME}.dtbo"
DTS="${OVERLAY_NAME}-overlay.dts"
MODULE="axs15260-ts"
ENV_FILE=""
BUILD_DIR=""

say() { printf '%s\n' "$*"; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

cleanup() {
	[[ -n "$BUILD_DIR" && -d "$BUILD_DIR" ]] && rm -rf "$BUILD_DIR"
}
trap cleanup EXIT

usage() {
	cat <<EOF
Usage: sudo $0 [--uninstall|--help]

Builds against the running kernel ($KREL) and installs:

  ${MODULE}.ko          AXS15260 touchscreen driver (I2C 0x3B, IRQ + wakeup)
  ${DTBO}   2-lane DSI panel, backlight, and touch overlay

The overlay is enabled via user_overlays in /boot/armbianEnv.txt or
/boot/orangepiEnv.txt (whichever exists).

Environment:
  KDIR   kernel build directory (default: /lib/modules/\$(uname -r)/build)
EOF
}

detect_env() {
	if [[ -f /boot/armbianEnv.txt ]]; then
		ENV_FILE=/boot/armbianEnv.txt
	elif [[ -f /boot/orangepiEnv.txt ]]; then
		ENV_FILE=/boot/orangepiEnv.txt
	else
		die "cannot find /boot/armbianEnv.txt or /boot/orangepiEnv.txt"
	fi
}

check_prereqs() {
	[[ ${EUID} -eq 0 ]] || die "run as root: sudo $0"
	[[ -d "$KDIR" ]] || die "kernel build tree not found at $KDIR"
	[[ -f "$KDIR/Module.symvers" ]] || \
		say "WARNING: $KDIR/Module.symvers is missing; modpost warnings may occur."
	command -v make   >/dev/null || die "make is missing"
	command -v gcc    >/dev/null || die "gcc is missing"
	command -v dtc    >/dev/null || die "dtc is missing (install device-tree-compiler)"
	command -v depmod >/dev/null || die "depmod is missing (install kmod)"
	detect_env
}

build() {
	BUILD_DIR="$(mktemp -d)"
	cp "$SCRIPT_DIR/axs15260-ts.c" "$BUILD_DIR/"
	printf 'obj-m := axs15260-ts.o\n' > "$BUILD_DIR/Makefile"

	say "==> Building ${MODULE}.ko against $KREL ..."
	make -C "$KDIR" M="$BUILD_DIR" modules

	say "==> Building $DTBO ..."
	dtc -@ -I dts -O dtb -o "$BUILD_DIR/$DTBO" "$SCRIPT_DIR/$DTS"
}

backup() {
	local src="$1"
	[[ -e "$src" ]] || return 0
	local dst
	dst="${src}.bak-$(date +%Y%m%d-%H%M%S)"
	cp -a "$src" "$dst"
	say "    backup: $dst"
}

enable_overlay() {
	backup "$ENV_FILE"
	if grep -q '^user_overlays=' "$ENV_FILE"; then
		if grep -qE "(^|[[:space:]])${OVERLAY_NAME}([[:space:]]|\$)" "$ENV_FILE"; then
			say "==> $ENV_FILE already loads ${OVERLAY_NAME}"
		else
			sed -i "s/^user_overlays=.*/& ${OVERLAY_NAME}/" "$ENV_FILE"
			say "==> Added ${OVERLAY_NAME} to user_overlays"
		fi
	else
		printf 'user_overlays=%s\n' "$OVERLAY_NAME" >> "$ENV_FILE"
		say "==> Added user_overlays=${OVERLAY_NAME}"
	fi
}

disable_overlay() {
	[[ -f "$ENV_FILE" ]] || return 0
	backup "$ENV_FILE"
	awk -v ov="$OVERLAY_NAME" '
		/^user_overlays=/ {
			n = split(substr($0, 15), a, /[ \t]+/)
			out = "user_overlays="
			for (i = 1; i <= n; i++)
				if (a[i] != "" && a[i] != ov)
					out = out (out == "user_overlays=" ? "" : " ") a[i]
			print out
			next
		}
		{ print }
	' "$ENV_FILE" > "${ENV_FILE}.tmp"
	mv "${ENV_FILE}.tmp" "$ENV_FILE"
	say "==> Removed ${OVERLAY_NAME} from user_overlays"
}

install_all() {
	local kextra="/lib/modules/${KREL}/extra"

	say "==> Installing ${MODULE}.ko into $kextra ..."
	install -d "$kextra"
	backup "$kextra/${MODULE}.ko"
	install -m 644 "$BUILD_DIR/${MODULE}.ko" "$kextra/${MODULE}.ko"
	depmod -a

	say "==> Installing $DTBO into $OVERLAY_DIR ..."
	install -d "$OVERLAY_DIR"
	backup "$OVERLAY_DIR/$DTBO"
	install -m 644 "$BUILD_DIR/$DTBO" "$OVERLAY_DIR/$DTBO"

	enable_overlay
	sync

	say ""
	say "Done. Reboot to apply:"
	say "  sudo reboot"
	say ""
	say "Verification commands after reboot:"
	say "  cat /sys/class/drm/card0-DSI-1/status"
	say "  dmesg | grep -i axs15260"
	say "  cat /proc/bus/input/devices | grep -A4 axs15260"
}

uninstall_all() {
	local kextra="/lib/modules/${KREL}/extra"

	detect_env

	say "==> Unloading ${MODULE} ..."
	rmmod axs15260_ts 2>/dev/null || true

	say "==> Removing module and overlay ..."
	rm -f "$kextra/${MODULE}.ko"
	depmod -a
	rm -f "$OVERLAY_DIR/$DTBO"
	disable_overlay

	say "Done. Reboot to drop the overlay."
}

case "${1:-}" in
	"")          check_prereqs; build; install_all ;;
	--uninstall) detect_env; uninstall_all ;;
	--help|-h)   usage ;;
	*)           usage; exit 1 ;;
esac
