# Runtime entity lists and entity strings

ESPHome knows its entities at compile time: fixed arrays per entity type, device class, unit and icon as indexes into
tables generated for this one firmware. A package arrives after the firmware was built, so its entities are in none of
those tables. This branch is what makes a package's sensor, switch or light a normal entity.

## What it brings

- **Entities can come and go at runtime.** Every entity type keeps the compile-time entities in a fixed array as before;
  entities registered later go into a PSRAM list. `unregister_<entity>` removes one again.
- **Clients follow.** After setup, a changed entity list makes the Home Assistant API clients list the entities again
  and the web server's event streams send the list again. Installing or removing a package needs no reboot and no
  re-adding of the device.
- **A package's strings work.** Device classes, units and icons the core's tables do not contain are added at runtime
  from PSRAM and released when the package goes; the lookups answer from both.
- **Log tags stay readable.** Components of a package log under their integration name instead of `<unknown>`.

## Files

This branch changes the ESPHome core, not a component of the topic. It holds the changed core files on upstream
`dev` 994a87176f: `esphome/core/application.h`, `esphome/core/component.cpp`, `esphome/core/component.h`,
`esphome/core/entity_base.cpp`, `esphome/core/entity_base.h`, `esphome/core/entity_helpers.py`,
`esphome/core/entity_list.h`, `esphome/cpp_helpers.py`, `esphome/components/web_server/event_source.cpp`,
`esphome/components/web_server/event_source.h`. `external_components` loads components only, so these files replace
the installed core's files of the same paths.

## Options

None. A configuration without packages keeps its fixed arrays.

## What it costs

The list of added entities and strings lives in PSRAM and is given back when it is empty.

---

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
