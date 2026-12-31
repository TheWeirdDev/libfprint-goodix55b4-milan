# Follow-ups

Open work left after the review and fixes released in v1.94.100.m3
(PR #3). Each item says why it matters and where to start. Remove an item
when it is done.

## Medium

### Formatting of `goodix.c` and `goodixtls.c`
Both files mix GNU style with K&R blocks inherited from goodixtls55x4
(`goodix_cmd.c` is already GNU style). Cosmetic; do it in a separate
commit.

### Study policy default after the damp measurement
Measured 2026-12-11 (`/dataset/damp/*`, 95 damp touches of the three
enrolled fingers, dry templates; runs vary a few touches because the engine
state carries over):

| policy  | damp, while learning | damp, after | dry, after | false accepts |
|---------|----------------------|-------------|------------|---------------|
| off     | 63/95                | 62/95       | 21/21      | 0/310         |
| native  | 79/95 (72 kept)      | 88/95       | 21/21      | 0/310         |
| bounded | 76/95 (52 kept)      | 87/95       | 21/21      | 0/310         |

Study recovers most damp misses under both policies, and bounded gets
the same acceptance while never replacing enrolled features. The bounded
score floor sweep (0..40, `GOODIX55B4_DATASET_SWEEP=1`) shows no trend
above the run-to-run noise (after learning 88..91/95, 0 false accepts at
every floor), so 30 stays. Damp touches are not poor images (median engine
quality 80+, 4 of 33 misses below 60), so the quality retry does not help
them. Decided 2026-12-11: native stays the default (bounded remains
available via `GOODIX55B4_STUDY_POLICY=bounded`). Still open: right-index
matches few damp touches (6..7/20) and so learns little from them.

A stronger variant discussed but not built: keep replacing features after
the template is full but never evict the 12 enrolled ones. Needs a change
in `milan/study/policy.c` victim selection and first a check that feature
positions are stable through study.

### Sensor reboot during a close (seen once)
On 2026-12-24 (55b4, firmware 10041) the sensor ACKed the first sleep
command of a close (0x60), never answered the second (0x92), and dropped off
USB about 1 s later. It re-enumerated 0.3 s after that and reported "MCU has
no config", so it had restarted. The driver recovered by itself: 0x92 timed
out, the close finished, and the next open worked. The session before it was
a normal match with no cancel. It happened while the device was opened and
closed every ~2 s, once in 47 closes; the 220 closes logged before that day
had none. Cause unknown. If it returns, compare the finger state at close and
the time since the last open, and try a close without 0x92. To look for it:
`journalctl -u fprintd | rg "timed out: 0x92|MCU has no config"` and
`journalctl -k | rg "USB disconnect"`.

## Larger

### Finish the Milan review
`driver/goodix55b4/milan/` was reviewed on 2026-12-06 except
`preprocess/classification.c` and `debug-hooks.c`, which were only
skimmed. Before changing anything there, read the Milan note below.

### Native fixtures for a template without a graph
The upstream `tests/native-*` fixtures all start from a template with a
graph. A synthetic match → study fixture on a gallery with no graph
(append path, shifted probe) would pin the case below where the matcher
returns identity. Generate it the way upstream does: synthetic inputs only,
and keep the DLL itself out of the repository.

### Review the Python tools
`tools/capture_dataset_55b4.py` and `tools/gx_tls.py` were only read as
references for the protocol, not reviewed.

## Notes for whoever picks these up
- Milan code that looks wrong but matches the DLL: do not "fix" it, or the
  engine stops matching the DLL byte for byte. Checked on 2026-12-06 against
  `GoodixEngineAdapter.dll` 2.0.310.900 (the build the upstream fixtures
  use), with probes under Wine and a Ghidra decompile:
  - `template/codec.c` packs orientation -32768 as 0 (a 180° flip). So does
    native `templatePack`, for every value tested.
  - `enrollment/propagation.c` `propagate_lower` chains paths as
    `compose (route, path)`, not `compose (path, route)`. Native
    `FUN_1800411f0` uses the same order.
  - `feature/materialization.c` takes the vertical boundary class before
    rounding y; `codec.c` unpack takes it after. The native materializer
    (`FUN_180049b90`) and unpacker (`FUN_18003d6c0`) do the same.
  - `match/selection.c` `block_candidate` tests the raw
    `comparison_metrics[4]` and sums `adjusted_detail`. Native
    `FUN_180055a40` does the same.
  - For a template with no graph, `relations.c` returns identity as the
    reference relation. It is never stored: the matched feature is always
    in the retained evidence, and `study_append` overwrites the identity
    with the real transform. The output is byte-identical to the DLL's.
  - Also checked and left alone: the broken-pixel filter in
    `feature/extraction.c` checks only x, but refinement keeps y in the
    frame. A RETRY_CENTER rollback keeps relations the removed sample
    created; they stay valid, and that sample is never the reference.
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
