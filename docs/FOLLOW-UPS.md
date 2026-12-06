# Follow-ups

Open work left after the review and fixes released in v1.94.100.m3
(PR #3). Each item says why it matters and where to start. Remove an item
when it is done.

## Medium

### Formatting of `goodix.c` and `goodixtls.c`
Both files mix GNU style with K&R blocks inherited from goodixtls55x4
(`goodix_cmd.c` is already GNU style). Cosmetic; do it in a separate
commit.

### Measure the study policies on damp skin
`GOODIX55B4_STUDY_POLICY` (`native` default, `bounded`, `off`) was chosen
from dry-finger data only. To compare how each policy accepts and learns
damp touches, capture a damp set after washing hands:

    tools/capture_dataset_55b4.py ~/55b4-set --finger right-index-damp --touches 20

and extend `tests/test-goodix55b4-dataset.c` (manifest line for the new
set; enroll on dry, probe with damp) to report per-policy acceptance and how
many damp touches are learned. Revisit the default and the bounded score
gate (`GOODIX55B4_STUDY_BOUNDED_MIN_SCORE`, 30) with that data. Fingerprints
are personal data: keep datasets outside the repository.

A stronger variant discussed but not built: keep replacing features after
the template is full but never evict the 12 enrolled ones. Needs a change
in `milan/study/policy.c` victim selection and first a check that feature
positions are stable through study.

## Larger

### Check Milan findings against the native DLL
`driver/goodix55b4/milan/` (~25k lines, vendored from goodix53x5) was
reviewed on 2026-12-06: `match/` first, then the rest. The fixes that
cannot change matching results are in (out-of-bounds read on templates
with more than 40 features, out-of-memory in feature collection no longer
reads as "no features", `build_mask` double count, failure paths log).
The findings below look like bugs in the code but may reproduce the DLL,
and none is covered by the native fixtures. Compare each with DLL output
(under Wine, as the upstream `tests/native-*` generators do) before
changing it:

- `template/codec.c` packs an orientation of -32768 as 0, a 180° flip.
  Extraction rounds every angle within ~1.4° of ±180° to -32768.
- `enrollment/propagation.c` `propagate_lower` composes multi-hop paths as
  `compose (route, path)`; with relations stored high-to-low index, the
  frames line up only as `compose (path, route)`. Matters with rotation.
- `relations.c` `goodix_milan_match_reference_transform` returns identity
  for a template with no graph, and `study_append` stores it as the new
  feature's relation when it creates the graph; `match_transform` looks
  intended. Needs an enrollment where no pair had more than 5 inliers.
- `feature/materialization.c` takes the vertical boundary class before the
  `+8 & 0xfff0` rounding; `codec.c` unpack takes it after, so a record can
  change class across save and reload.
- `match/selection.c` `goodix_milan_match_selection_block_candidate`
  passes the raw `comparison_metrics[4]`, not the `adjusted_detail` it
  computes, to `selection_type12_blocked`.

Checked and left alone: the broken-pixel filter in `feature/extraction.c`
checks only x, but refinement keeps y within the frame. A RETRY_CENTER
rollback (`delete_last`) keeps the graph and bridged relations the removed
sample created; they stay valid between the remaining samples, and the
removed sample is never the reference. `preprocess/classification.c` and
`debug-hooks.c` were only skimmed.

### Review the Python tools
`tools/capture_dataset_55b4.py` and `tools/gx_tls.py` were only read as
references for the protocol, not reviewed.

## Notes for whoever picks these up
- Build and test: `scripts/build-local.sh`, `scripts/run-tests.sh`
  (`GOODIX55B4_DATASET=~/55b4-set` adds the real-frame suite, ~3 min under
  ASan), `scripts/run-tsan.sh`.
- Hardware checks use the sanitized build with a throwaway state dir, e.g.
  `sudo env GOODIX55B4_STATE_DIR=$PWD/state ASAN_OPTIONS=detect_leaks=0
  G_MESSAGES_DEBUG=all .build/libfprint/builddir-asan/examples/img-capture`
  from a scratch directory. GLib debug output goes to stdout, warnings and
  sanitizer reports to stderr. Do not use `stdbuf` with ASan builds (or add
  `verify_asan_link_order=0`).
- The `ubuntu-latest` runner label moves to Ubuntu 26 from 2026-10-19;
  the test and Arch jobs run in an Arch container, so only the host
  changes, but watch the first runs after the switch.
