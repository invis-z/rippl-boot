# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tool for RKNanoD ROM maskrom and the rippl-boot RAM-run build.

Downloads a RAM-run binary over ROM maskrom, then (through RAM-run) backs up the 4 MiB eMMC boot
area, streams UF2 images (recovery, firmware or bootloader) and restores the stock ID block from a
boot area backup.
"""

import argparse
import errno
import hashlib
import struct
import sys
import time
from pathlib import Path

from idb_layout import (
    BOOTAREA_BYTES,
    BOOTAREA_SECTORS,
    HDR_FLAGS_OFFSET,
    HDR_SECTOR_CRC16_OFFSET,
    HDR_STAGE1_DUP_OFFSET,
    HDR_STAGE1_OFFSET,
    HDR_STAGE2_OFFSET,
    HEADER_CRC_MAGIC,
    HEADER_CRC_OFFSET,
    IDB_COPIES,
    IDB_FIRST_SECTOR,
    IDB_PLAIN_MAGIC,
    IDB_RAW_MAGIC,
    IDB_STAGE_TAG,
    IDB_STRIDE_SECTORS,
    SECTOR_SIZE,
    STAGE2_HEADER_OFFSET,
    STAGE2_MAGIC,
    STOCK_COPY_BYTES,
    STOCK_COPY_SECTORS,
)
from make_image import MASKROM_MAX_CODE_BYTES
from make_uf2 import (
    FAMILY_IDS,
    UF2_FAMILY_ID_OFFSET,
    UF2_FLAG_FAMILY_ID,
    UF2_MAGIC_START0,
    UF2_MAGIC_START1,
    pack_uf2,
)
from rk_crypto import crc16_ccitt, crc32_rk, rk_rc4

# USB standard and vendor request types (bmRequestType).
USB_REQ_TYPE_VENDOR_OUT = 0x40  # host-to-device, vendor, device recipient

# RKNanoD boot ROM maskrom USB identifiers and download protocol constants
MASKROM_VID = 0x2207
MASKROM_PID = 0x262D
MASKROM_BCD_USB = (0x0200, 0x0110)  # ROM maskrom enumerates as USB 2.00 or 1.10
STOCK_LOADER_BCD_USB = 0x0201  # the stock loader's Rockusb mode shares 2207:262d
MASKROM_BM_REQUEST_TYPE = USB_REQ_TYPE_VENDOR_OUT
MASKROM_B_REQUEST = 0x0C
MASKROM_W_INDEX_RUN = 0x0471
MASKROM_CHUNK_BYTES = 4096
MASKROM_MAX_FRAME_BYTES = MASKROM_MAX_CODE_BYTES + 2  # code plus big-endian CRC-16

# RAM-run vendor USB identifiers and control requests
RAMRUN_VID = 0x1209
RAMRUN_PID = 0x5251
RAMRUN_EP_OUT = 0x01
RAMRUN_EP_IN = 0x81
RAMRUN_REQ_TYPE = USB_REQ_TYPE_VENDOR_OUT
RAMRUN_REQ_READ_BOOTAREA = 0xF1
RAMRUN_REQ_END_STREAM = 0xFC
RAMRUN_REQ_MASKROM = 0xFD
RAMRUN_REQ_REBOOT = 0xFE
RAMRUN_READ_CHUNK_SECTORS = 64

# libusb errors worth retrying while a device is still enumerating or being set up by udev
TRANSIENT_USB_ERRNOS = frozenset({errno.EACCES, errno.ENODEV, errno.EBUSY})

FAMILY_BOOTLOADER = FAMILY_IDS[("8gb", "bootloader")]
FAMILY_REVERTER = FAMILY_IDS[("8gb", "reverter")]
REVERT_DONE_LINE = "OK: 5 stock ID block copies restored"

REVERT_WARNING = (
    "Warning: the stock ID block is restored, but the stock firmware may be gone, because\n"
    "rippl-boot keeps its firmware slots where FiiO's firmware was. If the player does not\n"
    "start, reinstall the stock firmware with FiiO's USB firmware update."
)


class RamrunError(RuntimeError):
    """RAM-run reported an "E:" line."""


def _bcd(value: int) -> str:
    """Format a bcdUSB value as major.minor (0x0201 -> '2.01')."""
    return f"{value >> 8}.{value & 0xFF:02x}"


def check_maskrom_bcd_usb(bcd_usb: int) -> None:
    """Refuse a 2207:262d device that is not ROM maskrom (bcdUSB 2.00 or 1.10)."""
    if bcd_usb == STOCK_LOADER_BCD_USB:
        raise RuntimeError(
            f"device is in stock loader Rockusb mode (bcdUSB {_bcd(bcd_usb)}), "
            "not ROM maskrom (bcdUSB 2.00 or 1.10)"
        )
    if bcd_usb not in MASKROM_BCD_USB:
        raise RuntimeError(
            f"unexpected bcdUSB {_bcd(bcd_usb)} on 2207:262d (expected 2.00 or 1.10)"
        )


def build_maskrom_payload(code: bytes) -> bytes:
    """RC4-scramble code in one stream and append big-endian CRC-16/CCITT (init 0xFFFF).

    Per the RKNanoD boot ROM maskrom rules:
    - Code must be 1..65,533 bytes (total with CRC <= 65,535 bytes).
    - If the total length is an exact multiple of 4096 bytes, append one zero pad byte
      so the ROM ends the transfer (and drops the trailing pad byte).
    """
    if not 1 <= len(code) <= MASKROM_MAX_CODE_BYTES:
        raise ValueError(f"maskrom code must be 1..{MASKROM_MAX_CODE_BYTES} bytes, got {len(code)}")
    scrambled = rk_rc4(code)
    crc = crc16_ccitt(scrambled, 0xFFFF)
    framed = scrambled + struct.pack(">H", crc)
    if len(framed) % MASKROM_CHUNK_BYTES == 0:
        framed += b"\x00"
    return framed


def split_maskrom_transfers(framed: bytes) -> list[bytes]:
    """Split a framed maskrom download into <=4096-byte control transfers."""
    return [framed[i:i + MASKROM_CHUNK_BYTES] for i in range(0, len(framed), MASKROM_CHUNK_BYTES)]


def _check_framed_crc(body: bytes) -> bytes | None:
    """Return the unscrambled code if body (scrambled code + CRC-16) checks out, else None."""
    if len(body) < 3 or len(body) > MASKROM_MAX_FRAME_BYTES:
        return None
    data, expected_crc = body[:-2], struct.unpack(">H", body[-2:])[0]
    if crc16_ccitt(data, 0xFFFF) != expected_crc:
        return None
    return rk_rc4(data)


def verify_maskrom_payload(framed: bytes, code_len: int | None = None) -> bytes:
    """Verify a framed maskrom payload locally before sending it over USB (avoids a ROM wedge)."""
    if len(framed) < 3 or len(framed) > MASKROM_MAX_FRAME_BYTES + 1:
        raise ValueError("invalid framed maskrom payload size")
    if code_len is not None:
        if (
            len(framed) == code_len + 3
            and len(framed) % MASKROM_CHUNK_BYTES == 1
            and framed[-1] == 0
        ):
            body = framed[:-1]
        elif len(framed) == code_len + 2:
            body = framed
        else:
            raise ValueError("invalid framed maskrom payload size")
        decoded = _check_framed_crc(body)
        if decoded is None:
            raise ValueError("maskrom CRC-16 mismatch")
        return decoded
    # Check the 4096*k+1 zero-padded form first when framed ends in 0x00: because
    # CRC-16/CCITT(M || H) == (L << 8) | 0x00 for all M, every padded frame would
    # also satisfy the unstripped check with one extra byte.
    if len(framed) > 1 and len(framed) % MASKROM_CHUNK_BYTES == 1 and framed[-1] == 0:
        decoded = _check_framed_crc(framed[:-1])
        if decoded is not None:
            return decoded
    decoded = _check_framed_crc(framed)
    if decoded is not None:
        return decoded
    raise ValueError("maskrom CRC-16 mismatch")


def _stages_scrambled(sec0: bytes) -> bool:
    """True if the header's flags say the stage sectors are RC4-scrambled (bit 0 clear)."""
    return (struct.unpack_from("<I", sec0, HDR_FLAGS_OFFSET)[0] & 1) == 0


