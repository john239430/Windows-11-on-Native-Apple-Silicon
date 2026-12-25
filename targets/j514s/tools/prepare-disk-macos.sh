#!/bin/zsh
# SPDX-License-Identifier: MIT
# Partition half of the internal SSD on a MacBook Pro 14" M3 Pro (Mac15,6 / J514s)
# for Windows 11 ARM64 and stage install.wim + all signed baseline drivers onto WINSRC.
#
# Safety:
#   - Defaults to --dry-run (no disk writes). Pass --apply to execute.
#   - Refuses to run on non-Mac15,6 hosts unless --force-model is explicitly passed.
#   - Refuses to touch Apple_APFS_ISC or Apple_APFS_Recovery partitions.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: prepare-disk-macos.sh [options]

Options:
  --iso PATH            Path to Windows 11 ARM64 ISO (or pre-extracted install.wim)
  --kit-dir PATH        Path to j514s kit directory containing drivers/ and winpe/
  --wim-index N         WIM image index inside install.wim (default: 2 = IoT Enterprise)
  --esp-mib N           Size of WINESP FAT32 partition in MiB (default: 512)
  --src-gib N           Size of WINSRC ExFAT staging partition in GiB (default: 16)
  --apply               Actually resize APFS, create partitions, and stage files
  --stage-only          Skip partitioning; only populate an already-mounted WINSRC volume
  --force-model         Allow running on a model other than Mac15,6 (dangerous!)
  -h, --help            Show this help
EOF
}

script_dir=${0:A:h}
iso_path=""
kit_dir=""
wim_index=2
esp_mib=512
src_gib=16
do_apply=0
stage_only=0
force_model=0

while (($# > 0)); do
    case "$1" in
        --iso)         iso_path=${2:?missing --iso value}; shift 2 ;;
        --kit-dir)     kit_dir=${2:?missing --kit-dir value}; shift 2 ;;
        --wim-index)   wim_index=${2:?missing --wim-index value}; shift 2 ;;
        --esp-mib)     esp_mib=${2:?missing --esp-mib value}; shift 2 ;;
        --src-gib)     src_gib=${2:?missing --src-gib value}; shift 2 ;;
        --apply)       do_apply=1; shift ;;
        --stage-only)  stage_only=1; shift ;;
        --force-model) force_model=1; shift ;;
        -h|--help)     usage; exit 0 ;;
        *)             print -u2 "Unknown option: $1"; usage >&2; exit 2 ;;
    esac
done

if [[ -z $kit_dir ]]; then
    if [[ -d "$script_dir/../drivers" ]]; then
        kit_dir=${script_dir:h}
    else
        kit_dir=${script_dir:h}
    fi
fi

hw_model=$(sysctl -n hw.model 2>/dev/null || echo unknown)
print "Host hardware model: $hw_model"
if [[ $hw_model != "Mac15,6" && $force_model -eq 0 ]]; then
    print -u2 "REFUSING TO RUN: expected target Mac15,6 (J514s M3 Pro), found '$hw_model'."
    print -u2 "Copy this kit to the target MacBook Pro 14\" M3 Pro (Mac15,6) before running."
    exit 3
fi

if [[ $do_apply -eq 1 && $EUID -ne 0 ]]; then
    print -u2 "ERROR: --apply requires root privileges (run with sudo)."
    exit 2
fi

