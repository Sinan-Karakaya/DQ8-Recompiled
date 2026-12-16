#!/usr/bin/env python3
"""Flag host-replaced functions whose guest state other guest code still uses.

A function listed in `stubs` of config/SLUS_212.07/dq8.toml is not translated:
the host implementation runs instead. If the original owned globals that
translated guest code also reads or writes, the host version never touches
them and the two sides drift apart. Two real cases:

  * `rand`: the host version ignored the generator state that the translated
    `srand` seeds, so every roll was near zero.
  * `sceSifInitIopHeap`/`sceSifFreeIopHeap`: the host init never set the flag
    the translated free path tests, so IOP memory was never released.

This tool reads the guest ELF without running it. For every replaced function
it collects the globals the original (and the helpers only it uses, to a depth
of 3) reads or writes, then lists those another live guest function also uses,
where one side writes what the other reads. "Live" means a direct `jal` chain
from game code (GAME_CODE below) reaches the function; the others are dropped,
most of them SDK code that nothing in the game calls.

Findings are compared with config/SLUS_212.07/stub-state-baseline.txt. A pair
missing from the baseline fails the check (exit 1): look at what the original
did with that state, make the host version agree with it or drop the stub, then
record the pair with --update-baseline. A baseline pair is only "seen", not
proven safe. Each stale pair (no longer reported) is listed so the file can
be pruned.

This is a linear scan, not a decompiler. It follows `lui`/`addiu`/`ori` and
$gp-relative addressing, treats `addu base, index` as the base, and keeps a
constant across calls and branches. Limits:
  * State reached through pointers loaded from memory is not seen (`rand`'s real
    state is one: the tool only notices it through the `_reent` pointer).
  * Guest code reached only through function pointers is not live, so a writer
    nothing calls directly is missed.
  * Taking an address (`lui`+`addiu` of a global) counts as both a read and a
    write of it, so read-only tables can show up as noise.
  * Only the main ELF is read. Overlay code (battle, menu, ...) is not
    analysed; a replaced function that only the overlays call is still checked
    against main-ELF users.
A clean run is a net for the common case, not proof.

Exit status: 0 clean, 1 findings missing from the baseline, 2 unusable input.
"""
from __future__ import annotations

import argparse
import bisect
import csv
import re
import struct
import sys
from pathlib import Path
from typing import NamedTuple

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_VERSION = "SLUS_212.07"

# $gp as the ELF's crt0 passes it to SetupThread. Keyed by game version.
GP = {"SLUS_212.07": 0x3D9770}

# Guest code from here up to the second address is the game; below it, the SDK
# and the C library. A function with a direct caller in this range is live.
GAME_CODE = (0x140000, 0x3C0000)

# Names the analyzer gave to code it could not name: game functions and callbacks.
GAME_NAME_PREFIXES = ("FUN_0", "CB")

# MIPS opcodes (EE): loads and stores that take a base register plus offset.
LOAD_OPS = {26, 27, 30, 32, 33, 34, 35, 36, 37, 38, 39, 49, 53, 54, 55}
STORE_OPS = {31, 40, 41, 42, 43, 44, 45, 46, 57, 61, 62, 63}
# Loads that fill an FPU/VU register and leave the GPR file alone.
NON_GPR_LOADS = {49, 53, 54}


class Function(NamedTuple):
    name: str
    start: int
    end: int


class Image:
    """The loadable segments of an ELF32 little-endian file."""

    def __init__(self, data: bytes) -> None:
        if len(data) < 0x34 or data[:4] != b"\x7fELF":
            raise ValueError("not an ELF file")
        self._data = data
        self._segments: list[tuple[int, int, int, int]] = []
        try:
            phoff = struct.unpack_from("<I", data, 0x1C)[0]
            phentsize, phnum = struct.unpack_from("<HH", data, 0x2A)
            for index in range(phnum):
                kind, offset, vaddr, _paddr, filesz, memsz = struct.unpack_from(
                    "<6I", data, phoff + index * phentsize)
                if kind == 1:  # PT_LOAD
                    if offset + filesz > len(data):
                        raise ValueError("ELF segment runs past the end of the file")
                    self._segments.append((vaddr, offset, filesz, memsz))
        except struct.error as error:
            raise ValueError(f"truncated ELF: {error}") from error
        if not self._segments:
            raise ValueError("ELF has no loadable segment")

    def word(self, address: int) -> int:
        for vaddr, offset, filesz, _ in self._segments:
            if vaddr <= address < vaddr + filesz:
                return struct.unpack_from("<I", self._data, offset + address - vaddr)[0]
        return 0

    def contains(self, address: int) -> bool:
        """Inside the loaded image, .bss included."""
        return any(vaddr <= address < vaddr + memsz for vaddr, _, _, memsz in self._segments)


def load_functions(path: Path) -> list[Function]:
    with open(path, newline="", encoding="utf-8") as handle:
        rows = [row for row in csv.reader(handle)][1:]
    functions = [Function(row[0], int(row[1], 16), int(row[2], 16)) for row in rows if len(row) >= 3]
    functions.sort(key=lambda function: function.start)
    return functions


