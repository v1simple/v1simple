# Unattended behavior bench

`behavior-bench.sh` exercises the installed production firmware without flashing.
It operates the actual maintenance website in Chrome, reads the saved settings
independently, records the physical display, reboots, and repeats the observation.
The alert suite sends controlled BLE alerts, a final clear, and then stays
connected without further notifications to observe disappearance and a fresh alert.

The fixed bench needs USB, its admitted camera view, the existing built `v1replay`
host tool, an installed Google Chrome, and access to the DUT maintenance Wi-Fi.
The wrapper installs pinned Python dependencies before opening the device. Camera
and Bluetooth permissions must already be available. No button presses are needed
once that bench is set up. Run with the bench device and intended emulator in
range. On entering maintenance the runner requests a fresh unlisted path from
the website. Its HTTP 404 and the matching line on the selected USB device bind
the two transports before the bench changes settings.

Use the installed firmware's USB-reported git and image identities. Save private
evidence to an absolute path outside any Git checkout:

```sh
./behavior-bench.sh run --git <installed-git> --image <installed-image> \
  --out-dir <private-new-run-directory>
```

Select USB explicitly with `--port` if several devices are attached. The default
URL and Wi-Fi name are the standard maintenance defaults; `--base-url` and `--ssid`
override them. `--suite colors` or `--suite clearance` runs one half. `--headed`
makes the automated Chrome window visible. The complete run requires 12 GB free
before recording; colors require 7 GB and clearance requires 5 GB. Capture also stops before disk
space falls below 1 GB. Original movies are never deleted automatically.

`--suite profiles` exercises the shipping website's New, description Edit,
duplicate-name rejection from a naturally stale second page, reboot retention,
and Delete. It saves every complete original profile before creating one uniquely
named temporary profile. Cleanup deletes only an exact document owned by this run,
and refuses deletion if that profile acquired a slot reference or an external edit.
This suite uses 1 GB of free-space allowance and does not require a camera.

`--suite acceptance` combines profiles, colors, clearance, and five externally
recorded speaker cases: Ka speech, detector-zero announcement suppression, X speech,
speaker-zero silence, and audible recovery. Every speaker case starts on a fresh normal boot;
the camera independently checks the associated alert and its disappearance. The
existing default `all` continues to mean colors plus clearance.

`--suite audio` runs those same five speaker cases and their ten acoustic/optical
checks on their own. It reuses the same continuous camera, original-state journal,
fresh-boot sequence, and verified restoration as acceptance, without repeating
profiles, color previews, or the separate clearance suite. It requires 12 GB free
per cycle and the same candidate, microphone, and real-detector-off admission.

For audible phases, the bench uses the saved DUT voice volume up to a ceiling
of 50/100. A muted starting level holds the audio test. Aim the external
microphone at the speaker opening and keep it fixed for the silence controls.
Each audible phase prints its speech-to-background ratio and ambiguous words
as soon as the recording is measured. The detector-zero check looks for an
alert's band and frequency words in order, using the shipped voice assets.
One possible band, number or direction word leaves the measurement incomplete. A pass requires two camera-confirmed audible controls and the
ability to detect their recorded speech at half amplitude at multiple points
in the muted recording, including its loudest quarter-second. Where the
positive encounters use different bands, a probe from the shipped target
clips also checks that the target prefix can be detected in that background.
A recording that hides a probe is incomplete. The speaker-zero check retains
the quiet RMS limit. During audible encounters the grader separately checks
for an additional alert announcement after the verified phrase. It retains
other sound and its sample intervals in the report. If any off-phrase window
exceeds the noise limit, the grader places both words of a half-level speech
probe over each affected tail window and checks that the prefix remains detectable.
A frozen PCM interval long enough to conceal a shipped spoken word or an above-limit
sound cut off at the observation end prevents a pass. Possible speech
or inadequate sensitivity remains incomplete. The original WAV and per-word scores remain available.
Add `--regrade-detector-mute` to the offline `analyze` command to apply the
announcement check to a previously collected audio or K-volume capture.

`--suite k-volume` sends three fresh K 24.150 GHz alerts on one normal boot
and one detector connection. The replay sets detector volume to 4, then 0,
then 4 while the table is clear before each alert. V2 keeps its saved speaker
level capped at 50. The camera must see all three alerts appear and clear.
One microphone WAV must identify the full K phrase on the first and last
alerts and show that voice was suppressed on the middle alert. Both voiced
controls must be detectable against the middle recording's background.
The original WAV is `audio-k-volume/microphone/microphone.wav`. The
`audio-result.json` report identifies each measured interval. This recipe
requires 8 GB and the same candidate, microphone and real-detector-off
admission as `audio`.

`--suite warning` is a camera-only zero-detector-volume regression. It sends the
fixed nine-second K encounter after seven seconds of connected idle, clears it,
and holds the connection for 30 seconds
without further notifications. Four checks require stable idle controls, the
15-second warning deadline, repeated complete red `VOL 0` glyphs alternating with
blank phases at the 250 ms cadence, and the original placeholder returning after
the ten-second warning. It temporarily silences the speaker, restores all owned
settings, and never starts a microphone recorder. It requires 5 GB, a qualified
candidate, and `--real-v1-off`; `all` and `acceptance` keep their existing scope.

`--suite jbv1` operates the installed Android JBV1 app through the physical DUT
proxy and the controlled detector emulator. Select the tablet explicitly:

```sh
./behavior-bench.sh run --suite jbv1 \
  --android-serial <authorized-device-serial> --adb <adb-executable> \
  --git <installed-git> --image <installed-image> \
  --out-dir <private-new-run-directory>
```

ADB must already be authorized on the unlocked tablet. The core and timing recipes
admit the supported app version on its disconnected Main screen, with proxy
mode enabled and local OBD and AutoPush disabled on the DUT. They preserve app
preferences, use fresh semantic UI observations, and record exact app/Android
identities. Missing controls, a changed app version or an uncertain observation
cannot pass. The emulator hides its upstream advertisement after the DUT
subscribes. Independent physical Bluetooth-rune observations establish the
phone's connection to the DUT proxy: the core recipe observes attachment and
departure; the timing recipe requires the complete green rune throughout its
watch. Both use verified green/red icon settings owned by the restoration journal.

