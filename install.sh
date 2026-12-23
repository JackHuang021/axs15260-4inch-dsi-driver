#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Build, install, or uninstall the 4" 480x800 2-lane DSI panel & touch drivers on Raspberry Pi 5.
set -euo pipefail

export PATH="/usr/local/sbin:/usr/sbin:/sbin:${PATH}"
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
KREL="$(uname -r)"
KDIR="${KDIR:-/lib/modules/${KREL}/build}"

OVERLAY_NAME="dsi-4inch-480x800"
PANEL_MOD="panel-dsi-4inch-480x800"

BOOT_DIR=""
CONFIG=""
OVERLAY_DIR=""
MODULES_LOAD="/etc/modules-load.d/${OVERLAY_NAME}.conf"

ACTION="install"
DSI_PORT=""
DISABLE_TOUCH=0

say() { printf '%s\n' "$*"; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

usage() {
	cat <<EOF
Usage: $0 [options]

Options:
  --dsi0            Configure for CAM/DISP 0 (dsi0 / i2c-10 / GPIO34 IRQ)
  --dsi1            Configure for CAM/DISP 1 (dsi1 / i2c-11 / GPIO46 IRQ)
  --disable-touch   Disable the AXS15260 touchscreen node in config.txt
  --uninstall       Remove installed modules, overlay, and config.txt entries
  -h, --help        Show this help message

If neither --dsi0 nor --dsi1 is given, the script auto-detects which CAM/DISP
connector has the panel MCU (0x45), falling back to --dsi0.

Environment:
  KDIR   Kernel headers directory (default: /lib/modules/\$(uname -r)/build)
EOF
}

parse_args() {
	while [[ $# -gt 0 ]]; do
		case "$1" in
			--dsi0)          DSI_PORT="dsi0" ;;
			--dsi1)          DSI_PORT="dsi1" ;;
			--disable-touch) DISABLE_TOUCH=1 ;;
			--uninstall)     ACTION="uninstall" ;;
			-h|--help)       usage; exit 0 ;;
			*)               usage; die "unknown option: $1" ;;
		esac
		shift
	done
}

detect_boot() {
	if [[ -f /boot/firmware/config.txt ]]; then
		BOOT_DIR=/boot/firmware
	elif [[ -f /boot/config.txt ]]; then
		BOOT_DIR=/boot
	else
		die "cannot find config.txt in /boot/firmware or /boot"
	fi
	CONFIG="${BOOT_DIR}/config.txt"
	OVERLAY_DIR="${BOOT_DIR}/overlays"
}

check_prereqs() {
	[[ -d "$KDIR" ]] || die "kernel headers not found at $KDIR.
Install them first:
  sudo apt update
  sudo apt install build-essential device-tree-compiler linux-headers-rpi-2712"

	local major minor
	major="$(uname -r | cut -d. -f1)"
	minor="$(uname -r | cut -d. -f2)"
	if (( major < 5 || (major == 5 && minor < 10) )); then
		die "kernel $(uname -r) is too old; at least 5.10 is required"
	fi

	command -v make   >/dev/null || die "make is missing (sudo apt install build-essential)"
	command -v gcc    >/dev/null || die "gcc is missing (sudo apt install build-essential)"
	command -v dtc    >/dev/null || die "dtc is missing (sudo apt install device-tree-compiler)"
	command -v depmod >/dev/null || die "depmod is missing (sudo apt install kmod)"

	if [[ ! -f "$KDIR/Module.symvers" ]]; then
		say "WARNING: $KDIR/Module.symvers is missing; install matching linux-headers if modprobe fails."
	fi
}

detect_dsi_port() {
	local sudo="$1"

	if [[ -n "$DSI_PORT" ]]; then
		return
	fi

	if [[ -d /sys/bus/i2c/devices/10-0045 ]]; then
		DSI_PORT="dsi0"
		say "==> Auto-detected panel MCU on CAM/DISP 0 (dsi0 / i2c-10)"
		return
	fi
	if [[ -d /sys/bus/i2c/devices/11-0045 ]]; then
		DSI_PORT="dsi1"
		say "==> Auto-detected panel MCU on CAM/DISP 1 (dsi1 / i2c-11)"
		return
	fi

	if command -v dtoverlay >/dev/null && command -v python3 >/dev/null; then
		local tmpdir detected=""
		tmpdir="$(mktemp -d)"
		cat >"$tmpdir/probe-dsi-i2c.dts" <<'EOF'
/dts-v1/;
/plugin/;
/ {
	compatible = "brcm,bcm2712";
	fragment@0 { target = <&i2c_csi_dsi0>; __overlay__ { status = "okay"; }; };
	fragment@1 { target = <&i2c_csi_dsi1>; __overlay__ { status = "okay"; }; };
};
EOF
		if dtc -q -@ -I dts -O dtb -o "$tmpdir/probe-dsi-i2c.dtbo" "$tmpdir/probe-dsi-i2c.dts" 2>/dev/null; then
			$sudo modprobe i2c-dev 2>/dev/null || true
			if $sudo dtoverlay "$tmpdir/probe-dsi-i2c.dtbo" 2>/dev/null; then
				sleep 0.3
				detected="$($sudo python3 - <<'PY' 2>/dev/null || true
import fcntl, os
I2C_SLAVE = 0x0703
for bus, port in ((10, "dsi0"), (11, "dsi1")):
    dev = f"/dev/i2c-{bus}"
    if not os.path.exists(dev):
        continue
    try:
        fd = os.open(dev, os.O_RDWR)
        fcntl.ioctl(fd, I2C_SLAVE, 0x45)
        data = os.read(fd, 32)
        os.close(fd)
        if len(data) == 32 and data[0x10] == 0x50:
            print(port)
            break
    except OSError:
        pass
PY
)"
				$sudo dtoverlay -r probe-dsi-i2c 2>/dev/null || true
			fi
		fi
		rm -rf "$tmpdir"

		if [[ -n "$detected" ]]; then
			DSI_PORT="$detected"
			say "==> Auto-detected panel MCU (0x45) on ${DSI_PORT}"
			return
		fi
	fi

	DSI_PORT="dsi0"
	say "==> Could not auto-detect panel port; defaulting to dsi0 (use --dsi1 for CAM/DISP 1)"
}

