# Code generation and startup for the safe mode tiers

One firmware instead of a firmware plus a separate recovery image: the same binary has to be able to start only part of
itself. This branch is the code generation and startup underneath the safe mode tiers; the configuration is in
[`pr/safe-mode-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/safe-mode-packages).

## What it brings

- **Every statement of the generated `main.cpp` belongs to a unit**: a component or an automation. A safe-mode split
  sorts the units into the shared part, the normal part and the rescue part.
- **Triggers belong to the tier of their automation.** An `on_boot` in a normal-only automation is not created in the
  safe tier, and a trigger is never left without its automation.
- **Tiers start in order, each sorted by setup priority**, and can be added at runtime: going to safe mode and back to
  normal happens in place, without a reboot.
- **Safe mode at any point of the boot.** A running tier stops at once; a component that crashed its setup in the
  recovery tier is left out on the next attempt.
- **`includes:` documents of `safe_mode` are merged like packages**, so a recovery UI stays one normal YAML file.
- **Boot progress**: `setup_percent()` reports the progress of a tier over its components, and never goes back. A boot
  screen can show real progress.

## Files

This branch changes the ESPHome core, not a component. It holds the changed core files on upstream `dev`
994a87176f: `esphome/__main__.py`, `esphome/automation.py`, `esphome/config.py`, `esphome/config_helpers.py`,
`esphome/core/__init__.py`, `esphome/core/config.py`, `esphome/core/application.h`, `esphome/core/application.cpp`.
`external_components` loads components only, so these files replace the installed core's files of the same paths.
The `safe_mode` of [`pr/safe-mode-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/safe-mode-packages)
needs them (`KEY_CODEGEN_SPLIT`, `defined_in`, the setup tiers of `Application`).

## Options

None here. All of it is driven by the [`safe_mode` options](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md#safe_mode).

---

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