The core adapter admits exact app name/code pairs `2026.11.04/2026110400` and
`2026.11.30/2026113000`, and binds fresh screen metadata to the installed version.
For a trial of an extension on the newer pair, add `--jbv1-version 2026.11.30`.
The runner checks the installed version name and code before controlling the app.
Each extension grades its own observations, command readbacks and restoration.
Use one V1Simple DUT for replay. A second DUT can subscribe to the Mac detector
before it stops advertising, making it impossible to attribute its commands
to the selected DUT. Leave the physical Gen2 off during the replay.

Build and install the current [Android observer/control helper](../../tools/android-observer/README.md)
on the selected tablet. Both recipes default to its immediate hierarchy
backend and verify the installed APK against the local built file. An explicit
`--android-observer-apk-sha256` can pin a retained helper from another build host.
Both recipes explicitly use the helper's separate accessibility controller for
clicks; the core recipe also uses long-clicks for mode. The controller revalidates
the exact visible, enabled node and its supported action, then sends one action,
retaining Android's delivery
receipt. There is no gesture fallback or input retry. Navigation waits for a
fresh observed destination within the original action deadline. The generic
Android adapter also supports the standard `uiautomator` observation backend;
both JBV1 recipes require the observer backend for their explicit semantic control.
A missing or partial tree cannot establish an app-state pass.

The core `jbv1` recipe checks two distinct Ka frequencies, actual JBV1 app mute and
volume restoration with returned detector feedback, the complete detector mode
cycle with fresh readback and restoration, clear/reappearance, and app reconnect.
It also checks the fixed synthetic connector-voltage fixture: an observed
V1Screen with an explicitly empty voltage-widget text before the actual `0x62`
query, the complete `0x63` reply, and a fresh visible `13.8V` widget after that
reply in the same live upstream session. A missing node or a hidden cached value
cannot establish the empty baseline. This qualifies the emulated
detector's voltage information through the proxy and app; it does not measure a
physical detector or vehicle supply.

`--suite jbv1-settings` captures the actual General → V1 preference page,
changes **V1 priority enabled** and **V1 mute button action**, and checks the
changed values after a cold app restart. Its journal saves the original XML,
selected values, other observed row values, app/device identity and every input
intent before changing a preference. Cleanup restores only values owned by the
run, checks the complete captured rows after reopening the page and restarting
the app, then returns to disconnected Main. A changed identity, unknown current
value, incomplete dialog or unrelated preference change prevents verification.
This is selected preference coverage; it does not back up the app database or
unobserved settings. The recipe uses the helper's guarded switch click and explicit
checked-list touch, with independent app readback after each input. It uses the
same DUT recovery owner and needs 1 GB of free space; it starts no camera or
detector replay.

`--suite jbv1-programming` exercises detector-programming round trips on the
fixed Gen2 4.1038 fixture. It captures the complete six-byte settings response
and original model, opens **V1 Quick Change** through the configured hold on the
settings strip, and tests X-band, K-band and front Laser in order. Each case
records its intent before one immediate write and restores the complete original
model before the next case. Passing requires the exact `0x13` payload, a
subsequent actual `0x11` query and canonical `0x12` reply, and fresh independent
app status after a cold reconnect. Each case requires its own observed bit;
an unrelated unreadable image cannot establish or block that case. X and K use
their complete observed status text without image capture. Front Laser uses
complete native PNG glyphs and color, bracketed by
matching semantic observations; the label text alone does not identify its bit.
The current optical qualification covers the native 30×32 label with complete
12×19 F/L strokes at their shared observed pose. The inactive gray plateau and
its one-pixel antialias fringe are checked independently; other geometry remains
unknown. A clipped column cannot become a narrower accepted letter.
Missing, dimmed, mixed-color or ambiguous glyphs remain unknown. A native input
receipt alone cannot establish that JBV1 sent a programming command.

Original settings are restored through the same app control while the fixture
is still connected, followed by graceful source shutdown and an original saved
fixture-state check. Other bytes, region, sweeps, modes and volumes must stay
unchanged in the model; the six user bytes have independent wire readback.
Equipment recovery requires a fresh original six-byte reply and the original
main-screen version, generation, mode and profile context. If an original write
was delivered but its UI qualification failed, independent recovery can verify
the equipment without repeating input; the failed transaction stays incomplete.
The three-case aggregate still needs every case's write and UI proof.

The 2026.11.30 release set uses `--jbv1-quick-change-bands` to qualify X
and K on this screen. It qualifies front Laser through the full profile
editor's Save control in `jbv1-profiles`. Each route requires the actual
detector write, fresh readback and restoration.

The programming recipe requires the observed **Unknown** generated-profile
label and the settings-strip long-press policy **V1 Quick Change**. It uses a
separate explicit area-hold gesture because the strip advertises no accessibility
click or long-click action. The fresh source, positive app context, boot,
foreground and helper identity are checked before one ADB hold. Command
completion alone is not delivery proof: the actual Quick Change dialog must be
observed before any toggle. An unresolved programming journal blocks app
shutdown restoration from being reported as verified. Ordinary exceptions use
live compensation; resuming a killed programming process is not qualified.

Quick Change can update JBV1's generated `Unknown` profile bookkeeping. The
recipe restores the observed detector settings and profile label; it does not
back up or prove an unchanged app database or timestamps. It creates no named
profile and uses no factory-reset or sweep-programming control. This recipe
needs 1 GB, records original XML and command/readback evidence, and starts no
camera. It qualifies programming through the real app and physical proxy with
the controlled detector model, rather than physical RF behavior.