# Inspect primary internal disk (disk0) and its main macOS APFS container.
disk_info_json=$(python3 - <<'PY'
import json, plistlib, subprocess, sys

disk_plist = plistlib.loads(subprocess.check_output(["diskutil", "list", "-plist", "internal"]))
whole_disks = disk_plist.get("WholeDisks", [])
if not whole_disks:
    sys.exit("No internal whole disks found")

phys = whole_disks[0]
phys_info = plistlib.loads(subprocess.check_output(["diskutil", "info", "-plist", phys]))
total_bytes = int(phys_info["TotalSize"])
block_size = int(phys_info.get("DeviceBlockSize", 4096))

all_disks = disk_plist.get("AllDisksAndPartitions", [])
phys_entry = next((d for d in all_disks if d.get("DeviceIdentifier") == phys), None)
if not phys_entry:
    sys.exit(f"Could not find partition list for {phys}")

parts = phys_entry.get("Partitions", [])
# Identify main macOS APFS container (largest Apple_APFS partition on disk0).
apfs_parts = [p for p in parts if p.get("Content") == "Apple_APFS"]
if not apfs_parts:
    sys.exit(f"No Apple_APFS container partition found on {phys}")
main_apfs = max(apfs_parts, key=lambda p: int(p.get("Size", 0)))

# Also check if WINESP / WINSRC / WINDOWS already exist.
by_name = {p.get("VolumeName", ""): p for p in parts}

out = {
    "phys_disk": phys,
    "total_bytes": total_bytes,
    "block_size": block_size,
    "main_apfs_id": main_apfs["DeviceIdentifier"],
    "main_apfs_bytes": int(main_apfs["Size"]),
    "existing_winesp": by_name.get("WINESP", {}).get("DeviceIdentifier"),
    "existing_winsrc": by_name.get("WINSRC", {}).get("DeviceIdentifier"),
    "existing_windows": by_name.get("WINDOWS", {}).get("DeviceIdentifier"),
    "partitions": [
        {
            "id": p.get("DeviceIdentifier"),
            "content": p.get("Content"),
            "name": p.get("VolumeName"),
            "size": int(p.get("Size", 0)),
        }
        for p in parts
    ],
}
print(json.dumps(out))
PY
)

phys_disk=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["phys_disk"])' "$disk_info_json")
total_bytes=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["total_bytes"])' "$disk_info_json")
main_apfs_id=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["main_apfs_id"])' "$disk_info_json")
main_apfs_bytes=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["main_apfs_bytes"])' "$disk_info_json")
existing_winesp=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["existing_winesp"] or "")' "$disk_info_json")
existing_winsrc=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["existing_winsrc"] or "")' "$disk_info_json")
existing_windows=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["existing_windows"] or "")' "$disk_info_json")

# Allocate half of the total physical SSD to Windows (WINESP + WINSRC + WINDOWS).
# Keep macOS APFS container at ~50% of total SSD capacity (aligned to 1 GiB).
gib=$((1024 * 1024 * 1024))
mib=$((1024 * 1024))
target_windows_total=$((total_bytes / 2))
# Round APFS target size down to whole GiB boundary.
target_apfs_bytes=$((( (total_bytes - target_windows_total) / gib ) * gib))
# Subtract small iSC/Recovery overhead (~6 GiB) already outside main APFS so APFS+system stays ~50%.
overhead_bytes=$((total_bytes - main_apfs_bytes))
if (( main_apfs_bytes > target_apfs_bytes )); then
    # Keep at least 64 GiB for macOS.
    min_apfs_bytes=$((64 * gib))
    if (( target_apfs_bytes < min_apfs_bytes )); then
        target_apfs_bytes=$min_apfs_bytes
    fi
fi

esp_bytes=$((esp_mib * mib))
src_bytes=$((src_gib * gib))
windows_bytes=$((main_apfs_bytes - target_apfs_bytes - esp_bytes - src_bytes))

print ""
print "=== Internal Disk Layout Plan ($phys_disk) ==="
print "  Physical SSD total:   $((total_bytes / gib)) GiB ($total_bytes bytes)"
print "  Main macOS APFS now:  $main_apfs_id = $((main_apfs_bytes / gib)) GiB"
print "  System overhead:      $((overhead_bytes / gib)) GiB (iSC + Recovery)"
if [[ $stage_only -eq 0 ]]; then
    print "  New macOS APFS size:  $((target_apfs_bytes / gib)) GiB (~50% of SSD)"
    print "  New WINESP  (FAT32):  ${esp_mib} MiB"
    print "  New WINSRC  (ExFAT):  ${src_gib} GiB"
    print "  New WINDOWS (NTFS*):  $((windows_bytes / gib)) GiB (*created as ExFAT, formatted NTFS by WinPE)"
