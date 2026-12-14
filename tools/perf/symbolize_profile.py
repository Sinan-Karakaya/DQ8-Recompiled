#!/usr/bin/env python3
"""Turn a DQ8_PROFILE sample file into a readable report.

    symbolize_profile.py PROFILE --binary dq8.unstripped [--out report.txt]
    symbolize_profile.py PROFILE --symbols dq8-<build-id>.syms.gz
    symbolize_profile.py --export-symbols dq8.unstripped OUT.syms.gz

The binary that ran on the device is stripped; symbolize against the unstripped
link output of the same build (the build ids must match). --export-symbols
saves just what this script needs (symbol table and load segments, a few MB)
so a profile can still be read after the build tree is gone.
"""

import argparse
import bisect
import collections
import gzip
import os
import re
import struct
import subprocess
import sys

# ---------------------------------------------------------------- ELF / symbols


def read_elf_info(path):
    """Build id and PT_LOAD segments (vaddr, offset, filesz) of an ELF64 file."""
    with open(path, "rb") as f:
        data = f.read(64)
        if data[:4] != b"\x7fELF" or data[4] != 2:
            raise SystemExit(f"{path}: not an ELF64 file")
        endian = "<" if data[5] == 1 else ">"
        phoff, = struct.unpack_from(endian + "Q", data, 0x20)
        phentsize, phnum = struct.unpack_from(endian + "HH", data, 0x36)
        f.seek(phoff)
        headers = f.read(phentsize * phnum)
        loads, build_id = [], ""
        for i in range(phnum):
            p_type, p_flags, p_offset, p_vaddr, _, p_filesz, _, _ = struct.unpack_from(
                endian + "IIQQQQQQ", headers, i * phentsize)
            if p_type == 1:
                loads.append((p_vaddr, p_offset, p_filesz))
            elif p_type == 4 and not build_id:
                f.seek(p_offset)
                notes = f.read(p_filesz)
                pos = 0
                while pos + 12 <= len(notes):
                    namesz, descsz, ntype = struct.unpack_from(endian + "III", notes, pos)
                    name = notes[pos + 12:pos + 12 + namesz]
                    desc_at = pos + 12 + ((namesz + 3) & ~3)
                    if ntype == 3 and name[:3] == b"GNU":
                        build_id = notes[desc_at:desc_at + descsz].hex()
                        break
                    pos = desc_at + ((descsz + 3) & ~3)
    return build_id, loads


def read_symbols(path):
    """(addresses, sizes, names) of function symbols, sorted by address."""
    nm = os.environ.get("LLVM_NM", "llvm-nm")
    out = subprocess.run([nm, "--defined-only", "--numeric-sort", "--print-size", "--demangle", path],
                         check=True, capture_output=True, text=True).stdout
    return parse_nm(out.splitlines())


def parse_nm(lines):
    addrs, sizes, names = [], [], []
    for line in lines:
        parts = line.split(" ", 3)
        if len(parts) == 4 and parts[2] in ("t", "T", "w", "W"):
            addrs.append(int(parts[0], 16))
            sizes.append(int(parts[1], 16))
            names.append(parts[3])
        elif len(parts) == 3 and parts[1] in ("t", "T", "w", "W"):
            addrs.append(int(parts[0], 16))
            sizes.append(0)
            names.append(parts[2])
    return addrs, sizes, names


def export_symbols(binary, out_path):
    build_id, loads = read_elf_info(binary)
    nm = os.environ.get("LLVM_NM", "llvm-nm")
    listing = subprocess.run([nm, "--defined-only", "--numeric-sort", "--print-size", "--demangle", binary],
                             check=True, capture_output=True, text=True).stdout
    with gzip.open(out_path, "wt") as f:
        f.write(f"build-id {build_id}\n")
        for vaddr, offset, filesz in loads:
            f.write(f"load {vaddr:x} {offset:x} {filesz:x}\n")
        f.write("symbols\n")
        f.write(listing)
    print(f"wrote {out_path} (build id {build_id})")