`--suite jbv1-profiles` tests a selected detector checkbox through the full profile
editor's **Save** route. Front Laser is the default. It is separate from the three-case Quick Change aggregate;
an accepted Quick Change input that sends no write cannot pass either recipe.
Supply `--detector-model <JSON>` explicitly, using a complete canonical detector
model or an owned recovery document's `original_model`. The selected model is
Gen2 4.1038, Advanced Logic, user bytes `7FFFFFFFFFFF`, with the original two
sweep slots. The runner admits its hash before hardware access, copies the
selected model into the run, and still requires actual pre-Connect state and
fresh independent settings replies to agree. There is no implicit saved model.

This route requires the preexisting generated `Unknown.G2` profile. It inventories
every Gen2 profile before Connect, excludes possible matching ties for both the
original and selected changed bodies, and reads the hidden **Current** sweep association
through an unsaved reveal/revert. Each Save needs a native receipt, the actual
complete settings write, a subsequent independent six-byte reply and the reopened
editor. It restores the complete original model and logical profile body, then
repeats the full inventory. Named rows and their timestamps must remain unchanged.
Generated-profile usage timestamps and selection history can change; this is
logical preservation with matching effects excluded for the unchanged catalog,
not a complete app-database backup. Unresolved ownership blocks verified app
shutdown. The suite uses the shared DUT lease and recovery journal, needs 1 GB,
and starts no camera. It does not qualify the main-screen Laser glyph or RF.

Select Ka Band with `--jbv1-profile-option ka-band`. It exercises the visible
**Ka** checkbox and the exact `7F→7B→7F` first-byte round trip while preserving
the other five bytes, mode, sweeps and catalog. The option is a single selection
for a `jbv1-profiles` run; `laser` retains the default check set and each
other admitted option requires its own write check. Other checkboxes and radio groups require their
own admitted input and preservation cases. This setting route adds no optical
Ka alert, detector-speaker or RF qualification.

Select Photo Verifier with `--jbv1-profile-option photo-verifier`. The suite
reads the original checkbox value, inverts it and restores that same original
value. Its inverted byte-3 bit-7 encoding produces the selected full-byte round
trip `7FFFFFFFFFFF→7FFFFF7FFFFF→7FFFFFFFFFFF`. The checkbox must be fully
visible and captioned **Photo Verifier**; all other bytes, mode, sweeps and
logical catalog preservation remain required. This qualifies programming only;
Photo alert handling and filtering need their own observations.

Select MRCT with `--jbv1-profile-option mrct`. Its visible, captioned **MRCT**
checkbox uses inverted byte-2 bit-7 encoding. The suite observes the original
value, inverts it and restores it through the same Save and cold-read route:
`7FFFFFFFFFFF→7FFF7FFFFFFF→7FFFFFFFFFFF` for the selected original model.
The distinct `jbv1_profile_mrct_write` check requires complete six-byte replies,
unchanged mode and sweep association, and the same catalog preservation.
This programming route adds no MRCT alert or filtering-effect qualification.

Select Ka Priority with `--jbv1-profile-option ka-priority`. This route requires
the blank native **Ka Priority** CheckBox by its exact resource ID, role and
actual checked state, plus observer helper 1.14. Its Save uses the explicit
`checked_context` mode: that one blank CheckBox and four positive name, Gen2,
USA and mode anchors must pass both native cache refreshes. The suite inverts
the observed original value and restores it; inverted byte-1 bit-4 encoding
produces `7FFFFFFFFFFF→7FEFFFFFFFFF→7FFFFFFFFFFF` for the selected model.
Complete six-byte readback, unchanged mode/sweeps and logical catalog return
remain required. This is a programming qualification, with no claim about
which alert wins a physical or app priority decision.

Select `--jbv1-profile-option rear-laser` or `fast-laser-detection` for the
corresponding blank native CheckBox. Both use the same helper 1.14 checked
context: one selected checked widget and four positive name/Gen2/USA/mode
anchors. The suite reads the original value, inverts it, then restores it.
Rear Laser is direct byte-1 bit-2 (`7FFFFFFFFFFF→7FFBFFFFFFFF→7FFFFFFFFFFF`
for the selected original); Fast Laser Detection is direct byte-1 bit-5
(`7FFFFFFFFFFF→7FDFFFFFFFFF→7FFFFFFFFFFF`). All six bytes, mode, sweeps,
original logical body and named catalog must return through the existing Save
and cold-read route. Rear Laser controls the rear sensor when Laser is enabled;
these programming cases add no physical sensor or detection-speed qualification.

Select `--jbv1-profile-option startup-sequence` for the blank native Startup
Sequence CheckBox. It uses the same helper 1.14 checked context and existing
Save/cold-read route, with direct byte-2 bit-0 encoding:
`7FFFFFFFFFFF→7FFFFEFFFFFF→7FFFFFFFFFFF` for the selected original. The
observed original value is inverted and restored; all six bytes, mode, sweeps
and logical catalog preservation remain required. The selected widget and all
four positive name/Gen2/USA/mode anchors must be visible together. This route
uses semantic ACTION_CLICK with the widget's actual nonempty bounds inside
the admitted root; it adds no scrolling or minimum-height rule. It qualifies
programming/readback only, not a physical detector startup or self-test sequence.

Select `--jbv1-profile-option resting-display`, `bsm-plus`, or `k-verifier` for
the corresponding native CheckBox. Each route reads the actual original state,
changes only its assigned bit (Resting Display byte 2 bit 1, inverse BSM+ byte 2
bit 2, or K Verifier byte 1 bit 1), and restores it through Save and cold full
six-byte readback. Logical profile reads retain offscreen values and their
actual visibility. Before changing the generated option, helper 1.15 may issue
one semantic SHOW_ON_SCREEN layout action; its fresh readback must show the
selected widget with every checkbox state unchanged. The value click and Save
still require visible controls and the existing name/Gen2/USA/mode context.
These cases qualify stored programming and preservation, without claiming
physical display, filtering, or radar behavior.