def load_stubs(text: str) -> dict[int, str]:
    """`stubs = ["name@0xADDR", ...]` of the [general] table, by address."""
    block = re.search(r"(?ms)^stubs\s*=\s*\[(.*?)^\]", text)
    if not block:
        raise ValueError("no `stubs = [ ... ]` list in the config")
    stubs: dict[int, str] = {}
    for line in block.group(1).splitlines():
        for entry in re.findall(r'"([^"]*)"', line.split("#", 1)[0]):
            match = re.fullmatch(r"([\w.]+)@0x([0-9A-Fa-f]+)", entry)
            if not match:
                # The recompiler also takes a bare name or address; this tool
                # needs both, so an entry it cannot place must not pass silently.
                raise ValueError(f"stubs entry {entry!r} is not name@0xADDR")
            stubs[int(match.group(2), 16)] = match.group(1)
    if not stubs:
        raise ValueError("the `stubs` list has no entry")
    return stubs


def _analyse(image: Image, function: Function, gp: int, is_data) -> tuple[set, set, set, set]:
    """-> (addresses read, written, address-taken, direct callees outside itself)."""
    known: dict[int, int] = {}  # register -> constant it holds
    read: set[int] = set()
    written: set[int] = set()
    taken: set[int] = set()
    calls: set[int] = set()
    for address in range(function.start, function.end, 4):
        word = image.word(address)
        op, rs, rt, rd = word >> 26, (word >> 21) & 31, (word >> 16) & 31, (word >> 11) & 31
        imm = word & 0xFFFF
        simm = imm - 0x10000 if imm & 0x8000 else imm
        base = gp if rs == 28 else known.get(rs)
        if op in (2, 3):  # j, jal
            target = (word & 0x3FFFFFF) << 2
            if not function.start <= target < function.end:
                calls.add(target)
        elif op == 15:  # lui
            known[rt] = imm << 16
        elif op in (9, 25, 13):  # addiu, daddiu, ori
            if base is None:
                known.pop(rt, None)
                continue
            value = (base | imm) if op == 13 else (base + simm) & 0xFFFFFFFF
            if is_data(value):
                taken.add(value)
            known[rt] = value
        elif op in LOAD_OPS or op in STORE_OPS:
            if base is not None:
                value = (base + simm) & 0xFFFFFFFF
                if image.contains(value):
                    (written if op in STORE_OPS else read).add(value)
            if op in LOAD_OPS and op not in NON_GPR_LOADS:
                known.pop(rt, None)
        elif op == 0:  # SPECIAL
            if (word & 63) in (33, 45) and (rs in known or rt in known):  # addu, daddu
                known[rd] = known[rs] if rs in known else known[rt]
            else:
                known.pop(rd, None)
    return read, written, taken, calls


def find_shared_state(image: Image, functions: list[Function], stubs: dict[int, str],
                      gp: int, game_code: tuple[int, int] = GAME_CODE
                      ) -> dict[tuple[str, int], set[str]]:
    """(replaced function, global address) -> names of the live guest functions
    that use that address, for state one side writes and the other reads."""
    starts = [function.start for function in functions]
    index_of = {start: i for i, start in enumerate(starts)}

    def is_data(value: int) -> bool:
        if not image.contains(value):
            return False
        k = bisect.bisect_right(starts, value) - 1
        return k < 0 or value >= functions[k].end

    info = [_analyse(image, function, gp, is_data) for function in functions]
    callers: dict[int, set[int]] = {}
    for i, (_, _, _, calls) in enumerate(info):
        for target in calls:
            callers.setdefault(target, set()).add(i)

    # Helpers that exist only for replaced functions: every direct caller is
    # replaced or itself private. Their state is the replaced function's.
    private = {index_of[a] for a in stubs if a in index_of}
    changed = True
    while changed:
        changed = False
        for i in list(private):
            for target in info[i][3]:
                j = index_of.get(target)
                if j is not None and j not in private and callers.get(target, set()) <= private:
                    private.add(j)
                    changed = True

    users: dict[int, list[tuple[str, int]]] = {}
    for i, (read, written, taken, _) in enumerate(info):
        if i in private:
            continue
        for kind, addresses in (("r", read), ("w", written), ("&", taken)):
            for address in addresses:
                users.setdefault(address, []).append((kind, i))

    def closure(i: int, depth: int = 3) -> set[int]:
        seen, todo = {i}, [(i, 0)]
        while todo:
            k, d = todo.pop()
            for target in info[k][3]:
                j = index_of.get(target)
                if j is not None and j not in seen and j in private and d < depth:
                    seen.add(j)
                    todo.append((j, d + 1))
        return seen

    def live(i: int) -> bool:
        """Some direct call chain from game code reaches function i."""
        seen, todo = set(), [i]
        while todo:
            k = todo.pop()
            if k in seen:
                continue
            seen.add(k)
            start = functions[k].start
            if not callers.get(start):
                continue
            if functions[k].name.startswith(GAME_NAME_PREFIXES) and start >= game_code[0]:
                return True
            for c in callers[start]:
                if c in private:
                    continue
                if game_code[0] <= functions[c].start < game_code[1]:
                    return True
                todo.append(c)
        return False

    findings: dict[tuple[str, int], set[str]] = {}
    for address, name in stubs.items():
        if address not in index_of:
            continue
        group = closure(index_of[address])
        writes = set().union(*(info[k][1] | info[k][2] for k in group))
        reads = set().union(*(info[k][0] | info[k][2] for k in group))
        for value in writes | reads:
            others = users.get(value, [])
            outside_write = any(kind in ("w", "&") for kind, _ in others)
            outside_read = any(kind in ("r", "&") for kind, _ in others)
            if not ((value in writes and outside_read) or (value in reads and outside_write)):
                continue
            names = {functions[i].name for _, i in others if live(i)}
            if names:
                findings.setdefault((name, value), set()).update(names)
    return findings