def load_symbol_file(path):
    with gzip.open(path, "rt") as f:
        lines = f.read().splitlines()
    build_id, loads = "", []
    for i, line in enumerate(lines):
        if line.startswith("build-id "):
            build_id = line.split()[1]
        elif line.startswith("load "):
            loads.append(tuple(int(v, 16) for v in line.split()[1:4]))
        elif line == "symbols":
            return build_id, loads, parse_nm(lines[i + 1:])
    raise SystemExit(f"{path}: no symbol table")


# ---------------------------------------------------------------- profile


class Profile:
    def __init__(self, path):
        self.meta, self.threads, self.maps, self.stacks = {}, {}, [], []
        with open(path) as f:
            for line in f:
                line = line.rstrip("\n")
                if not line or line.startswith("#"):
                    continue
                key, _, rest = line.partition(" ")
                if key == "stack":
                    fields = rest.split()
                    self.stacks.append((int(fields[0]), int(fields[1]), [int(v, 16) for v in fields[2:]]))
                elif key == "thread":
                    tid, _, name = rest.partition(" ")
                    self.threads[int(tid)] = name
                elif key == "map":
                    fields = rest.split(None, 5)
                    start, end = (int(v, 16) for v in fields[0].split("-"))
                    self.maps.append((start, end, int(fields[2], 16), fields[5] if len(fields) > 5 else fields[0]))
                else:
                    self.meta[key] = rest
        self.maps.sort()
        self.map_starts = [m[0] for m in self.maps]


class Resolver:
    def __init__(self, profile, build_id, loads, symbols):
        self.profile = profile
        self.exe = profile.meta.get("exe", "")
        self.loads = loads
        self.addrs, self.sizes, self.names = symbols
        self.cache = {}
        if build_id and profile.meta.get("build-id") and build_id != profile.meta["build-id"]:
            print(f"WARNING: build id mismatch: profile {profile.meta['build-id']}, symbols {build_id};"
                  " function names will be wrong", file=sys.stderr)

    def resolve(self, address):
        """(module, symbol) for an absolute address."""
        hit = self.cache.get(address)
        if hit:
            return hit
        result = ("?", f"?{address:x}")
        i = bisect.bisect_right(self.profile.map_starts, address) - 1
        if i >= 0:
            start, end, offset, path = self.profile.maps[i]
            if address < end:
                file_offset = address - start + offset
                module = os.path.basename(path)
                if path == self.exe or module == os.path.basename(self.exe):
                    result = (module, self.symbol(file_offset))
                else:
                    result = (module, f"[{module}]")
        self.cache[address] = result
        return result

    def symbol(self, file_offset):
        vaddr = None
        for seg_vaddr, seg_offset, seg_filesz in self.loads:
            if seg_offset <= file_offset < seg_offset + seg_filesz:
                vaddr = seg_vaddr + file_offset - seg_offset
                break
        if vaddr is None:
            return f"?+{file_offset:x}"
        i = bisect.bisect_right(self.addrs, vaddr) - 1
        if i < 0:
            return f"?{vaddr:x}"
        if self.sizes[i] and vaddr >= self.addrs[i] + self.sizes[i]:
            # Inside a gap; fall back to the nearest preceding sized symbol.
            return f"{short_name(self.names[i])}+{vaddr - self.addrs[i]:x}?"
        return short_name(self.names[i])


def short_name(name):
    """Drop argument lists so overloads and lambdas read as their function."""
    depth, out = 0, []
    for ch in name:
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        elif depth == 0:
            out.append(ch)
    text = "".join(out).strip()
    return text if len(text) < 140 else text[:137] + "..."


# ---------------------------------------------------------------- categories

