# v1replay

Use this macOS tool to feed generated or private V1 Gen2 traffic to v1simple over BLE. Use `export` to inspect a scenario without opening Bluetooth.

## Build

From the repository root, build with the Xcode command-line tools. The offline build embeds the Bluetooth permission description. On first use, allow Bluetooth for the launching terminal under **System Settings → Privacy & Security → Bluetooth**.

```sh
cd tools/v1replay
./scripts/build.sh
.build/v1replay help
```

<a id="safe-use"></a>

| Command after `.build/v1replay` | What it does |
|---|---|
| `demo` | Play a generated ramp. Add `--paused` to step through it or `--speed 4 --loop` to repeat it. |
| `idle` | Advertise a modeled detector and send idle frames. |
| `play /external/input.json` | Play a private encounter interactively. |
| `bench --exit-on-complete` | Run the generated bench once and stop the peripheral. The unified bench runner uses `--machine-events` and keeps the link open through its evidence window. |
| `export --bench --format csv` | Write expected state at each sample to stdout. Demo and external packet exports also support `hex` and `lightblue`, e.g. `export --synthetic --format lightblue`. |
| `crib` | Print the checksummed vectors for the [manual LightBlue test](LIGHTBLUE_CRIB.md). |
| `proxy --capture /external/run/capture.jsonl` | Connect to a real V1 first, advertise to v1simple and capture frames in both directions. Two links share one radio, so capture timing cannot establish direct-link latency. |

<a id="privacy-boundary"></a>

**Private files.** Keep inputs, captures, redirected exports and scenario evidence outside every Git checkout. The tool resolves input paths and rejects any with a Git ancestor. Exports go to stdout. Requested scenario evidence contains resolved values, counts and their SHA-256, omitting private paths, notes, labels and absolute timestamps. The source-only check runs on every build. Use the appropriate [publisher or fork privacy checks](../../docs/DEVELOPMENT.md).

## Managed bench

The default sequence runs for 298 seconds at 3 Hz. It exercises K/Ka ramps and priority handoff, two- and three-row tables, card removal/return, a long synthetic approach, mute/content changes, mode/volume and clear periods, followed by Ku and Photo cases. Each active step sends a complete table and display data for its priority row. A clear sends a count-zero table.

Playback waits for a short B2CE notification subscription and the DUT's START request. Losing either freezes the scenario clock. While subscribed and waiting for START, the peripheral sends idle ID31 to grant the accessory a transmit slot. `--no-alerts`, `--no-wait` and `--always-alerts` are rejected in managed mode. Presets own their idle periods. With an external bench scenario, use `--rate` for a fixed cadence or `--idle-lead` for a 0–30 second lead. Choose one scenario per run.

| `bench` option | Exercise |
|---|---|
| `--reader-qualification` | 68 s of X/K/Ka strength, mute color, direction changes and primary/secondary card positions. |
| `--ku-qualification` | 12 s rotating K, Ka and Ku priority. Ku uses alert-row bit 4 and the K display lamp. Included in the default sequence. |
| `--photo-label-qualification` | 32 s holding each of seven named Photo subtypes on the same K signal. The default uses a separate 10-second K/Ka/Photo priority rotation. |
| `--junk-qualification` | 4 s from ordinary K through junk-bit K to a clear table with the J/blank counter blink. Also appears at second 256 in the default. |
| `--persistence-coverage` | 64 s of ordinary radar input for observing the DUT's configured persistence. |
| `--profile-controls-qualification` | 89 s testing box mute and detector scan ranges. See the profile and phase table below. |
| `--scenario /external/input.json` | Use the input's resolved offsets. Add `--scenario-evidence /external/run/scenario.json --machine-events` to record the resolved scenario and transport events. |

The default `--blink-profile scenario` blinks priority band and arrow together in authored multi-alert intervals. Use `steady` as the negative control or `stress` to blink every active priority (`--blink-arrow` aliases `stress`). Camera evidence establishes what the panel shows.

### Profile controls qualification

