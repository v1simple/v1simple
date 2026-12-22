# Reading the recorded display

[Bench commands](UNATTENDED_BENCH.md) · [Display priorities](../VALENTINE_PHILOSOPHY.md)

`bench.sh` prints `COMPLETE` when it has the raw recording. Open `visual_fields_result.json` beside `replay/` for the separate screen comparison.

| Result | Meaning |
| --- | --- |
| `PASS` | Each supported primary field matched at least once and all required comparisons agreed. |
| `FAIL` | A readable field or required card contradicted the expected display. A mismatch takes precedence over missing observations. |
| `INCONCLUSIVE` | Missing evidence, unreadable pixels or unsupported content prevented a decision. |

## What the reader checks

1. [Preflight](../../scripts/bench/camera_preflight.py) locates the SCAN screen. [Registration](../../scripts/bench/camera_registration.py) corrects translation and uniform scale. Avoid rotation and perspective changes.
2. [Capture](../../scripts/bench/camera_capture.py) saves the video and frame timing. Keep these files together with the original identity, settings, stimulus and capture manifest.
3. [The reader](../../scripts/bench/read_replay_fields.py) verifies the capture, timing and declared file hashes before decoding. A broken declaration stops comparison. `legacy-unverified` indicates an older run without a manifest.
4. For stable, unmuted X, K and Ka, it samples 180 ms after the replay request with 20 ms tolerance. The primary alert must agree across the previous, current and next stimuli.
5. It maps the registered 1280 × 720 image into reference coordinates **before** reading frequency, count, band, arrows and cards. The pixel decoder never receives the expected answer. Declared blinking can explain an absent band or arrow.

Cards must match in identity, direction and quantity. Duplicate alerts count separately. A gray or unreadable card still occupies space. The reader allows configured persistence plus 350 ms after the host accepts the last removal packet. Live cards remain required during that interval. Missing timing or persistence leaves removal uncertain.

These samples establish visible content at the sampled times. They cannot establish device latency, every frame, blink cadence, card order or silent expiry. Primary Ku, Photo, laser, ALP and muted alerts are outside this comparison. Numeric Ku cards are supported.

## Review a recording offline

Set `REPLAY_DIR` to a retained replay directory and `REPORT_PATH` to a new file outside it. Keep recordings and device details private.

```sh
visual_python="$(./scripts/bench_python.sh --visual)"
"$visual_python" scripts/bench/read_replay_fields.py "$REPLAY_DIR" \
  --output "$REPORT_PATH" --progress
```

Use `--limit N` to inspect just the first N eligible samples. For a reader change, run the [field checks](../../scripts/test_read_replay_fields.py) and [preflight checks](../../scripts/test_camera_preflight.py).

```sh
PYTHONPATH=scripts "$visual_python" -m unittest scripts.test_read_replay_fields
"$visual_python" scripts/test_camera_preflight.py
```

## Video retention

Run `python3 scripts/cleanup_camera_videos.py` to preview eligible videos under `~/.local/share/v1simple/bench`. For an older or custom recording directory, pass `--root "$capture_root"` explicitly. The cleanup tool ignores `BENCH_ARTIFACT_ROOT`.

Review the preview before adding `--apply`. **This deletes eligible videos older than 14 days** and requires `lsof`. Reports, logs, stills and timing files remain.
