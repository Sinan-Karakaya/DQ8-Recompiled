import contextlib
import importlib.util
import io
from pathlib import Path
import struct
import tempfile
import unittest

SPEC = importlib.util.spec_from_file_location(
    "stub_state_check",
    Path(__file__).resolve().parents[1] / "oracle" / "stub_state_check.py")
check = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(check)

BASE = 0x140000  # first address of game code
DATA = 0x150000  # inside the segment's memory size, outside every function
T0, T1, A0, GP, RA = 8, 9, 4, 28, 31


def i_type(op, rs, rt, imm):
    return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def lui(rt, imm):
    return i_type(15, 0, rt, imm)


def addiu(rt, rs, imm):
    return i_type(9, rs, rt, imm)


def lw(rt, offset, base):
    return i_type(35, base, rt, offset)


def sw(rt, offset, base):
    return i_type(43, base, rt, offset)


def ori(rt, rs, imm):
    return i_type(13, rs, rt, imm)


def addu(rd, rs, rt):
    return (rs << 21) | (rt << 16) | (rd << 11) | 33


def jal(target):
    return (3 << 26) | ((target >> 2) & 0x3FFFFFF)


JR_RA = (RA << 21) | 8
NOP = 0


def elf(words):
    """One PT_LOAD at BASE holding `words`, with room for data after them."""
    code = struct.pack(f"<{len(words)}I", *words)
    header = bytearray(0x34)
    header[:4] = b"\x7fELF"
    struct.pack_into("<I", header, 0x1C, 0x34)
    struct.pack_into("<HH", header, 0x2A, 32, 1)
    program = struct.pack("<8I", 1, 0x54, BASE, BASE, len(code), 0x20000, 7, 0x10)
    return bytes(header) + program + code


class Program:
    """Functions laid out one after another from BASE."""

    def __init__(self):
        self.words = []
        self.functions = []

    def add(self, name, words):
        start = BASE + 4 * len(self.words)
        self.words += list(words) + [JR_RA, NOP]
        self.functions.append(check.Function(name, start, BASE + 4 * len(self.words)))
        return start

    def find(self, stubs, gp=0, game_code=check.GAME_CODE):
        return check.find_shared_state(check.Image(elf(self.words)), self.functions, stubs, gp, game_code)


def set_state(register):
    return [lui(T0, DATA >> 16), sw(register, 0, T0)]


def get_state():
    return [lui(T0, DATA >> 16), lw(T1, 0, T0)]


class FindSharedStateTests(unittest.TestCase):
    def program(self, guest_state, stub_state=None):
        """A replaced `rand`, a guest `srand` and the game function calling both."""
        program = Program()
        rand = program.add("rand", stub_state if stub_state is not None else get_state() + set_state(T1))
        srand = program.add("srand", guest_state)
        program.add("FUN_00140100", [jal(rand), NOP, jal(srand), NOP])
        return program, {rand: "rand"}

    def test_guest_writer_of_a_replaced_functions_state_is_reported(self):
        program, stubs = self.program(set_state(A0))
        self.assertEqual(program.find(stubs), {("rand", DATA): {"srand"}})

    def test_state_the_guest_never_touches_is_not_reported(self):
        program, stubs = self.program(
            [lui(T0, DATA >> 16), sw(A0, 0x40, T0)], stub_state=get_state() + set_state(T1))
        self.assertEqual(program.find(stubs), {})

    def test_two_readers_do_not_conflict(self):
        program, stubs = self.program(get_state(), stub_state=get_state())
        self.assertEqual(program.find(stubs), {})

    def test_guest_function_nothing_calls_is_not_live(self):
        program = Program()
        rand = program.add("rand", get_state() + set_state(T1))
        program.add("orphan", set_state(A0))
        program.add("FUN_00140100", [jal(rand), NOP])
        self.assertEqual(program.find({rand: "rand"}), {})

    def test_replaced_function_nothing_calls_directly_is_still_checked(self):
        # Pointer calls leave no `jal`, and 28% of the real replacements are like this.
        program = Program()
        rand = program.add("rand", get_state() + set_state(T1))
        srand = program.add("srand", set_state(A0))
        program.add("FUN_00140100", [jal(srand), NOP])
        self.assertEqual(program.find({rand: "rand"}), {("rand", DATA): {"srand"}})

    def test_gp_relative_state_and_an_addiu_address_match(self):
        program = Program()
        rand = program.add("rand", [lw(T1, 0x10, GP)])
        srand = program.add("srand", [lui(T0, DATA >> 16), addiu(T0, T0, 0x10), sw(A0, 0, T0)])
        program.add("FUN_00140100", [jal(rand), NOP, jal(srand), NOP])
        self.assertEqual(program.find({rand: "rand"}, gp=DATA), {("rand", DATA + 0x10): {"srand"}})

    def test_helper_only_the_replaced_function_calls_owns_the_same_state(self):
        program = Program()
        helper_address = BASE + 4 * 8  # filled in below, where the layout puts it
        rand = program.add("rand", [jal(helper_address), NOP])
        reader = program.add("seed_reader", get_state())
        helper = program.add("FUN_00140200", set_state(A0))
        self.assertEqual(helper, helper_address)
        program.add("FUN_00140300", [jal(rand), NOP, jal(reader), NOP])
        # The helper's write is rand's own state; the reader is a live guest user of it.
        self.assertEqual(program.find({rand: "rand"}), {("rand", DATA): {"seed_reader"}})