Select `--jbv1-profile-option ka-sensitivity`, `k-sensitivity`, or
`x-sensitivity` for the native Full/Original/Relaxed radio group. The suite
reads the selected starting value, saves each of the other two values, and
restores the starting value. Each Save requires an independent complete six-byte
reply and a cold editor read. The exact selected radio ID and caption distinguish
the repeated labels across bands; name, Gen2, USA and mode remain visible Save
guards. Reserved encodings and unknown values refuse input. This qualifies the
stored sensitivity setting and preservation, without an RF sensitivity claim.

`--suite jbv1-quiet-handoff` checks one local/phone/local volume-ownership
sequence through the shared Runner. Supply `--detector-model <JSON>` explicitly:
Gen2 4.1038, Advanced Logic, user bytes `7FFFFFFFFFFF`, two sweep slots and
current/saved volume pairs `4/0`. The raw caller input and canonical selected
model are hash-bound and copied into the run; there is no implicit fixture file
or device identity. This bounded route supports JBV1 `2026.11.04`.

With proxy enabled and OBD/AutoPush disabled in the saved baseline, it temporarily
enables a one-second local fade to volume `1`. A real JBV1 slider selects current
volume `6` without saving it. Actual command/model and returned-display history
must show that local policy preserves the phone choice while attached, then uses
`6` as its fresh restoration value across two later local fade/clear episodes
after one verified app stop. It rejects transient unrelated state changes and
stale volume `4` even when a later matching value would hide them. One owned
compensating slider returns the original current volume before the source stops.
The complete original model and saved values are checked again in the final
native drain and persisted state; saved-volume coverage is model-only on this
route. App, screen timeout and DUT configuration restoration use the existing
independent owners. An unresolved source model blocks verified app shutdown.

This suite requires 1 GB, collects no camera or microphone recording, and makes
no RF, physical speaker, phone speech, HCI identity or latency claim. Its four
required checks cover the ownership sequence, full-model restoration, source
lifecycle and disconnected Android Main return.

Three additional explicit-model suites use the same DUT lease, Android helper,
recorders and independent recovery owners. Each requires `--detector-model`
with the admitted Gen2 4.1038, Advanced Logic, `7FFFFFFFFFFF`, two-slot and
current/saved `4/0` controlled fixture. The raw input and canonical model are
copied and hash-bound within the run. No private fixture path or device serial
is supplied by a recipe. Select the Android device and expected helper APK with
the ordinary arguments.

- `--suite jbv1-background` sends Home once during the original Ka warning,
  positively observes the selected Launcher with the same app process, delivers
  clear and a different Ka frequency while backgrounded, then explicitly brings
  V1Screen forward. It requires the fresh current warning and unchanged complete
  model. Every retained camera exposure from Home through the fresh return is
  graded for the physical proxy indicator, with source-frame count and gaps.
  This is observed indicator continuity at capture cadence; it is not HCI or a
  guarantee about events between exposures. The current navigation contract
  expects `com.zui.launcher/.drawer.DrawerLauncher`; another launcher needs its
  own explicit admission rather than accepting arbitrary foreign foregrounds.
- `--suite jbv1-alerts` presents settled X, K and Laser phases with clear states,
  independent native app observations, source settings queries and final model
  return. Physical X/K primary content and the proxy indicator are graded.
  Physical Laser primary content remains explicitly unqualified. Intentional
  app presentation and hidden/retained alert rows use the declared native
  reader contract; missing data cannot become an invented clear state. This
  recipe requires a fresh visible priority alert and an unmuted physical X/K
  primary. Existing policies such as Silent Ride can legitimately suppress that
  primary or send ESP mute, leaving the suite INCOMPLETE. This recipe does not
  qualify policy muting or establish all-band compatibility.
  On JBV1 2026.11.30 the release runner also selects two explicit configurations.
  With `--jbv1-alert-policy installed`, the tablet's X, K and Laser Silent Ride
  switches must be enabled. The test looks for the matching native alert row,
  its Silent Ride label at zero speed and the detector's mute response.
  With `--jbv1-alert-policy unmuted`, the runner records the original switches,
  temporarily disables those three, and checks the visible priority alerts.
  Both configurations use the same 24.075 GHz K alert. A location lockout
  on that frequency makes the K policy check inconclusive.
  A cold app restart and native settings readback verify the original values
  when the equipment is returned.
- `--suite jbv1-live-interruption` stops the app once during a confirmed live
  Ka warning. It brackets a stopped-process observation window and grades
  every retained physical DUT-warning exposure in that window. Clear and a
  new Ka warning must be delivered while the app remains stopped at the
  recorded process boundaries. One owned cold relaunch and explicit reconnect
  must expose the new frequency; an observed stale old frequency remains a
  failure even if a later correct capture appears. Boot, complete model and
  source generation remain fixed. Process observations are bounded samples,
  not a continuous operating-system process trace.

Two further recipes are staged candidates pending native qualification of their
exact source, helper, app and firmware tuple. They use the same explicit two-slot
model admission and 12 GB camera reservation:

- `--suite jbv1-dut-reset` performs one journaled native USB reset on the existing
  owned serial handle while the upstream source stays running. It requires one
  fresh USB-reset BOOT/readiness sequence, one upstream retirement/rejoin,
  unchanged complete detector model and persistent DUT settings/profiles, one
  owned app reconnect and fresh warning, and complete settled warning windows
  before and after the reset. It does not claim power-loss equivalence,
  uninterrupted warning visibility through boot, or reset latency.
- `--suite jbv1-multiple-alerts` presents two Ka identities, changes literal row
  order, transfers source priority, removes one identity and clears. It requires
  complete accepted table/display bundles and fresh native counter/active-primary
  observations. Every original exposure in each settled window must independently
  show the expected physical primary, secondary cards and proxy rune. App ranking
  is observed; matching the source priority is not imposed on the app. This does
  not qualify track IDs, ranking preferences, short-alert timing, RF or audio.

The explicit `--suite jbv1-dark-display` recipe uses that same two-slot model,
12 GB camera reservation, and existing Runner:

