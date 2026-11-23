# USB profile compatibility examples

The host restore test sends each original `vN.input.json` through the CLI and reads the bytes it uploaded. The native USB document test feeds the same original file to the firmware parser, commits against a populated recipient, reopens settings and both profile stores, and exports. Both compare against the complete, hand-specified `vN.after-reboot.json`. Catalog enumeration order can vary. Slot order, frequency-definition order, exact names, and all other fields are part of the comparison.

| Input format | Behavior pinned by the example |
| --- | --- |
| v1 | The source name ends with a nonbreaking space. An existing case-equivalent variant name forces `#2`. Two slots reuse the same original profile, while the dark, zero-volume slot gets its own mute bit, volume, mode and display commands. Unassigned profile data survives. Three zero colors resolve to the respective slot defaults. |
| v2 | Display off also turns off the Bluetooth LED. Saved volume retains zero muted volume, no feedback, and restoration on disconnect. Zero colors resolve per slot and the explicit color survives. |
| v3 | The custom frequency list and explicit LED, feedback and disconnect choices survive. The recipient's existing volume and dark-mode overrides clear. |
| v4 | Explicit zero volumes and a dark-mode-off override survive. All four versions receive inactive app audio actions and the original box limits. |

The case and whitespace choices reproduce the conditions behind `ce10f44` and `3de796b`. The `rejected/` files exercise a colliding catalog, a v3 zero color, and the integral-looking float and boolean accepted by the host before `b722b4e`. These files are constructed examples in their original wire formats. Keep the expected exports independent of the converters.
