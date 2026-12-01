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
Password text is omitted. Hidden nodes are marked and cannot receive adapter input.

`device.semantic_click(selector)` and `device.semantic_long_click(selector)`
explicitly use `.Control`; each requires
the observer backend. It first obtains a fresh observation, then the controller
independently traverses the active window and requires a unique package/resource
ID. The exact text, description, class and bounds must still match. The target
must be enabled, visible and clickable or long-clickable, as appropriate, immediately
before one explicitly selected `ACTION_CLICK` or
[`ACTION_LONG_CLICK`](https://developer.android.com/reference/android/view/accessibility/AccessibilityNodeInfo.AccessibilityAction#ACTION_LONG_CLICK)
invocation. Clickable and long-clickable flags are separately observed in the
receipt. There is no gesture fallback or automatic input retry. Target data is
sent as bounded base64 JSON rather than remote shell text.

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