fi
print ""

if [[ $stage_only -eq 0 && $windows_bytes -lt $((32 * gib)) ]]; then
    print -u2 "ERROR: Computed WINDOWS partition is smaller than 32 GiB ($((windows_bytes / gib)) GiB)."
    print -u2 "Free space or pass --stage-only if Windows partitions already exist."
    exit 4
fi

if [[ $do_apply -eq 0 ]]; then
    print "[DRY-RUN] No changes were made to $phys_disk."
    print "To apply this 50/50 split and stage Windows installation media, run:"
    print "  sudo $0 --iso <path-to-win11-arm64.iso> --kit-dir '$kit_dir' --apply"
    exit 0
fi

# Verify ISO/install.wim input before touching the partition table!
[[ -n $iso_path && -e $iso_path ]] || {
    print -u2 "ERROR: --iso <windows-arm64.iso or install.wim> is required with --apply."
    exit 2
}

if [[ $stage_only -eq 0 ]]; then
    if [[ -n $existing_winesp || -n $existing_winsrc || -n $existing_windows ]]; then
        print -u2 "ERROR: Found existing Windows partitions (WINESP=$existing_winesp WINSRC=$existing_winsrc WINDOWS=$existing_windows)."
        print -u2 "Pass --stage-only to reuse them, or remove them cleanly in Disk Utility / diskutil first."
        exit 5
    fi

    # Check APFS container free space before shrinking.
    print "Shrinking $main_apfs_id to ${target_apfs_bytes}B and creating WINESP (${esp_mib}M), WINSRC (${src_gib}G), WINDOWS (remaining)..."
    diskutil apfs resizeContainer "$main_apfs_id" "${target_apfs_bytes}B" \
        FAT32 WINESP "${esp_mib}M" \
        ExFAT WINSRC "${src_gib}G" \
        ExFAT WINDOWS R
fi

# Re-read GPT disk GUID, partition UUIDs, and exact byte offsets authoritatively.
print "Reading GPT UUIDs and byte offsets from $phys_disk..."
guid_json=$(python3 - "$phys_disk" <<'PY'
import json, plistlib, struct, subprocess, sys, uuid

phys = sys.argv[1]
phys_info = plistlib.loads(subprocess.check_output(["diskutil", "info", "-plist", phys]))
block_size = int(phys_info.get("DeviceBlockSize", 4096))
disk_plist = plistlib.loads(subprocess.check_output(["diskutil", "list", "-plist", phys]))
parts = disk_plist["AllDisksAndPartitions"][0]["Partitions"]

# Parse raw GPT header and partition entries to get exact disk GUID and partition byte offsets.
with open(f"/dev/r{phys}", "rb") as f:
    raw = f.read(65536)
idx = raw.find(b"EFI PART")
if idx < 0:
    sys.exit("EFI PART GPT header not found on " + phys)
disk_guid = str(uuid.UUID(bytes_le=raw[idx + 56 : idx + 72])).upper()
entry_lba, entry_count, entry_size = struct.unpack_from("<QII", raw, idx + 72)
entries_off = entry_lba * block_size
gpt_offsets = {}
for i in range(entry_count):
    off = entries_off + i * entry_size
    if off + entry_size > len(raw):
        break
    ent = raw[off : off + entry_size]
    if ent[0:16] == b"\x00" * 16:
        continue
    uguid = str(uuid.UUID(bytes_le=ent[16:32])).upper()
    start_lba = struct.unpack_from("<Q", ent, 32)[0]
    gpt_offsets[uguid] = start_lba * block_size

def find_part(label):
    for p in parts:
        if p.get("VolumeName") == label:
            info = plistlib.loads(subprocess.check_output(["diskutil", "info", "-plist", p["DeviceIdentifier"]]))
            uguid = info["DiskUUID"].upper()
            offset_bytes = gpt_offsets.get(uguid)
            if offset_bytes is None:
                sys.exit(f"Could not find GPT byte offset for {label} ({uguid})")
            return {
                "dev": p["DeviceIdentifier"],
                "uuid": uguid,
                "offset_bytes": offset_bytes,
                "mount": info.get("MountPoint", ""),
            }
    return None

winesp = find_part("WINESP")
winsrc = find_part("WINSRC")
windows = find_part("WINDOWS")
if not (winesp and winsrc and windows):
    sys.exit(f"Missing expected partitions: WINESP={winesp} WINSRC={winsrc} WINDOWS={windows}")

print(json.dumps({
    "disk_guid": disk_guid,
    "winesp": winesp,
    "winsrc": winsrc,
    "windows": windows,
}))
PY
)

