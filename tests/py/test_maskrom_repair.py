# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for tools/maskrom_repair.py."""

import argparse
import contextlib
import io
import struct
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import idb_layout as L
import make_uf2
import maskrom_repair
import pack_idb
from make_image import MASKROM_MAX_CODE_BYTES
from rk_crypto import crc16_ccitt, crc32_rk, rk_rc4

SECTOR = L.SECTOR_SIZE
STOCK_STAGE1_SECTOR = 4
STOCK_STAGE1_DUP_SECTOR = 12
STOCK_STAGE1_SECTORS = 4
STOCK_STAGE2_SECTOR = 20
STOCK_STAGE2_SECTORS = 32


def make_stock_copy(stage1: bytes, stage2: bytes) -> bytes:
    """Build a 53-sector copy in the stock FiiO layout (stages at +4, +12 and +20)."""
    copy = bytearray(L.STOCK_COPY_BYTES)
    st1 = pack_idb.scramble_sectors(pack_idb.pad_stage(stage1, STOCK_STAGE1_SECTORS))
    st2 = pack_idb.scramble_sectors(pack_idb.pad_stage(stage2, STOCK_STAGE2_SECTORS))
    copy[STOCK_STAGE1_SECTOR * SECTOR:(STOCK_STAGE1_SECTOR + STOCK_STAGE1_SECTORS) * SECTOR] = st1
    copy[
        STOCK_STAGE1_DUP_SECTOR * SECTOR:(STOCK_STAGE1_DUP_SECTOR + STOCK_STAGE1_SECTORS) * SECTOR
    ] = st1
    copy[STOCK_STAGE2_SECTOR * SECTOR:(STOCK_STAGE2_SECTOR + STOCK_STAGE2_SECTORS) * SECTOR] = st2
    sec0 = bytearray(SECTOR)
    struct.pack_into("<I", sec0, 0, L.IDB_PLAIN_MAGIC)
    struct.pack_into(
        "<IIIIII",
        sec0,
        L.HDR_STAGE2_OFFSET,
        STOCK_STAGE2_SECTOR,
        STOCK_STAGE2_SECTORS,
        STOCK_STAGE1_SECTOR,
        STOCK_STAGE1_SECTORS,
        STOCK_STAGE1_DUP_SECTOR,
        STOCK_STAGE1_SECTORS,
    )
    for i in range(8):
        crc = crc16_ccitt(bytes(copy[(4 + i) * SECTOR:(5 + i) * SECTOR]), 0xFFFF)
        struct.pack_into("<H", sec0, L.HDR_SECTOR_CRC16_OFFSET + i * 2, crc)
    copy[0:SECTOR] = rk_rc4(bytes(sec0))
    sec1 = bytearray(SECTOR)
    struct.pack_into("<HH", sec1, 0, 0x000C, 68)
    sec1[0x0A:0x0E] = b"NANO"
    copy[SECTOR:2 * SECTOR] = sec1
    sec2 = bytearray(SECTOR)
    struct.pack_into(
        "<HHI",
        sec2,
        0x1EE,
        crc16_ccitt(bytes(sec0), 0),
        crc16_ccitt(bytes(sec1), 0),
        crc32_rk(bytes(copy[4 * SECTOR:52 * SECTOR])),
    )
    sec2[0x1FA:0x1FD] = b"CRC"
    copy[2 * SECTOR:3 * SECTOR] = rk_rc4(bytes(sec2))
    return bytes(copy)


def copy_offset(index: int) -> int:
    """Byte offset of ID block copy index (0-based) in a boot area backup."""
    return (L.IDB_FIRST_SECTOR + index * L.IDB_STRIDE_SECTORS) * SECTOR


def make_bootarea(copy: bytes) -> bytes:
    """A 4 MiB boot area with copy written to all five ID block positions."""
    bootarea = bytearray(L.BOOTAREA_BYTES)
    for idx in range(L.IDB_COPIES):
        bootarea[copy_offset(idx):copy_offset(idx) + len(copy)] = copy
    return bytes(bootarea)


