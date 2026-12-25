#!/bin/zsh
# SPDX-License-Identifier: MIT
# Host-side USB-C DFU boot runner for J514s (MacBook Pro 14" M3 Pro / Mac15,6 / T6030).
# Supports both automated WinPE install (--winpe) and installed internal Windows boot (--internal).
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: boot.sh [options]

Modes:
  --winpe                  Boot Mu UEFI + appended WinPE RAMdisk for automated install (default)
  --internal               Boot Mu UEFI directly into internal ANS Windows installation

Options:
  --device DEV             Explicit Aura proxy USB CDC serial device (auto-detects if omitted)
  --guest-serial DEV       Explicit secondary USB CDC device for guest serial=cdc
  --serial MODE            Serial mode: auto, cdc, capture, disabled (default: auto)
  --no-chainload           Skip chainloading aura-windows.macho (if already resident)
  --no-mtp                 Disable MTP keyboard/trackpad handoff (fallback)
  --no-usb                 Disable non-proxy USB-C passthrough (fallback)
  --no-pcie                Disable PCIe / Wi-Fi / Bluetooth / SD handoff (fallback)
  --no-cpufreq             Leave the CPU clusters at their iBoot state (no boot DVFS)
  --no-unified-display     Disable J514s unified GPU+DCP display handoff (fallback to BasicDisplay)
  --no-reboot              Stay in Aura proxy on Windows shutdown/reboot instead of hardware rebooting
  --validate-only          Generate & validate profile JSON without touching hardware
  --kit-dir PATH           Path to kit root (default: parent of scripts/)
  --out PATH               Directory for retained boot logs (default: logs/boot-<timestamp>)
  -h, --help               Show this help
EOF
}

script_dir=${0:A:h}
kit_dir=${script_dir:h}
mode="winpe"
device=""
guest_serial=""
serial_mode="auto"
do_chainload=1
enable_mtp=1
enable_usb=1
enable_pcie=1
enable_cpufreq=1
enable_unified_display=1
reboot_on_exit=1
validate_only=0
out_dir=""

while (($# > 0)); do
    case "$1" in
        --winpe)         mode="winpe"; shift ;;
        --internal)      mode="internal"; shift ;;
        --device)        device=${2:?missing --device}; shift 2 ;;
        --guest-serial)  guest_serial=${2:?missing --guest-serial}; shift 2 ;;
        --serial)        serial_mode=${2:?missing --serial}; shift 2 ;;
        --no-chainload)  do_chainload=0; shift ;;
        --no-mtp)             enable_mtp=0; shift ;;
        --no-usb)             enable_usb=0; shift ;;
        --no-pcie)            enable_pcie=0; shift ;;
        --no-cpufreq)         enable_cpufreq=0; shift ;;
        --no-unified-display) enable_unified_display=0; shift ;;
        --no-reboot)          reboot_on_exit=0; shift ;;
        --validate-only) validate_only=1; shift ;;
        --kit-dir)       kit_dir=${2:?missing --kit-dir}; shift 2 ;;
        --out)           out_dir=${2:?missing --out}; shift 2 ;;
        -h|--help)       usage; exit 0 ;;
        *)               print -u2 "Unknown option: $1"; usage >&2; exit 2 ;;
    esac
done

images_dir="$kit_dir/images"
proxy_dir="$kit_dir/aura/proxyclient"
python_bin="$kit_dir/aura/.venv/bin/python"
[[ -x $python_bin ]] || python_bin=$(command -v python3)

mu_fd="$images_dir/MACBOOKPRO14M3PRO_EFI.fd"
aura_win="$images_dir/aura-windows.macho"
winpe_img="$images_dir/winpe-appended.img"

[[ -f $mu_fd ]] || { print -u2 "ERROR: Missing Mu FD: $mu_fd"; exit 2; }
[[ -f $aura_win ]] || { print -u2 "ERROR: Missing Aura Windows image: $aura_win"; exit 2; }
if [[ $mode == "winpe" ]]; then
    [[ -f $winpe_img ]] || { print -u2 "ERROR: Missing WinPE appended image: $winpe_img"; exit 2; }
fi

if [[ -z $out_dir ]]; then
    stamp=$(date +%Y%m%d-%H%M%S)
    out_dir="$kit_dir/logs/boot-${mode}-${stamp}"
fi
mkdir -p "${out_dir:h}"

