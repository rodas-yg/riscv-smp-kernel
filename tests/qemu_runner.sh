#!/usr/bin/env bash
# tests/qemu_runner.sh
#
# Automated QEMU integration test runner for riscv-smp-kernel.
# Boots a test kernel ELF across N simulated RISC-V harts with an attached
# VirtIO-MMIO raw block image and validates all 6 SMP & parallel stages.

set -euo pipefail

KERNEL_ELF="${1:-build/kernel_test.elf}"
SMP="${2:-4}"
FS_IMG="${3:-build/fs.img}"
QEMU_BIN="${QEMU:-qemu-system-riscv64}"
TIMEOUT_SECS="${TIMEOUT_SECS:-20}"
LOG_FILE="build/qemu_test.log"

if ! command -v "$QEMU_BIN" >/dev/null 2>&1; then
    echo "ERROR: '$QEMU_BIN' is not installed." >&2
    echo "Install on macOS: brew install riscv64-elf-gcc qemu" >&2
    exit 1
fi

if [[ ! -f "$KERNEL_ELF" ]]; then
    echo "ERROR: Test kernel ELF '$KERNEL_ELF' not found. Run 'make test'." >&2
    exit 1
fi

mkdir -p "$(dirname "$LOG_FILE")"
rm -f "$LOG_FILE"

if [[ ! -f "$FS_IMG" ]]; then
    python3 -c "open('$FS_IMG', 'wb').write(b'\x00' * (4 * 1024 * 1024))"
fi

echo "[runner] Launching $QEMU_BIN (-smp $SMP) with $KERNEL_ELF (timeout=${TIMEOUT_SECS}s)..."

set +e
python3 - "$QEMU_BIN" "$SMP" "$KERNEL_ELF" "$FS_IMG" "$TIMEOUT_SECS" "$LOG_FILE" <<'PY'
import subprocess
import sys

qemu_bin, smp, kernel_elf, fs_img, timeout_s, log_path = sys.argv[1:7]
cmd = [
    qemu_bin,
    "-machine", "virt",
    "-accel", "tcg,thread=multi",
    "-bios", "none",
    "-smp", smp,
    "-m", "128M",
    "-nographic",
    "-global", "virtio-mmio.force-legacy=false",
    "-drive", f"file={fs_img},if=none,format=raw,id=x0",
    "-device", "virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0",
    "-kernel", kernel_elf,
]

try:
    proc = subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=float(timeout_s),
        text=True,
    )
    with open(log_path, "w", encoding="utf-8") as f:
        f.write(proc.stdout)
    print(proc.stdout, end="")
    sys.exit(proc.returncode)
except subprocess.TimeoutExpired as exc:
    out = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
    with open(log_path, "w", encoding="utf-8") as f:
        f.write(out)
    print(out, end="")
    print(f"\n[runner] ERROR: QEMU timed out after {timeout_s}s", file=sys.stderr)
    sys.exit(124)
PY
QEMU_STATUS=$?
set -e

if [[ $QEMU_STATUS -ne 0 ]]; then
    echo "[runner] FAIL: QEMU exited with non-zero status ($QEMU_STATUS)" >&2
    exit "$QEMU_STATUS"
fi

if grep -q "\[PANIC\]" "$LOG_FILE"; then
    echo "[runner] FAIL: Kernel panic detected in $LOG_FILE" >&2
    exit 1
fi

if ! grep -q "=== ALL BOOT TESTS PASSED ===" "$LOG_FILE"; then
    echo "[runner] FAIL: Missing success sentinel in $LOG_FILE" >&2
    exit 1
fi

echo "[runner] SUCCESS: All RISC-V SMP & Parallel OS tests passed on $SMP harts."