For this test, run `bench --profile-controls-qualification --machine-events`. Apply the test profile through v1simple and confirm complete readback before the first active row at second 12. The emulator starts with all bands enabled and Custom Frequencies off. After Apply it filters authored rows by the written band and frequency settings and promotes the first remaining row if the priority row is filtered.

- Enable K, Ka, Laser and Custom Frequencies. Set sweep 0 to **24000–24200 MHz** and sweep 1 to **33900–35000 MHz**. A physical detector requires its own reported sweep sections.
- Enable the K box at **24050–24150 MHz**, with **Mute outside** and **Unmute inside**. Leave other boxes at defaults and disable their band actions.
- Disable speed mute and volume fade. Set alert persistence to zero. Record the applied mode, display policy and main/muted volumes.

| Replay seconds | Authored rows (MHz) | Expected behavior with that profile |
|---|---|---|
| 0–12 | Clear | Confirm Apply and readback |
| 12–15 | K 24049 | Outside box: DUT requests mute |
| 15–18 | K 24050 | Inclusive lower edge: DUT releases its mute |
| 18–21 | K 24150 | Inclusive upper edge: stays unmuted |
| 21–24 | K 24151 | Outside edited upper edge: DUT requests mute |
| 24–27 | K 24151 priority + K 24100 | Inside secondary prevents global box mute. DUT releases |
| 27–29 | Clear | Clear encounter |
| 29–32 | K 24049 | DUT requests mute |
| 32–35 | K 24049 priority + Ka 33950 | Ka box action disabled. DUT releases |
| 35–38 | Ka 33950 | Unselected band alone stays unmuted |
| 38–40 | Clear | Clear encounter |
| 40–43 | K 24049 | DUT requests mute |
| 43–46 | Laser priority + K 24049 | Laser prevents box mute. DUT releases |
| 46–48 | Clear | Clear encounter |
| 48–51 | K 24049 | DUT requests mute |
| 51–53 | Clear | DUT releases its mute on clear |
| 53–56 | K 24000 | Scan lower edge admitted. Outside box requests mute |
| 56–59 | K 23999 | Scan excludes row. Emitted clear releases owned mute |
| 59–62 | K 24200 | Scan upper edge admitted. Outside edited box requests mute |
| 62–65 | K 24201 | Scan excludes row. Emitted clear releases owned mute |
| 65–68 | Ka 33900 | Scan lower edge admitted. No Ka box action |
| 68–71 | Ka 33899 | Scan excludes row |
| 71–74 | Ka 35000 | Scan upper edge admitted. No Ka box action |
| 74–77 | Ka 35001 | Scan excludes row |
| 77–79 | Clear | Separates the following explicit starting-mute control |
| 79–82 | Ka 33950 | **One modeled detector mute ON checkpoint**. DUT should leave it muted |
| 82–85 | New K 24100 | Explicit Unmute inside must produce a DUT mute OFF request |
| 85–89 | Clear | Tail holds the authored mute |

Only the checkpoint at second 79 seeds detector mute. The authored tail stays muted. Verify the DUT's OFF command separately using `dut_mute_command` (`muted`, `hostMonotonicNs`), then check the reported display state. Correlate authored rows in scenario evidence with filtered `stimulus_requested` rows and notification events. This tests the DUT against modeled scan and mute behavior. Real RF reception and detector speaker output need a physical V1. [DUT setup and return procedure](../../docs/behavior/IN_THE_BOX.md#focused-dut-bench)

## Playback keys

| Keys | Action |
|---|---|
| Space, `n`, `r` | Pause/resume, step a sample, restart |
| `.`, `,` | Seek next/previous strength change |
| `]`, `[`, `1` | Double speed, halve speed, reset to 1× |
| `m`, `p`, `q` | Cycle mute override, toggle display power, quit and flush state |

Automation driving these keys needs a PTY. Pausing holds a sample without retransmitting it. When UI work needs continuous detector traffic, author repeated samples and advance after the expected notification. Seeking, looping and restarting restore the sample's authored mute unless a live override owns it. The next authored mute edge or console release ends that override.