def verify_stock_idb_copy(copy: bytes) -> bool:
    """Verify a 53-sector stock ID block copy.

    Checks the magics, the eight header CRC-16s, the sector +2 CRC-16s and Rockchip CRC-32,
    the sector +1 "NANO" tag and the RK26 tag at the end of every stage.
    """
    if len(copy) != STOCK_COPY_BYTES:
        return False
    if struct.unpack_from("<I", copy, 0)[0] != IDB_RAW_MAGIC:
        return False

    sec0 = rk_rc4(copy[0:SECTOR_SIZE])
    if struct.unpack_from("<I", sec0, 0)[0] != IDB_PLAIN_MAGIC:
        return False

    scrambled = _stages_scrambled(sec0)
    stage2_off, stage2_cnt = struct.unpack_from("<II", sec0, HDR_STAGE2_OFFSET)
    stage1_off, stage1_cnt = struct.unpack_from("<II", sec0, HDR_STAGE1_OFFSET)
    stage1_dup_off, stage1_dup_cnt = struct.unpack_from("<II", sec0, HDR_STAGE1_DUP_OFFSET)

    for i in range(8):
        stored = struct.unpack_from("<H", sec0, HDR_SECTOR_CRC16_OFFSET + i * 2)[0]
        actual = crc16_ccitt(copy[(4 + i) * SECTOR_SIZE:(5 + i) * SECTOR_SIZE], 0xFFFF)
        if stored != actual:
            return False

    sec1 = copy[SECTOR_SIZE:2 * SECTOR_SIZE]
    if struct.unpack_from("<H", sec1, 0x02)[0] == 0 or sec1[0x0A:0x0E] != b"NANO":
        return False

    body_end = STOCK_COPY_SECTORS - 1  # sectors +4..+51 hold the stages
    sec2 = rk_rc4(copy[2 * SECTOR_SIZE:3 * SECTOR_SIZE])
    if sec2[0x1FA:0x1FD] != b"CRC":
        return False
    sec0_crc, sec1_crc, body_crc = struct.unpack_from("<HHI", sec2, 0x1EE)
    if (
        crc16_ccitt(sec0, 0x0000) != sec0_crc
        or crc16_ccitt(sec1, 0x0000) != sec1_crc
        or crc32_rk(copy[4 * SECTOR_SIZE:body_end * SECTOR_SIZE]) != body_crc
    ):
        return False

    def _stage_ok(start: int, count: int) -> bool:
        """True if the stage lies within sectors +4..+51 and ends in the RK26 tag."""
        if count == 0 or start < 4 or start + count > body_end:
            return False
        last = copy[(start + count - 1) * SECTOR_SIZE:(start + count) * SECTOR_SIZE]
        if scrambled:
            last = rk_rc4(last)
        return last[-len(IDB_STAGE_TAG):] == IDB_STAGE_TAG

    if not _stage_ok(stage1_off, stage1_cnt):
        return False
    if stage1_dup_cnt > 0 and not _stage_ok(stage1_dup_off, stage1_dup_cnt):
        return False
    return _stage_ok(stage2_off, stage2_cnt)


