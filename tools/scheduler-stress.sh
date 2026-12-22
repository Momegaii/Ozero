#!/usr/bin/env bash
# Repeatable scheduler fault campaign (Issue #21).
#
# Boots the ISO in QEMU many times across CPU models and SMP counts and stops
# each guest as soon as the boot self-tests finish. A run is PASS only when the
# completion marker is present and the serial log has no EXCEPTION or PANIC
# line. Every run keeps its own log; the summary names each attempt.
#
# Usage:
#   bash tools/scheduler-stress.sh [runs-per-cell]
# Environment:
#   QEMU, ISO, QEMU_FIRMWARE (bios|uefi), STRESS_TIMEOUT (seconds),
#   STRESS_CPUS (space separated CPU models), STRESS_SMPS (space separated),
#   QEMU_LOCK_ORDER=1 when the ISO was built with LOCK_ORDER=1.
set -uo pipefail

QEMU="${QEMU:-qemu-system-x86_64}"
ISO="${ISO:-build/ozero.iso}"
FIRMWARE="${QEMU_FIRMWARE:-bios}"
RUNS="${1:-6}"
TIMEOUT="${STRESS_TIMEOUT:-45}"
CPUS="${STRESS_CPUS:-qemu64 Haswell-v1}"
SMPS="${STRESS_SMPS:-2 4}"
OUT="${STRESS_OUT:-build/stress}"
MARKER="OZERO: wave3 self-test complete"
LOCK_ORDER="${QEMU_LOCK_ORDER:-0}"
LOCK_MARKER="OZERO: lock order check=on"

if ! command -v "$QEMU" >/dev/null 2>&1; then
    echo "error: $QEMU is not installed" >&2
    exit 2
fi
if [[ ! -f "$ISO" ]]; then
    echo "error: boot image not found: $ISO" >&2
    exit 2
fi

firmware_args=()
if [[ "$FIRMWARE" == "uefi" ]]; then
    OVMF_CODE_PATH="${QEMU_OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
    OVMF_VARS_PATH="${QEMU_OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}"
    if [[ ! -f "$OVMF_CODE_PATH" || ! -f "$OVMF_VARS_PATH" ]]; then
        echo "error: OVMF firmware not found" >&2
        exit 2
    fi
    mkdir -p "$OUT"
    cp "$OVMF_VARS_PATH" "$OUT/OVMF_VARS.fd"
    firmware_args=(
        -drive "if=pflash,format=raw,unit=0,readonly=on,file=$OVMF_CODE_PATH"
        -drive "if=pflash,format=raw,unit=1,file=$OUT/OVMF_VARS.fd"
    )
fi

mkdir -p "$OUT"
REPORT="$OUT/report.txt"
: >"$REPORT"

pass=0
fault=0
timeout_count=0
missing_marker=0
total=0

run_cell() {
    local cpu="$1" smp="$2" index="$3"
    local tag="${FIRMWARE}-${cpu}-smp${smp}-run${index}"
    local log="$OUT/${tag}.log"
    local debug="$OUT/${tag}.qemu.log"
    local pid status
    rm -f "$log"
    total=$((total + 1))

    "$QEMU" -machine q35 -cpu "$cpu" -smp "$smp" -m 512M "${firmware_args[@]}" \
        -cdrom "$ISO" -boot d -display none -serial "file:$log" -monitor none \
        -no-reboot -no-shutdown -d int,guest_errors,cpu_reset -D "$debug" \
        >/dev/null 2>&1 &
    pid=$!

    local waited=0
    while kill -0 "$pid" 2>/dev/null; do
        if grep -q "$MARKER" "$log" 2>/dev/null &&
           { [[ "$LOCK_ORDER" != "1" ]] ||
             grep -q "$LOCK_MARKER" "$log" 2>/dev/null; }; then
            break
        fi
        if grep -qE "OZERO: (EXCEPTION|PANIC)" "$log" 2>/dev/null; then
            # Give the fault report time to flush, then stop the guest.
            sleep 1
            break
        fi
        if (( waited >= TIMEOUT * 5 )); then
            break
        fi
        sleep 0.2
        waited=$((waited + 1))
    done
    kill "$pid" 2>/dev/null
    wait "$pid" 2>/dev/null
    status=$?

    local verdict
    if grep -qE "OZERO: (EXCEPTION|PANIC)" "$log" 2>/dev/null; then
        verdict="FAULT"
        fault=$((fault + 1))
    elif ! grep -q "$MARKER" "$log" 2>/dev/null; then
        verdict="TIMEOUT"
        timeout_count=$((timeout_count + 1))
    elif [[ "$LOCK_ORDER" == "1" ]] &&
         ! grep -q "$LOCK_MARKER" "$log" 2>/dev/null; then
        verdict="MISSING-LOCK-MARKER"
        missing_marker=$((missing_marker + 1))
    else
        verdict="PASS"
        pass=$((pass + 1))
    fi
    printf '%-6s %s (log %s)\n' "$verdict" "$tag" "$log" | tee -a "$REPORT"
}

for cpu in $CPUS; do
    for smp in $SMPS; do
        for ((i = 1; i <= RUNS; i++)); do
            run_cell "$cpu" "$smp" "$i"
        done
    done
done

{
    echo
    echo "campaign summary: firmware=$FIRMWARE lock_order=$LOCK_ORDER runs=$total pass=$pass fault=$fault timeout=$timeout_count missing_marker=$missing_marker"
    echo "cpu models: $CPUS"
    echo "smp counts: $SMPS"
    echo "commit: $(git rev-parse HEAD)"
    echo "qemu: $("$QEMU" --version | head -1)"
} | tee -a "$REPORT"

if (( fault > 0 || timeout_count > 0 || missing_marker > 0 )); then
    exit 1
fi
exit 0
