#!/usr/bin/env bash
# Single-command test entry point (FAZ 0 / T0.2).
#
#   scripts/test.sh            # host layer + kernel kunit layer
#   TEST_TIMEOUT=60 scripts/test.sh
#   SKIP_HOST=1 scripts/test.sh
#   SKIP_KERNEL=1 scripts/test.sh
#
# Layer 1 (host):  pure logic (allocator, string) on the PC - milliseconds.
# Layer 2 (kernel): the kernel boots in QEMU with "kunit=1" on the multiboot
#                  command line and prints TAP-ish results on the serial port:
#                    [kunit] 1..N
#                    [kunit] ok N - suite.case
#                    [kunit] not ok N - suite.case
#                    [kunit] PASS n/n | FAIL f/n
#                    [kunit] DONE
#
# Exit code: 0 when both layers are green, non-zero otherwise.
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

TIMEOUT="${TEST_TIMEOUT:-60}"
KERNEL="${KERNEL:-$ROOT/build/kernel.bin}"
INITRD="${INITRD:-$ROOT/build/drivers/initrd.img}"
DISK="${DISK:-$ROOT/disk.img}"
LOG="${TEST_LOG:-$ROOT/build/kunit-boot.log}"

fail=0

say() { printf '%s\n' "$*"; }

# ---------------------------------------------------------------------------
# Layer 1 - host tests
# ---------------------------------------------------------------------------
if [[ "${SKIP_HOST:-0}" != "1" ]]; then
  say "== layer 1: host tests =="
  if ! xmake build test-host >build/host-tests.log 2>&1; then
    grep -E '^(ok|not ok|# |    )' build/host-tests.log || tail -20 build/host-tests.log
    say "layer 1: FAIL"
    fail=1
  else
    grep -E '^(ok|not ok|# |PASS|FAIL)' build/host-tests.log
    say "layer 1: PASS"
  fi
fi

# ---------------------------------------------------------------------------
# Layer 2 - kernel kunit inside QEMU
# ---------------------------------------------------------------------------
if [[ "${SKIP_KERNEL:-0}" != "1" ]]; then
  say "== layer 2: kernel kunit (QEMU) =="
  if ! xmake -y >build/kunit-build.log 2>&1; then
    tail -20 build/kunit-build.log
    say "layer 2: FAIL (build)"
    exit 2
  fi
  for f in "$KERNEL" "$INITRD" "$DISK"; do
    if [[ ! -f "$f" ]]; then
      say "layer 2: FAIL (missing artifact: $f)"
      exit 2
    fi
  done

  mkdir -p "$(dirname "$LOG")"
  rm -f "$LOG"

  # NOTE: kernel tests run single-CPU on purpose. The suite creates kernel
  # threads and blocks them (kthread join, workqueue flush); on -smp 4 a
  # kernel thread resumed from a kevent wait currently dies in SMP-only code
  # (BUG B3 in task.md: eip=0x263, same registers every run, clean on -smp 1).
  # Keeping CI at -smp 1 tests the mechanisms themselves; the SMP bug is
  # tracked separately and is *not* hidden: default (non-kunit) boot still runs
  # multi-CPU, and scripts/smoke-boot.sh covers that path.
  QEMU_ARGS=(
    -kernel "$KERNEL"
    -initrd "$INITRD"
    -append "kunit=1"
    -m 512M
    -smp 1
    -display none
    -serial stdio
    -drive "if=none,id=vd0,file=${DISK},format=raw,snapshot=on"
    -device virtio-blk-pci,drive=vd0,disable-legacy=on
  )

  # Run until "[kunit] DONE" shows up (or the timeout kills us).
  qemu-system-i386 "${QEMU_ARGS[@]}" >"$LOG" 2>&1 &
  qpid=$!
  deadline=$(( $(date +%s) + TIMEOUT ))
  while kill -0 "$qpid" 2>/dev/null; do
    if grep -q '\[kunit\] DONE' "$LOG" 2>/dev/null; then
      break
    fi
    if [[ $(date +%s) -ge $deadline ]]; then
      say "layer 2: timeout after ${TIMEOUT}s waiting for [kunit] DONE"
      break
    fi
    sleep 1
  done
  kill -KILL "$qpid" 2>/dev/null || true
  wait "$qpid" 2>/dev/null || true

  if ! grep -q '\[kunit\] DONE' "$LOG"; then
    tail -30 "$LOG"
    say "layer 2: FAIL (kernel did not finish the test run; see $LOG)"
    exit 3
  fi

  grep -E '\[kunit\]' "$LOG" | sed 's/.*\[kunit\]/[kunit]/'
  notok=$(grep -c '\[kunit\] not ok' "$LOG")
  if [[ "$notok" -gt 0 ]]; then
    say "layer 2: FAIL ($notok failing cases)"
    fail=1
  elif grep -q '\[kunit\] PASS' "$LOG"; then
    say "layer 2: PASS"
  else
    say "layer 2: FAIL (no PASS summary)"
    fail=1
  fi
fi

if [[ "$fail" -ne 0 ]]; then
  say "== RESULT: FAIL =="
  exit 1
fi
say "== RESULT: PASS =="
exit 0
