# UpMix vocal experiment checkpoint

The owner asked to preserve the current state on 2026-11-16 after reporting that
the build currently installed in the car sounded good overall. He clarified that
its vocal problem remains and motivated this work; C26 has not been listened to
in the car. Further experiments must preserve the installed build's perceived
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
The listening reference is the currently installed car build. Its exact binary
hash has not been verified here; the saved local libraries must not be assumed
to be that installed artifact. A source commit
does not establish that these newer sources produced the listened build.
No package or installation is implied by this checkpoint.

## Evidence and current limits

The C26 single-graph candidate passes the worker/D3 validation gate, calibrated
C parity checks and the QNX/QEMU instruction benchmark. Historical sampled
wall/mix AUC was 0.914/0.901, and held-song AUC 0.892 versus net c's 0.732;
these precede the tie-rule correction described below. Raw rear and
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

## Checkpoint validation and completed memory pilot

At the checkpoint, `scripts/run_tests.sh` and
`scripts/test_java_transports.sh` both completed with exit 0. The APAC capture
integration case was skipped because its fixture capture is unavailable. The
Sound processing persistence test passed all four stock Java variants.

`oracle_memory.py` completed equal-budget readout training from C26 with and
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

## Speaker-aware continuation (2026-11-17)

The owner explicitly authorised improving the overall sound using the speaker
reference and Virtual Cabin, in addition to fixing vocals. The installed build
is the listening reference; proposed improvements can change its behaviour when
the combined measurements and listening support the change.

The transfer attack now has an independent posterior state from the semantic
band used by the section gate and Intense rear-floor confidence. Its default
remains 30 ms. Changing it no longer moves a whole section's latch or changes
rear-floor confidence merely by changing a transfer time constant. The new
regression test exercises different centre attacks with identical section and
semantic-band decisions, including mask clearing; it fails against the old code.
The additional state is 513 floats (2052 bytes) per scene instance. Audio-path
tests and the engine port checks passed during this continuation.

`speaker_attack_audit.py` evaluates 41 source-selected paired excerpts through
the existing conditional J525 electronic model, retaining its filters and
inter-circuit delays. It reports front, centre, rear doors, C-pillar effects and
sub circuits separately. It includes identical input gain, a common electronic
time origin and model metadata. These are sums of full-scale-normalised circuit mean squares, not watts or SPL: driver
sensitivity, cabin acoustics, live controls and listener-ear responses remain
outside this model. The excerpts supply at most one second of filter prehistory.

The audit shows why PCM centre capture alone cannot select the vocal attack:
10 ms increases that capture, while the model's front-zone 300–3000 Hz power
over the first 25 ms of the 18 vocal-onset probes changes by a median -0.105 dB and
as much as -0.932 dB relative to 30 ms. Instrument-probe centre changes are small
in this selected set, but it is not a complete false-capture or listening test.
The signal in these probes is the whole mixture; this does not isolate vocal-body
attenuation. These findings support evaluating the complete path before selecting
a faster setting.

An isolated ideal-mask experiment (`native_grid_ceiling.py`) on the same native
1024-point sine-window STFT found 26–35% less instrument transfer when native
vocal cells are untied from the old coarse half-even mapping, at equal vocal
capture. Both arms hold their decisions for two hops; both control-pair phases
were checked. This experiment excludes neural errors, smoothing, gates, guards
and the amplifier. It motivates a finer-output experiment, not an audible claim.

`native_vocal.py` compares coarse and native vocal heads on a common new ruler.
A C framing/mailbox probe verified the target window centres; a separate impulse
test verifies the corresponding sine windows. The native three-lane head starts
within 1e-6 of the old mapped logits on the PC, including the half-even boundary
bins. A paired CPU smoke verifies gradients, frozen trunk and identical audio
and gains. Both full arms completed 8000 steps with paired inputs and gains. Exact tie-correct
AUC on the common new ruler is 0.84776/0.85033 (coarse/native) for development
windows and 0.86582/0.86984 for extra windows of the same songs. AUC is the median
of per-window scores; it is not pooled ROC or a listening result. Its new-ruler scores must be compared
between its own two arms. Native weights require a future native C/export path;
they cannot be installed as the existing SCNSPLT1 model.

The previous paired memory pilot also completed. Exact tie-correct dev AUC is
0.89581 versus control 0.89295; extra-window AUC is 0.90201 versus 0.89960.
Wrong-song context gives 0.89421/0.90009. Ten logged input/gain fingerprints
match between arms. This one-seed privileged-context result does not establish
a production memory design or resolve every genre's tradeoff.

An independent review found that the old sampled AUC credited ties incorrectly.
`mask_net.score_auc` now uses the exact rank definition with half credit for ties,
without consuming the training RNG. A constant classifier scores 0.5; discrete
tie tests match an independent pairwise definition. Frozen checkpoints were
rescored, without retraining. Historical sampled AUC values are superseded where
an exact rescore exists; posterior and rendered PCM measurements are unaffected.