# Auto-detect USB CDC ports if running against live hardware.
if [[ $validate_only -eq 0 ]]; then
    if [[ -z $device ]]; then
        ports=(/dev/cu.usbmodem*(N))
        if (( ${#ports[@]} == 0 )); then
            print -u2 "ERROR: No /dev/cu.usbmodem* Aura proxy devices detected."
            print -u2 "Ensure the M3 Pro is booted into Aurora Stage 1 and connected via USB-C DFU port."
            exit 3
        fi
        device=${ports[1]}
        if [[ $serial_mode == "auto" ]]; then
            if (( ${#ports[@]} >= 2 )); then
                serial_mode="cdc"
                guest_serial=${ports[2]}
            else
                serial_mode="capture"
            fi
        fi
    elif [[ $serial_mode == "auto" ]]; then
        if [[ -n $guest_serial ]]; then
            serial_mode="cdc"
        else
            serial_mode="capture"
        fi
    fi
else
    [[ $serial_mode != "auto" ]] || serial_mode="capture"
fi

# Chainload aura-windows.macho over Stage 1 plain proxy if requested.
if [[ $validate_only -eq 0 && $do_chainload -eq 1 ]]; then
    print "Chainloading $aura_win via $device..."
    AURADEVICE="$device" M1N1DEVICE="$device" "$python_bin" "$proxy_dir/tools/chainload.py" "$aura_win"
    print "Waiting for Aura Windows resident to re-enumerate on USB CDC..."
    sleep 3
    # Re-detect ports after chainload (Windows resident exposes 2 CDC endpoints).
    ports=(/dev/cu.usbmodem*(N))
    if (( ${#ports[@]} >= 1 )); then
        device=${ports[1]}
        if [[ $serial_mode == "cdc" || ( $serial_mode == "capture" && ${#ports[@]} -ge 2 ) ]]; then
            if [[ -z $guest_serial && ${#ports[@]} -ge 2 ]]; then
                serial_mode="cdc"
                guest_serial=${ports[2]}
            fi
        fi
    fi
fi

# Compute exact SHA-256 hashes and generate pinned aura.windows.boot.v1 profile JSON.
profile_file=$(mktemp "${TMPDIR:-/tmp}/j514s-profile.XXXXXX")
trap 'rm -f "$profile_file"' EXIT

python3 - "$profile_file" "$mode" "$mu_fd" "$winpe_img" "$serial_mode" "$enable_mtp" "$enable_usb" "$enable_pcie" "$enable_cpufreq" "$enable_unified_display" "$reboot_on_exit" <<'PY'
import hashlib, json, os, sys
from pathlib import Path

out_path, mode, mu_fd, winpe_img, serial_mode, enable_mtp, enable_usb, enable_pcie, enable_cpufreq, enable_unified_display, reboot_on_exit = sys.argv[1:]

def sha256(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        while chunk := f.read(4 * 1024 * 1024):
            h.update(chunk)
    return h.hexdigest()

mu_path = Path(mu_fd).resolve()
profile_dir = Path(out_path).resolve().parent
profile = {
    "schema": "aura.windows.boot.v1",
    "name": f"j514s-windows-{mode}",
    "target": {
        "chip_id": "0x6030",
        "model": "Mac15,6",
    },
    "mu": {
        "path": os.path.relpath(mu_path, profile_dir),
        "sha256": sha256(mu_path),
        "entry_offset": "0x0",
    },
    "framebuffer": "bgra-shadow",
    "unified_display": "j514s-v1" if enable_unified_display == "1" else "disabled",
    "usb": "j514s-v1" if enable_usb == "1" else "disabled",
    "mtp": "j514s-v1" if enable_mtp == "1" else "disabled",
    "pcie": "j514s-v1" if enable_pcie == "1" else "disabled",
    "tso": True,
    # aura raises the J514s clusters for boot only when the profile asks
    # (j514s-boot-v1: P-cluster target from the ADT ladder).
    "cpufreq": "boot-dvfs" if enable_cpufreq == "1" else "disabled",
    "serial": serial_mode,
    "on_reset": "reboot" if reboot_on_exit == "1" else "stay",
    "on_poweroff": "reboot" if reboot_on_exit == "1" else "stay",
}

if mode == "winpe":
    w_path = Path(winpe_img).resolve()
    profile["append"] = [
        {
            "path": os.path.relpath(w_path, profile_dir),
            "sha256": sha256(w_path),
            "offset": "0x1e00000",
        }
    ]

Path(out_path).write_text(json.dumps(profile, indent=2) + "\n", encoding="utf-8")
PY

print "Validating boot profile ($mode, serial=$serial_mode, usb=$enable_usb, mtp=$enable_mtp, pcie=$enable_pcie, cpufreq=$enable_cpufreq, reboot=$reboot_on_exit)..."
"$python_bin" "$proxy_dir/tools/boot_windows.py" validate --profile "$profile_file"

if [[ $validate_only -eq 1 ]]; then
    print "Profile validation PASSED (hardware untouched)."
    exit 0
fi

boot_args=(
    "$proxy_dir/tools/boot_windows.py" boot
    --profile "$profile_file"
    --device "$device"
    --out "$out_dir"
)
if [[ $serial_mode == "cdc" && -n $guest_serial ]]; then
    boot_args+=(--guest-serial-device "$guest_serial")
fi

print "Launching J514s Windows ($mode) on $device -> logs in $out_dir ..."
exec "$python_bin" "${boot_args[@]}"
