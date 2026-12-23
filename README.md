# rippl-boot

Second-stage bootloader, updatable UF2 recovery module and maskrom repair tools for the Snowsky (FiiO) Echo Mini (Rockchip RKNanoD).

> [!WARNING]
> **This project is under early development and comes with no warranty.** Writing to internal eMMC boot areas can leave a device unbootable if interrupted or misconfigured. Nothing should be flashed to real hardware until proven in emulation and on a player recoverable through maskrom.

## Architecture

- **Stage 1 and Stage 2 (ID block, written once):** the RKNanoD boot ROM loads a compact ID block holding a header, Stage 1 and Stage 2 (34 sectors). Stage 2 is a small, screenless C bootloader: it handles power-hold, the watchdog, a self-check CRC, power-on recovery and maskrom key detection before touching eMMC, and the handoff. Firmware `Slot A` and `Slot B` hold the same image: Stage 2 boots A, then B, retrying each once, and passes `r0`/`r1` to the firmware. It reads and checks only the image's boot range, the segments it loads; any payload after it is the firmware's to read and check, while recovery installs, mirrors and verifies the whole image. `r0` says which slot it booted, whether it fell back and why A failed; `r1` is the whole image's body CRC. Recovery is entered with `r1` = 0 and `r0` saying why: Menu held, the firmware asked for an update (the `0x5255` PMU request), or no valid firmware. Stage 2 contains no ID-block write code.
- **Recovery module (`Copy A` / `Copy B` in `boot0`):** updatable interactive recovery built with TinyUSB. It presents a 128 MiB virtual FAT16 drive named `RIPPLBOOT` holding `INFO_UF2.TXT`, a self-contained offline help page (`INDEX.HTM`) and, after a failure, `FAILED.TXT`, and logs to a 45×13-character terminal (7×13 px font). It installs firmware and recovery-module updates. Both copies hold the same image, as do both firmware slots: an update writes an invalid side first (otherwise B), verifies it, copies it over the other side and verifies that too. A side is written header last, behind a wiped header, so one that was not written to the end is never taken for a bootable image. At start-up recovery repairs a bad side from the good one and an out-of-date A from B. Nothing is written while either side has a read error. Recovery reads an image in 32-sector runs to check it; a check that fails that way is done again sector by sector, where a failed read is retried once more, and recovery says when only the slow way passed.
- **Metadata and session log (`boot0`):** after the recovery copies, two CRC-checked copies of the region table (the info record), then the last recovery session log. `boot1` is the firmware's: Stage 2 and recovery never use it.
- **RAM-run repair build (≤ 65,533 bytes):** sent over the boot ROM's maskrom USB download protocol by `tools/maskrom_repair.py` (Python, pyusb). `ramrun.bin` is the only build that writes the ID block: it writes it zero-padded to 53 sectors in all 5 copies. Installing firmware also lays out the eMMC: Slot A at 4–34 MiB, Slot B at 34–64 MiB and the volume from there to the end, whatever was there before. A new info record is written once the first slot is written and verified, before the other is touched, so a power cut always leaves one that starts. A player set up when the record was still in `boot1` gets it in both places, as long as `boot1` holds one, so its old Stage 2 keeps working until the new ID block is on. For zero-write hardware testing, `ramrun_dryrun.bin` verifies everything and writes nothing, and `MASKROM.IMG` is an RKnanoFW image that enters ROM maskrom from the stock firmware.

## Recovery menu

Hold Menu at power-on to enter recovery. When the firmware asks for an update, recovery opens its UF2 drive straight away instead of showing the menu. In the menu, ◀ starts USB UF2 recovery, Play jumps to ROM maskrom (USB `2207:262d`) and Power reboots. In USB UF2 recovery, Power reboots when idle and Play jumps to ROM maskrom; holding Power for about 1 s during a transfer aborts it and reboots. If USB is connected at start-up and no key is pressed for 30 s, recovery drops to ROM maskrom. Holding ◀ at start-up with USB connected goes straight to ROM maskrom. It is read before the ADC is set up, so it works even on a cold start where the set-up fails; ▶ and Play do the same only while the reference is still on from before a restart. From off, hold RST and ◀, plug USB in, then let go of RST.