GUEST = re.compile(r"_0x[0-9a-f]+\b")
CATEGORIES = [
    ("VU1 microcode", re.compile(r"ps2_vu_program|VU1|Vu1|vu1|ps2_vu_|VectorUnit|VUCore|vu_")),
    ("GS rasterizer", re.compile(r"GSCpuBackend|GSMem::|gs_cpu|Rasteri|rasteri|GSMemory|Psmct|PSMCT|psmct|Psmt|swizzle|Swizzle|"
                                 r"ps2_gs_|GSLocal|drawSprite|drawTriangle|DrawTriangle|DrawSprite|texel|Texel|blend|Blend")),
    ("GS frontend / GIF", re.compile(r"\bGS::|GIF|Gif|gif_|GSThreaded|GSPrimitive|gs_frontend")),
    ("VIF / DMA", re.compile(r"VIF|Vif|vif|DMA|Dma|dma")),
    ("guest memory access", re.compile(r"Ps2Fast|PS2Memory|ps2_memory|Ps2Memory|readMemory|writeMemory|READ8|READ16|"
                                       r"READ32|READ64|READ128|WRITE8|WRITE16|WRITE32|WRITE64|WRITE128|lookupTlb")),
    ("EE scheduler / kernel", re.compile(r"EeScheduler|ee_scheduler|ps2_syscalls|ps2_stubs|Kernel|fiber|Fiber|"
                                         r"swapcontext|dispatch|Dispatch|lookupFunction|PS2Runtime::")),
    ("IOP / sound", re.compile(r"ps2x::iop|ps2_native_iop|Iop|IOP|iop_|Spu|SPU|spu_|Sound|sound|Audio|audio|miniaudio|"
                               r"\bma_|Mixer|mixer|ADPCM|adpcm")),
    ("FMV decode", re.compile(r"\bff_|\bav_|mpeg|Mpeg|MPEG|IPU|Ipu|ipu_")),
    ("present / raylib", re.compile(r"UploadFrame|rl[A-Z]|raylib|Draw[A-Z]|Texture|SDL_|presentHost|EndDrawing")),
]
MODULE_CATEGORIES = [
    ("GPU driver / SDL", re.compile(r"GL|EGL|gallium|dri|pvr|PVR|srv|mali|Mali|SDL|drm|gbm|vulkan|xcb|X11")),
    ("IOP / sound", re.compile(r"pulse|asound|sndfile")),
    ("libc / libm", re.compile(r"^libc|^libm|^ld-|libstdc|libgcc|vdso|libpthread")),
]


def category(module, symbol, exe):
    if module not in ("?", os.path.basename(exe)):
        for name, pattern in MODULE_CATEGORIES:
            if pattern.search(module):
                return name
        return f"other library ({module})"
    if GUEST.search(symbol) and "ps2_vu_program" not in symbol:
        return "EE game code (recompiled)"
    for name, pattern in CATEGORIES:
        if pattern.search(symbol):
            return name
    if symbol.startswith("mem") or symbol.startswith("__mem") or symbol.startswith("std::"):
        return "libc / libm"
    return "other runtime"


# ---------------------------------------------------------------- report


def logical_stack(resolver, pc, lr, frames):
    """Symbols from leaf outwards, dropping the link register when it repeats
    the leaf (a non-leaf function that already made a call) or the first frame
    (a non-leaf function that has not yet)."""
    leaf = resolver.resolve(pc)
    stack = [leaf]
    if lr:
        caller = resolver.resolve(lr)
        if caller[1] != leaf[1] and (not frames or lr != frames[0]):
            stack.append(caller)
    stack.extend(resolver.resolve(f) for f in frames)
    return stack


def pct(part, whole):
    return 100.0 * part / whole if whole else 0.0