def read_baseline(path: Path) -> set[tuple[str, int]]:
    pairs: set[tuple[str, int]] = set()
    if not path.is_file():
        return pairs
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        fields = line.split()
        if len(fields) != 2:
            raise ValueError(f"{path}:{number}: expected `<function> <0xADDRESS>`")
        if not fields[1].lower().startswith("0x"):
            raise ValueError(f"{path}:{number}: the address must be hexadecimal, as 0x...")
        pairs.add((fields[0], int(fields[1], 16)))
    return pairs


BASELINE_HEADER = """\
# Replaced functions that share guest state with live guest code, as reported by
# tools/oracle/stub_state_check.py. A line means the pair was seen, not that it
# is proven harmless: the check only fails for a pair that is not listed here.
# Regenerate with --update-baseline after a deliberate change, and read the diff.
#
# <replaced function> <address>  # guest functions that use the address
"""


def write_baseline(path: Path, findings: dict[tuple[str, int], set[str]]) -> None:
    lines = [BASELINE_HEADER]
    for (name, address), users in sorted(findings.items(), key=lambda item: (item[0][1], item[0][0])):
        shown = " ".join(sorted(users)[:4]) + (" ..." if len(users) > 4 else "")
        lines.append(f"{name} {address:#x}  # {shown}\n")
    path.write_text("".join(lines), encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--elf", required=True, help="the guest ELF of the extracted disc (SLUS_212.07)")
    parser.add_argument("--version", default=DEFAULT_VERSION)
    parser.add_argument("--config", help="dq8.toml with the stubs list (default: the repo's)")
    parser.add_argument("--functions", help="functions.enriched.csv (default: the repo's)")
    parser.add_argument("--baseline", help="accepted pairs (default: the repo's)")
    parser.add_argument("--update-baseline", action="store_true",
                        help="record the current findings as accepted")
    args = parser.parse_args(argv)

    if args.version not in GP:
        print(f"stub_state_check: no $gp known for {args.version}", file=sys.stderr)
        return 2
    config_dir = REPO_ROOT / "config" / args.version
    config = Path(args.config) if args.config else config_dir / "dq8.toml"
    functions_csv = Path(args.functions) if args.functions else config_dir / "functions.enriched.csv"
    baseline = Path(args.baseline) if args.baseline else config_dir / "stub-state-baseline.txt"
    try:
        image = Image(Path(args.elf).read_bytes())
        functions = load_functions(functions_csv)
        stubs = load_stubs(config.read_text(encoding="utf-8"))
        accepted = set() if args.update_baseline else read_baseline(baseline)
    except (OSError, ValueError) as error:  # UnicodeDecodeError is a ValueError
        print(f"stub_state_check: {error}", file=sys.stderr)
        return 2

    findings = find_shared_state(image, functions, stubs, GP[args.version])
    if args.update_baseline:
        write_baseline(baseline, findings)
        print(f"stub_state_check: wrote {len(findings)} pairs to {baseline}")
        return 0

    new = sorted(set(findings) - accepted, key=lambda pair: (pair[0], pair[1]))
    stale = sorted(accepted - set(findings))
    for name, address in stale:
        print(f"stub_state_check: note: {name} {address:#x} is in the baseline but no longer reported")
    if not new:
        print(f"stub_state_check: ok ({len(findings)} known pairs, {len(stubs)} replaced functions)")
        return 0
    print(f"stub_state_check: {len(new)} replaced function(s) share guest state with live guest code "
          f"and are not in {baseline.name}:")
    for name, address in new:
        users = sorted(findings[(name, address)])
        shown = " ".join(users[:4]) + (f" (+{len(users) - 4} more)" if len(users) > 4 else "")
        print(f"  {name}: {address:#x} also used by {shown}")
    print("For each: find what the original does with that state. Make the host version agree with it, "
          "or remove the stub so the guest code runs.\nThen record the pair with --update-baseline.")
    return 1


if __name__ == "__main__":
    sys.exit(main())
