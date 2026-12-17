# SPDX-License-Identifier: GPL-2.0-or-later
"""Interactive 12-step hardware verification harness for rippl-boot over ROM maskrom."""

import argparse
import errno
import sys
import time
from pathlib import Path
from typing import Any

import maskrom_repair


# USB standard requests used by step 12 (bmRequestType, bRequest, feature selector).
USB_REQ_TYPE_STANDARD_OUT_ENDPOINT = 0x02
USB_REQ_TYPE_STANDARD_IN_ENDPOINT = 0x82
USB_REQ_GET_STATUS = 0x00
USB_REQ_SET_FEATURE = 0x03
USB_FEATURE_ENDPOINT_HALT = 0x00

# RAM-run log lines the steps wait for.
RECOVERY_WRITTEN_LINE = "OK: recovery written to copies A and B and verified"
RECOVERY_DRYRUN_LINE = "DRY-RUN OK: recovery verified (0 sectors written)"
IDB_DRYRUN_LINE = "DRY-RUN OK: ID block verified (0 sectors written)"
STOCK_IDB_DRYRUN_LINE = "DRY-RUN OK: stock ID block verified (0 sectors written)"

MASKROM_DESC = "ROM maskrom (2207:262d, bcdUSB 2.00/1.10)"
RAMRUN_ONLY_STEPS = ("10", "11", "12")


def find_maskrom() -> tuple[int, int] | None:
    """Return (bus, address) of a player in ROM maskrom, or None if there is none."""
    import usb.core
    import usb.util

    dev = usb.core.find(idVendor=maskrom_repair.MASKROM_VID, idProduct=maskrom_repair.MASKROM_PID)
    if dev is None:
        return None
    try:
        maskrom_repair.check_maskrom_bcd_usb(dev.bcdUSB)
        return (dev.bus, dev.address)
    finally:
        usb.util.dispose_resources(dev)


def wait_for_maskrom_initial(timeout_s: float = 120.0) -> tuple[int, int]:
    """Wait until a player in ROM maskrom is present."""
    pos = find_maskrom()
    if pos is not None:
        return pos
    print(f"Waiting for the Echo Mini in {MASKROM_DESC}...")
    print("  -> Launch MASKROM.IMG (or press Play in recovery) and plug USB in.")
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        pos = find_maskrom()
        if pos is not None:
            return pos
        time.sleep(0.25)
    raise RuntimeError(f"timed out waiting for {MASKROM_DESC}")


def wait_for_maskrom_reconnect(prev_bus_addr: tuple[int, int], timeout_s: float) -> float:
    """Wait for ROM maskrom to disconnect and enumerate again; return the elapsed seconds."""
    t0 = time.monotonic()
    saw_gone = False
    deadline = t0 + timeout_s
    while time.monotonic() < deadline:
        cur = find_maskrom()
        if cur is None:
            saw_gone = True
        elif saw_gone or cur != prev_bus_addr:
            # Settle briefly so udev finishes setting permissions on the new node.
            time.sleep(0.3)
            return time.monotonic() - t0
        time.sleep(0.1)
    raise RuntimeError(f"timed out after {timeout_s:.0f} s waiting for ROM maskrom to reconnect")


def wait_for_ramrun_disconnect(timeout_s: float = 10.0) -> None:
    """Wait until RAM-run (1209:5251) disconnects after a reboot request."""
    import usb.core
    import usb.util

    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        dev = usb.core.find(idVendor=maskrom_repair.RAMRUN_VID, idProduct=maskrom_repair.RAMRUN_PID)
        if dev is None:
            return
        usb.util.dispose_resources(dev)
        time.sleep(0.1)
    raise RuntimeError("RAM-run (1209:5251) did not disconnect after the reboot request")