def build_report(profile, resolver, top):
    lines = []
    out = lines.append
    total = sum(count for count, _, _ in profile.stacks)
    exe = profile.meta.get("exe", "")
    has_frames = any(len(addrs) > 2 for _, _, addrs in profile.stacks)
    out(f"profile: {total} samples over {profile.meta.get('seconds', '?')} s "
        f"({profile.meta.get('arch', '?')}, build {profile.meta.get('build-id', '?')}, "
        f"dropped {profile.meta.get('dropped', '0')})")
    out("")

    by_thread = collections.Counter()
    by_category = collections.Counter()
    by_category_thread = collections.defaultdict(collections.Counter)
    by_self = collections.Counter()
    self_threads = collections.defaultdict(collections.Counter)
    inclusive = collections.Counter()
    callers = collections.defaultdict(collections.Counter)
    for count, tid, addrs in profile.stacks:
        thread = re.sub(r"[-_]?\d+$", "", profile.threads.get(tid, str(tid))) or str(tid)
        pc, lr, frames = addrs[0], addrs[1] if len(addrs) > 1 else 0, addrs[2:]
        stack = logical_stack(resolver, pc, lr, frames)
        module, symbol = stack[0]
        cat = category(module, symbol, exe)
        by_thread[thread] += count
        by_category[cat] += count
        by_category_thread[thread][cat] += count
        by_self[(symbol, module)] += count
        self_threads[(symbol, module)][thread] += count
        seen = set()
        for _, name in stack:
            if name not in seen:
                inclusive[name] += count
                seen.add(name)
        for _, name in stack[1:]:
            if name != symbol:
                callers[symbol][name] += count
                break

    out("CPU time by thread")
    for thread, count in by_thread.most_common():
        out(f"  {pct(count, total):5.1f}%  {thread}")
    out("")
    out("CPU time by kind of work (where the sampled instruction was)")
    for cat, count in by_category.most_common():
        out(f"  {pct(count, total):5.1f}%  {cat}")
    for thread, _ in by_thread.most_common(3):
        out(f"  in {thread}:")
        thread_total = by_thread[thread]
        for cat, count in by_category_thread[thread].most_common(8):
            out(f"    {pct(count, thread_total):5.1f}%  {cat}")
    out("")
    out(f"Top {top} functions by own time")
    for (symbol, module), count in by_self.most_common(top):
        threads = ", ".join(f"{t} {pct(c, count):.0f}%" for t, c in self_threads[(symbol, module)].most_common(2))
        where = "" if module == os.path.basename(exe) else f"  [{module}]"
        out(f"  {pct(count, total):5.1f}%  {symbol}{where}   ({threads})")
    out("")
    out("Callers of the top 15")
    for (symbol, _), _ in by_self.most_common(15):
        if callers[symbol]:
            listed = ", ".join(f"{name} {pct(c, by_self_total(by_self, symbol)):.0f}%"
                               for name, c in callers[symbol].most_common(3))
            out(f"  {symbol}: {listed}")
    if has_frames:
        out("")
        out(f"Top {top} functions including what they call (stacks are cut at 8 frames)")
        for name, count in inclusive.most_common(top):
            out(f"  {pct(count, total):5.1f}%  {name}")
    return "\n".join(lines) + "\n"


def by_self_total(by_self, symbol):
    return sum(c for (name, _), c in by_self.items() if name == symbol)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("profile", nargs="?")
    parser.add_argument("--binary", help="unstripped dq8 from the same build")
    parser.add_argument("--symbols", help="file written by --export-symbols")
    parser.add_argument("--export-symbols", nargs=2, metavar=("BINARY", "OUT"))
    parser.add_argument("--top", type=int, default=40)
    parser.add_argument("--out", help="write the report here instead of stdout")
    args = parser.parse_args()

    if args.export_symbols:
        export_symbols(*args.export_symbols)
        return
    if not args.profile or not (args.binary or args.symbols):
        parser.error("need PROFILE and --binary or --symbols")
    profile = Profile(args.profile)
    if args.binary:
        build_id, loads = read_elf_info(args.binary)
        symbols = read_symbols(args.binary)
    else:
        build_id, loads, symbols = load_symbol_file(args.symbols)
    report = build_report(profile, Resolver(profile, build_id, loads, symbols), args.top)
    if args.out:
        with open(args.out, "w") as f:
            f.write(report)
        print(f"wrote {args.out}")
    else:
        sys.stdout.write(report)


if __name__ == "__main__":
    main()
