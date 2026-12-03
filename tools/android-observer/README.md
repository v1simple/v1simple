# Android UI observer

The optional bench observer reads the current accessibility hierarchy without
waiting for Android's UI to become idle. It addresses `uiautomator dump`
returning `ERROR: could not get idle state` on a continuously updating screen.
The `.Observer` instrumentation is read-only. It does not freeze the application,
inject input, access application files, use the network, or request Android permissions.
The same APK also contains a separate, explicitly invoked `.Control` component
for the explicit single accessibility actions described below.

Build with an existing Android 35 SDK and a JDK; the build does not download tools:

```sh
python3 tools/android-observer/build.py --sdk "$ANDROID_SDK_ROOT" --jdk "$JAVA_HOME"
```

Separate toolchain installations can supply `--android-jar` and `--build-tools`.
The default output is `.artifacts/android-observer/observer.apk`, with a local
debug signing key and a source/APK hash receipt. These generated files are ignored.
Building does not install anything or communicate with a device.

After separately installing the helper on the selected test device, choose the
backend explicitly in `scripts/bench/android.py`:

```python
device = AndroidDevice.select(
    serial, observation_backend="observer", observer_apk_sha256=expected_apk_sha256
)
snapshot = device.snapshot()
```

The default generic backend remains `uiautomator`. The observer backend verifies
the helper's package version, records its exact installed APK hash, matches a
fresh request token, and requires a successful complete result. It does not
silently fall back after a failed observation.

