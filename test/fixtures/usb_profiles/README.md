# USB profile compatibility examples

Compare each `vN.input.json` with its hand-specified format 5 export, `vN.after-reboot.json`. Only catalog order may vary. All four acquire inactive In-the-Box actions.

- **v1** preserves the trailing nonbreaking space, shared profile and collision suffix `#2`. Slot commands and default colors migrate.
- **v2** preserves display and Bluetooth LED off, zero muted volume, feedback, disconnect policy and slot colors.
- **v3** preserves ordered frequencies and explicit policies while clearing obsolete slot overrides.
- **v4** preserves zero volumes and a dark-mode override set to false.

From the repository root, `python3 scripts/test_usb_profiles.py` checks the restore upload. `pio test -e native -f test_usb_profile_document` commits to populated stores, reopens and exports. For `rejected/` inputs, the host must stop before sending a USB request and the firmware must leave storage unchanged.
