# Handoff audit — reconstruction notes

This document records how the audit tool reasons about the two-crate handoff
fixture, how the bench's hidden calibration was recovered, and which figures the
checks pin down. It is written so a reviewer can re-derive every number from the
frozen inputs without trusting the code.

## 1. The instrument (`devices/bench.elf`)

The binary is a fixed synthetic transmitter. Its behaviour was recovered by
disassembly (`objdump -d`), DWARF inspection (`readelf --debug-dump=info`,
which exposes `lab/device.cpp`, the `Pulse` struct and the `observed` helper),
and black-box probing. The model reproduces it byte-for-byte.

### Observable contract

Header: `<name> <count>` with `name ∈ {west, east}` and `1 ≤ count ≤ 10000`.
Then exactly `count` records of four numbers: `contact elapsed reading steady`.
Non-finite values, `contact ∉ [0,3]`, `elapsed < 0`, `reading ∉ [0,250]`, or
`|steady| > 1` make the program print nothing and exit `2`. Trailing lines
beyond `count` are ignored. A short file is an error.

On success the stdout is fixed to one decimal:

```
ticket gross=<g> tare=30.0 net=<g-30> stable=yes
```

where `g` is the plain mean of all readings. Exit status `0`.

### Hidden calibration (what the ticket does not show)

The DWARF reveals a per-record internal tare that the printed ticket never
exposes. From the `observed` helper and the two branch sites in `main`:

```
tare(record) = 30.0 + 0.4 * steady
```

except that the **east** channel on records 4, 5, 8 uses a flat previous-pad
offset instead:

```
tare(record) = 30.0 + 2.3          (east records 4, 5, 8)
```

The two offsets are an `if/else` branch, not a sum. The audit uses the hidden
payload `reading - tare(record)` as evidence, so the same reading yields a
*fresh* payload on a clean record and a *stale*, pad-contaminated payload on a
record where the previous pad is still pressing.

For the frozen fixture this gives two payload levels: `119.74` and `120.26`
(mean `120.0`) fresh, and `117.40` / `118.00` on the stale east records.

## 2. Merging the two transcriptions

West and east are sampled at the same instants with the same contacts. A sample
is present only when both carry the same contact and elapsed time. The fresh
observation of a contact is the west payload; the east payload is corrected by a
read of the same physical weight (the pad offset, when present, is removed).

Each pair of consecutive samples is one **occurrence** — one weighing of one pan
face. The two cells of a face are redundant channels, so the face's net is the
*mean* of the two cells, not their sum.

### Assumptions and limits

* An occurrence is one weighing. Its net is the mean of the two cell readings;
  the tool never treats the two cells or the two transmitters as additive.
* The interval widens with the cell half-spread and the force budget; it is an
  engineering bound, not a statistical guarantee.
* The "optimistic" bound admits the stale east take as a low reading of the same
  contact. It is reported *separately* precisely because accepting it means
  keeping the previous pad's residual in the net — the double count the audit is
  meant to catch.
* Geometry tests compatibility only. It never assigns identity from a shared
  sample number, and it declines to separate the crates when the moment band is
  covered by more than one label or by none.

## 3. Occurrences, owners and vouchers

An occurrence can belong to a crate when:

* its time overlaps the crate window (`data/loads.csv`);
* both receiver slots have a live tare for the crate's issued reference within
  the register's validity interval (`data/tare_register.csv`);
* the tare uncertainty is within the crate's `max_uncertainty_kg`;
* the receiver slot is one of the crate's `receiver_options`.

For the fixture this yields:

| occurrence | face    | time          | owners      |
|-----------:|---------|---------------|-------------|
| 0          | lower   | 0.12–0.21     | L01         |
| 1          | handoff | 0.30–0.39     | L01         |
| 2          | lower   | 0.48–0.57     | L01, L02    |
| 3          | handoff | 0.66–0.75     | L01, L02    |
| 4          | lower   | 0.84–0.93     | L02         |
| 5          | handoff | 1.02–1.11     | L02         |

Occurrences 2 and 3 are the **shared** segment where both crates were on the
scales at once. The crate voucher is `required_net ± max_unsettled`
(`combinations/reservations.csv`): L01 `[117.7, 119.5]`, L02 `[117.8, 120.4]`.

## 4. Net interval and the "still explicable" range

A crate's net is the mean of the occurrences it is credited with. Each
occurrence contributes its centre `c` and a standard error
`u = sqrt(half_spread² + mean_force_error²)`; the mean of `n` occurrences has
standard error `sqrt(Σu²)/n`.

Every partition of the two shared occurrences is enumerated. An occurrence may
go to either owner or be *retained* (settled once, not re-credited):

* **strict** — only fresh observations count;
* **optimistic** — a stale east take may stand in for the crate, its displaced
  centre folded into the uncertainty.

With the fixture data (all centres `120.0`, per-occurrence `u` ≈ 0.331 lower /
0.344 handoff):

