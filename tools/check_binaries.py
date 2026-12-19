# SPDX-License-Identifier: GPL-2.0-or-later
"""Static checks on the rippl-boot device build outputs.

Checks:
1. Sizes: stage1.bin and stage2.bin fit their ID block sectors (less the RK26 tag),
   recovery_8gb.bin fits a boot0 recovery copy, ramrun.bin and ramrun_dryrun.bin fit a ROM
   maskrom download, MASKROM.IMG stays under 64 KiB, and idb_copy.bin is exactly 34 sectors.
2. Symbol isolation: stage2.elf links no eMMC write, multi-block read, ID block, layout or
   TinyUSB code (rb_emmc_write*, rb_emmc_read_run, rb_sector_stream*, rb_idb_*,
   rb_layout_*, tud_*); recovery.elf no ID block or layout code; ramrun.elf and
   ramrun_dryrun.elf no multi-block read code, and ramrun_dryrun.elf no eMMC write code;
   maskrom_stub.elf no eMMC, ID block or TinyUSB code; ramrun.elf does link the ID block writer
   and verifiers.
3. Every ELF is pure Cortex-M3 Thumb-2.
4. Control flow of stage2.elf: every loop (strongly connected component) has an exit edge, so
   no loop is an unconditional spin. This does not show an exit is ever taken: a poll with no
   iteration bound passes. stage2_main never returns, tail-calls only no-return functions, and
   cannot fall off its end.
"""

import argparse
import re
import subprocess
import sys
from pathlib import Path

import idb_layout
from make_image import BOOT0_COPY_BYTES, MASKROM_MAX_CODE_BYTES

MASKROM_IMG_MAX_BYTES = 0x10000

FUNC_HEADER_RE = re.compile(r"^([0-9a-fA-F]+)\s+<([^>]+)>:$")
INSN_RE = re.compile(r"^\s*([0-9a-fA-F]+):\s+[0-9a-fA-F]+(?:\s+[0-9a-fA-F]+)?\s+(\S+)\s*(.*)$")
TARGET_HEX_RE = re.compile(r"\b([0-9a-fA-F]+)\s+<([^>]+)>")

UNCOND_BRANCHES = {"b", "b.n", "b.w"}
CALLS = {"bl", "blx"}
PADDING = {"nop", "nop.n", "nop.w"}
COND_BRANCH_PREFIXES = (
    "beq", "bne", "bcs", "bhs", "bcc", "blo", "bmi", "bpl",
    "bvs", "bvc", "bhi", "bls", "bge", "blt", "bgt", "ble",
    "cbz", "cbnz",
)
NORETURN_FUNCS = {
    "stage2_jump_maskrom",
    "stage2_jump_image",
    "stage2_fault_handler",
    "boot_recovery_or_maskrom",
}

MULTI_BLOCK_READ = ("rb_emmc_read_run", "dwmmc_read_run")  # recovery only
STAGE2_FORBIDDEN = ("rb_emmc_write", "rb_sector_stream", "rb_idb_", "rb_layout_", "tud_")
STAGE2_FORBIDDEN += MULTI_BLOCK_READ

Insn = tuple[int, str, str]  # (address, mnemonic, operands)


def run_tool(args: list[str]) -> str:
    """Run a binutils tool and return its standard output."""
    res = subprocess.run(args, check=True, text=True, capture_output=True)
    return res.stdout


def get_symbols(elf: Path) -> set[str]:
    """Names of every symbol in an ELF (from arm-none-eabi-nm)."""
    out = run_tool(["arm-none-eabi-nm", str(elf)])
    syms: set[str] = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            syms.add(parts[2])
    return syms