def is_rippl_idb_copy(copy: bytes) -> bool:
    """True if an ID block copy holds rippl-boot (compact header or an RBS2 Stage 2)."""
    if len(copy) < SECTOR_SIZE or struct.unpack_from("<I", copy, 0)[0] != IDB_RAW_MAGIC:
        return False
    sec0 = rk_rc4(copy[0:SECTOR_SIZE])
    if struct.unpack_from("<I", sec0, 0)[0] != IDB_PLAIN_MAGIC:
        return False
    if struct.unpack_from("<I", sec0, HEADER_CRC_OFFSET)[0] == HEADER_CRC_MAGIC:
        return True
    stage2_off = struct.unpack_from("<I", sec0, HDR_STAGE2_OFFSET)[0]
    start = stage2_off * SECTOR_SIZE
    if stage2_off == 0 or start + SECTOR_SIZE > len(copy):
        return False
    first = copy[start:start + SECTOR_SIZE]
    if _stages_scrambled(sec0):
        first = rk_rc4(first)
    return struct.unpack_from("<I", first, STAGE2_HEADER_OFFSET)[0] == STAGE2_MAGIC


def validate_bootarea(bootarea: bytes) -> bytes:
    """Check a 4 MiB boot area backup and return its first CRC-valid stock ID block copy.

    Refuses a backup in which any copy holds rippl-boot's ID block.
    """
    if len(bootarea) != BOOTAREA_BYTES:
        raise ValueError(
            f"a boot area backup must be exactly {BOOTAREA_BYTES} bytes, got {len(bootarea)}"
        )
    valid_copies: list[tuple[int, bytes]] = []
    bad_numbers: list[int] = []
    for copy_idx in range(IDB_COPIES):
        off = (IDB_FIRST_SECTOR + copy_idx * IDB_STRIDE_SECTORS) * SECTOR_SIZE
        chunk = bootarea[off:off + STOCK_COPY_BYTES]
        if is_rippl_idb_copy(chunk):
            raise ValueError(
                f"ID block copy {copy_idx + 1} of the boot area backup holds rippl-boot's "
                "ID block, not the stock one"
            )
        if verify_stock_idb_copy(chunk):
            valid_copies.append((copy_idx + 1, chunk))
        else:
            bad_numbers.append(copy_idx + 1)
    if not valid_copies:
        raise ValueError("boot area backup contains no CRC-valid stock ID block copy")
    first_number, first_copy = valid_copies[0]
    differing = [number for number, chunk in valid_copies[1:] if chunk != first_copy]
    if bad_numbers or differing:
        details = []
        if bad_numbers:
            details.append(f"damaged: {_number_list(bad_numbers)}")
        if differing:
            details.append(f"different from copy {first_number}: {_number_list(differing)}")
        print(
            f"Warning: using stock ID block copy {first_number} of {IDB_COPIES} "
            f"({'; '.join(details)})",
            file=sys.stderr,
        )
    return first_copy