| crate | strict hull       | optimistic hull    | strict reconciles? |
|-------|-------------------|--------------------|--------------------|
| L01   | `[119.7612, 120.2388]` | `[118.4426, 120.2388]` | no  |
| L02   | `[119.7612, 120.2388]` | `[117.1935, 120.0219]` | yes |

L02's fresh interval meets its voucher `[117.8, 120.4]`. L01's fresh interval
misses `[117.7, 119.5]`; it only reaches the voucher if the **stale** take
(the previous pad's residual, ~117.4–118.0) is credited. That is exactly the
double-count the audit refuses to make silently. Nine partitions exist; three
let *both* crates reconcile optimistically, and none does strictly.

## 5. Three ways the same weight gets counted twice

The audit reports these separately so they cannot be confused:

| source            | what it would add                         | fixture figure |
|-------------------|-------------------------------------------|---------------:|
| cell redundancy   | the second cell of the same face          | 720.000 kg     |
| channel redundancy| the second (east) transmitter             | 1439.960 kg    |
| repeated weighing | summing the six weighings instead of one  | 480.000 kg     |
|                   | net per crate (240 kg physical)           |                |
| stale pad         | crediting the previous pad as fresh       | 4.900 kg       |

The correct bookkeeping is **one net per crate** — the mean of the weighings
that crate is credited with. With two crates at 120 kg that is `net_once =
240.0 kg`; summing all six weighings instead would add the `480.0 kg` of
repeated weighing, and summing both cells or both channels would add the
`720.0`/`1439.96 kg` above.

## 6. Pan geometry

The two face frames differ. A one-dimensional similarity fit maps handoff `x`
into the lower frame: `x_lower = 1.258621·x_handoff − 0.315345`, with vertical
offset `−0.74 m` and zero residual. The centre of force along a face is

```
x = (x0·F0 + x1·F1) / (F0 + F1)
```

with a lever-arm tolerance from the cell force budget. The observed force split
is essentially symmetric (119.74 vs 120.26), so the centre pins to the cell
midpoint and the tolerance is tiny. That point (`x ≈ 0.4658` in the lower frame)
is covered only by the late samples' motion boxes — and those are labelled
*both* L01 and L02. **Position alone therefore does not separate the crates**;
it is reported as insufficient rather than used as an identity proof. Two
fragments that share a sample number are never paired into one crate.

The time windows overlap on `[0.46, 0.78]` s: contacts before 0.46 belong only
to L01, contacts after 0.78 only to L02, and the overlap is the region that must
be resolved by a reweigh rather than by position.

## 7. Two dispositions of the same open slip

Both reuse the same voucher data and differ only in bench time and scope.

**Partial reweigh** (`partial`, earliest 1.40 s, duration 1.65 s, until 4.85 s):
keep L02's ticket (its strict interval reconciles) and locally reweigh L01 in
the shared window. The old ticket that stays useful is L02's *exclusive*
occurrences (4 and 5); the shared occurrences 2 and 3 are settled by the fresh
L01 weighing alone. Result: 1 of 2 crates transferable now, slot finishes at
3.05 s, earliest release 1.49 s.

**Separate static bench** (`separate`, earliest 1.80 s, duration 2.30 s, until
5.20 s): reweigh both crates together. This separates the two nets cleanly but
occupies the next review window: 0 transferable now, 2 after the slot, earliest
release 4.10 s.

Neither disposition settles any occurrence twice (`double_settles = no`). The
comparison is reported explicitly so the choice of net range, transferable count
and earliest release is traceable.

## 8. Separating contact

If an optimistic explanation lets both crates through but no strict one does,
the tool names the occurrence whose reassignment breaks the joint verdict — here,
occurrence 2, which the optimistic optimum gives to L01; giving it to L02
breaks the joint fit. A reweigh of that contact during the L02 window separates
the crates without moving the whole group to the static bench.

## 9. Missing evidence

`--missing N` removes sample N's evidence. The result is a *retained
constraint*, not a substituted ticket conclusion. Removing a contested stale
take (e.g. sample 4) leaves L01 unable to reconcile even optimistically, so the
tool reports both crates as needing a reweigh rather than borrowing the ticket's
verdict. Removing sample 0 leaves five occurrences and one fewer exclusive L01
witness; the partition set is still enumerated.

## 10. Reproducibility and budget

* The tool never modifies the frozen inputs or `devices/bench.elf`; `--probe`
  runs the real ELF and reports `match=yes` against the model.
* All output is deterministic: no wall-clock time, no locale, no unordered
  containers in the report. `--fingerprint` is an FNV-1a digest over the
  decision inputs and outputs.
* Wall time on the fixture is ~0.02 s and peak RSS ~10 MiB, far inside the
  2-core / 256 MiB / 35 s envelope.

## 11. Checks

`ctest` runs: the two original bench replays, the reference-table probe, the
ELF-vs-model probe, deterministic fingerprint, the missing-evidence check, and
`audit_selftest`, which re-derives the device contract, the interval hulls (to
5 × 10⁻⁴), the double-count identities and the disposition invariants.