```sh
./behavior-bench.sh run --suite jbv1-dark-display \
  --git <installed-firmware-git> --image <installed-image> \
  --android-serial <selected-device> --android-observation observer \
  --android-observer-apk-sha256 <installed-helper-sha256> \
  --detector-model <absolute-controlled-model.json> \
  --out-dir <absolute-new-private-run-directory>
```

It requires the supported JBV1 `2026.11.04` / `2026110400` package and the current
observer-backed tablet contract, saved proxy on with OBD/AutoPush off, existing
quiet policies off, and a fresh native **V1 display mode: NO ACTION** value.
It preserves the complete visible display-policy rows; partial and unseen rows
remain explicitly unobserved. No app preference is changed to prepare the case.
During one continuous eligible Ka warning it opens the actual display popup,
sends detector-display OFF (`0x32`), observes fresh returned display-power bit
`0x08` clear, then sends ON (`0x33`) and observes that bit set. The ON route first
observes the old popup expire to actual Main, opens one fresh popup, and acts
within the original response deadline. A uniquely authenticated native refusal
that proves zero input may admit one fresh ON controller request; an attempted
or uncertain input is terminal and cannot be repeated.

App state is independently decoded from XML/PNG/XML brackets against all seven
competing display drawables extracted from the exact owned installed APK. The
run privately retains the pulled APK, its remote and local hashes, package tuple,
asset hashes and extraction receipt. Unknown, partial, decorated or ambiguous
pixels stay INCOMPLETE; source commands and returned bits never fill a UI value.
No proprietary reference raster is included in the repository.

Every original camera exposure from the settled pre-OFF warning through settled
post-ON warning, including both controls and popup expiry, must show the complete
Ka warning and green proxy indicator. Decoder jobs are bounded to at most 300
original exposures; their frame identities and clocks must exactly cover the
selected interval without omissions, duplicates or retiming. This verifies the
intentional V1Simple behavior: detector-display power can be off while V1Simple
continues showing the warning. It does not require DUT blanking or establish RF,
audio, HCI, events between exposures or panel-only latency.

The five required checks cover actual command/feedback, independent current app
drawables, continued physical warning plus indicator, complete source/settings
return and Android restoration. A failure first closes qualification, positively
stops the owned app, and may use one durable recovery-only source toggle to
restore a freshly proven OFF state. Such compensation cannot qualify app ON.
Unresolved source, process, transient power or preference ownership blocks the
default app stop; Android timeout and DUT recovery still run independently.

These camera suites reserve 12 GB per cycle. Background and live interruption
change no app preferences; broader alerts temporarily use journaled display and
persistence settings and restore them through the existing DUT owner. Their app
stop guards refuse an unresolved source model, and Android timeout and DUT
recovery remain independent. Startup or controller uncertainty never triggers
an automatic repeat input. Each result must name the actual app, Android,
helper, firmware image and modeled detector tuple. The cases do not establish
real-detector/RF behavior, phone speech, GPS/OBD, or a general version-support
promise. `--cycles N` repeats complete independent, restored suite runs; it is
repeat-cycle coverage rather than a sustained continuously attached endurance
measurement.

The programming, profile and sweep fixtures finish their short authored clear timeline,
then continue requested empty alert-table and idle display traffic. These hold
packets have no authored stimulus tag and keep the normal no-alert stream alive.
Recipes that explicitly select silence after completion retain that silence.

`--suite jbv1-sweeps` enables Custom Frequencies through one owned Quick Change
input, requires its exact `0x13` settings write and fresh `0x19`/`0x20` section
and `0x16`/`0x17` sweep exchanges, then reads the actual **Current Sweeps** table.
The configured double-tap on the settings strip opens this table using one
natively validated double-tap. If its controller proves a layout rejection sent
zero touch events, the recipe may capture the complete context again and make
one new admission attempt within the original deadline. Any attempted or
uncertain touch is terminal; the recipe permits at most one actual double-tap.
All fixture sweep indices and integer MHz edges
must agree with the returned data. A cached table opened without those fresh
exchanges cannot pass. The recipe restores the original six settings bytes
through the app and verifies a fresh complete readback before stopping the
detector source. It does not write sweep definitions or qualify the CF indicator.

Reading sweeps can persist JBV1's generated `Unknown.G2` sweep set. This recipe
requires that row to be absent initially, records the complete visible original
catalog, and owns only a newly generated row whose body matches the original
wire definitions. Offline cleanup rechecks that body, its timestamps and every
other observed row before opening Delete. A native confirmation guard binds the
exact generated name and buttons before one OK input. Fresh catalog reads,
including after a cold restart, must match the original before restoration can
pass. Changed, missing or uncertain ownership prevents deletion and verified
restoration. This is observed-catalog preservation, not a complete app-database
backup. The recipe needs 1 GB and starts no camera.

`--suite jbv1-sweep-writes` tests a separate six-slot programming case through
the installed app and physical proxy. Supply `--detector-model <JSON>` explicitly.
It accepts a complete canonical model or an owned document's `original_model`,
requires Gen2 4.1038, Advanced Logic and user bytes `7FFFFFFFFFFF`, and refuses
two-slot models without padding them. The six slots must be K 24050–24150 MHz,
Ka 34100–34200 MHz, followed by four explicit zero/zero inactive slots. All four
current and saved volume fields must be declared and remain unchanged. There is
no default model or implicit conversion from an earlier fixture. The CLI admits
the input hash before opening a device; immutable input and canonical model
copies bind final evidence and recovery.

The recipe inventories all named sweep bodies and catalog metadata before
Connect, requires no preexisting `Unknown.G2`, and excludes matching ties for
both the original and target bodies. It enables CF through an independently
verified settings transaction, changes only the second row's upper edge from
34.200 to 34.300 GHz using native editable-field input, then presses the actual
Save control once. The write check requires every actual `0x15` definition in
order, final-only commit, an accepted `0x21=0`, and a later independent `0x16`
with all six exact `0x17` replies and fresh Current Sweeps UI. The selected
installed SDK sets reserved index bit `0x80`; this raw sender variant is explicit,
while historical zero-flag protocol fixtures retain their default meaning.