def _number_list(numbers: list[int]) -> str:
    """Format copy numbers for a message: [2] -> 'copy 2', [2, 4] -> 'copies 2 and 4'."""
    if len(numbers) == 1:
        return f"copy {numbers[0]}"
    return f"copies {', '.join(str(n) for n in numbers[:-1])} and {numbers[-1]}"


def build_revert_uf2_from_bootarea(bootarea: bytes) -> bytes:
    """Check a 4 MiB stock boot area backup and wrap its 53-sector ID block as a reverter UF2."""
    return pack_uf2(validate_bootarea(bootarea), FAMILY_REVERTER)


def download_maskrom(code: bytes, wait_s: float = 5.0) -> None:
    """Send a RAM-run binary to a device in RKNanoD boot ROM maskrom mode (2207:262d)."""
    import usb.core
    import usb.util

    framed = build_maskrom_payload(code)
    verify_maskrom_payload(framed, code_len=len(code))
    chunks = split_maskrom_transfers(framed)
    deadline = time.monotonic() + wait_s
    last_err: Exception | None = None

    while True:
        dev = usb.core.find(idVendor=MASKROM_VID, idProduct=MASKROM_PID)
        if dev is not None:
            sent_any = False
            try:
                check_maskrom_bcd_usb(dev.bcdUSB)
                for chunk in chunks:
                    dev.ctrl_transfer(
                        MASKROM_BM_REQUEST_TYPE,
                        MASKROM_B_REQUEST,
                        0,
                        MASKROM_W_INDEX_RUN,
                        chunk,
                        5000,
                    )
                    sent_any = True
                return
            except usb.core.USBError as exc:
                if (
                    sent_any
                    or exc.errno not in TRANSIENT_USB_ERRNOS
                    or time.monotonic() >= deadline
                ):
                    raise
                last_err = exc
            finally:
                usb.util.dispose_resources(dev)
        if time.monotonic() >= deadline:
            break
        time.sleep(0.2)
    if last_err is not None:
        raise last_err
    raise RuntimeError("no RKNanoD maskrom device (2207:262d) found")


