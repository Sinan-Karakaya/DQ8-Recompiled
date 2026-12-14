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

All take `<elf> <functions.csv>` and only write with `--apply`. Code is assumed to end at 0x38DA80.