Restoration performs a separate original-table Save/readback and CF-off
transaction, verifies the complete original model through graceful source
shutdown, and removes only the run's owned generated row. Fresh named-body and
catalog reads must match the originals. Eight checks separately cover the
snapshot, CF setup, target write, original-table restoration, CF restoration,
source lifecycle, cache cleanup and Android return. Failed qualification is
retained through compensation; uncertain ownership blocks deletion and verified
app shutdown. This suite needs 1 GB and starts no camera. It does not qualify RF,
real-detector sweep calibration, panel rendering, or a complete app-database
backup. Automatic process-crash compensation is not inferred from a journal.

`--suite jbv1-controls` adds the complete current-volume ranges to the core
round trip. It exercises all ten detector main-volume values and all ten
detector muted-volume values through the real JBV1 sliders, then all sixteen
app/system alert-volume values. Each detector step requires the actual paired
`0x39` command, returned `0x31` volume feedback, and fresh app readback. App-volume
steps close and reopen the dialog and require the detector volumes and mute
state to stay unchanged. Separate journals restore the original detector and
app values before disconnecting. Saved detector volumes are checked against the
emulator's model; the recipe does not claim a fresh final saved-volume wire query
when JBV1 does not send one.

The controls recipe also includes the separate detector soft-mute case, available
alone with `--suite jbv1-soft-mute`. One guarded touch on JBV1's alert mute popup
must produce actual `0x34`, returned muted feedback, and a fresh visible user-mute
memo. The source then clears the held Ka alert and introduces a new eligible Ka
frequency. JBV1 must send actual `0x35`, followed by returned unmuted feedback and
fresh new-alert UI with the mute memo cleared. This exercises the clear/new-alert
policy with the popup configured for **Mute until new**. It does not establish a
manual undo gesture or every other mute policy. Original camera exposures check
normal, muted, and recovered displays over three settled 1.2-second windows,
including the green proxy-connection rune in every readable frame.

Soft-mute recovery may reset the controlled emulator's owned mute state after a
failed policy case. That once-only reset has a separate durable receipt and is
excluded from qualification: recovery, including any app command it provokes,
cannot turn the failed case into a pass. Unknown state, changed model ownership,
or an uncertain earlier reset prevents another reset. The controls and soft-mute
recipes require 16 GB and 12 GB of free space respectively, and use the same
Android identity, camera, DUT admission and restoration as the core recipe.

The core and timing recipes use the existing camera, DUT/radio leases and restoration
journal. Private evidence includes original Android XML, command and notification
records, physical camera pixels and cleanup receipts. Android restoration
returns the admitted disconnected Main screen without clearing app data. The
settings recipe supplies its separate owned-field recovery before changing
preferences. The DUT's owned display/persistence settings and original profile bytes
are checked after restoration.

The physical reader checks the complete MUTED badge and gray band/arrow shapes
separately from the app's mute label and detector volume feedback. Its templates
come from the shipping font and display geometry; expected values enter only
after pixel reading. Partial glyphs and uncertain mute presentation cannot pass.

The core recipe grades long, controlled states. Select the separate passive case
with `--suite jbv1-timing`, using the same Android, DUT identity and private output
arguments. It reuses the same preserving lifecycle, camera and verified cleanup.
After two actual seconds of clear Android observations, the runner advances the
held prefix once. The source then sends a fixed train of three nominal 500 ms Ka
alerts at 34.700, 34.750 and 34.800 GHz, with one-second clears between alerts and
at least two seconds of final clear coverage. Observed matches never advance or
extend a pulse. The result distinguishes fixed-train completion from completion
of the authored long holds.

The timing case requests a passive Android resource-query observation every
50 ms during a bounded watch. It explicitly selects the versioned set of 13 IDs
consumed by the app-field reader. Each complete observation records all query
return counts, including zero, and the original XML for every returned match
with its actual visibility and root/window identity. Missing queries cannot
establish a state. Queries select resource names, never expected text or values;
the helper's default full-hierarchy path remains separate.

Android timing "clear" requires a positively captured primary idle mode/status
label, the supported app/version metadata, complete query receipts, and one
captured priority-frequency widget with empty text. A missing widget or a
zero-result query cannot supply that empty text. Positive priority frequency,
band, counter or secondary-status fields prevent the idle classification.
The independent primary-idle observation retains the overall alert and table
fields, including any visible table rows; it does not assert that every table
or hidden widget is absent. The camera independently checks visible alert
disappearance against its original idle reference.

The watch records actual read bounds, intervals and explicit errors; requested
cadence is not assumed to be achieved. Pre/post clock probes retain full host
request/return brackets and
the Android boottime value's 10 ms quantization. A consistent pre/post bridge
bounds the mapping under a recorded equal-rate clock assumption, without
extrapolation or a half-round-trip assumption. Its uncertainty remains part of
every Android onset interval.

The independent camera reader examines every original exposure across the
watch, including transitions and the physical green proxy rune. Pixel and
hierarchy readers do not receive expected content. All reads, errors, source
frames and unconfirmed optical groups remain retained; values are never filled
forward and a settling crop cannot hide a short alert. Reports show the observed
identity/clear order, missing or uncertain observations, actual source request
and notification-acceptance durations, sampling gaps and conservative onset
intervals. Three pulses do not establish a latency percentile or a general loss
rate. Host notification acceptance is not an on-air or DUT receipt timestamp;
Android hierarchy visibility is not rendered-pixel or scanout timing.

Reports apply no product latency deadline and cannot establish absence of events
between Android reads. Coverage does not qualify JBV1 speech, GPS/OBD inputs,
all app policies or bands, or physical-detector settings behavior. Both recipes
use the DUT's BLE proxy with the Mac supplying controlled detector packets.
A camera-only `analyze` command cannot requalify the app, command and cleanup
portions of a JBV1 run; its original
complete result remains authoritative. The existing `all` selection keeps its
previous meaning.