def open_ramrun_device(wait_s: float = 15.0):
    """Wait for and claim the rippl-boot RAM-run vendor USB device (1209:5251)."""
    import usb.core
    import usb.util

    deadline = time.monotonic() + wait_s
    last_err: Exception | None = None
    while True:
        dev = usb.core.find(idVendor=RAMRUN_VID, idProduct=RAMRUN_PID)
        if dev is not None:
            try:
                try:
                    cfg = dev.get_active_configuration()
                except usb.core.USBError as exc:
                    if exc.errno in TRANSIENT_USB_ERRNOS:
                        raise
                    cfg = None
                if cfg is None or cfg.bConfigurationValue != 1:
                    dev.set_configuration(1)
                usb.util.claim_interface(dev, 0)
                # Start clean: stop any read left over from an aborted run, drop its unsent
                # data, and finish any UF2 session it left open.
                dev.clear_halt(RAMRUN_EP_IN)
                end_stream(dev, echo=False)
                return dev
            except usb.core.USBError as exc:
                close_ramrun_device(dev)
                if exc.errno not in TRANSIENT_USB_ERRNOS or time.monotonic() >= deadline:
                    raise
                last_err = exc
            except Exception:
                close_ramrun_device(dev)
                raise
        if time.monotonic() >= deadline:
            break
        time.sleep(0.2)
    if last_err is not None:
        raise last_err
    raise RuntimeError("no rippl-boot RAM-run device (1209:5251) found")


def ramrun_request(dev, request: int, value: int = 0, index: int = 0, timeout: int = 1000) -> None:
    """Send a RAM-run vendor control request with no data stage."""
    dev.ctrl_transfer(RAMRUN_REQ_TYPE, request, value, index, b"", timeout)


def backup_bootarea_from_ramrun(dev, out_path: Path, force: bool = False) -> bytes:
    """Read the 4 MiB eMMC boot area (LBA 0..0x1FFF) through RAM-run, check it and save it."""
    import usb.core

    buf = bytearray()
    for start_lba in range(0, BOOTAREA_SECTORS, RAMRUN_READ_CHUNK_SECTORS):
        count = min(RAMRUN_READ_CHUNK_SECTORS, BOOTAREA_SECTORS - start_lba)
        ramrun_request(dev, RAMRUN_REQ_READ_BOOTAREA, start_lba, count, timeout=5000)
        want = count * SECTOR_SIZE
        got = bytearray()
        zlp_count = 0
        while len(got) < want:
            try:
                part = bytes(dev.read(RAMRUN_EP_IN, min(4096, want - len(got)), timeout=5000))
            except usb.core.USBTimeoutError:
                part = b""
                zlp_count = 2
            if not part:
                zlp_count += 1
                if zlp_count > 2:
                    # Stop the sectors still coming, or they would be read as log text below.
                    try:
                        dev.clear_halt(RAMRUN_EP_IN)
                    except usb.core.USBError:
                        pass
                    errors = _error_lines(end_stream(dev, echo=False)) or ["no reason given"]
                    raise RuntimeError(
                        f"short USB read during the boot area backup at LBA {start_lba:#x} "
                        f"(got {len(got)}/{want} bytes); RAM-run: {'; '.join(errors)}"
                    )
                continue
            zlp_count = 0
            got.extend(part)
        buf.extend(got)
    data = bytes(buf)
    validate_bootarea(data)
    with open(out_path, "wb" if force else "xb") as fh:
        fh.write(data)
    digest = hashlib.sha256(data).hexdigest()
    print(f"Backed up and verified the 4 MiB boot area -> {out_path} (SHA-256 {digest})")
    return data


def _error_lines(log: str) -> list[str]:
    """The "E:" lines of a RAM-run log."""
    return [line.strip() for line in log.splitlines() if line.strip().startswith("E:")]


def _ok_lines(log: str) -> list[str]:
    """The "OK:" and "DRY-RUN OK:" lines of a RAM-run log."""
    return [
        line.strip()
        for line in log.splitlines()
        if line.strip().startswith(("OK:", "DRY-RUN OK:"))
    ]


def _read_log(dev, timeout_ms: int, echo: bool) -> str:
    """Read one chunk of RAM-run log, or "" if none arrives in time."""
    import usb.core

    try:
        data = bytes(dev.read(RAMRUN_EP_IN, SECTOR_SIZE, timeout=timeout_ms))
    except usb.core.USBTimeoutError:
        return ""
    text = data.decode("ascii", errors="replace")
    if echo:
        sys.stdout.write(text)
        sys.stdout.flush()
    return text