STAGE1 = b"\x00\x20\x00\x03\x09\x00\x00\x03" + bytes(360)
BOOTLOADER_FAMILY = make_uf2.FAMILY_IDS[("8gb", "bootloader")]
REVERTER_FAMILY = make_uf2.FAMILY_IDS[("8gb", "reverter")]


class FakeRamrun:
    """A RAM-run vendor device: records what the tool sends and answers END_STREAM.

    end_logs holds the log text RAM-run sends for each END_STREAM in turn ("END" is added);
    stream_log is sent while UF2 blocks are still being written.
    """

    def __init__(self, end_logs=(), stream_log=""):
        self.events: list[tuple] = []
        self.end_logs = list(end_logs)
        self.stream_log = stream_log
        self.pending = b""

    def ctrl_transfer(self, bm, req, val, idx, data, timeout):
        assert bm == maskrom_repair.RAMRUN_REQ_TYPE and data == b""
        self.events.append(("ctrl", req))
        if req == maskrom_repair.RAMRUN_REQ_END_STREAM:
            text = self.end_logs.pop(0) if self.end_logs else ""
            self.pending += (text + "END\n").encode()

    def clear_halt(self, ep):
        self.events.append(("clear_halt", ep))
        self.pending = b""

    def write(self, ep, data, timeout):
        assert ep == maskrom_repair.RAMRUN_EP_OUT
        self.events.append(("write", len(data)))
        if self.stream_log:
            self.pending += self.stream_log.encode()
            self.stream_log = ""
        return len(data)

    def read(self, ep, size, timeout=5000):
        import usb.core

        assert ep == maskrom_repair.RAMRUN_EP_IN
        if not self.pending:
            raise usb.core.USBTimeoutError("timeout")
        out, self.pending = self.pending[:size], self.pending[size:]
        return out

    def writes(self) -> list[int]:
        return [n for kind, n in self.events if kind == "write"]