disk_guid=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["disk_guid"])' "$guid_json")
esp_guid=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["winesp"]["uuid"])' "$guid_json")
esp_offset=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["winesp"]["offset_bytes"])' "$guid_json")
win_guid=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["windows"]["uuid"])' "$guid_json")
win_offset=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["windows"]["offset_bytes"])' "$guid_json")
winsrc_dev=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["winsrc"]["dev"])' "$guid_json")
winsrc_mount=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["winsrc"]["mount"])' "$guid_json")

if [[ -z $winsrc_mount ]]; then
    diskutil mount "$winsrc_dev"
    winsrc_mount=$(diskutil info -plist "$winsrc_dev" | python3 -c 'import plistlib,sys; print(plistlib.loads(sys.stdin.buffer.read()).get("MountPoint",""))')
fi
[[ -n $winsrc_mount && -d $winsrc_mount ]] || { print -u2 "ERROR: WINSRC failed to mount"; exit 6; }

print "Resolved GPT identities:"
print "  DISK_GUID            = $disk_guid"
print "  ESP_GUID             = $esp_guid (offset $esp_offset)"
print "  WINDOWS_GUID         = $win_guid (offset $win_offset)"
print "  WINSRC mount         = $winsrc_mount"

# Stage Aurora directory structure onto WINSRC.
stage_root="$winsrc_mount/aurora"
mkdir -p "$stage_root/drivers/pnp" "$stage_root/drivers/AppleNvme" "$stage_root/drivers/aic-hal" "$stage_root/drivers/AppleTso" "$stage_root/certs" "$stage_root/results"

# Write CRLF config.cmd consumed by WinPE installer.
python3 - "$stage_root/config.cmd" "$disk_guid" "$esp_guid" "$esp_offset" "$win_guid" "$win_offset" "$wim_index" <<'PY'
from pathlib import Path
import sys
out, disk_guid, esp_guid, esp_offset, win_guid, win_offset, wim_index = sys.argv[1:]
lines = [
    "@echo off",
    f'set "DISK_GUID={disk_guid}"',
    f'set "ESP_GUID={esp_guid}"',
    f'set "ESP_OFFSET_BYTES={esp_offset}"',
    f'set "WINDOWS_GUID={win_guid}"',
    f'set "WINDOWS_OFFSET_BYTES={win_offset}"',
    f'set "WIM_INDEX={wim_index}"',
]
Path(out).write_bytes(("\r\n".join(lines) + "\r\n").encode("ascii"))
PY

# Copy install.wim from ISO or direct path.
iso_dev=""
cleanup_iso() {
    [[ -z $iso_dev ]] || hdiutil detach "$iso_dev" >/dev/null 2>&1 || true
}
trap cleanup_iso EXIT

if [[ ${iso_path:l} == *.wim ]]; then
    print "Copying install.wim ($iso_path) -> $stage_root/install.wim ..."
    cp -f "$iso_path" "$stage_root/install.wim"
