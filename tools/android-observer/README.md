# Android UI observer

Use the observer on a bench tablet when `uiautomator dump` cannot get an idle screen. It reads Android accessibility nodes while the app keeps running. A sample can span several screen updates. Use a camera or microphone to measure visible or audible onset.

## Build and select the helper

From the repository root, build with an installed Android 35 SDK, build tools and JDK. For a split SDK, use `--android-jar` and `--build-tools` in place of `--sdk`. The build signs the APK locally. The output directory contains `observer.apk`, `debug.keystore` and `build-receipt.json`. [Build options](build.py)

```sh
python3 tools/android-observer/build.py --sdk "$ANDROID_SDK_ROOT" --jdk "$JAVA_HOME"
```

Set `serial` to the test tablet’s ADB serial, then install the signed helper from the repository root.

```sh
adb -s "$serial" install -r .artifacts/android-observer/observer.apk
```

In your bench script, pass the same serial and the APK digest from the receipt. The adapter checks the installed helper version and hash. Omitting `observation_backend` selects `uiautomator`. [Android adapter](../../scripts/bench/android.py)

```python
from pathlib import Path
import json
from scripts.bench.android import AndroidDevice

receipt = json.loads(Path(".artifacts/android-observer/build-receipt.json").read_text())
device = AndroidDevice.select(serial, observation_backend="observer",
                              observer_apk_sha256=receipt["apk_sha256"])
snapshot = device.snapshot()
```

The current APK is `org.v1simple.observer` 1.15 (code 16). It instruments its own package and requests no Android permissions. `.Observer` reads the active window, omits password text and rejects incomplete trees. `.PopupObserver` reads the nonfocused mute popup and its focused V1Screen anchor as separate trees. [Manifest](AndroidManifest.xml) · [Popup selection](src/org/v1simple/observer/PopupWindowCapture.java)

## Continuous passive observations

On Android API 34 or later, `start_observations` opens one read-only stream. Choose a new evidence directory outside the repository. The adapter blocks input and one-shot reads until `finish()` drains the stream. Finishing early marks the session incomplete.

```python
stream = device.start_observations(duration_ms=15000, interval_ms=50,
                                   output_directory=evidence_dir)
try:
    while not stream.done:
        for sample in stream.poll(timeout_s=0.1):
            consume(sample)
finally:
    stream_receipt = stream.finish()
```

A stream reads the full hierarchy by default. Pass `resource_ids` for a projection of 1–20 exact IDs. Each completed sample records query counts, actual nodes and Android time bounds. An empty query can also mean Android failed to return a match. Require a positive screen or idle indicator before declaring an alert cleared. Use the recorded gaps to report coverage. To compare with host events, bracket the stream with `device.clock_probes()` and map the interval with `ClockBridge.from_probes(before, after)`. [Stream limits](src/org/v1simple/observer/Stream.java)

## Explicit controls

Choose the action the app exposes. Match a unique target and supply the required screen context. Recheck the app or detector after input. ADB completion or Android input acceptance alone cannot establish that a setting changed.

| Task | Adapter method |
| --- | --- |
| Activate a control | `semantic_click` or `semantic_long_click`. Use `clickable_ancestor=True` for the nearest capable parent. For a click, `expected_checked` guards the original state. Use `checkable_selector` to identify one switch in a row with several. |
| Confirm a dialog | `semantic_click(..., context=...)` binds the action to the visible prompt and controls. `validated_touch` handles a choice list with one checked entry and requires the title and all choices. |
| Edit or reveal a field | `semantic_set_progress` checks the observed range. `semantic_set_text` checks the original text and context. `semantic_scroll` moves a scrollable view. `semantic_show_on_screen` reveals a checkable item and verifies its checked state afterward. |
| Use a gesture | `long_press` sends one ADB hold. `area_long_press` and `validated_area_double_tap` require an exact view area and visible same-screen context. |
| Touch the mute popup | `popup_snapshot` identifies the separate popup. `validated_window_touch` revalidates it and its anchor before one touch. |

Keep the action receipt or `AndroidControlError` with the source snapshot. After an uncertain dispatch, inspect the destination before issuing further input. [Control implementation](src/org/v1simple/observer/Control.java) · [Bench examples](../../docs/behavior/UNATTENDED_BENCH.md)