def end_stream(dev, earlier_log: str = "", echo: bool = True, idle_timeout_s: float = 120.0) -> str:
    """Send END_STREAM and read the RAM-run log up to its "END" line; return the whole log.

    RAM-run answers only after handling everything sent before the request, and reports a
    UF2 cut off mid-block or with blocks missing. The wait gives up only after idle_timeout_s
    without any new log output.
    """
    # RAM-run answers no USB request while it writes the ID block copies, so allow for that.
    ramrun_request(dev, RAMRUN_REQ_END_STREAM, timeout=5000)
    log = earlier_log
    last_output = time.monotonic()
    # Only whole lines count: "END" with its newline still to come would leave that byte behind
    # for the next read from the device.
    while "END" not in (line.strip() for line in log.split("\n")[:-1]):
        text = _read_log(dev, 200, echo)
        if text:
            log += text
            last_output = time.monotonic()
        elif time.monotonic() - last_output > idle_timeout_s:
            raise RuntimeError(
                f"RAM-run sent nothing for {idle_timeout_s:.0f} s before END "
                "(a slow eMMC operation, or RAM-run hung)"
            )
    return log


def stream_uf2_on_device(dev, uf2_bytes: bytes) -> str:
    """Stream one UF2 file to a claimed RAM-run device and return its log.

    Raises RamrunError for the first "E:" line, and also when RAM-run reported no image
    as done (the file held no UF2 blocks it accepts).
    """
    log = ""
    for off in range(0, len(uf2_bytes), SECTOR_SIZE):
        # Long timeout: RAM-run stops reading while it checks the existing slots or copies.
        dev.write(RAMRUN_EP_OUT, uf2_bytes[off:off + SECTOR_SIZE], timeout=120000)
        if off % (64 * SECTOR_SIZE) == 0:
            log += _read_log(dev, 10, echo=True)
            if _error_lines(log):
                break  # RAM-run ignores the rest of this image anyway
    log = end_stream(dev, log)
    errors = _error_lines(log)
    if errors:
        raise RamrunError(errors[0])
    if not _ok_lines(log):
        raise RamrunError("no image accepted from this file")
    return log


def close_ramrun_device(dev) -> None:
    """Best-effort release of the claimed RAM-run USB interface and backend handle."""
    import usb.core
    import usb.util

    try:
        usb.util.release_interface(dev, 0)
    except usb.core.USBError:
        pass
    try:
        usb.util.dispose_resources(dev)
    except usb.core.USBError:
        pass


def uf2_families(uf2_bytes: bytes) -> set[int]:
    """Family IDs of every UF2 block in a file (empty if no block carries one)."""
    families: set[int] = set()
    for off in range(0, len(uf2_bytes) - SECTOR_SIZE + 1, SECTOR_SIZE):
        m0, m1, flags = struct.unpack_from("<III", uf2_bytes, off)
        if m0 == UF2_MAGIC_START0 and m1 == UF2_MAGIC_START1 and flags & UF2_FLAG_FAMILY_ID:
            families.add(struct.unpack_from("<I", uf2_bytes, off + UF2_FAMILY_ID_OFFSET)[0])
    return families


def confirm(question: str, assume_yes: bool) -> bool:
    """Ask a [y/N] question; without a terminal only --yes answers it."""
    if assume_yes:
        return True
    if not sys.stdin.isatty():
        return False
    return input(f"{question} [y/N] ").strip().lower() in ("y", "yes")


def preflight(args: argparse.Namespace, uf2_files: list[tuple[Path, bytes]]) -> bytes | None:
    """Every check that can refuse the run, done before anything is sent to the device."""
    if args.backup_bootarea and args.backup_bootarea.exists() and not args.force:
        raise SystemExit(
            f"error: {args.backup_bootarea} already exists; refusing to overwrite a backup "
            "(pass --force to replace it)"
        )
    revert_uf2 = None
    if args.revert_bootarea:
        try:
            revert_uf2 = build_revert_uf2_from_bootarea(args.revert_bootarea.read_bytes())
        except (OSError, ValueError) as exc:
            raise SystemExit(f"error: cannot revert from {args.revert_bootarea}: {exc}") from exc
    installs_bootloader = any(FAMILY_BOOTLOADER in uf2_families(data) for _, data in uf2_files)
    if installs_bootloader and not args.backup_bootarea:
        print(
            "Warning: installing the bootloader without --backup-bootarea in this run. Unless you\n"
            "have a stock boot area backup from an earlier run, you cannot revert to the stock ID\n"
            "block. (A player already running rippl-boot has no stock ID block to back up.)",
            file=sys.stderr,
        )
        if not confirm("Continue without a backup?", args.yes):
            raise SystemExit("aborted: no backup (pass --yes to continue without one)")
    return revert_uf2


