# PAL (SLES_539.74) function-boundary repairs

Ghidra's map of the PAL ELF leaves functions that are only reached through
pointers, code tails and split functions outside or across function bounds.
`ps2_recomp` then emits `ctx->pc = target; return;` and the guest stops with
`[guest-branch:missing-target]`. These scripts were applied to
`config/SLES_539.74/functions.csv`, in this order, after
`../fix_truncated_boundaries.py --in-place`:

1. `fallthrough.py` – extend ends that fall through to the next `jr ra`.
2. `../seed_pointer_table_functions.py` + `split_at.py <elf> <csv> 3DD3F0 3DD66C` – ctor table.
3. `pointer_targets.py` – carve/split functions that a stored pointer targets (repeat until 0).
4. `gapfill.py` – linear-sweep carve of the remaining uncovered code gaps.
5. `merge_split_functions.py` – merge functions that a PC-relative branch crosses.
6. `../fix_truncated_boundaries.py --in-place` and `fallthrough.py` once more.
7. `align_nested_ends.py <csv>` – alternate entries kept inside a merged function end where it ends.

Steps 3-7 also run on each overlay: `<script> build/overlays/<name>.elf config/SLES_539.74/functions_<name>.csv`
(the scripts read the image layout from the ELF's program headers).

`fix_mmio_addresses.py <elf> config/SLES_539.74/dq8.toml --only-timers --apply` rewrites the `[mmio]` sites
of the EE timers to the full register address (applied: 12 sites). The analyzer only recorded the `lui` base, so `lui 0x1000; ori 0x1010; lw 0(v0)` was
recompiled as a read of 0x10000000 (T0_COUNT) instead of 0x10001010 (T2_MODE); libkernel's timer alarms
(DelayThread) never fired and loading a save hung. The NTSC-U config has the same defect. The other
121 sites (DMAC, IPU, INTC) also hold only the base, but the game runs as upstream does with them, so
they are left alone until something needs them.

All only write with `--apply`. In the main ELF code is assumed to end at 0x38DA80.