The helper instruments only its own package, `org.v1simple.observer`. It calls
[`Instrumentation.getUiAutomation`](https://developer.android.com/reference/android/app/Instrumentation#getUiAutomation(int))
and [`UiAutomation.getRootInActiveWindow`](https://developer.android.com/reference/android/app/UiAutomation#getRootInActiveWindow())
to inspect the active window across application boundaries. It preserves existing
accessibility services. Traversal has deadline, node, depth and output limits;
missing children or exceeded limits produce an error instead of a partial tree.
Password text is omitted. Hidden nodes are marked and cannot receive click or
value input. The explicit layout-only reveal below is the sole exception.

`device.long_press(selector, duration_ms=900)` remains an explicit ADB gesture
route. It resolves fresh semantic bounds, pins boot/foreground/helper identity,
and dispatches one `input swipe x y x y duration` command. Its `adb_long_press`
receipt reports `transport_outcome="command_completed"` or `"uncertain"`, the
actual snapshot target, native-screen coordinates, hold duration and host bounds.
ADB exit zero establishes command completion, not touch delivery; it does not
produce an `accepted` flag. A failed or timed-out dispatch retains the original
snapshot and an attempted-input `AndroidControlError` receipt and is never retried.
Independent detector commands and fresh UI determine the result. This route never
runs as an automatic fallback from a semantic long-click.

`device.area_long_press(selector, context=(...), duration_ms=900)` is a separate
explicit route for a resource-identified view group whose app listener handles
touch while the node advertises neither click nor long-click. It requires the
observer backend, an exact package/resource/class selector, positive geometry
inside the observed root, and 2–8 unique visible, enabled context nodes with
positive text from that same app screen. The receipt retains the complete source
and context, reports `input_method="adb_area_long_press"`, and makes the same
command-completion-only claim as the ordinary ADB hold. Boot, foreground and
helper identity are checked before one dispatch. The caller must independently
observe the intended destination before proceeding. Ordinary `long_press`
continues to require the target's advertised interaction capability.

`device.validated_area_double_tap(selector, context=(...))` is an explicit native
route for the same noninteractive view area. `.Control` revalidates the unique
target, complete positive context, active root and focused application window on
the default display before injecting two DOWN/UP pairs from one instrumentation
process. It queues each event once, pairs every attempted DOWN with an UP in
`finally`, and recycles events. The requested gap from the first UP to the second
DOWN is 80 ms; a rejected first pair or a gap outside 60–120 ms prevents the
second pair. The controller also limits first-DOWN to second-DOWN time to 160 ms
and checks the platform double-tap timeout. The watchdog cannot finish during
the gesture. There is no separate-shell-tap fallback or automatic retry.

Its `validated_area_double_tap` receipt retains actual per-event attempt counts,
injection acceptance, uptime timestamps, elapsed-time call bounds, context/root
identity and coordinates. Overall acceptance requires all four events to be
accepted. Injection acceptance does not prove an application gesture or its
destination; the caller must independently observe the expected result. Partial
or uncertain dispatch preserves the complete request and raw controller result.

`device.semantic_click(selector)` and `device.semantic_long_click(selector)`
explicitly use `.Control`; each requires the observer backend. A fresh observation
selects exactly one node using all supplied selector attributes. The controller
independently requires the same unique selector match and exact package, resource
ID, text, description, class and bounds. Repeated resource IDs are allowed only
when the complete selector is unique. Framework IDs such as `android:id/title`
remain owned by the node's actual foreground package.

`semantic_click(selector, context=(prompt, ok, cancel))` explicitly binds a
direct click to positive surrounding text, such as a named confirmation dialog.
Each selector must name a unique visible node in the same app. There must be at
least two context nodes besides the target; including the target once is allowed.
The controller freshly checks every selector, original node attributes and checked
state, the original active root, and the focused default-display application
window before one advertised ACTION_CLICK. A changed or missing prompt, button,
window or root rejects the request before input. This route cannot combine with
ancestor selection or checked guards. The full context/root remains in the
request and receipt, with `context_mode="positive_context"` and native validation
metadata. Rejection or uncertain delivery never triggers another click.

`semantic_click(selector, clickable_ancestor=True)` explicitly selects the nearest
clickable node on the selected node's actual parent chain, including itself. The
chain is bounded to sixteen parents and its exact attributes and relationship are
revalidated natively; an anonymous parent is never selected by coordinates.
`semantic_long_click(selector, clickable_ancestor=True)` instead resolves the
nearest long-clickable parent, including the selected node, and requires its
advertised ACTION_LONG_CLICK. The native controller rechecks that no nearer node
has that capability and invokes ACTION_LONG_CLICK exactly once. This route has
no checked guard or checkable-target option. A false action return remains a
rejected attempt receipt, even if an app listener opened a dialog before returning
false; the caller must freshly identify that dialog before any further input.
With `expected_checked=True` or `False`, the nearest ancestor subtree containing
checkable nodes must contain exactly one, before reaching a scrolling container
or the window root. That guard must be visible, enabled,
non-password and still have the expected checked state. The request and receipt
retain the anchor, parent path, target, guard and expected state. Ambiguous or
changed state fails before input; this is not a repeated toggle-until-matched loop.

`semantic_click(selector, expected_checked=False, checkable_target=True)` explicitly
clicks the guarded checkable node itself, rather than the title or ancestor. The
native action must be advertised by that actual node; the receipt identifies
`target_role="checkable"`. This is a separately selected route, not an automatic
retry after an ineffective title click.

`semantic_click(anchor, expected_checked=False, checkable_target=True,
checkable_selector=target)` is an explicit same-row route for a named table row
containing several checkables. The anchor must be a unique visible enabled
TextView with exact package/resource ID/text; the target selector must name its
visible enabled clickable Switch or CheckBox and its actual original checked
state. Selection stops at the anchor's nearest TableRow. A missing, duplicated,
or nested target cannot select a checkable from another row.

This route retains the exact row path, root and every same-row checkable's
identity and checked state. Android API34 or later and both acknowledged native
cache clears are required. The controller revalidates the nearest ancestor
relation, full same-row checkable set, target identity, root bounds and focused
application window on display zero before one advertised ACTION_CLICK. Native
receipts report `row_scope_validated`, `row_checkable_count`, and
`row_cache_clear_count=2`, with the complete request and raw response retained.
The SDK does not decide which owned switch combinations the caller permits;
the caller must guard its admitted catalog and independently verify the result.
There is no coordinate fallback or automatic retry.

`validated_touch(selector, expected_checked=False, context=(...))` is a separate
operation for checkable choices that do not expose an accessibility click. The
caller supplies selectors for the positive dialog title and every choice. The
native controller revalidates all context attributes and checked states, requires
the complete visible checkable set under the actual ListView parent and exactly
one checked choice, and rejects a missing, extra, foreign or changed choice. Only
an active, focused application window on default display zero is supported.
The center comes from the freshly validated native target bounds and must be
inside the target and window. There are no host-provided coordinates.

The controller injects exactly one touchscreen DOWN and one UP in a `finally`
cleanup, recycling both events. It records separate attempt counts, acceptance,
coordinates, context counts, elapsed-time bounds and event uptime timestamps.
Both injections must be accepted for delivery acceptance. The watchdog does not
finish the helper between the pair; a failed or interrupted dispatch remains
uncertain and is never repeated. The input method and control action are both
`validated_touch`. It never runs automatically as a semantic-click fallback.
[`UiAutomation.injectInputEvent`](https://developer.android.com/reference/android/app/UiAutomation#injectInputEvent(android.view.InputEvent,boolean))
provides cross-application event injection; acceptance still requires independent
application readback before a test can pass. Ordinary semantic clicks remain
accessibility actions. No generic canvas touch is supported.

`semantic_set_progress(selector, value)` requires an advertised
[`ACTION_SET_PROGRESS`](https://developer.android.com/reference/android/view/accessibility/AccessibilityNodeInfo.AccessibilityAction#ACTION_SET_PROGRESS)
and fresh range metadata. The requested finite value must be within the observed
range, integral for an integer range, and representable by the action's float
argument. The controller verifies the same range and current value immediately
before one call. `semantic_scroll(selector, direction="forward" | "backward")`
requires a scrollable node advertising the selected action and invokes it once.

`semantic_show_on_screen(selector, scroll_ancestor=...)` requires helper1.15 and
Android API34 or newer. It requests one advertised ACTION_SHOW_ON_SCREEN on an
exact CheckBox or RadioButton, using its observed checked state and nearest
visible, enabled ScrollView. Only this layout action permits a hidden or clipped
target and its logical descendants below the scroller. The helper revalidates
the entire path, root, focused default-display application window and checked
target after two acknowledged cache clears. It never clicks, toggles or falls
back to a gesture. The adapter then requires a fresh visible target inside that
same scroller and an unchanged complete checked-state inventory within the same
boot, helper and activity, under the original deadline. `ActionResult.after_snapshot`
retains that readback; the JBV1 driver stores both XML captures and the raw reply,
including unadmitted readback evidence on failure when available. Controller
acceptance alone does not qualify a reveal. This action does not relax the
visibility/context requirements of a later click or Save operation.
The caller independently observes the result and owns bounded navigation.

`semantic_set_text(selector, text, context=(...))` replaces one directly observed
`android.widget.EditText` value once. It requires the exact original text,
package/resource/class selector, a visible enabled nonpassword editable node
advertising ACTION_SET_TEXT, and 2–8 distinct positive context selectors from
the same active application window. The bounded replacement is printable ASCII,
1–128 characters, and must differ from the original. Android API34 or newer is
required; both native cache-clear calls must acknowledge success. The controller
rechecks the fresh root, focus, target and complete context before one action.
The receipt retains the exact replacement and admission evidence. It does not
prove field persistence or a detector write: the caller independently reads the
complete editor afterward and owns any Save and restoration. There is no typing
fallback or automatic retry after rejection or uncertain dispatch.

The one-shot Observer includes action IDs, checked/checkable state and range
minimum, maximum, current value and type. This reports actual accessibility
capabilities rather than inferring support from a widget class. Explicitly hidden
nodes can retain clipped or reversed bounds without coercion; invalid geometry
cannot authorize input. Reversed visible bounds fail observation. A failed
observer XML admission raises `AndroidObservationError` with raw XML, raw helper
response and an identity/time receipt for private evidence preservation; none of
that failed UI data is admitted as an observation.

Every action target must be enabled, visible and meet the selected capability
immediately before exactly one `performAction` call. There is no gesture fallback
or automatic input retry. Target and parameter data use bounded base64 JSON rather
than remote shell text.

A separate `popup_snapshot(selector, context=(...))` observes the proven
three-node nonfocused mute popup. It uses the public interactive-window inventory
on default display zero, rather than pretending the popup belongs to the focused
root. `PopupSnapshot.anchor` is the complete actual focused V1Screen hierarchy;
`popup_nodes` and `popup_raw_xml` retain the separate FrameLayout → RelativeLayout
(`id/rl`) → ImageView tree. Window IDs, types, layers, bounds and focus/active flags
are retained with the exact positive info, generation, priority frequency and band
context. Availability retries discard the entire incomplete attempt within one
deadline. A complete inventory is one `getWindowsOnAllDisplays()` result, never a
merge of earlier results. Its scope is interactive window metadata plus the
selected app trees, not every composited surface or every foreign hierarchy.

`validated_window_touch(selector, context=(...))` is an explicit separate input
route for that noncheckable popup. The controller freshly reads the same popup
and focused anchor and compares their metadata, exact shape and context with the
independent observer source. Accessibility window IDs can be renumbered when a
new UiAutomation session connects. Cross-session comparison therefore excludes
only the two window IDs and their role-consistent node `window-id` attributes.
Each capture still requires distinct actual window IDs and exact window-to-node
ID agreement; every other field remains strict. Original and fresh IDs remain in
the receipt with `window_identity_scope="per_instrumentation_role_consistent"`;
the evidence does not claim physical-window identity continuity across sessions. It requires default-display application windows,
a nonfocused/inactive popup above the focused/active app window and eligible
matching package nodes. Its one DOWN/UP pair uses the freshly observed popup
center. It never substitutes a semantic click or the choice-dialog touch route.

The action receipt contains the original and freshly revalidated popup binding,
actual inventory, source request, native point and separate injection counts,
acceptance and clock bounds. `ActionResult` and `AndroidControlError` expose
`raw_popup_xml` and `raw_popup_observer_response` in addition to the focused main
snapshot and raw controller reply. Callers preserve all sources before projecting
app fields. A failed pre-input observation similarly retains its raw sources on
`AndroidObservationError`; it admits no input. The original Observer, Control and
Stream routes retain their existing scopes.

The receipt records a fresh request token, exact helper build, revalidated target,
Android action time bounds and the action's acceptance. Acceptance is input
delivery evidence; independent application and detector readbacks determine the
test result. A rejected, malformed or uncertain controller response raises
`AndroidControlError` with invocation bounds and structured diagnostic data, so
the caller can preserve failed-action evidence without repeating the input.

This is an accessibility observation taken over a recorded device time interval.
A changing screen can change during traversal; it is not an atomic rendering
snapshot or proof of display onset. Screenshot and timing evidence remain separate.

## Continuous passive observations

Helper 1.4 also exposes a separate read-only `.Stream` instrumentation. It keeps
one accessibility connection for a bounded session instead of starting one for
every read. Android API 34 or newer is required: every attempt clears the cache,
then reads the active-window root once without waiting for idle or stable content.
The requested interval is a target; actual observation start/end times and gaps
are retained. A missed or failed read produces an explicit error, never a repeated
previous value or invented sample.

Default full-hierarchy child reads use Android's hybrid prefetch strategy.
Cache contents are cleared once before each attempt; caching remains enabled
during traversal. Samples retain `nodes_visited` even on a failed read to expose
read capacity without returning partial XML. Actual connected-app cadence must
be measured; the requested interval is not a guaranteed sample rate.

```python
before = device.clock_probes(count=5)
stream = device.start_observations(
    duration_ms=15000, interval_ms=50, output_directory=private_evidence_directory
)
try:
    while not stream.done:
        for sample in stream.poll(timeout_s=0.1):
            consume_actual_sample(sample)
finally:
    receipt = stream.finish()
after = device.clock_probes(count=5)
bridge = ClockBridge.from_probes(before, after)
```

The caller continues its existing replay/capture pump while polling. Normal
completion follows the requested duration, not a matching app value. Calling
`finish()` early stops only the owned helper/process and marks the session
incomplete. `finish()` is idempotent and drains remaining output into
`stream.samples`. Input and one-shot instrumentation on this device adapter are
blocked until finish. No second controller runs during the stream.

For a consumer with an explicitly defined resource-ID projection, pass
`resource_ids=("example.app:id/status", "example.app:id/frequency", ...)` to
`start_observations`. One to twenty distinct canonical IDs are supported. This
selects `observation_scope="resource_ids"`, rather than a full hierarchy. Each
attempt queries every ID with the public
`AccessibilityNodeInfo.findAccessibilityNodeInfosByViewId` API. A complete sample
records the exact ordered query list and every returned match count, including
zero. It includes the actual active-root attributes and all returned match
attributes as flat XML records with `observation-role="active_root"` or
`"resource_match"`; match records carry `query-resource-id`. These records have no
invented ancestry. Every returned match must have the actual root's package and
window ID and the exact queried resource ID. A root refresh guards the connection
and window before admission. The host validates query coverage and matches against
the complete raw XML. Error samples may retain a diagnostic query-return prefix,
but never partial XML or interpreted widget values.

The header states `query_completion_semantics="public_api_returned_list"`.
An empty result is not a framework acknowledgement of absence: the public API
can also return an empty list on a remote failure. Queries can omit views not
shown by the framework. Consumers must require fresh positive screen/idle
sentinels and contradictory-alert controls; missing IDs alone cannot prove a
clear screen. Neither scope receives expected widget values. Query scope keeps
the same timing, identity, deadline, output and cleanup bounds as full scope.

Each complete sample contains its original scoped XML, independently read nodes, actual
root package/window ID and Android elapsed-time bounds. It has no inferred
`foreground_activity`. The root observation timestamp and its visible nodes are
the native window identity evidence. Host receipt bounds describe pipe delivery,
not the Android screen's onset. Complete/error sample sequences, header/final
identity, installed APK hash and limit/count/cleanup receipts are retained in a
private destination outside the repository. Original ADB output, native event
records and complete XML files have hashes for independent offline admission.

Limits are explicit: duration 100..60000 ms, interval 20..1000 ms, 2000 attempts,
5000 nodes and 196608 XML bytes per read, 16 MiB total XML and 32 MiB host output.
A host deadline and owned-process cleanup also bound a failed instrumentation.
An output limit, malformed event, reboot or helper change withdraws completeness.

`clock_probes()` reads `/proc/uptime` under full host request/return brackets and
pins the boot identity. This Linux proc value uses boottime, including suspend;
its two decimal places truncate by up to 10 ms. It corresponds to the helper's
`elapsedRealtimeNanos`, rather than Android's sleep-excluding uptime APIs.
`ClockBridge` intersects conservative offset intervals from pre/post probes,
refuses inconsistent clocks or extrapolation, and records its equal-rate clock
assumption. It never assumes half of an ADB round trip. `map_interval()` returns
host bounds with calibration uncertainty intact. Semantic observations still
measure accessibility content, not physical tablet pixels or audio onset.