Stage 2 sets up the key ADC before it reads Menu: a 1 MHz clock, and the reference turned on (`GRF_VREF_CON` bit 0) with trim 3 and bandgap 5, where the battery scale expects it. A reset turns the reference off, and then only ◀ reads right.

## Building and testing

Prerequisites: `cmake`, `ninja`, `arm-none-eabi-gcc`, `gcc`, `python3` (`pip install -r requirements.txt` for `pyelftools`, `pyusb` and `unicorn`). Clone with submodules (`git submodule update --init`).

```sh
# Build bare-metal Cortex-M3 artefacts (stage1, stage2, idb_copy, recovery, ramrun, ramrun_dryrun, MASKROM.IMG, UF2s)
cmake --preset device && cmake --build --preset device

# Build and run host unit tests (ASan/UBSan), the SPDX check, static binary checks (sizes, symbol isolation,
# Thumb-2 only, and that every Stage 2 loop has an exit edge) and the Unicorn emulation tests
cmake --preset host && cmake --build --preset host && ctest --preset host --output-on-failure
```

## Hardware tests

`tools/run_maskrom_tests.py` walks through the hardware checks step by step over ROM maskrom. First build the device preset, then produce the fault-injection binaries (`stage2_prod.bin`, `stage2_*_test.bin` and `recovery_prod_ramrun.bin`):

```sh
cmake --build --preset device --target fault_tests
python3 tools/run_maskrom_tests.py --dir build/device
```

`--dir` defaults to the script's own directory, which suits a test bundle with the script and binaries side by side.

`--only N` runs step N alone. Step 9 saves a boot-area backup and refuses to replace an existing file unless `--force` is given.

## Backup and revert

`tools/maskrom_repair.py` checks its inputs before it writes anything to the player, and RAM-run checks every UF2 again:

- `--backup-bootarea FILE` refuses to replace an existing file unless `--force` is given. It only accepts a stock boot area: a player that already runs rippl-boot has no stock ID block to back up.
- `--revert-bootarea FILE` checks the backup first and refuses one that holds rippl-boot's ID block.
- `--uf2 FILE` can be repeated, and one file may hold several images. After each file the tool asks RAM-run to finish the stream: a file cut off mid-block or missing blocks is reported (`E: UF2 ends mid-block`, `E: UF2 ended early (n of N blocks)`), and any `E:` line stops the run without a reboot.
- The dry-run RAM-run (`ramrun_dryrun.bin`) writes nothing. It checks firmware and recovery UF2s as they stream, so it needs their blocks in address order, as `make_uf2.py` writes them; out-of-order blocks are rejected with `E: dry-run needs UF2 blocks in address order`.
- Installing `bootloader_8gb.uf2` without `--backup-bootarea` in the same run warns and asks for confirmation (`[y/N]`); without a terminal it needs `--yes`.

A revert restores only the stock ID block. rippl-boot keeps its firmware slots where FiiO's firmware was, so after a revert the stock firmware may be gone. If the player does not start, reinstall the stock firmware with FiiO's USB firmware update.

## Licence

Licensed under the GNU General Public License v2.0 or later (`GPL-2.0-or-later`); see [LICENSE](LICENSE). Third-party components (such as TinyUSB) retain their own compatible licences and SPDX headers.

## AI-generated code and licensing note

This repository includes material generated by, or with the assistance of, AI/LLMs. As a result, it may contain content that is not clearly attributable to a human author and could raise questions regarding copyright, authorship, or public-domain status, depending on the jurisdiction and the specific source material involved.

Before publishing, redistributing, or incorporating this material into a commercial or sensitive project, it is advisable to review the contents with a qualified legal professional to confirm that all applicable licence, notice, and attribution obligations are met.

This notice is for informational purposes only and does not constitute legal advice.