def parse_disassembly(elf: Path) -> dict[str, list[Insn]]:
    """Disassemble an ELF into {function: [(address, mnemonic, operands), ...]}."""
    out = run_tool(["arm-none-eabi-objdump", "-d", str(elf)])
    funcs: dict[str, list[Insn]] = {}
    cur: str | None = None
    for line in out.splitlines():
        m_fn = FUNC_HEADER_RE.match(line)
        if m_fn:
            cur = m_fn.group(2)
            funcs.setdefault(cur, [])
            continue
        if cur is None:
            continue
        m_in = INSN_RE.match(line)
        if m_in:
            addr = int(m_in.group(1), 16)
            mnem = m_in.group(2).lower()
            ops = m_in.group(3).strip()
            # Ignore literal pool data directives (.word / .short / .byte).
            if mnem.startswith("."):
                continue
            funcs[cur].append((addr, mnem, ops))
    return funcs


def tarjan_scc(nodes: list[int], adj: dict[int, list[int]]) -> list[list[int]]:
    """Strongly connected components of a directed graph (Tarjan's algorithm)."""
    index_counter = 0
    stack: list[int] = []
    on_stack: set[int] = set()
    indices: dict[int, int] = {}
    lowlink: dict[int, int] = {}
    sccs: list[list[int]] = []

    def strongconnect(v: int) -> None:
        nonlocal index_counter
        indices[v] = index_counter
        lowlink[v] = index_counter
        index_counter += 1
        stack.append(v)
        on_stack.add(v)

        for w in adj.get(v, ()):
            if w not in indices:
                strongconnect(w)
                lowlink[v] = min(lowlink[v], lowlink[w])
            elif w in on_stack:
                lowlink[v] = min(lowlink[v], indices[w])

        if lowlink[v] == indices[v]:
            comp: list[int] = []
            while True:
                w = stack.pop()
                on_stack.remove(w)
                comp.append(w)
                if w == v:
                    break
            sccs.append(comp)

    sys.setrecursionlimit(max(2000, len(nodes) * 4))
    for n in nodes:
        if n not in indices:
            strongconnect(n)
    return sccs


def is_cond_branch(mnem: str) -> bool:
    """True for a conditional branch (b<cond>, cbz, cbnz with any width suffix)."""
    return any(mnem == p or mnem.startswith(p + ".") for p in COND_BRANCH_PREFIXES)


def is_return_insn(mnem: str, ops: str) -> bool:
    """True for an instruction that returns or jumps through a register (bx, pop/ldm/ldr pc)."""
    if mnem.startswith("bx"):
        return True
    if mnem.startswith(("pop", "ldmia")) and "pc" in ops:
        return True
    return mnem.startswith("ldr") and ops.startswith("pc,")


def branch_target(ops: str) -> tuple[int | None, str | None]:
    """(target address, target symbol without +offset or .clone suffix) of a direct branch."""
    m_tgt = TARGET_HEX_RE.search(ops)
    if m_tgt is None:
        return None, None
    return int(m_tgt.group(1), 16), m_tgt.group(2).split("+")[0].split(".")[0]


def is_noreturn_call(mnem: str, ops: str) -> bool:
    """True for an unconditional bl/blx/b to one of NORETURN_FUNCS."""
    if mnem not in CALLS and mnem not in UNCOND_BRANCHES:
        return False
    return branch_target(ops)[1] in NORETURN_FUNCS


