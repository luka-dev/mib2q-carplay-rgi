# UpMix vocal experiment checkpoint

The owner asked to preserve the current state on 2026-11-16 after reporting that
the current build sounded good. Further experiments must preserve its perceived
centre stability, attacks, front width, timbre and rear presentation. Classifier
scores and total channel energy alone do not establish an audible improvement.

## Source and listening baseline

This source checkpoint includes the SCENE refinements, float output and programme
gain path, and an optional single-graph vocal classifier with a frozen net-c
trunk. It also preserves the Sound processing preference across power cycles.
The experimental classifier is loaded explicitly; no new trained weights are
included in this commit. Dataset licensing remains unresolved.

The local `build/unprotected` libraries predate the single-graph port. Their
pre-commit copies, existing Java archives, shipped net-c blob and SHA-256 manifest
are preserved privately in `build/checkpoints/2026-11-16-listened-baseline/`.
The exact artifact heard by the owner has not been identified. A source commit
does not establish that these newer sources produced the listened build.
No package or installation is implied by this checkpoint.

## Evidence and current limits

The C26 single-graph candidate passes the worker/D3 validation gate, calibrated
C parity checks and the QNX/QEMU instruction benchmark. Its frozen wall/mix AUC
is 0.914/0.901, and its held-song AUC is 0.892 versus net c's 0.732. Raw rear and
LFE decisions remain bit-identical to the frozen C trunk; final rear PCM can
still change because centre extraction changes the front residual and guards.

The quality goal remains open. C26's selected readout worsens instrument
posterior in two genre groups. A finer global scale/bias search over scales
0.5–8 did not satisfy all original-window constraints. C8 can satisfy those
original windows, but its selected setting fails additional windows from the
same held-out songs. Those additional windows are not an independent song set.
Aggregate corpus attribution must be compared at matched vocal output, with
individual song losses reported alongside the total.

The calibrated candidate's first-phrase capture remains below net c in the
first 25 ms. A 10 ms vocal attack helps that metric; the default remains 30 ms
until instrumental false captures and perceptual stability have been checked.
Natural end-of-stream draining, native/upmixed stream timing, realtime timing,
physical CPU load and comparative listening remain unfinished.

## Next experiment

At the checkpoint, `scripts/run_tests.sh` and
`scripts/test_java_transports.sh` both completed with exit 0. The APAC capture
integration case was skipped because its fixture capture is unavailable. The
Sound processing persistence test passed all four stock Java variants.

`oracle_memory.py` compares equal-budget readout training from C26 with and
without instrument context from a disjoint preceding 12 seconds. The oracle
uses known nonvocal stems and is a research upper-bound probe, not deployable
song memory. Both arms receive deterministic paired mixtures and gains;
fingerprints are checked. Correct context, cold start and wrong-song context
are evaluated. The exporter rejects an oracle checkpoint rather than silently
omitting its context projection.

Private experiment logs and the working handoff are in
`build/upmix-ideas/finetune/`; trained weights remain under `build/`.

## Acceptance for further changes

Compare against the preserved baseline at matched loudness and known latency.
Check phrase starts and ends, instrumental attacks, rapid source changes,
centre image stability, front width, rear localisation and timbre. Analyse
attack/decay and short excerpts as well as long-term energy. Use the amplifier
model as electrical evidence, with its limits in
[Speaker Reference](SPEAKER_REFERENCE.md); listening and physical measurements
are separate evidence. Keep experimental readouts and attack values explicit
until both the measurements and listening support changing a default.