A diagnostic global native-head offset fitted on 57 songs preserves mean source
energy weighted vocal posterior on 29 other development songs while lowering
instrument posterior by 0.01190; on extra windows of those same 29 songs the
changes are -0.00111 vocal and -0.00927 instrument. This is a classifier proxy,
not actual vocal PCM transfer. Individual songs still lose vocal posterior,
and the tested affine readout grid does not satisfy all original genre
constraints. No new sound default or car installation follows from these results.

The actual C centre subsystem comparison subsequently matched source-attributed
C-vocal PCM transfer on 57 development songs and checked 29 others. The native
head reduced mean instrument capture by about 0.52% on the check songs, with a
paired exploratory interval including zero; frozen guitar-wall false capture
increased about 1.6%. The native head was not promoted. This isolated block
bypasses upstream rear subtraction and downstream guards, so it cannot establish
full-scene quality. True vocal and residual stems independently share captured
mixture controls; the validation does not fit a transfer from Y/M.

`transfer_vocal.py` now implements the next paired loss experiment with the same
native architecture in both arms. It uses coherent source Mid power and the
authority-limited C-transfer power curve, with exact 30/300 ms recurrence and
piecewise gradients. The control retains the original BCE. Seven small tests
passed with the actual C26 initialization, finite-difference gradients and C
operator parity. A paired RTX 5080 benchmark also passed; 100 steps took
9.38/10.52 seconds and about 3.74 GB. The loss omits section gate, trim, rears,
OLA cross-frame terms and amplifier/cabin, so its engineering weights are not
perceptual acceptance criteria. The full 8000-step pair completed with identical logged gained inputs and frozen
rear weights. At a matched mean C-vocal transfer fitted on 57 development songs,
29 check songs show about 17.9% less C-instrument energy and about 1.0% less
C-vocal transfer on average. Some songs lose more vocal transfer; the original
all-genre constraints still fail. Exact classification AUC decreases, showing
that classification and actual transfer are different objectives. No model was
promoted from this result.

An instrumented, serial-only `scene_engine_frame` replay now propagates supplied
vocal and non-vocal stems through captured mixture controls, including upstream
rear subtraction, anchor and centre/bleed paths. Independent original-C parity,
forced-bound and odd-chunk tests pass. Actual initialized Normal/Intense presets
are extracted from production C. The replay still omits streaming outer controls,
LFE, real amplifier state and cabin acoustics. Six source-selected check excerpts
through this frame replay and the conditional amplifier model show body-band
changes down to about -0.83 dB in active 100 ms blocks. These are electrical
circuit mean-square differences, not an audibility limit or ear-level SPL.

A subsequent paired continuation tests a zero-initialized 512-parameter local
phase residual in the same native vocal head. Both arms start from the completed
transfer-loss model, use identical seed, data, gains, loss and 8000-step budget,
and preserve frozen rear weights. CPU and GPU parity/gradient checks passed;
full training is active. Both readouts will be independently calibrated to the
same fixed BCE reference on the same fit songs before check-song evaluation.
This tests easier access to local features; it does not establish that the
previous head lacks that information. No production native-head exporter or C
implementation exists yet.

The local-phase pair subsequently completed. Its additional instrument reduction
was about 0.51% against the paired continuation at a common C-vocal fit point. The
original genre constraints still fail through the tested affine scale 64. A full
29-song conditional FRAME/amplifier panel finds local vocal-band changes that
broadband averages hide. These circuit measurements do not establish audibility
or fidelity in the car, and no native model has been promoted.

A bounded 2000-step paired objective experiment is now running from a common
fixed BCE initialization. It replaces the maximal-authority vocal target with
supplied-vocal operator preservation relative to a frozen training-only teacher.
Both arms use scale1/bias0 during training and evaluation; this experiment allows
no post-hoc mean-capture fitting. The teacher is an unheard research reference,
not a verified copy of the installed build. Actual per-channel waveform, body and
interference checks remain necessary before interpreting the outcome.

The 2000-step pair and all 29-song conditional panels have now completed. The
reference-operator candidate has mixed results: its held local proxy error is
higher, while per-circuit vocal waveform error after the conditional amplifier
is lower than the paired control. It also transfers less voice into C. Original
genre conditions and local body non-regression are not established, so this is
not a promoted sound default.

A separate same-posterior C-gain experiment verifies a static raw bank-matrix
intermediate-state overshoot of about 2.13 dB above the stronger endpoint. This
is not a measured cabin level or a cause established for the owner's complaint.
A linear alternative removes that static bound but reduces vocal body in the
conditional six-clip FRAME comparison. No production gain law changed. Actual
outer stream guard decisions need measurement before interpreting that tradeoff.