build() {
	say "==> Building kernel modules against ${KREL} ..."
	make -C "$SCRIPT_DIR" KDIR="$KDIR" -j"$(nproc)"

	say "==> Compiling device-tree overlay ..."
	dtc -@ -I dts -O dtb -o "$SCRIPT_DIR/${OVERLAY_NAME}.dtbo" \
		"$SCRIPT_DIR/${OVERLAY_NAME}-overlay.dts"
}

install_all() {
	local sudo=""
	[[ ${EUID} -eq 0 ]] || sudo="sudo"

	detect_boot
	detect_dsi_port "$sudo"

	say "==> Installing kernel modules ..."
	$sudo make -C "$SCRIPT_DIR" KDIR="$KDIR" modules_install >/dev/null
	$sudo depmod -a "$KREL"

	say "==> Installing overlay into ${OVERLAY_DIR} ..."
	$sudo install -d "$OVERLAY_DIR"
	$sudo install -m 644 "$SCRIPT_DIR/${OVERLAY_NAME}.dtbo" "$OVERLAY_DIR/"

	local overlay_line="dtoverlay=${OVERLAY_NAME}"
	[[ "$DSI_PORT" == "dsi0" ]] && overlay_line="${overlay_line},dsi0"
	(( DISABLE_TOUCH )) && overlay_line="${overlay_line},disable_touch"

	say "==> Updating ${CONFIG} (${overlay_line}) ..."
	$sudo sed -i "/^# >>> ${OVERLAY_NAME} >>>$/,/^# <<< ${OVERLAY_NAME} <<<$/d" "$CONFIG"
	{
		echo ""
		echo "# >>> ${OVERLAY_NAME} >>>"
		echo "[all]"
		if ! grep -qE '^[[:space:]]*dtoverlay=vc4-kms-v3d([,[:space:]-]|$)' "$CONFIG"; then
			echo "dtoverlay=vc4-kms-v3d"
		fi
		echo "$overlay_line"
		echo "# <<< ${OVERLAY_NAME} <<<"
	} | $sudo tee -a "$CONFIG" >/dev/null

	say "==> Writing ${MODULES_LOAD} ..."
	if (( DISABLE_TOUCH )); then
		printf 'axs-panel-mcu\n%s\n' "$PANEL_MOD" | $sudo tee "$MODULES_LOAD" >/dev/null
	else
		printf 'axs-panel-mcu\naxs15260-ts\n%s\n' "$PANEL_MOD" | $sudo tee "$MODULES_LOAD" >/dev/null
	fi

	say ""
	say "Done. Reboot to apply the overlay and load the modules:"
	say "  sudo reboot"
	say ""
	say "After reboot:"
	say "  dmesg | grep -Ei 'dsi-4inch|axs|rp1.?dsi'"
	say "  cat /sys/class/drm/card*-DSI-*/status"
	say "  cat /sys/class/backlight/axs-panel-bl/brightness"
	say "  grep -A5 -i axs /proc/bus/input/devices"
	say "  grep -i axs /proc/interrupts"
}

uninstall_all() {
	local sudo=""
	[[ ${EUID} -eq 0 ]] || sudo="sudo"

	detect_boot

	say "==> Removing installed modules ..."
	$sudo rm -f \
		"/lib/modules/${KREL}/updates/${PANEL_MOD}.ko"* \
		"/lib/modules/${KREL}/updates/axs15260-ts.ko"* \
		"/lib/modules/${KREL}/updates/axs-panel-mcu.ko"* \
		"/lib/modules/${KREL}/extra/${PANEL_MOD}.ko"* \
		"/lib/modules/${KREL}/extra/axs15260-ts.ko"* \
		"/lib/modules/${KREL}/extra/axs-panel-mcu.ko"*
	$sudo depmod -a "$KREL"

	say "==> Removing overlay and config.txt entries ..."
	$sudo rm -f "$OVERLAY_DIR/${OVERLAY_NAME}.dtbo"
	$sudo rm -f "$MODULES_LOAD"
	$sudo sed -i "/^# >>> ${OVERLAY_NAME} >>>$/,/^# <<< ${OVERLAY_NAME} <<<$/d" "$CONFIG"

	say "Done. Reboot to complete removal:"
	say "  sudo reboot"
}

parse_args "$@"
case "$ACTION" in
	install)   check_prereqs; build; install_all ;;
	uninstall) uninstall_all ;;
esac
