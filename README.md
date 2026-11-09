# package_manager

The package system: parts of a configuration built together with the firmware as separate packages (opkg `.ipk`), and
installed, started, stopped and removed at runtime, without a reflash and without a reboot.

## Why

A device can ship with a small, tested firmware and offer everything else as an install: a full app, a sensor driver, a
language. An end user only ever deals with packages, and everything is still plain ESPHome underneath.

## What it brings

- **Install from a storage or from online repositories**, dependencies first, SHA-256 checked. A package matches exactly
  the firmware it was built with (per-compile firmware id), so nothing incompatible can be installed.
- **Runs from PSRAM.** Installed code lives in the `packages` flash partition or in a package disk file on SD, USB or a
  network share and is loaded into PSRAM to start. Package code never runs from flash, so a flash write does not stall
  it.
- **Stops cleanly.** Stop, disable and remove take back everything the package registered, entities included.
- **Every function on every interface**: Home Assistant API actions, MQTT, the web server (REST and a card) and YAML
  actions. It works without a display.
- **Settings per package**: every option of a package's components with its type, compiled value and allowed values,
  applied before setup. Only pins that are valid and free on this firmware are offered.
- **Dependencies, hold, search, repositories with signatures**, as a package manager is expected to behave.
- **Boots whatever can come up.** A package that crashed while starting is disabled at the next boot. A package marked
  `required`, or a default store that cannot be loaded once the storages are up, enters safe mode.

## Most important options

### Build packages with the firmware

Each named document becomes its own package; the build leaves the `.ipk` files next to the firmware.

```yaml
package_manager:
  packages:
    my_sensor: my_sensor.yaml
```

```yaml
package_manager:
  packages:
    messenger:
      file: apps/messenger.yaml
      title: Messenger
      section: Apps
    weather:
      file: apps/weather.yaml
      depends: [messenger]
      required: true
```

### Install from repositories

```yaml
http_request:
  id: http_client

package_manager:
  http_request_id: http_client
  repositories:
    - name: main
      url: https://example.org/esphome-packages
```

```yaml
package_manager:
  http_request_id: http_client
  repositories:
    - name: main
      url: https://example.org/esphome-packages
      public_key: RWQAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
    - name: extra
      url: https://example.org/more-packages
```

### Install from a storage

```yaml
button:
  - platform: template
    name: Install my sensor
    on_press:
      - package_manager.install:
          name: my_sensor
          source: /sdcard/packages/my_sensor.ipk
          version: "1.0"
```

## Partition

The partition table needs a data partition named `packages`, with any data subtype. Package disks on other storages are
added at runtime (`disk_create`, `disk_add`).

## All options

[ALL-OPTIONS.md](ALL-OPTIONS.md): every option, action and interface, the repository layout, signing.

---

Needs: `pr/core-runtime-entities`, `pr/core-undoable-registrations`, `pr/core-safe-mode-tiers`, `pr/build-packages`, `pr/storage-packages` (all merged in).

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