The Android adapter and JBV1 evidence regression tests run in `ci-test.sh`.
The device recipe records the exact installed app, helper, Android and DUT
identities alongside its actual-app, protocol, camera and restoration results.

A fade exposure can remain unreadable between a complete glyph and blank.
Only then, the analyzer inspects every retained native frame in a bounded
neighborhood. Opposite complete endpoints must be within 50 ms, with intact
controls, consecutive source frames, and no visible added content or reversal
outside the existing noise bounds. A threshold crossing at a fringe already
visible in a complete warning can remain optical noise within those same bounds;
coherent changes of color remain rejected.
Intermediate fading subsets remain marked unreadable, with a separate transition
receipt; the cadence calculation uses the endpoint interval. This does not prove
individual strokes below visibility. Wrong stable text, persistent partials,
missing frames and uncertain transitions cannot pass.

For audio, acceptance, or warning, retain the qualified firmware, ELF, and their `identity.json`
manifest together. The manifest must name the exact full commit, successful CI
result and exit code, image identity, and SHA-256 of its files. The repository's
existing exact-commit CI marker must match. The runner checks the application
descriptor against the ELF and independently pins the USB-reported installed
identity. It records the current host tools, dependencies, and executable hashes
separately; modified host tools are not represented as CI-qualified firmware.

```sh
./behavior-bench.sh run --suite acceptance --cycles 2 \
  --git <qualified-commit> --image <installed-image> \
  --firmware <private-retained-candidate>/firmware.bin \
  --microphone <named-microphone-input> --real-v1-off \
  --out-dir <private-new-campaign-directory>
```

The real detector must remain off throughout emulator testing, and the named
microphone must hear the DUT speaker. Acceptance reserves 24 GB per requested
cycle. Each cycle restores and rechecks the original configuration before the
next begins. A failure or incomplete cycle stops the campaign; no partly completed
mutation phase is retried. Both bench commands acquire the same DUT lease before
device work and before any radio lease. It covers serial reopen gaps and all
cycles, preventing a raw upload or another preserving run between phases.

Audio capture uses the native macOS recorder with microphone permission already
granted. It retains each source buffer's timestamp and sample count, the local
WAV, and the capture-clock mapping. Missing samples, writer backpressure, early
exit, or incomplete observation coverage stop qualification. Acoustic checks
compare the shipped phrase and individual words, reject competing words or extra
speech, and account for measured clock uncertainty and analysis resolution.
Phrase identity, first-word onset and completion are separate results. When
an unexplained sound occurs entirely after one uniquely identified and aligned
phrase, the acoustic encounter stays incomplete. The camera can still grade the
first-word interval. The encounter cannot serve as a positive mute control.
For a live encounter, the whole first-word interval must follow host acceptance of
the live table and precede host acceptance of its clear. An interval entirely
after clear fails onset even when every word is correct; a boundary-straddling
interval is incomplete. A phrase already started may finish within the retained
connected quiet tail; this observation allowance never permits a late start.
These anchors describe host acceptance and captured sound, not DUT receipt.
Silence needs visible live alerts and audible controls before and after it; an
unavailable or digitally flat microphone cannot pass a silence case.
Silence grades every fully recorded 20 ms RMS-energy window at a one-sample hop
against the existing microphone-baseline/audible-control limit. Any over-limit
window is significant; overlapping windows form one event with exact source
sample and peak-energy witnesses. This catches a short burst independently of
the former 50 ms diagnostic grid. It is an acoustic test criterion, not an
absolute sound-pressure or human-audibility threshold.

The colors suite checks two different custom frequency colors, band-color mode,
all six primary and secondary meter colors, independent Save readback, and
retention across reboots. Each palette requires a state-changing browser Save
with its own receipt. If the first palette already matches the saved settings,
the suite runs it last. The clearance suite tests zero- and three-second
persistence, secondary-card expiry, a primary clear followed by connected silence,
and a fresh alert on the same BLE connection. Pixel observations require visible
control regions and distinct frames; a black screen or missing evidence cannot
pass as successful disappearance. The declared timing allowance is an optical
observation budget, not a measured device-receipt latency guarantee.

Clearance checks cover the frequency, arrows, main meter and secondary cards.
The counter and status strip provide visibility controls. The silence test first
retires both protocol owners: the detailed alert table and the separate display
packet. A table-clear packet alone does not mean the detector's display is idle.

Before changing any setting, the runner saves the configuration and USB profiles
and durably records each intended change. Cleanup restores only those owned
fields, then reboots and compares settings and profiles against the original
snapshot. New runs also require the complete USB profile export to match its
original SHA-256 digest. Recovery records from earlier runs retain their
original content comparison. A conflicting external edit prevents an overwrite. There are no
factory resets, complete-backup imports, credential changes, or detector Apply
operations. Evidence contains private settings and is created with private file
permissions.

Slot writes wait for a successful read of the assigned profile while a background
SD backup is busy. Only reads are polled; the mutation still has one attempt.
Restoration runs after the recorder stops and before video verification, so media
processing cannot delay returning the DUT to its original configuration.

`result.json` reports `PASS`, `FAIL`, or `INCOMPLETE`. A pass requires every selected
check plus verified restoration. A contradicted behavior remains a failure even
if cleanup also fails. Collection problems and ambiguous writes are incomplete;
they do not establish a firmware defect. The runner never repeats an uncertain
browser Save. USB logs, browser evidence, camera originals, timing, pixel readings,
and restoration differences remain available for inspection.

After a killed host process or unplugged device, reconnect the same device and run:

```sh
./behavior-bench.sh restore --out-dir <existing-private-run-directory>
```

This uses the durable recovery record and rechecks the saved firmware and USB
identity and saved connection settings. It does not rerun the test.
For a campaign, the same command targets only its recorded interrupted cycle.
`restoration-result.json` reports recovery only; it never replaces the qualification
verdict in `result.json`. To reread a complete capture without hardware:

```sh
./behavior-bench.sh analyze --out-dir <existing-private-run-directory>
```