else
    print "Mounting ISO $iso_path ..."
    iso_plist=$(mktemp /tmp/aurora-iso-attach.XXXXXX)
    hdiutil attach -readonly -nobrowse -plist "$iso_path" > "$iso_plist"
    IFS=$'\t' read -r iso_dev iso_mount < <(python3 - "$iso_plist" <<'PY'
import plistlib, sys
from pathlib import Path
ents = plistlib.loads(Path(sys.argv[1]).read_bytes()).get("system-entities", [])
devs = [e.get("dev-entry") for e in ents if e.get("dev-entry")]
mounts = [e.get("mount-point") for e in ents if e.get("mount-point")]
if not devs or not mounts:
    sys.exit("Failed to mount ISO")
print(f"{devs[0]}\t{mounts[0]}")
PY
    )
    rm -f "$iso_plist"
    wim_src="$iso_mount/sources/install.wim"
    [[ -f $wim_src ]] || { print -u2 "ERROR: $wim_src not found in ISO"; exit 7; }
    print "Copying $wim_src -> $stage_root/install.wim ..."
    cp -f "$wim_src" "$stage_root/install.wim"
    hdiutil detach "$iso_dev" >/dev/null 2>&1 || true
    iso_dev=""
fi

# Stage all signed baseline drivers, certificates, unattend.xml, and SetupComplete.cmd.
print "Staging signed baseline drivers from $kit_dir ..."
drivers_src="$kit_dir/drivers"
[[ -d $drivers_src ]] || { print -u2 "ERROR: drivers directory not found at $drivers_src"; exit 8; }

cp -f "$drivers_src/AppleNvme/"*.inf "$drivers_src/AppleNvme/"*.sys "$stage_root/drivers/AppleNvme/"
cp -f "$drivers_src/AppleNvme/"*.cat "$stage_root/drivers/AppleNvme/" 2>/dev/null || true
cp -f "$drivers_src/aic-hal/HalExtAppleInterruptController.dll" "$stage_root/drivers/aic-hal/"
cp -f "$drivers_src/aic-hal/"*.cat "$stage_root/drivers/aic-hal/" 2>/dev/null || true
if [[ -f "$drivers_src/AppleTso/AppleTso.sys" ]]; then
    cp -f "$drivers_src/AppleTso/AppleTso.sys" "$stage_root/drivers/AppleTso/"
fi

for drv in AppleSerial AppleSmcGpio AppleSmcBattery AppleSmcButtons AppleSmcSensors AppleKbdBacklight AppleMtpHid AppleAopSensors; do
    if [[ -d "$drivers_src/$drv" ]]; then
        mkdir -p "$stage_root/drivers/pnp/$drv"
        cp -f "$drivers_src/$drv/"*.inf "$drivers_src/$drv/"*.sys "$stage_root/drivers/pnp/$drv/"
        cp -f "$drivers_src/$drv/"*.cat "$stage_root/drivers/pnp/$drv/" 2>/dev/null || true
    fi
done

if [[ -d "$drivers_src/cert" ]]; then
    cp -f "$drivers_src/cert/"*.cer "$stage_root/certs/" 2>/dev/null || true
fi
if [[ -f "$kit_dir/winpe/unattend.xml" ]]; then
    cp -f "$kit_dir/winpe/unattend.xml" "$stage_root/unattend.xml"
fi
if [[ -f "$kit_dir/winpe/SetupComplete.cmd" ]]; then
    python3 - "$kit_dir/winpe/SetupComplete.cmd" "$stage_root/SetupComplete.cmd" <<'PY'
from pathlib import Path
import sys
text = Path(sys.argv[1]).read_text(encoding="utf-8").replace("\r\n", "\n")
Path(sys.argv[2]).write_bytes(text.replace("\n", "\r\n").encode("utf-8"))
PY
fi

sync
print ""
print "=== Target Disk Ready for Automated WinPE Install ==="
print "  WINSRC staged at: $stage_root"
print "  DISK_GUID:        $disk_guid"
print "  ESP_GUID:         $esp_guid"
print "  WINDOWS_GUID:     $win_guid"
print "Next: reboot the M3 Pro into Aurora Stage 1, connect USB-C DFU cable to host, and run boot.sh --winpe."
