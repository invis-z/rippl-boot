# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that the Python copies of C constants match the C headers.

The headers are parsed with regular expressions: object-like #defines and enum entries whose
values are integer literals (with u/U/l/L suffixes) or simple expressions of earlier names.
Quoted #includes are followed, and identity wrapper macros such as RB_U(x) are unwrapped.
"""

import importlib.util
import re
import struct
import unittest
from pathlib import Path

import idb_layout
import make_image
import make_uf2
import maskrom_repair

REPO_ROOT = Path(__file__).resolve().parents[2]
HEADERS = (
    "include/rippl_boot/boot_abi.h",
    "lib/include/rb_idb.h",
    "lib/include/rb_uf2.h",
    "lib/include/rb_layout.h",
    "hw/rknanod_regs.h",
)
INCLUDE_DIRS = ("include", "lib/include", "hw")

COMMENT_RE = re.compile(r"/\*.*?\*/|//[^\n]*", re.S)
DEFINE_RE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+(\w+)(\([^)]*\))?[ \t]*(.*)$", re.M)
INCLUDE_RE = re.compile(r'^[ \t]*#[ \t]*include[ \t]+"([^"]+)"', re.M)
ENUM_RE = re.compile(r"\benum\b[^{;]*\{([^}]*)\}", re.S)
NUMBER_RE = re.compile(r"\b(0[xX][0-9a-fA-F]+|\d+)[uUlL]*\b")
NAME_RE = re.compile(r"\b[A-Za-z_]\w*\b")
SAFE_EXPR_RE = re.compile(r"^[\d\s()+\-*/%<>|&^~]*$")


class CHeaders:
    """Integer constants from a set of C headers."""

    def __init__(self, root: Path, headers: tuple[str, ...]):
        self.root = root
        self.values: dict[str, int] = {}
        self.wrappers: set[str] = set()
        self.seen: set[Path] = set()
        for header in headers:
            self._parse(root / header)

    def _resolve_include(self, including: Path, name: str) -> Path | None:
        for base in (including.parent, *(self.root / d for d in INCLUDE_DIRS)):
            if (base / name).is_file():
                return base / name
        return None

    def _parse(self, path: Path) -> None:
        if path in self.seen:
            return
        self.seen.add(path)
        text = COMMENT_RE.sub(" ", path.read_text(encoding="utf-8"))
        text = re.sub(r"\\\n", " ", text)
        for name in INCLUDE_RE.findall(text):
            resolved = self._resolve_include(path, name)
            if resolved is not None:
                self._parse(resolved)

        # Walk #defines and enum bodies in file order so later entries can use earlier names.
        items: list[tuple[int, str, str | None, str]] = []
        for m in DEFINE_RE.finditer(text):
            items.append((m.start(), m.group(1), m.group(2), m.group(3)))
        for m in ENUM_RE.finditer(text):
            items.append((m.start(), "", "enum", m.group(1)))
        for _pos, name, params, body in sorted(items, key=lambda item: item[0]):
            if params == "enum":
                self._parse_enum(body)
            elif params:
                self._note_wrapper(name, params, body)
            elif body.strip():
                value = self.evaluate(body)
                if value is not None:
                    self.values[name] = value

    def _note_wrapper(self, name: str, params: str, body: str) -> None:
        """Remember a one-argument macro that only pastes a suffix on (e.g. RB_U(x) x##u)."""
        param = params.strip("()").strip()
        if re.fullmatch(rf"\(?\s*{re.escape(param)}\s*(##\s*[uUlL]+)?\s*\)?", body.strip()):
            self.wrappers.add(name)

    def _parse_enum(self, body: str) -> None:
        next_value = 0
        for entry in body.split(","):
            entry = entry.strip()
            if not entry:
                continue
            name, _, expr = entry.partition("=")
            name = name.strip()
            if not re.fullmatch(r"[A-Za-z_]\w*", name):
                continue
            value = self.evaluate(expr) if expr.strip() else next_value
            if value is None:
                continue
            self.values[name] = value
            next_value = value + 1

    def evaluate(self, expr: str) -> int | None:
        """Value of a constant expression of literals and known names, or None."""
        for _ in range(8):
            unwrapped = re.sub(
                r"\b(" + "|".join(map(re.escape, self.wrappers)) + r")\s*\(([^()]*)\)",
                r"(\2)",
                expr,
            ) if self.wrappers else expr
            if unwrapped == expr:
                break
            expr = unwrapped
        expr = NUMBER_RE.sub(lambda m: str(int(m.group(1), 0)), expr)

        def _name(m: re.Match) -> str:
            value = self.values.get(m.group(0))
            return str(value) if value is not None else m.group(0)

        expr = NAME_RE.sub(_name, expr).replace("/", "//")
        if not SAFE_EXPR_RE.match(expr) or not expr.strip():
            return None
        try:
            return int(eval(expr, {"__builtins__": {}}, {}))  # noqa: S307 (checked above)
        except (SyntaxError, ZeroDivisionError, TypeError):
            return None

    def get(self, *names: str) -> int:
        """Value of the first of names that the headers define; fail clearly if none is."""
        for name in names:
            if name in self.values:
                return self.values[name]
        raise AssertionError(
            f"none of {', '.join(names)} is defined in the parsed headers "
            f"({', '.join(HEADERS)}); was it renamed? Update tests/py/test_c_constants.py"
        )


def load_emulator_module():
    """Import tests/emu/test_stage2_emu.py (needs unicorn), or return None."""
    path = REPO_ROOT / "tests" / "emu" / "test_stage2_emu.py"
    spec = importlib.util.spec_from_file_location("test_stage2_emu", path)
    module = importlib.util.module_from_spec(spec)
    try:
        spec.loader.exec_module(module)
    except ImportError:
        return None
    return module


class CConstantsTest(unittest.TestCase):
    c: CHeaders

    @classmethod
    def setUpClass(cls):
        cls.c = CHeaders(REPO_ROOT, HEADERS)

    def same(self, python_value: int, *c_names: str) -> None:
        """Assert a Python value equals the first defined of c_names."""
        self.assertEqual(
            self.c.get(*c_names), python_value, f"Python value differs from {c_names[0]}"
        )

    def test_parser_handles_suffixes_expressions_and_wrappers(self):
        c = CHeaders.__new__(CHeaders)
        c.values = {"A": 3, "B": 0x10}
        c.wrappers = {"RB_U"}
        self.assertEqual(48, c.evaluate("A * B"))
        self.assertEqual(19, c.evaluate("(A + B)"))
        self.assertEqual(0x10, c.evaluate("0x10u"))
        self.assertEqual(4, c.evaluate("RB_U(1) << 2"))
        self.assertEqual(8, c.evaluate("B / 2u"))
        self.assertIsNone(c.evaluate("(uint32_t)A"))
        self.assertIsNone(c.evaluate("UNKNOWN + 1"))
        with self.assertRaisesRegex(AssertionError, "NOT_A_NAME"):
            self.c.get("NOT_A_NAME")

    def test_uf2_family_ids_and_limits(self):
        for (model, kind), family in make_uf2.FAMILY_IDS.items():
            with self.subTest(model=model, kind=kind):
                self.same(family, f"BOOT_UF2_FAMILY_{model.upper()}_{kind.upper()}")
        self.same(make_uf2.UF2_MAX_BLOCKS, "RB_UF2_MAX_BLOCKS")
        self.same(make_uf2.UF2_BLOCK_BYTES, "RB_UF2_BLOCK_BYTES")
        self.same(make_uf2.UF2_MAGIC_START0, "RB_UF2_MAGIC_START0")
        self.same(make_uf2.UF2_MAGIC_START1, "RB_UF2_MAGIC_START1")
        self.same(make_uf2.UF2_MAGIC_END, "RB_UF2_MAGIC_END")
        self.same(make_uf2.UF2_FLAG_FAMILY_ID, "RB_UF2_FLAG_FAMILY_ID")

    def test_magics(self):
        self.same(make_image.IMAGE_MAGIC, "BOOT_IMAGE_MAGIC")
        self.same(make_image.RECOVERY_MAGIC, "BOOT_RECOVERY_MAGIC")
        self.same(make_image.INFO_MAGIC, "BOOT_INFO_MAGIC")
        self.same(make_image.LOG_MAGIC, "BOOT_LOG_MAGIC")
        self.same(idb_layout.STAGE2_MAGIC, "BOOT_STAGE2_MAGIC")
        self.same(idb_layout.HEADER_CRC_MAGIC, "RB_IDB_HEADER_CRC_MAGIC")
        self.same(idb_layout.IDB_RAW_MAGIC, "RB_IDB_RAW_MAGIC")
        self.same(idb_layout.IDB_PLAIN_MAGIC, "RB_IDB_PLAIN_MAGIC")
        self.same(struct.unpack("<I", idb_layout.IDB_STAGE_TAG)[0], "RB_IDB_STAGE_TAG")
        # The bytes on disk spell the names.
        for name, text in (
            ("BOOT_IMAGE_MAGIC", b"RBFW"),
            ("BOOT_RECOVERY_MAGIC", b"RBRC"),
            ("BOOT_INFO_MAGIC", b"RBIN"),
            ("BOOT_LOG_MAGIC", b"RBLG"),
            ("BOOT_STAGE2_MAGIC", b"RBS2"),
            ("RB_IDB_HEADER_CRC_MAGIC", b"RBC1"),
        ):
            with self.subTest(name=name):
                self.assertEqual(text, struct.pack("<I", self.c.get(name)))

    def test_abi_records_models_and_ram(self):
        self.same(make_image.SECTOR_SIZE, "BOOT_SECTOR_SIZE")
        self.same(make_image.ABI_VERSION, "BOOT_ABI_VERSION")
        self.same(make_image.MAX_SEGMENTS, "BOOT_MAX_SEGMENTS")
        self.same(make_image.BUILD_TAG_BYTES, "BOOT_BUILD_TAG_BYTES")
        self.same(make_image.MODELS["8gb"], "BOOT_MODEL_ECHO_8GB")
        self.same(make_image.MODELS["512mb"], "BOOT_MODEL_ECHO_512MB")
        self.same(make_image.CORE0_RAM_START, "BOOT_CORE0_RAM_START")
        self.same(make_image.STAGE2_RAM_START, "BOOT_STAGE2_RAM_START")
        self.same(make_image.CORE0_RAM_END, "BOOT_CORE0_RAM_END")
        self.same(make_image.ROM_LOAD_ADDR, "BOOT_ROM_LOAD_ADDR")
        self.same(make_image.MASKROM_MAX_CODE_BYTES, "BOOT_MASKROM_MAX_CODE_BYTES")
        self.same(make_image.BOOT0_COPY_A_SECTOR, "BOOT0_COPY_A_SECTOR")
        self.same(make_image.BOOT0_COPY_B_SECTOR, "BOOT0_COPY_B_SECTOR")
        self.same(make_image.BOOT0_COPY_SECTORS, "BOOT0_COPY_SECTORS")
        self.same(make_image.BOOT0_COPY_BYTES, "BOOT0_COPY_BYTES")
        self.same(make_image.BOOT0_INFO_A_SECTOR, "BOOT0_INFO_A_SECTOR")
        self.same(make_image.BOOT0_INFO_B_SECTOR, "BOOT0_INFO_B_SECTOR")

    def test_id_block_layout(self):
        self.same(idb_layout.IDB_FIRST_SECTOR, "BOOT_IDB_FIRST_SECTOR")
        self.same(idb_layout.IDB_STRIDE_SECTORS, "BOOT_IDB_STRIDE_SECTORS")
        self.same(idb_layout.IDB_COPIES, "BOOT_IDB_COPIES")
        self.same(idb_layout.IDB_RESERVED_END_SECTOR, "BOOT_IDB_RESERVED_END_SECTOR")
        self.same(idb_layout.BOOTAREA_SECTORS, "RB_BOOTAREA_SECTORS")
        self.same(idb_layout.STOCK_COPY_SECTORS, "BOOT_IDB_COPY_SECTORS")
        self.same(idb_layout.STOCK_COPY_BYTES, "RB_IDB_STOCK_COPY_BYTES")
        self.same(idb_layout.HDR_FLAGS_OFFSET, "RB_IDB_HDR_FLAGS")
        self.same(idb_layout.HDR_STAGE2_OFFSET, "RB_IDB_HDR_STAGE2_SECTOR")
        self.same(idb_layout.HDR_STAGE1_OFFSET, "RB_IDB_HDR_STAGE1_SECTOR")
        self.same(idb_layout.HDR_STAGE1_DUP_OFFSET, "RB_IDB_HDR_STAGE1_DUP_SECTOR")
        self.same(idb_layout.HDR_SECTOR_CRC16_OFFSET, "RB_IDB_STOCK_CRC16_TABLE")
        self.same(idb_layout.RIPPL_STAGE1_SECTOR, "RB_IDB_RIPPL_STAGE1_SECTOR")
        self.same(idb_layout.RIPPL_STAGE2_SECTOR, "RB_IDB_RIPPL_STAGE2_SECTOR")
        self.same(idb_layout.RIPPL_STAGE2_SECTORS, "RB_IDB_RIPPL_STAGE2_SECTORS")
        self.same(idb_layout.RIPPL_COPY_SECTORS, "RB_IDB_RIPPL_COPY_SECTORS")
        self.same(idb_layout.RIPPL_COPY_BYTES, "RB_IDB_RIPPL_COPY_BYTES")
        self.same(idb_layout.HEADER_CRC_OFFSET, "RB_IDB_HEADER_CRC_OFFSET")
        self.same(idb_layout.HEADER_CRC_SPAN, "RB_IDB_HEADER_CRC_SPAN")
        self.same(idb_layout.STAGE2_HEADER_OFFSET, "RB_IDB_STAGE2_HEADER_OFFSET")
        self.assertIs(maskrom_repair.STOCK_COPY_SECTORS, idb_layout.STOCK_COPY_SECTORS)

    def test_id_block_offsets_match_the_rom_format(self):
        # Fixed by the boot ROM and the stock loader; written out here so a change to the
        # shared names cannot move the C and Python sides together unnoticed.
        expected = {
            "RB_IDB_HDR_FLAGS": 0x08,
            "RB_IDB_HDR_STAGE2_SECTOR": 0x38,
            "RB_IDB_HDR_STAGE2_COUNT": 0x3C,
            "RB_IDB_HDR_STAGE1_SECTOR": 0x40,
            "RB_IDB_HDR_STAGE1_COUNT": 0x44,
            "RB_IDB_HDR_STAGE1_DUP_SECTOR": 0x48,
            "RB_IDB_HDR_STAGE1_DUP_COUNT": 0x4C,
            "RB_IDB_STOCK_CRC16_TABLE": 0x50,
            "RB_IDB_HEADER_CRC_OFFSET": 0x50,
            "RB_IDB_STOCK_SEC1_AREA_SIZE": 0x02,
            "RB_IDB_STOCK_SEC1_TAG": 0x0A,
            "RB_IDB_STOCK_SEC2_SEC0_CRC16": 0x1EE,
            "RB_IDB_STOCK_SEC2_SEC1_CRC16": 0x1F0,
            "RB_IDB_STOCK_SEC2_BODY_CRC32": 0x1F2,
            "RB_IDB_STOCK_SEC2_TAG": 0x1FA,
            "RB_IDB_STOCK_FIRST_STAGE_SECTOR": 4,
            "RB_IDB_STOCK_BODY_SECTORS": 48,
            "BOOT_IDB_COPY_SECTORS": 53,
            "BOOT_IDB_FIRST_SECTOR": 0x40,
            "BOOT_IDB_STRIDE_SECTORS": 0x400,
            "BOOT_IDB_COPIES": 5,
        }
        for name, value in expected.items():
            with self.subTest(name=name):
                self.assertEqual(value, self.c.get(name))


class EmulatorConstantsTest(unittest.TestCase):
    """The constants tests/emu/test_stage2_emu.py copies from C."""

    c: CHeaders

    @classmethod
    def setUpClass(cls):
        cls.emu = load_emulator_module()
        if cls.emu is None:
            raise unittest.SkipTest("unicorn is not installed")
        cls.c = CHeaders(REPO_ROOT, HEADERS)

    def same(self, python_value: int, *c_names: str) -> None:
        """Assert a Python value equals the first defined of c_names."""
        self.assertEqual(
            self.c.get(*c_names), python_value, f"emulator value differs from {c_names[0]}"
        )

    def test_handoff(self):
        e = self.emu
        for name in (
            "BOOT_HANDOFF_MAGIC",
            "BOOT_HANDOFF_MAGIC_MASK",
            "BOOT_HANDOFF_SLOT_B",
            "BOOT_HANDOFF_FALLBACK",
            "BOOT_HANDOFF_REASON_SHIFT",
            "BOOT_HANDOFF_REASON_MASK",
            "BOOT_HANDOFF_REASON_MISSING",
            "BOOT_HANDOFF_REASON_READ",
            "BOOT_HANDOFF_REASON_HEADER",
            "BOOT_HANDOFF_REASON_CRC",
            "BOOT_PMU_MAGIC_UPDATE",
            "BOOT_RECOVERY_HANDOFF_MAGIC",
            "BOOT_RECOVERY_HANDOFF_MENU_KEY",
            "BOOT_RECOVERY_HANDOFF_FIRMWARE_ASKED",
            "BOOT_RECOVERY_HANDOFF_NO_FIRMWARE",
            "BOOT_REGION_SLOT_A",
            "BOOT_REGION_SLOT_B",
            "BOOT_REGION_VOLUME",
        ):
            with self.subTest(name=name):
                self.same(getattr(e, name), name)
        self.same(e.ROM_MASKROM_ADDR, "BOOT_ROM_MASKROM_ADDR")
        self.same(e.PMU_HANDOFF, "BOOT_PMU_HANDOFF_REG")

    def test_key_bands(self):
        e = self.emu
        self.same(e.ADC_MENU_MIN, "RB_SARADC_KEY_MENU_MIN")
        self.same(e.ADC_MENU_MAX, "RB_SARADC_KEY_MENU_MAX")
        self.assertTrue(e.ADC_MENU_MIN <= e.ADC_MENU <= e.ADC_MENU_MAX)
        self.same(e.ADC_LEFT_MAX, "RB_SARADC_KEY_LEFT_MAX")
        self.assertLessEqual(e.ADC_LEFT, e.ADC_LEFT_MAX)
        self.assertGreaterEqual(e.ADC_PLAY, self.c.get("RB_SARADC_KEY_PLAY_MIN"))
        self.assertLessEqual(e.ADC_PLAY, self.c.get("RB_SARADC_KEY_PLAY_MAX"))
        self.assertGreaterEqual(e.ADC_RELEASED, self.c.get("RB_SARADC_KEY_RELEASED_MIN"))

    def test_registers(self):
        e = self.emu
        for name in (
            "SARADC_DATA",
            "SARADC_CTRL",
            "WDT_CR",
            "WDT_TORR",
            "WDT_CRR",
            "WDT_CR_STOP",
            "WDT_CR_RUN",
            "CRU_PLL_CON0",
            "CRU_PLL_CON1",
            "CRU_MODE_CON",
            "CRU_CLKSEL0",
            "CRU_CLKSEL1",
            "CRU_WDT_RESET",
            "GRF_VBUS_STATUS",
            "GRF_VREF_CON",
            "CRU_SARADC_DIV",
            "CRU_SARADC_DIV_1MHZ",
            "PMU_HANDOFF",
            "GPIO2_DATA",
            "GPIO2_DIR",
            "GPIO2_EXT_PORT",
            "GPIO2_POWER_KEY_BIT",
            "GPIO2_POWER_HOLD_BIT",
            "DWMMC_CTRL",
            "DWMMC_CTYPE",
            "DWMMC_CMDARG",
            "DWMMC_CMD",
            "DWMMC_RESP0",
            "DWMMC_RINTSTS",
            "DWMMC_STATUS",
            "DWMMC_FIFO",
            "SYSTICK_CTRL",
            "SCB_AIRCR",
        ):
            with self.subTest(name=name):
                self.same(getattr(e, name), f"RB_{name}")
        self.same(e.SYSTICK_CTRL_START, "RB_SYSTICK_CTRL_START")
        self.same(e.AIRCR_SYSRESETREQ, "RB_AIRCR_SYSRESETREQ")
        self.same(e.DWMMC_BASE, "RB_EMMC_BASE")
        self.same(e.ROM_PRIV_RAM, "RB_BOOTROM_PRIV_RAM")
        self.same(e.ROM_PRIV_RAM + e.ROM_PRIV_RAM_BYTES, "RB_BOOTROM_PRIV_RAM_END")


if __name__ == "__main__":
    unittest.main()