def check_noreturn_function(fname: str, insns: list[Insn]) -> list[str]:
    """Check that a function that must never return has no way out other than no-return calls.

    Flags returns, tail calls (b to another function) to targets outside NORETURN_FUNCS, and
    falling off the end: a last instruction (ignoring trailing alignment nops) that would run
    on past the function, such as a call to a function that returns. Unconditional branches
    within the function, and calls and tail calls to NORETURN_FUNCS, are fine.
    """
    errors: list[str] = []
    if not insns:
        return [f"{fname} has no instructions"]
    addrs = {a for a, _, _ in insns}
    for addr, mnem, ops in insns:
        if is_return_insn(mnem, ops):
            errors.append(f"{fname} has unexpected return at {addr:#x}: {mnem} {ops}")
        elif mnem in UNCOND_BRANCHES:
            tgt_addr, tgt_sym = branch_target(ops)
            if tgt_addr is not None and tgt_addr not in addrs and tgt_sym not in NORETURN_FUNCS:
                errors.append(
                    f"{fname} tail-calls non-noreturn target {tgt_sym} at {addr:#x}"
                )

    body = list(insns)
    while len(body) > 1 and body[-1][1] in PADDING:  # alignment padding before a literal pool
        body.pop()
    last_addr, last_mnem, last_ops = body[-1]
    ends_cleanly = (
        is_return_insn(last_mnem, last_ops)  # reported above
        or is_noreturn_call(last_mnem, last_ops)
        or (last_mnem in UNCOND_BRANCHES and branch_target(last_ops)[0] is not None)
    )
    if not ends_cleanly:
        errors.append(
            f"{fname} can fall off its end after {last_mnem} {last_ops} at {last_addr:#x}"
        )
    return errors


def verify_stage2_cfg(stage2_elf: Path) -> list[str]:
    """Run the loop-exit check on every Stage 2 function and the no-return check on stage2_main."""
    errors: list[str] = []
    funcs = parse_disassembly(stage2_elf)
    if "stage2_main" not in funcs:
        return ["stage2_main not found in stage2.elf disassembly"]

    for fname, insns in funcs.items():
        if not insns:
            continue
        addr_set = {a for a, _, _ in insns}
        adj: dict[int, list[int]] = {a: [] for a in addr_set}
        exits: set[int] = set()

        for i, (addr, mnem, ops) in enumerate(insns):
            next_addr = insns[i + 1][0] if i + 1 < len(insns) else None
            tgt_addr, tgt_sym = branch_target(ops)

            if mnem in UNCOND_BRANCHES:
                if tgt_addr is not None and tgt_addr in addr_set:
                    adj[addr].append(tgt_addr)
                else:
                    exits.add(addr)
            elif is_cond_branch(mnem):
                if tgt_addr is not None and tgt_addr in addr_set:
                    adj[addr].append(tgt_addr)
                else:
                    exits.add(addr)
                if next_addr is not None:
                    adj[addr].append(next_addr)
                else:
                    exits.add(addr)
            elif is_return_insn(mnem, ops):
                exits.add(addr)
            elif mnem.startswith("bl"):
                if tgt_sym in NORETURN_FUNCS:
                    exits.add(addr)
                elif next_addr is not None:
                    adj[addr].append(next_addr)
                else:
                    exits.add(addr)
            elif mnem.startswith(("tbb", "tbh")):
                # Table branches in Thumb-2 are compiler switch statements with bounded cases.
                exits.add(addr)
                if next_addr is not None:
                    adj[addr].append(next_addr)
            else:
                if next_addr is not None:
                    adj[addr].append(next_addr)
                else:
                    exits.add(addr)

        sccs = tarjan_scc([a for a, _, _ in insns], adj)
        for comp in sccs:
            comp_set = set(comp)
            is_cycle = len(comp) > 1 or comp[0] in adj[comp[0]]
            if not is_cycle:
                continue
            has_exit = any(
                (n in exits) or any(dst not in comp_set for dst in adj[n])
                for n in comp
            )
            if not has_exit:
                errors.append(
                    f"loop with no exit edge detected in {fname} at "
                    f"{', '.join(hex(a) for a in sorted(comp))}"
                )

    errors.extend(check_noreturn_function("stage2_main", funcs["stage2_main"]))
    return errors