## External encounters

The [decoder](Sources/v1replay/Encounter.swift) requires `band`, `frequencyMHz` and a nonempty `samples` array. Use relative `offsetSeconds` for each sample. Legacy `timestamp` values are converted to relative time, spreading whole-second samples within each second. Optional sample fields include `muteState` and `phaseIndex` (0–9999, labeled `external_N`).

Choose one alert format per sample.

- **Single alert** requires `strength` (0–8) and `direction`, even when `active: false` clears the alert. Override the defaults with `band` and `frequencyGHz`.
- **Alert table** uses `alerts` alone in place of the single-alert fields. Use `[]` to clear or supply one to three rows with distinct band and frequency pairs. Each row takes exactly `band`, `frequencyMHz` (0 for laser), `strength` (0–8), `direction` and `priority`. Set `priority` to true on exactly one row.

An optional sample field `"detectorVolume": {"main": 4, "muted": 0}` sets the two current detector volumes (0–9) at the start of that sample. Consecutive identical pairs create one checkpoint. To exercise a volume change before an alert, put the checkpoint on a preceding clear sample. Packet export and playback carry the resulting pair in the ID31 display frame.

<a id="expected-bench-csv"></a>

The expected bench CSV gives offset, phase, active count, priority frequency/band/direction/bars, authored arrow blink and up to two secondary cards in alert-table order. Absent fields are empty. Frequencies are MHz. Card strength scales from raw 0–8 to six cells. Display grace and card persistence require a panel observation.

## Protocol behavior

- **Handshake.** Checksummed requests use `DA E6`, broadcast data `D8 EA` and targeted replies `D6 EA`. The model answers version, serial (`REPLAY0001`), voltage (13.8 V) and volume. `--header draft` reproduces historical host vectors that current firmware rejects. See `help` for packet, mode, volume, cadence and logging options.
- **Companion tests.** `bench --hide-after-subscribe` stops advertising while the DUT owns a short subscription, keeping replies and the existing link active. Advertising resumes after the last short subscriber leaves. Check the companion's selected device independently. `advertising_state` reports the local CoreBluetooth state.
- <a id="controlled-command-ack-fault"></a>**Command timeout.** `bench --command-ack-hold-ms 7000 --machine-events` delays the first START write acknowledgement once per process. Zero enables acknowledged writes without delay. Omit the option for normal write-without-response. The range is 0–10000 ms. Disconnect, lost ownership, power loss or stop cancels the pending ACK. Inspect `command_ack_held`, `command_ack_released` and `command_ack_cancelled`. Subscription acknowledgements belong to CoreBluetooth.
- **Handshake notification.** Use `bench --handshake-only` for one clear row followed by silence. Its separate `--handshake-notification-hold-ms` control accepts 0–1999 ms and releases on the second START or timeout. Choose one fault per run.
- <a id="detector-settings-state"></a>**Detector state.** Interactive `demo`, `play` and `idle` keep accepted settings bytes, mode, volume and committed sweep definitions beside the binary. Use `--state-file PATH` for isolation. The managed bench runner retains a new run-local file. The model defaults to two sweep slots and supports 2–64 contiguous slots, with zero edges for unused slots. The final write commits the table. Rejection preserves it and a transport reset drops pending writes. A region change restores the two defaults and clears extra slots.

<a id="limitations"></a>

A `detector_command` event timestamps a completely decoded command and records its wire bytes, sequence, characteristic, transport generation and modeled result. Verify replies and persisted state separately. Notification acceptance reports the local stack. Establish reception and rendering with DUT and camera observations. macOS controls the BLE connection interval.

## Verification

Run these from the tool directory. The protocol check compares generated Swift packets to the firmware parser. The macOS runner exercises scenario timing, CSV, session ownership, ACK faults and software notification delivery.

```sh
python3 verify/check_publication_safety.py
python3 verify/verify_protocol.py
../../scripts/run_macos_replay_tests.sh
```
