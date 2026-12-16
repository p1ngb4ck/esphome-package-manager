# Registrations a package makes can be undone

A component registers callbacks with others: a listener on the network state, a timer, a state callback on a sensor.
Removing a package means every one of those registrations has to disappear with it, or the core calls into code that
no longer exists.

## What it brings

- **Packages can be stopped and removed safely.** While package code runs, every callback it adds is noted together with
  the exact way to take it out again; a stop removes exactly those and nothing else.
- **Timers go with their component.** `Scheduler::cancel_component` cancels every timeout, interval and deferred call of
  one component.
- **Packages may register more than the core counted.** A static callback list sized at compile time overflows into a
  normal list instead of dropping the registration of a package built later.
- **Stopping is refused while it is unsafe.** While LVGL is paused nothing of LVGL may be touched, so stop, disable,
  remove and the restart after an update are refused with an INFO line, and the package index changes only after a
  stop has succeeded.

## Files

This branch changes the ESPHome core, not a component of the topic. It holds the changed core files on upstream
`dev` 994a87176f: `esphome/core/helpers.h`, `esphome/core/helpers.cpp`, `esphome/core/scheduler.h`,
`esphome/core/scheduler.cpp`. `external_components` loads components only, so these files replace the installed
core's files of the same paths.

## Options

None. Outside package code the hook is a null pointer and nothing is noted.

---

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