class MaskromRepairTest(unittest.TestCase):
    def test_maskrom_framing_round_trip_and_4096_pad_rule(self):
        # Normal size (not a multiple of 4096 after +2 CRC).
        sample = bytes((i * 11 + 3) & 0xFF for i in range(500))
        framed = maskrom_repair.build_maskrom_payload(sample)
        self.assertEqual(502, len(framed))
        self.assertEqual(sample, maskrom_repair.verify_maskrom_payload(framed))

        # Exact 4094-byte code -> +2 CRC = 4096 -> must append 1 pad byte (4097 total).
        boundary = bytes((i * 5) & 0xFF for i in range(4094))
        framed_boundary = maskrom_repair.build_maskrom_payload(boundary)
        self.assertEqual(4097, len(framed_boundary))
        chunks = maskrom_repair.split_maskrom_transfers(framed_boundary)
        self.assertEqual([4096, 1], [len(c) for c in chunks])
        self.assertEqual(boundary, maskrom_repair.verify_maskrom_payload(framed_boundary))

        # Exact 4095-byte code -> +2 CRC = 4097 (NO pad byte; must not strip CRC byte!).
        unpadded_4097 = bytes((i * 7 + 1) & 0xFF for i in range(4095))
        framed_4097 = maskrom_repair.build_maskrom_payload(unpadded_4097)
        self.assertEqual(4097, len(framed_4097))
        self.assertEqual(unpadded_4097, maskrom_repair.verify_maskrom_payload(framed_4097))

        # Exact 4095-byte code whose CRC-16 low byte is 0x00: exact code_len disambiguates.
        prefix_scr = maskrom_repair.rk_rc4(unpadded_4097[:4094])
        last_scr_byte = (maskrom_repair.crc16_ccitt(prefix_scr, 0xFFFF) >> 8) & 0xFF
        cand = maskrom_repair.rk_rc4(prefix_scr + bytes([last_scr_byte]))
        framed_cand = maskrom_repair.build_maskrom_payload(cand)
        self.assertEqual(4097, len(framed_cand))
        self.assertEqual(0, framed_cand[-1])
        self.assertEqual(cand, maskrom_repair.verify_maskrom_payload(framed_cand, code_len=4095))

        # The maximum 65,533-byte payload succeeds; one byte more is rejected.
        max_code = bytes(MASKROM_MAX_CODE_BYTES)
        self.assertEqual(
            max_code,
            maskrom_repair.verify_maskrom_payload(maskrom_repair.build_maskrom_payload(max_code)),
        )
        with self.assertRaises(ValueError):
            maskrom_repair.build_maskrom_payload(bytes(MASKROM_MAX_CODE_BYTES + 1))

    def test_corrupted_maskrom_crc_is_rejected_before_sending(self):
        framed = bytearray(maskrom_repair.build_maskrom_payload(b"hello maskrom"))
        framed[0] ^= 0x01
        with self.assertRaises(ValueError):
            maskrom_repair.verify_maskrom_payload(bytes(framed))

    def test_validate_bootarea_and_build_revert_uf2(self):
        stage2 = bytes((i * 13 + 7) & 0xFF for i in range(1024))
        copy = make_stock_copy(STAGE1, stage2)
        bootarea = bytearray(make_bootarea(copy))

        uf2 = maskrom_repair.build_revert_uf2_from_bootarea(bytes(bootarea))
        # 53 sectors = 27,136 bytes -> 106 UF2 blocks of 256 bytes each.
        blocks = L.STOCK_COPY_BYTES // make_uf2.UF2_PAYLOAD_BYTES
        self.assertEqual(106, blocks)
        self.assertEqual(blocks * make_uf2.UF2_BLOCK_BYTES, len(uf2))
        m0, m1, flags, addr, plen, blk_no, total, fam = struct.unpack_from("<8I", uf2, 0)
        self.assertEqual(make_uf2.UF2_MAGIC_START0, m0)
        self.assertEqual(make_uf2.UF2_MAGIC_START1, m1)
        self.assertEqual(make_uf2.UF2_FLAG_FAMILY_ID, flags)
        self.assertEqual(0, addr)
        self.assertEqual(make_uf2.UF2_PAYLOAD_BYTES, plen)
        self.assertEqual(0, blk_no)
        self.assertEqual(blocks, total)
        self.assertEqual(REVERTER_FAMILY, fam)

        # One damaged copy (copy 1 bad, copies 2..5 good) still yields a CRC-valid copy.
        damage = STOCK_STAGE2_SECTOR * SECTOR + 10
        one_bad = bytearray(bootarea)
        one_bad[copy_offset(0) + damage] ^= 0xFF
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            self.assertEqual(copy, maskrom_repair.validate_bootarea(bytes(one_bad)))
        self.assertEqual(
            "Warning: using stock ID block copy 2 of 5 (damaged: copy 1)\n", stderr.getvalue()
        )

        # All 5 copies CRC-damaged -> must reject.
        all_bad = bytearray(bootarea)
        for idx in range(L.IDB_COPIES):
            all_bad[copy_offset(idx) + damage] ^= 0xFF
        with self.assertRaisesRegex(ValueError, "no CRC-valid stock ID block copy"):
            maskrom_repair.validate_bootarea(bytes(all_bad))

        # Wrong total size -> must reject.
        with self.assertRaises(ValueError):
            maskrom_repair.validate_bootarea(bytes(1024))

    def test_error_and_ok_lines(self):
        log = "Receiving...\nOK: 5 ID block copies written and verified\nE: bad UF2 block\nEND\n"
        self.assertEqual(["E: bad UF2 block"], maskrom_repair._error_lines(log))
        self.assertEqual(
            ["OK: 5 ID block copies written and verified"], maskrom_repair._ok_lines(log)
        )
        self.assertEqual(
            ["DRY-RUN OK: ID block verified (0 sectors written)"],
            maskrom_repair._ok_lines("DRY-RUN OK: ID block verified (0 sectors written)\n"),
        )

    def test_stream_sends_every_block_then_reads_up_to_end(self):
        uf2 = make_uf2.pack_uf2(bytes(1024), make_uf2.FAMILY_IDS[("8gb", "recovery")])
        dev = FakeRamrun(end_logs=["OK: recovery written to copies A and B and verified\n"])
        with contextlib.redirect_stdout(io.StringIO()):
            log = maskrom_repair.stream_uf2_on_device(dev, uf2)
        self.assertEqual([SECTOR] * 4, dev.writes())
        self.assertEqual(("ctrl", maskrom_repair.RAMRUN_REQ_END_STREAM), dev.events[-1])
        self.assertIn("OK: recovery written", log)

    def test_stream_fails_on_any_error_line_or_no_result(self):
        uf2 = make_uf2.pack_uf2(bytes(1024), make_uf2.FAMILY_IDS[("8gb", "recovery")])
        # A joined file: the first image is fine, the second is reported bad after it.
        dev = FakeRamrun(end_logs=["OK: recovery written\nE: firmware verify failed\n"])
        with contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(maskrom_repair.RamrunError, "^E: firmware verify"):
                maskrom_repair.stream_uf2_on_device(dev, uf2 + uf2)
            # A cut-off file is sent as it is; RAM-run reports it at END_STREAM.
            dev = FakeRamrun(end_logs=["E: UF2 ends mid-block\n"])
            with self.assertRaisesRegex(maskrom_repair.RamrunError, "mid-block"):
                maskrom_repair.stream_uf2_on_device(dev, uf2[:-100])
            self.assertEqual([SECTOR] * 3 + [SECTOR - 100], dev.writes())
            # A file RAM-run accepted nothing from.
            with self.assertRaisesRegex(maskrom_repair.RamrunError, "no image accepted"):
                maskrom_repair.stream_uf2_on_device(FakeRamrun(), bytes(SECTOR))

    def test_stream_stops_sending_after_an_error_line(self):
        uf2 = make_uf2.pack_uf2(bytes(256 * 200), make_uf2.FAMILY_IDS[("8gb", "firmware")])
        dev = FakeRamrun(stream_log="E: eMMC read error, not writing\n")
        with contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(maskrom_repair.RamrunError, "read error"):
                maskrom_repair.stream_uf2_on_device(dev, uf2)
        self.assertEqual(1, len(dev.writes()))
        self.assertEqual(("ctrl", maskrom_repair.RAMRUN_REQ_END_STREAM), dev.events[-1])

    def test_end_stream_gives_up_only_after_silence(self):
        dev = FakeRamrun()
        dev.ctrl_transfer = lambda *a: None  # RAM-run never answers
        with self.assertRaisesRegex(RuntimeError, "sent nothing"):
            maskrom_repair.end_stream(dev, echo=False, idle_timeout_s=0.3)

    def test_end_stream_reads_the_newline_after_end(self):
        # "END" and its newline can come in separate packets. Both are read, so nothing is left
        # in the pipe for whatever is read from the device next.
        class OneByteAtATime(FakeRamrun):
            def read(self, ep, size, timeout=5000):
                return super().read(ep, 1, timeout)

        dev = OneByteAtATime(end_logs=["OK: done\n"])
        log = maskrom_repair.end_stream(dev, echo=False)
        self.assertEqual("OK: done\nEND\n", log)
        self.assertEqual(b"", dev.pending)

    def test_open_starts_clean(self):
        dev = FakeRamrun(end_logs=["E: UF2 ended early (3 of 40 blocks)\n"])
        dev.pending = b"stale sector data"
        dev.get_active_configuration = lambda: argparse.Namespace(bConfigurationValue=1)
        with (
            mock.patch("usb.core.find", return_value=dev),
            mock.patch("usb.util.claim_interface"),
        ):
            self.assertIs(dev, maskrom_repair.open_ramrun_device(wait_s=0))
        self.assertEqual(
            [("clear_halt", maskrom_repair.RAMRUN_EP_IN),
             ("ctrl", maskrom_repair.RAMRUN_REQ_END_STREAM)],
            dev.events,
        )
        self.assertEqual(b"", dev.pending)

    def test_run_backs_up_first_and_reboots_only_on_success(self):
        uf2 = make_uf2.pack_uf2(bytes(1024), BOOTLOADER_FAMILY)
        calls = []
        devs = []

        def run(end_log):
            dev = FakeRamrun(end_logs=[end_log])
            devs.append(dev)
            args = self._args(backup_bootarea=Path("B.BIN"), no_reboot=False)
            with (
                mock.patch.object(maskrom_repair, "open_ramrun_device", return_value=dev),
                mock.patch.object(maskrom_repair, "close_ramrun_device"),
                mock.patch.object(
                    maskrom_repair,
                    "backup_bootarea_from_ramrun",
                    side_effect=lambda *a, **k: calls.append(("backup", len(dev.writes()))),
                ),
                contextlib.redirect_stdout(io.StringIO()),
            ):
                maskrom_repair.run_on_ramrun(args, [(Path("bl.uf2"), uf2)], None)
            return dev

        dev = run("OK: 5 ID block copies written and verified\n")
        self.assertEqual([("backup", 0)], calls)  # nothing streamed before the backup
        self.assertEqual(("ctrl", maskrom_repair.RAMRUN_REQ_REBOOT), dev.events[-1])
        with self.assertRaises(maskrom_repair.RamrunError):
            run("E: ID block verification failed\n")
        self.assertNotIn(("ctrl", maskrom_repair.RAMRUN_REQ_REBOOT), devs[-1].events)

    def test_maskrom_bcd_usb_check(self):
        for bcd in maskrom_repair.MASKROM_BCD_USB:
            maskrom_repair.check_maskrom_bcd_usb(bcd)
        with self.assertRaisesRegex(RuntimeError, "Rockusb"):
            maskrom_repair.check_maskrom_bcd_usb(maskrom_repair.STOCK_LOADER_BCD_USB)
        with self.assertRaisesRegex(RuntimeError, "unexpected bcdUSB"):
            maskrom_repair.check_maskrom_bcd_usb(0x0300)

    def test_download_refuses_a_bad_payload_before_any_usb(self):
        bad = bytearray(maskrom_repair.build_maskrom_payload(b"\x01" * 100))
        bad[0] ^= 1
        with (
            mock.patch.object(maskrom_repair, "build_maskrom_payload", return_value=bytes(bad)),
            mock.patch("usb.core.find") as find,
        ):
            with self.assertRaisesRegex(ValueError, "CRC-16 mismatch"):
                maskrom_repair.download_maskrom(b"\x01" * 100, wait_s=0)
        find.assert_not_called()

    def test_copy_number_lists(self):
        self.assertEqual("copy 2", maskrom_repair._number_list([2]))
        self.assertEqual("copies 2 and 4", maskrom_repair._number_list([2, 4]))
        self.assertEqual("copies 1, 3 and 5", maskrom_repair._number_list([1, 3, 5]))

    def test_backup_bootarea_skips_zlps_and_refuses_existing_file_without_force(self):
        stage2 = bytes((i * 17 + 3) & 0xFF for i in range(1024))
        expected = make_bootarea(make_stock_copy(STAGE1, stage2))

        class FakeDev:
            def __init__(self, stuck_zlp=False):
                self.pos = 0
                self.end = 0
                self.emit_zlp = True
                self.stuck_zlp = stuck_zlp
                self.log = b""
                self.calls: list[str] = []

            def clear_halt(self, ep):
                assert ep == maskrom_repair.RAMRUN_EP_IN
                self.calls.append("clear_halt")

            def ctrl_transfer(self, bm, req, val, idx, data, timeout):
                if req == maskrom_repair.RAMRUN_REQ_END_STREAM:
                    self.calls.append("end_stream")
                    self.log = b"E: eMMC read error at LBA 0x0\nEND\n"
                    return
                assert (bm, req, data) == (
                    maskrom_repair.RAMRUN_REQ_TYPE,
                    maskrom_repair.RAMRUN_REQ_READ_BOOTAREA,
                    b"",
                )
                self.pos = val * SECTOR
                self.end = (val + idx) * SECTOR
                self.emit_zlp = True

            def read(self, ep, size, timeout=5000):
                assert ep == maskrom_repair.RAMRUN_EP_IN
                if self.log:
                    out, self.log = self.log, b""
                    return out
                if self.stuck_zlp:
                    return b""
                if self.emit_zlp:
                    self.emit_zlp = False
                    return b""
                take = min(SECTOR, size, self.end - self.pos)
                out = expected[self.pos:self.pos + take]
                self.pos += take
                self.emit_zlp = True
                return out

        with tempfile.TemporaryDirectory() as tmp:
            out_path = Path(tmp) / "BOOTAREA.BIN"
            with contextlib.redirect_stdout(io.StringIO()) as stdout:
                got = maskrom_repair.backup_bootarea_from_ramrun(FakeDev(), out_path)
            self.assertIn("Backed up and verified the 4 MiB boot area -> ", stdout.getvalue())
            self.assertEqual(expected, got)
            self.assertEqual(expected, out_path.read_bytes())
            with self.assertRaises(FileExistsError):
                maskrom_repair.backup_bootarea_from_ramrun(FakeDev(), out_path)
            out_path.write_bytes(b"old")
            with contextlib.redirect_stdout(io.StringIO()):
                maskrom_repair.backup_bootarea_from_ramrun(FakeDev(), out_path, force=True)
            self.assertEqual(expected, out_path.read_bytes())
            stuck = FakeDev(stuck_zlp=True)
            with self.assertRaisesRegex(RuntimeError, "short USB read.*read error at LBA 0x0"):
                maskrom_repair.backup_bootarea_from_ramrun(stuck, out_path, force=True)
            # The sector stream is stopped before the log is asked for.
            self.assertEqual(["clear_halt", "end_stream"], stuck.calls)

    def test_rippl_id_blocks_are_never_accepted_as_stock(self):
        stage2 = pack_idb.stamp_stage2_self_crc(bytes((i * 3) & 0xFF for i in range(2048)))
        compact = pack_idb.pack_idb_copy(STAGE1[:10], stage2)
        old_layout = make_stock_copy(STAGE1, stage2)
        stock = make_stock_copy(STAGE1, bytes((i * 3) & 0xFF for i in range(2048)))
        self.assertTrue(maskrom_repair.is_rippl_idb_copy(compact))
        unstamped = pack_idb.pack_idb_copy(STAGE1[:10], bytes(2048), stamp_self_crc=False)
        crc_marker = rk_rc4(unstamped[:SECTOR])[L.HEADER_CRC_OFFSET:L.HEADER_CRC_OFFSET + 4]
        self.assertEqual(b"RBC1", crc_marker)
        self.assertTrue(maskrom_repair.is_rippl_idb_copy(unstamped))
        self.assertTrue(maskrom_repair.is_rippl_idb_copy(old_layout))
        self.assertFalse(maskrom_repair.is_rippl_idb_copy(stock))
        self.assertTrue(maskrom_repair.verify_stock_idb_copy(old_layout))
        for copy in (compact, old_layout):
            with self.assertRaisesRegex(ValueError, "copy 1 of the boot area backup holds"):
                maskrom_repair.validate_bootarea(make_bootarea(copy))
        mixed = bytearray(make_bootarea(stock))
        mixed[copy_offset(3):copy_offset(3) + len(compact)] = compact
        with self.assertRaisesRegex(ValueError, "copy 4 of the boot area backup holds"):
            maskrom_repair.validate_bootarea(bytes(mixed))

    def test_stock_copy_needs_its_header_crc16_table(self):
        copy = bytearray(make_stock_copy(STAGE1, bytes(1024)))
        self.assertTrue(maskrom_repair.verify_stock_idb_copy(bytes(copy)))
        # Change one header CRC-16 and re-stamp the header's own CRC, so only the table
        # check can catch it (the body CRC-32 still matches).
        sec0 = bytearray(rk_rc4(bytes(copy[:SECTOR])))
        sec0[L.HDR_SECTOR_CRC16_OFFSET] ^= 1
        copy[:SECTOR] = rk_rc4(bytes(sec0))
        sec2 = bytearray(rk_rc4(bytes(copy[2 * SECTOR:3 * SECTOR])))
        struct.pack_into("<H", sec2, 0x1EE, crc16_ccitt(bytes(sec0), 0x0000))
        copy[2 * SECTOR:3 * SECTOR] = rk_rc4(bytes(sec2))
        self.assertFalse(maskrom_repair.verify_stock_idb_copy(bytes(copy)))

    def _args(self, **kw):
        base = dict(backup_bootarea=None, revert_bootarea=None, force=False, yes=False)
        base.update(kw)
        return argparse.Namespace(**base)

    def test_preflight_refusals_and_backup_confirmation(self):
        stock = make_bootarea(make_stock_copy(STAGE1, bytes(1024)))
        rippl = make_bootarea(pack_idb.pack_idb_copy(STAGE1[:10], bytes(2048)))
        bootloader = make_uf2.pack_uf2(bytes(L.RIPPL_COPY_BYTES), BOOTLOADER_FAMILY)
        firmware = make_uf2.pack_uf2(bytes(1024), make_uf2.FAMILY_IDS[("8gb", "firmware")])
        recovery = make_uf2.pack_uf2(bytes(1024), make_uf2.FAMILY_IDS[("8gb", "recovery")])
        self.assertEqual({BOOTLOADER_FAMILY}, maskrom_repair.uf2_families(bootloader))
        self.assertEqual(set(), maskrom_repair.uf2_families(bytes(SECTOR)))
        joined = recovery + bootloader
        self.assertEqual(2, len(maskrom_repair.uf2_families(joined)))
        with tempfile.TemporaryDirectory() as tmp:
            backup = Path(tmp) / "BOOTAREA.BIN"
            backup.write_bytes(stock)
            with self.assertRaises(SystemExit):
                maskrom_repair.preflight(self._args(backup_bootarea=backup), [])
            self.assertIsNone(
                maskrom_repair.preflight(self._args(backup_bootarea=backup, force=True), [])
            )

            uf2 = maskrom_repair.preflight(self._args(revert_bootarea=backup), [])
            self.assertEqual({REVERTER_FAMILY}, maskrom_repair.uf2_families(uf2))
            bad = Path(tmp) / "RIPPL.BIN"
            bad.write_bytes(rippl)
            with self.assertRaises(SystemExit):
                maskrom_repair.preflight(self._args(revert_bootarea=bad), [])
            with self.assertRaises(SystemExit):
                maskrom_repair.preflight(self._args(revert_bootarea=Path(tmp) / "missing.bin"), [])

            bl_files = [(Path("bl.uf2"), bootloader)]
            maskrom_repair.preflight(self._args(), [(Path("fw.uf2"), firmware)])
            with contextlib.redirect_stderr(io.StringIO()):
                with mock.patch("sys.stdin.isatty", return_value=False):
                    with self.assertRaises(SystemExit):
                        maskrom_repair.preflight(self._args(), bl_files)
                maskrom_repair.preflight(self._args(yes=True), bl_files)
                maskrom_repair.preflight(
                    self._args(backup_bootarea=Path(tmp) / "new.bin"), bl_files
                )
                with (
                    mock.patch("sys.stdin.isatty", return_value=True),
                    mock.patch("builtins.input", return_value="n"),
                ):
                    with self.assertRaises(SystemExit):
                        maskrom_repair.preflight(self._args(), bl_files)
                with (
                    mock.patch("sys.stdin.isatty", return_value=True),
                    mock.patch("builtins.input", return_value="y"),
                ):
                    maskrom_repair.preflight(self._args(), bl_files)
            # A joined file goes through: RAM-run handles each image in turn.
            maskrom_repair.preflight(self._args(yes=True), [(Path("all.uf2"), joined)])

    def test_main_reports_ramrun_error_lines_without_a_traceback(self):
        with tempfile.TemporaryDirectory() as tmp:
            fw = Path(tmp) / "fw.uf2"
            fw.write_bytes(make_uf2.pack_uf2(bytes(1024), make_uf2.FAMILY_IDS[("8gb", "firmware")]))
            error = maskrom_repair.RamrunError("E: eMMC read error, not writing")
            with (
                mock.patch("sys.argv", ["maskrom_repair.py", "--uf2", str(fw)]),
                mock.patch.object(maskrom_repair, "run_on_ramrun", side_effect=error),
                contextlib.redirect_stderr(io.StringIO()) as stderr,
            ):
                self.assertEqual(1, maskrom_repair.main())
        self.assertEqual(
            "error: RAM-run reported: E: eMMC read error, not writing\n", stderr.getvalue()
        )


if __name__ == "__main__":
    unittest.main()