def send_and_expect_maskrom(
    bin_path: Path,
    min_s: float,
    max_s: float,
    wait_timeout_s: float,
    prompt: str | None = None,
) -> str:
    """Send a binary over maskrom and check that ROM maskrom comes back within [min_s, max_s]."""
    prev = wait_for_maskrom_initial()
    if prompt:
        input(f"  ACTION: {prompt}\n  Press Enter when ready...")
        prev = wait_for_maskrom_initial()
    maskrom_repair.download_maskrom(bin_path.read_bytes())
    elapsed = wait_for_maskrom_reconnect(prev, timeout_s=wait_timeout_s)
    if elapsed < min_s or elapsed > max_s:
        raise RuntimeError(
            f"reconnected in {elapsed:.1f} s (expected {min_s:.1f} s..{max_s:.1f} s)"
        )
    return f"reconnected in {MASKROM_DESC} in {elapsed:.1f} s"


def select_steps(suite: list, only: list[str]) -> list:
    """Keep steps named by --only: a number matches that step only, a word searches step names."""
    return [
        step
        for step in suite
        if any(tok == step[0] if tok.isdigit() else tok.lower() in step[1].lower() for tok in only)
    ]


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Step-by-step hardware verification of rippl-boot over ROM maskrom."
    )
    parser.add_argument(
        "--dir",
        type=Path,
        default=Path(__file__).resolve().parent,
        help="Directory holding the binaries and UF2 files (default: this script's directory; "
        "in the repo, pass --dir build/device). The make_fault_tests.py outputs "
        "(stage2_*_test.bin, stage2_prod.bin, recovery_prod_ramrun.bin) must be there too: "
        "build them with the fault_tests target",
    )
    parser.add_argument(
        "--only",
        action="append",
        default=[],
        help="Run only the step with this number, or the steps whose names contain this word "
        "(repeatable, e.g. --only 9 --only backup)",
    )
    parser.add_argument(
        "--backup-out",
        type=Path,
        default=Path("BOOTAREA.BIN"),
        help="Where step 9 saves the checked 4 MiB boot area backup (default: BOOTAREA.BIN)",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="Let step 9 replace an existing --backup-out file",
    )
    parser.add_argument(
        "--no-flash-boot0",
        action="store_true",
        help="Skip step 5 (writing recovery_8gb.uf2 to boot0)",
    )
    return parser