class AddressFormTests(unittest.TestCase):
    """Each way a guest function can reach the replaced function's global."""

    def assert_reported(self, guest_words, address, stub_words=None):
        program = Program()
        rand = program.add("rand", stub_words or [lui(T0, address >> 16), lw(T1, address & 0xFFFF, T0)])
        guest = program.add("srand", guest_words)
        program.add("FUN_00140100", [jal(rand), NOP, jal(guest), NOP])
        self.assertEqual(program.find({rand: "rand"}), {("rand", address): {"srand"}})

    def test_low_half_above_0x7fff_is_subtracted_from_the_high_half(self):
        address = 0x158000  # lui 0x16 then addiu -0x8000
        self.assert_reported([lui(T0, 0x16), addiu(T0, T0, -0x8000), sw(A0, 0, T0)], address,
                             stub_words=[lui(T0, 0x16), lw(T1, -0x8000, T0)])

    def test_ori_ors_its_immediate_instead_of_adding_it(self):
        # With bit 15 set, ori gives 0x158010 where addiu would give 0x148010.
        self.assert_reported([lui(T0, 0x15), ori(T0, T0, 0x8010), sw(A0, 0, T0)], 0x158010,
                             stub_words=[lui(T0, 0x16), lw(T1, -0x7FF0, T0)])

    def test_indexed_access_counts_as_its_base(self):
        self.assert_reported([lui(T0, DATA >> 16), addu(T0, T0, A0), sw(A0, 0, T0)], DATA)

    def test_taking_the_address_counts_as_a_use(self):
        self.assert_reported([lui(T0, DATA >> 16), addiu(T0, T0, 0)], DATA)


class LiveTests(unittest.TestCase):
    HIGH = (BASE + 0x100, check.GAME_CODE[1])  # code below it is SDK, not game

    def layout(self, game_calls_mid, srand_name="srand"):
        """srand and mid are SDK code, below the game start; `top` is game code."""
        program = Program()
        rand = program.add("rand", get_state() + set_state(T1))
        srand = program.add(srand_name, set_state(A0))
        mid = program.add("mid", [jal(srand), NOP])
        while BASE + 4 * len(program.words) < self.HIGH[0]:
            program.add("pad", [])
        program.add("FUN_00140100", [jal(rand), NOP] + ([jal(mid), NOP] if game_calls_mid else []))
        return program, {rand: "rand"}

    def test_a_chain_of_callers_that_ends_in_game_code_is_live(self):
        program, stubs = self.layout(game_calls_mid=True)
        self.assertEqual(program.find(stubs, game_code=self.HIGH), {("rand", DATA): {"srand"}})

    def test_an_unnamed_function_below_the_game_start_is_not_game_code(self):
        program, stubs = self.layout(game_calls_mid=False, srand_name="FUN_0srand")
        self.assertEqual(program.find(stubs, game_code=self.HIGH), {})

    def test_sdk_code_no_game_code_reaches_is_not_live(self):
        program, stubs = self.layout(game_calls_mid=False)
        self.assertEqual(program.find(stubs, game_code=self.HIGH), {})

    def test_a_helper_other_guest_code_also_calls_is_guest_state(self):
        program = Program()
        helper_address = BASE + 4 * 10  # after rand's 6 words and other's 4
        rand = program.add("rand", get_state() + [jal(helper_address), NOP])
        other = program.add("other", [jal(helper_address), NOP])
        helper = program.add("helper", set_state(A0))
        self.assertEqual(helper, helper_address)
        program.add("FUN_00140300", [jal(rand), NOP, jal(other), NOP])
        self.assertEqual(program.find({rand: "rand"}), {("rand", DATA): {"helper"}})


class CommandLineTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        root = Path(self.temp.name)
        program = Program()
        rand = program.add("rand", get_state() + set_state(T1))
        srand = program.add("srand", set_state(A0))
        program.add("FUN_00140100", [jal(rand), NOP, jal(srand), NOP])
        self.rand = rand
        (root / "game.elf").write_bytes(elf(program.words))
        (root / "functions.csv").write_text(
            "name,start,end,size\n" + "".join(
                f"{f.name},{f.start:#x},{f.end:#x},{f.end - f.start}\n" for f in program.functions),
            encoding="utf-8")
        (root / "dq8.toml").write_text(f'[general]\nstubs = [\n    "rand@{rand:#x}",\n]\n', encoding="utf-8")
        self.root = root
        self.baseline = root / "baseline.txt"

    def run_check(self, *extra):
        argv = ["--elf", str(self.root / "game.elf"), "--config", str(self.root / "dq8.toml"),
                "--functions", str(self.root / "functions.csv"), "--baseline", str(self.baseline), *extra]
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = check.main(argv)
        return status, out.getvalue(), err.getvalue()

    def test_new_pair_fails_and_names_the_function_and_address(self):
        status, out, _ = self.run_check()
        self.assertEqual(status, 1)
        self.assertIn(f"rand: {DATA:#x} also used by srand", out)

    def test_recorded_pair_passes_and_a_stale_one_is_only_noted(self):
        self.assertEqual(self.run_check("--update-baseline")[0], 0)
        self.assertIn(f"rand {DATA:#x}", self.baseline.read_text(encoding="utf-8"))
        status, out, _ = self.run_check()
        self.assertEqual((status, "ok" in out), (0, True))
        self.baseline.write_text(self.baseline.read_text(encoding="utf-8") + f"gone {DATA + 4:#x}\n",
                                 encoding="utf-8")
        status, out, _ = self.run_check()
        self.assertEqual(status, 0)
        self.assertIn(f"gone {DATA + 4:#x} is in the baseline but no longer reported", out)

    def test_unusable_input_exits_with_status_2(self):
        (self.root / "game.elf").write_bytes(b"not an elf")
        self.assertEqual(self.run_check()[0], 2)
        (self.root / "game.elf").write_bytes(elf([NOP]))
        (self.root / "dq8.toml").write_text("[general]\n", encoding="utf-8")
        self.assertEqual(self.run_check()[0], 2)

    def test_truncated_elf_exits_with_status_2(self):
        (self.root / "game.elf").write_bytes(elf([NOP])[:0x40])
        status, _, err = self.run_check()
        self.assertEqual(status, 2)
        self.assertIn("ELF", err)

    def test_unknown_version_exits_with_status_2(self):
        self.assertEqual(self.run_check("--version", "SLES_000.00")[0], 2)

    def test_a_stubs_entry_it_cannot_place_is_an_error_not_a_skip(self):
        for entry in ('"0x%X"' % self.rand, '"rand"', '"rand@%d"' % self.rand):
            (self.root / "dq8.toml").write_text(f"[general]\nstubs = [\n    {entry},\n]\n", encoding="utf-8")
            status, _, err = self.run_check()
            self.assertEqual(status, 2, entry)
            self.assertIn("is not name@0xADDR", err)

    def test_a_commented_out_stub_is_not_active(self):
        (self.root / "dq8.toml").write_text(
            f'[general]\nstubs = [\n    # "rand@{self.rand:#x}",\n    "other@0x150000",\n]\n', encoding="utf-8")
        status, out, _ = self.run_check()
        self.assertEqual((status, "1 replaced" in out), (0, True))

    def test_update_baseline_replaces_a_baseline_that_cannot_be_read(self):
        self.baseline.write_text("rand 1234\n", encoding="utf-8")  # decimal, not 0x...
        self.assertEqual(self.run_check()[0], 2)
        self.assertEqual(self.run_check("--update-baseline")[0], 0)
        self.assertEqual(self.run_check()[0], 0)

    def test_malformed_baseline_line_is_reported(self):
        self.baseline.write_text("rand\n", encoding="utf-8")
        status, _, err = self.run_check()
        self.assertEqual(status, 2)
        self.assertIn("expected `<function> <0xADDRESS>`", err)


if __name__ == "__main__":
    unittest.main()