def run_on_ramrun(
    args: argparse.Namespace, uf2_files: list[tuple[Path, bytes]], revert_uf2: bytes | None
) -> None:
    """Back up, revert and stream UF2 files on the RAM-run device, then reboot it."""
    dev = open_ramrun_device()
    try:
        if args.backup_bootarea:
            try:
                backup_bootarea_from_ramrun(dev, args.backup_bootarea, force=args.force)
            except ValueError as exc:
                raise SystemExit(
                    f"error: the player's boot area cannot be used as a stock backup: {exc}"
                ) from exc
        if revert_uf2 is not None:
            log = stream_uf2_on_device(dev, revert_uf2)
            if REVERT_DONE_LINE in log:
                print(REVERT_WARNING)
        for _, data in uf2_files:
            stream_uf2_on_device(dev, data)
        if not args.no_reboot:
            ramrun_request(dev, RAMRUN_REQ_REBOOT)
    finally:
        close_ramrun_device(dev)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Download RAM-run over RKNanoD ROM maskrom, then back up the eMMC boot area, "
        "stream UF2 images or restore the stock ID block through it."
    )
    parser.add_argument(
        "--ramrun",
        type=Path,
        metavar="FILE",
        help="Download this RAM-run binary (ramrun.bin or ramrun_dryrun.bin) to a player in "
        "ROM maskrom (2207:262d) before the other steps",
    )
    parser.add_argument(
        "--backup-bootarea",
        type=Path,
        metavar="FILE",
        help="Read the 4 MiB eMMC boot area (LBA 0..0x1FFF), check it holds the stock ID block, "
        "and save it to FILE (refuses an existing FILE unless --force)",
    )
    parser.add_argument(
        "--uf2",
        type=Path,
        action="append",
        default=[],
        metavar="FILE",
        help="Stream a UF2 file (recovery, firmware or bootloader) to RAM-run; repeatable, "
        "sent in the order given",
    )
    parser.add_argument(
        "--revert-bootarea",
        type=Path,
        metavar="FILE",
        help="Restore the stock ID block (all 5 copies) from a boot area backup made with "
        "--backup-bootarea; refuses a backup holding rippl-boot's ID block and does not "
        "restore stock firmware",
    )
    parser.add_argument(
        "--no-reboot",
        action="store_true",
        help="Leave RAM-run running at the end instead of rebooting the player",
    )
    parser.add_argument(
        "--force", action="store_true", help="Let --backup-bootarea replace an existing file"
    )
    parser.add_argument(
        "--yes", action="store_true", help="Install the bootloader without a backup, without asking"
    )
    args = parser.parse_args()

    need_ramrun = bool(args.backup_bootarea or args.uf2 or args.revert_bootarea)
    if not args.ramrun and not need_ramrun:
        parser.error("specify --ramrun, --backup-bootarea, --uf2 and/or --revert-bootarea")
    if args.revert_bootarea and args.uf2:
        parser.error("cannot combine --revert-bootarea with --uf2 in the same run")

    try:
        uf2_files = [(path, path.read_bytes()) for path in args.uf2]
    except OSError as exc:
        parser.error(f"cannot read UF2 file: {exc}")
    revert_uf2 = preflight(args, uf2_files)

    try:
        if args.ramrun:
            download_maskrom(args.ramrun.read_bytes())
            print(f"Downloaded {args.ramrun} over maskrom.")
        if need_ramrun:
            run_on_ramrun(args, uf2_files, revert_uf2)
    except RamrunError as exc:
        print(f"error: RAM-run reported: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
