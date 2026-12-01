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