def main() -> int:
    args = build_parser().parse_args()
    d = args.dir

    # Shared state across steps (step 4 gates step 5; steps 9 -> 12 share one ramrun_dryrun).
    ramrun_state: dict[str, Any] = {"recovery_ramrun_ok": False}

    def step_stage2_badcrc() -> str:
        return send_and_expect_maskrom(d / "stage2_badcrc_test.bin", 0.0, 6.0, 10.0)

    def step_stage2_fault() -> str:
        return send_and_expect_maskrom(d / "stage2_fault_test.bin", 0.0, 6.0, 10.0)

    def step_stage2_hang() -> str:
        print("  Waiting ~11 s for the Stage 2 SysTick timeout to beat the watchdog (hands off)...")
        return send_and_expect_maskrom(d / "stage2_hang_test.bin", 7.0, 18.0, 25.0)

    def step_recovery_startup_guard() -> str:
        print(
            "  Waiting ~30 s for the recovery start-up guard to return to maskrom "
            "(do NOT press any key).\n"
            "  Recovery's start-up repair may rewrite a damaged recovery copy or firmware slot."
        )
        res = send_and_expect_maskrom(d / "recovery_prod_ramrun.bin", 24.0, 38.0, 45.0)
        ramrun_state["recovery_ramrun_ok"] = True
        return res

    def step_write_boot0() -> str:
        if not ramrun_state.get("recovery_ramrun_ok"):
            raise RuntimeError(
                "refusing to write boot0: step 4 (recovery start-up guard) did not pass"
            )
        prev = wait_for_maskrom_initial()
        maskrom_repair.download_maskrom((d / "ramrun.bin").read_bytes())
        dev_r = maskrom_repair.open_ramrun_device(wait_s=15.0)
        try:
            rec_log = maskrom_repair.stream_uf2_on_device(
                dev_r, (d / "recovery_8gb.uf2").read_bytes()
            )
            if RECOVERY_WRITTEN_LINE not in rec_log:
                raise RuntimeError(f"RAM-run did not report {RECOVERY_WRITTEN_LINE!r}")
            maskrom_repair.ramrun_request(dev_r, maskrom_repair.RAMRUN_REQ_MASKROM)
        finally:
            maskrom_repair.close_ramrun_device(dev_r)
        elapsed = wait_for_maskrom_reconnect(prev, timeout_s=10.0)
        return (
            f"recovery written to boot0 copies A and B and verified; "
            f"reconnected in ROM maskrom in {elapsed:.1f} s"
        )

    def step_stage2_maskrom_key() -> str:
        return send_and_expect_maskrom(
            d / "stage2_prod.bin",
            0.0,
            6.0,
            10.0,
            prompt="HOLD Left (keep holding for ~1 s after pressing Enter)",
        )

    def step_stage2_both_recovery_copies_fail() -> str:
        return send_and_expect_maskrom(
            d / "stage2_badboot0_test.bin",
            0.0,
            6.0,
            10.0,
            prompt="HOLD Menu (keep holding for ~1 s after pressing Enter)",
        )

    def step_stage2_menu_to_recovery() -> str:
        return send_and_expect_maskrom(
            d / "stage2_prod.bin",
            1.0,
            60.0,
            65.0,
            prompt=(
                "HOLD Menu and press Enter -> release once recovery appears, "
                "then press Play in recovery to return to maskrom"
            ),
        )

    def step_ramrun_backup() -> str:
        wait_for_maskrom_initial()
        maskrom_repair.download_maskrom((d / "ramrun_dryrun.bin").read_bytes())
        dev_r = maskrom_repair.open_ramrun_device(wait_s=15.0)
        ramrun_state["dev"] = dev_r
        data = maskrom_repair.backup_bootarea_from_ramrun(dev_r, args.backup_out, force=args.force)
        return f"4 MiB boot area checked ({len(data)} bytes) -> {args.backup_out}"

    def step_ramrun_dryrun_uf2() -> str:
        dev_r = ramrun_state.get("dev") or maskrom_repair.open_ramrun_device(wait_s=15.0)
        ramrun_state["dev"] = dev_r
        recovery = (d / "recovery_8gb.uf2").read_bytes()
        rec_log = maskrom_repair.stream_uf2_on_device(dev_r, recovery)
        if RECOVERY_DRYRUN_LINE not in rec_log:
            raise RuntimeError(f"RAM-run did not report {RECOVERY_DRYRUN_LINE!r}")
        # Cut-off files must be reported at the end of the stream, and leave RAM-run ready.
        half = len(recovery) // 2 // maskrom_repair.SECTOR_SIZE * maskrom_repair.SECTOR_SIZE
        for cut, expected in ((half, "E: UF2 ended early"), (half + 100, "E: UF2 ends mid-block")):
            try:
                maskrom_repair.stream_uf2_on_device(dev_r, recovery[:cut])
            except maskrom_repair.RamrunError as exc:
                if not str(exc).startswith(expected):
                    raise RuntimeError(f"cut-off UF2: expected {expected!r}, got {exc}") from exc
            else:
                raise RuntimeError(f"cut-off UF2 was not reported ({expected!r})")
        bl_log = maskrom_repair.stream_uf2_on_device(dev_r, (d / "bootloader_8gb.uf2").read_bytes())
        if IDB_DRYRUN_LINE not in bl_log:
            raise RuntimeError(f"RAM-run did not report {IDB_DRYRUN_LINE!r}")
        return "recovery + bootloader UF2 verified, cut-off UF2s reported (dry-run)"

    def step_ramrun_dryrun_revert() -> str:
        dev_r = ramrun_state.get("dev") or maskrom_repair.open_ramrun_device(wait_s=15.0)
        ramrun_state["dev"] = dev_r
        revert_uf2 = maskrom_repair.build_revert_uf2_from_bootarea(args.backup_out.read_bytes())
        rev_log = maskrom_repair.stream_uf2_on_device(dev_r, revert_uf2)
        if STOCK_IDB_DRYRUN_LINE not in rev_log:
            raise RuntimeError(f"RAM-run did not report {STOCK_IDB_DRYRUN_LINE!r}")
        return "stock ID block revert verified (dry-run)"

    def step_ramrun_ep_stall_clear() -> str:
        import usb.core

        dev_r = ramrun_state.get("dev") or maskrom_repair.open_ramrun_device(wait_s=15.0)
        ramrun_state["dev"] = dev_r

        def ep_in_status() -> bytes:
            return bytes(
                dev_r.ctrl_transfer(
                    USB_REQ_TYPE_STANDARD_IN_ENDPOINT,
                    USB_REQ_GET_STATUS,
                    0,
                    maskrom_repair.RAMRUN_EP_IN,
                    2,
                    1000,
                )
            )

        def read_sector0(timeout: int) -> bytes:
            maskrom_repair.ramrun_request(dev_r, maskrom_repair.RAMRUN_REQ_READ_BOOTAREA, 0, 1)
            return bytes(
                dev_r.read(maskrom_repair.RAMRUN_EP_IN, maskrom_repair.SECTOR_SIZE, timeout=timeout)
            )

        # 1. Idle EP1 IN STALL -> EPIPE + GET_STATUS -> CLEAR_HALT -> DATA0 read works again.
        dev_r.ctrl_transfer(
            USB_REQ_TYPE_STANDARD_OUT_ENDPOINT,
            USB_REQ_SET_FEATURE,
            USB_FEATURE_ENDPOINT_HALT,
            maskrom_repair.RAMRUN_EP_IN,
            b"",
            1000,
        )
        st = ep_in_status()
        if st != b"\x01\x00":
            raise RuntimeError(f"GET_STATUS(EP1 IN) expected 0100 after STALL, got {st.hex()}")
        try:
            dev_r.read(maskrom_repair.RAMRUN_EP_IN, maskrom_repair.SECTOR_SIZE, timeout=500)
        except usb.core.USBError as exc:
            if exc.errno != errno.EPIPE:
                raise RuntimeError(f"expected EPIPE on the stalled EP1 IN, got {exc}") from exc
        else:
            raise RuntimeError("a read on the stalled EP1 IN unexpectedly succeeded")

        dev_r.clear_halt(maskrom_repair.RAMRUN_EP_IN)
        st = ep_in_status()
        if st != b"\x00\x00":
            raise RuntimeError(f"GET_STATUS(EP1 IN) expected 0000 after clear_halt, got {st.hex()}")

        sec0 = read_sector0(timeout=2000)
        if len(sec0) != maskrom_repair.SECTOR_SIZE:
            raise RuntimeError(f"short read after clear_halt: {len(sec0)} bytes")
        if (
            args.backup_out.exists()
            and sec0 != args.backup_out.read_bytes()[: maskrom_repair.SECTOR_SIZE]
        ):
            raise RuntimeError(f"sector 0 read after clear_halt did not match {args.backup_out}")

        # 2. Active non-stalled EP1 IN transfer cancelled by clear_halt (no stale packet leaks).
        maskrom_repair.ramrun_request(dev_r, maskrom_repair.RAMRUN_REQ_READ_BOOTAREA, 0, 1)
        time.sleep(0.05)
        dev_r.clear_halt(maskrom_repair.RAMRUN_EP_IN)
        try:
            leaked = bytes(
                dev_r.read(maskrom_repair.RAMRUN_EP_IN, maskrom_repair.SECTOR_SIZE, timeout=300)
            )
        except usb.core.USBTimeoutError:
            pass
        else:
            raise RuntimeError(
                f"stale EP1 IN packet leaked after clear_halt ({len(leaked)} bytes)"
            )

        # 3. The endpoint still carries correct data after the cancelled transfer.
        if read_sector0(timeout=2000) != sec0:
            raise RuntimeError("sector 0 read after the cancelled transfer did not match")

        maskrom_repair.ramrun_request(dev_r, maskrom_repair.RAMRUN_REQ_REBOOT)
        maskrom_repair.close_ramrun_device(ramrun_state.pop("dev"))
        wait_for_ramrun_disconnect(timeout_s=10.0)
        return "EP1 IN stall/clear_halt, active transfer cancel, re-read and reboot all passed"

    suite = [
        ("1", "Stage 2 self-CRC mismatch bailout", step_stage2_badcrc),
        ("2", "Stage 2 HardFault bailout", step_stage2_fault),
        ("3", "Stage 2 ~11 s hang timeout", step_stage2_hang),
        (
            "4",
            "Recovery ~30 s startup guard -> maskrom (may repair mirrors)",
            step_recovery_startup_guard,
        ),
        ("5", "Write recovery_8gb.uf2 to boot0 copies A and B -> maskrom", step_write_boot0),
        ("6", "Stage 2 Left + USB maskrom shortcut", step_stage2_maskrom_key),
        (
            "7",
            "Stage 2 -> maskrom when both recovery copies fail",
            step_stage2_both_recovery_copies_fail,
        ),
        ("8", "Stage 2 Menu -> recovery -> Play -> maskrom", step_stage2_menu_to_recovery),
        ("9", "RAM-run boot area backup (4 MiB)", step_ramrun_backup),
        (
            "10",
            "RAM-run dry-run recovery + bootloader verify, cut-off UF2s",
            step_ramrun_dryrun_uf2,
        ),
        ("11", "RAM-run dry-run stock revert verify", step_ramrun_dryrun_revert),
        ("12", "RAM-run DWC2 EP1 IN stall/clear_halt + reboot", step_ramrun_ep_stall_clear),
    ]

    if args.no_flash_boot0:
        suite = [step for step in suite if step[0] != "5"]

    if args.only:
        suite = select_steps(suite, args.only)
        if not suite:
            print("error: no steps match --only", file=sys.stderr)
            return 2

    if any(tid == "9" for tid, _, _ in suite) and args.backup_out.exists() and not args.force:
        print(
            f"error: {args.backup_out} already exists; step 9 would replace it "
            "(move it away or pass --force)",
            file=sys.stderr,
        )
        return 2

    print("============================================================")
    print(" rippl-boot maskrom hardware steps")
    print("============================================================")
    if any(tid not in RAMRUN_ONLY_STEPS for tid, _, _ in suite):
        wait_for_maskrom_initial()
        print(f"Found the Echo Mini in {MASKROM_DESC}.\n")
    else:
        print("Running RAM-run steps directly against 1209:5251.\n")

    results: list[tuple[str, str, bool, str]] = []
    try:
        for tid, desc, fn in suite:
            print(f"[{tid}] {desc}")
            try:
                detail = fn()
                print(f"  -> PASS: {detail}\n")
                results.append((tid, desc, True, detail))
            except Exception as exc:  # noqa: BLE001
                msg = str(exc)
                print(f"  -> FAIL: {msg}\n")
                results.append((tid, desc, False, msg))
                if tid == "9":
                    # Steps 10-12 need the ramrun_dryrun that step 9 starts.
                    break
    finally:
        open_dev = ramrun_state.pop("dev", None)
        if open_dev is not None:
            maskrom_repair.close_ramrun_device(open_dev)

    passed = sum(1 for r in results if r[2])
    print("============================================================")
    print(f" SUMMARY: {passed}/{len(results)} PASSED")
    print("============================================================")
    for tid, desc, ok, detail in results:
        status = "PASS" if ok else "FAIL"
        print(f"  [{status}] {tid:>2s}. {desc} - {detail}")

    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