def check_device_dir(device_dir: Path) -> list[str]:
    """Run every check on a device build directory; return the failures."""
    errors: list[str] = []

    # 1. Sizes.
    size_checks = [
        ("stage1.bin", idb_layout.RIPPL_STAGE1_MAX_BYTES),
        ("stage2.bin", idb_layout.RIPPL_STAGE2_MAX_BYTES),
        ("recovery_8gb.bin", BOOT0_COPY_BYTES),
        ("ramrun.bin", MASKROM_MAX_CODE_BYTES),
        ("ramrun_dryrun.bin", MASKROM_MAX_CODE_BYTES),
        ("MASKROM.IMG", MASKROM_IMG_MAX_BYTES),
    ]
    for name, limit in size_checks:
        path = device_dir / name
        if not path.is_file():
            errors.append(f"missing build output: {path}")
            continue
        sz = path.stat().st_size
        if sz == 0 or sz > limit:
            errors.append(f"{name} size {sz} out of range 1..{limit}")

    idb_path = device_dir / "idb_copy.bin"
    if not idb_path.is_file() or idb_path.stat().st_size != idb_layout.RIPPL_COPY_BYTES:
        errors.append(
            f"idb_copy.bin missing or wrong size (expected {idb_layout.RIPPL_COPY_BYTES})"
        )

    # 2. Symbol isolation.
    stage2_syms = get_symbols(device_dir / "stage2.elf")
    for s in sorted(stage2_syms):
        if any(tok in s for tok in STAGE2_FORBIDDEN):
            errors.append(f"forbidden symbol in stage2.elf: {s}")

    rec_syms = get_symbols(device_dir / "recovery.elf")
    for s in sorted(rec_syms):
        if any(tok in s for tok in ("rb_emmc_write_idb", "rb_idb_", "rb_layout_")):
            errors.append(f"forbidden ID block/layout symbol in recovery.elf: {s}")

    ramrun_syms = get_symbols(device_dir / "ramrun.elf")
    for req in ("rb_emmc_write_idb_copies", "rb_idb_verify_rippl", "rb_idb_verify_stock"):
        if req not in ramrun_syms:
            errors.append(f"expected symbol missing from ramrun.elf: {req}")

    for s in sorted(ramrun_syms):
        if any(tok in s for tok in MULTI_BLOCK_READ):
            errors.append(f"multi-block read symbol in ramrun.elf: {s}")

    dryrun_syms = get_symbols(device_dir / "ramrun_dryrun.elf")
    for s in sorted(dryrun_syms):
        if any(tok in s for tok in ("rb_emmc_write", "rb_sector_stream")):
            errors.append(f"forbidden eMMC write symbol in ramrun_dryrun.elf: {s}")
        if any(tok in s for tok in MULTI_BLOCK_READ):
            errors.append(f"multi-block read symbol in ramrun_dryrun.elf: {s}")

    stub_syms = get_symbols(device_dir / "maskrom_stub.elf")
    for s in sorted(stub_syms):
        if any(tok in s for tok in ("rb_emmc_", "rb_sector_stream", "rb_idb_", "tud_")):
            errors.append(f"forbidden symbol in maskrom_stub.elf: {s}")

    # 3. Ensure every Cortex-M3 ELF is pure Thumb-2 (no ARM32 multilib objects linked).
    for elf_name in ("stage1.elf", "stage2.elf", "recovery.elf", "ramrun.elf",
                     "ramrun_dryrun.elf", "maskrom_stub.elf"):
        attrs = run_tool(["arm-none-eabi-readelf", "-A", str(device_dir / elf_name)])
        if "Tag_ARM_ISA_use: Yes" in attrs or "Tag_THUMB_ISA_use: Thumb-2" not in attrs:
            errors.append(f"{elf_name} is not pure Cortex-M3 Thumb-2 (check -mthumb link flags)")

    # 4. Control-flow checks on stage2.elf.
    errors.extend(verify_stage2_cfg(device_dir / "stage2.elf"))
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description="Run static binary checks on rippl-boot ARM ELFs.")
    parser.add_argument("device_dir", type=Path, help="Device build directory (build/device)")
    args = parser.parse_args()

    errors = check_device_dir(args.device_dir)
    if errors:
        for e in errors:
            print(f"FAIL: {e}", file=sys.stderr)
        return 1
    print("check_binaries: size, symbol isolation, Thumb-2 and control-flow checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