The report names its required cases and its exercised scope. Missing physical
touch/BOOT actuation, controlled supply faults, real-detector Apply, and physical
ALP/GPS/OBD fixtures remain explicitly unexercised; they cannot become a full
hardware pass. Real-detector Apply is separate from this real-detector-off
campaign. The acoustic checks use recorded sound against the shipped source clips;
camera-only suites do not claim audio coverage. Offline `analyze` rereads individual
display-only suites and does not replace the original qualification verdict. It
also reads complete `audio` and `k-volume` captures, including older captures
whose exact ordered phase inventory identifies a supported recipe. Audio
reanalysis requires a new private destination separate from the source:

```sh
./behavior-bench.sh analyze --out-dir <absolute-retained-audio-directory> \
  --analysis-dir <absolute-new-private-analysis-directory>
```

The CLI prints each speaker/screen result. `audio-result.json` joins the recorded
image/boot, phase bundle hashes, replay source, WAV and sample ranges, camera
evidence and original configuration-restoration receipt. For a single-session
K-volume capture, the per-encounter reports identify the accepted volume
packet and the original camera frames for idle, K, and clear. The audible
controls also identify frames showing K during the spoken phrase.

For the five-case audio recipe and older per-boot K-volume recordings, each
`audio-<phase>/onset.json` retains the requested stimulus, exact accepted first
bundle, decoded native exposures, and preceding/first-readable witnesses for
band, band plus frequency, and complete primary content including direction and
counter. Pixel readers receive only registered pixels. The first-450-ms search
is an analysis bound, not a product latency limit: a response beyond it has
incomplete onset evidence. A missing decisive exposure widens the bracket and
withdraws timing precision. A response already readable before the request
cannot establish a response to that request. These are exposure-start brackets;
the retained source rows preserve exposure duration and exact video PTS.
`audio-<phase>/clear.json` bounds the last visibly live exposure and first of
three fully clear exposures against the accepted terminal idle display.
Native camera observations also bracket the first-word clock interval and
require the correct primary content to remain visibly live throughout it.
The preceding/first-readable and last-live/first-clear exposures are also saved
as lossless original-frame PNGs under each phase's `witnesses/` directory.
Their paths, sizes and hashes accompany the corresponding source frame and PTS
in the onset/clear reports; they are written only after exact native decoding
has succeeded.
Acoustic results retain word-identity competitors,
abnormal gaps, duplicate speech, source samples, first-word clock bounds and
separate finish grading. PASS, FAIL and INCOMPLETE map to exit statuses 0, 1 and 2.
The analysis leaves the original qualification intact and makes no new device
restoration claim. Aggregate acceptance/profile runs and campaigns remain
unsupported for offline reanalysis.
The separate warning suite supports offline `analyze` with its original declared
timing allowance and verified camera/transport evidence.
Keep release decisions tied to the exact firmware identity and the existing full
CI/release checks; a host-tool test does not qualify a different installed image.

Host regression checks (no DUT):

```sh
"$(./scripts/bench_python.sh --visual)" -m unittest discover -s scripts -p 'test_behavior_*.py'
BEHAVIOR_BROWSER_LIVE_TESTS=1 "$(./scripts/bench_python.sh --browser)" \
  -m unittest discover -s scripts -p 'test_behavior_*.py'
```

The second command also uses an existing built web interface and Chrome against a
local test server. It exercises real Display and profile storage interactions,
including ignored writes, failed initial reads, baseline drift, stale-name
collisions, and a lost response after a committed write.

The warning cadence check reads every retained native camera frame in the active
window. It verifies consecutive source identities and timestamps, measures each
visible/blank edge as an interval, and requires a complete `VOL 0` witness in
every visible phase. Presence alone does not prove text. Same-direction edges
measure the full cycle, retaining the 10 ms aggregate half-cycle allowance while
allowing at most 50 ms of optical rise/fall asymmetry per phase. Missing frames,
extra phases and rapid flashing cannot pass by aliasing the text sample grid.

### Saved-state recovery in the web UI

`ColorsPage.svelte` retains the submitted draft through Save or Reset and its
readback. A lost write response triggers a read, never a repeated write. If that
read fails, Save, Reset and Preview wait for **Reload saved display settings**.
The editor stays mounted: later input remains a draft, while unchanged fields
take the device's current values. Reset leaves brightness and the separately
saved Quiet screen setting alone; preview expiration remains firmware-owned.

`routes/autopush/+page.svelte` distinguishes saved slots, a submitted slot, and
the baseline of any later editor. It closes an unchanged submitted editor only
after authoritative readback. While slot readback is unresolved, existing drafts
can be edited or cancelled, but new Edit, Save, default selection and Apply wait
for **Reload saved slots**. A draft opened before an earlier ACK is reconciled
against its own baseline, so a name-only edit cannot restore obsolete persistence
or override fields. Lost default-selection responses use the same read recovery.

The actual-component regressions in `routes/colors/readback.test.js` and
`routes/autopush/readback.test.js` cover healthy, failed and delayed reads,
accepted and lost replies, cancel/reopen, later drafts and different slots. They
substitute HTTP responses and assert subsequent write payloads; production
storage, reboot retention and visible pixels remain the device bench's checks.

Saved Wi-Fi network edits display the current priority until the user chooses
a value. Omitting priority preserves a configured slot's current order, or
appends an empty slot after the existing priorities. If the range is full,
choose an explicit priority or reorder before adding. Indexed edits and scan
saves carry the SSID that occupied the slot when opened, so a later replacement
cannot receive the stale write.

Profile Edit carries the revision of the saved profile opened by the editor.
The store checks it under the lock used to save. If the profile changed or was
deleted, the page keeps the draft and requires an explicit review of the saved
profile before editing it again. A lost Edit reply also requires review.

An uncertain profile Delete refreshes the saved catalog before releasing its
mutation controls. An unavailable catalog leaves the target's Apply action
disabled and exposes **Reload saved profiles**, which retries only the read.
Confirmed deletion removes the row and Apply action. An open draft can be
saved through the create-only naming dialog.
