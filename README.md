# esphome-package-manager

ESPHome as a base system with installable packages: a firmware that is pre-built and flashed from a web page, apps and
drivers installed on the device later, and still plain ESPHome underneath. Every configuration keeps working, everything
stays modifiable.

## Why

- **Pre-built firmware as the goal.** A device can be set up without a build environment and without writing YAML.
- **Installing every component, hopefully, in the future.** What works as a package today shows the way for the rest.
- **Finished projects for end users.** Installing apps, together with a web flasher and pre-built firmwares, makes
  really end-user-ready projects possible.
- **Still a completely modifiable and extendable base**, fully compatible with ESPHome.

## How

- **Away from splitting the flash for OTA.** An update is received completely into PSRAM and written from there, with
  progress in the UI, from storages too (`execute_from_psram`, [OTA](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/ota-packages),
  [firmware_update](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/firmware-update-packages)).
- **The C6 can always be flashed.** Serial flashing of the coprocessor and updates from a storage extend the ways to
  reach it ([esp32_hosted](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/esp32-hosted-packages)).
- **An extra partition for packages, the package manager and build changes** allow packages from repositories
  ([package_manager](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/package-manager), [build](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/build-packages)).
- **Packages are built together with the firmware** and published automatically for every build. A package matches
  exactly the firmware it was built with, so what a device is offered always fits.

## What

Beyond the package system itself, this is the base a device can be built on:

- **Broad hardware drivers**: USB drivers beyond upstream ([esphome-usb-host](https://github.com/p1ngb4ck/esphome-usb-host),
  [esphome-usb-drivers](https://github.com/p1ngb4ck/esphome-usb-drivers)), Bluetooth including offloading to the C6
  ([esphome-bluetooth](https://github.com/p1ngb4ck/esphome-bluetooth)), new displays
  ([esphome-mipi-display](https://github.com/p1ngb4ck/esphome-mipi-display)), `usb_hid` completed on NonaSuomy's base with
  our layout additions ([esphome-hid](https://github.com/p1ngb4ck/esphome-hid)), `usb_ethernet`.
- **Apps**: SIP phone ([esphome-phone](https://github.com/p1ngb4ck/esphome-phone)), messenger
  ([esphome-messenger](https://github.com/p1ngb4ck/esphome-messenger)), games
  ([esphome-emulator](https://github.com/p1ngb4ck/esphome-emulator)), camera app, settings UI with assistants, and the
  apps one expects: editor, file manager, log viewer.

## When

Close to the first public beta. Most of the features above work well; the page with the installer follows once the few
remaining points are done.

## Quick start

```yaml
external_components:
  - source: github://p1ngb4ck/esphome-package-manager@main
    components: [package_manager, storage, web_server]

http_request:
  id: http_client

package_manager:
  http_request_id: http_client
  repositories:
    - name: main
      url: https://example.org/esphome-packages
  packages:
    my_sensor: my_sensor.yaml
```

Every named document is built as its own package next to the firmware. The partition table needs a data partition named
`packages`. `external_components` brings components only: the core and build changes ([foundations](#foundations)) come
with the ESPHome install, so for the whole system install ESPHome from this repository's `main`.

### Most important options

**Packages built with the firmware**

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
      required: true
```

**A flash layout with one app partition and packages**

```yaml
esp32:
  variant: esp32p4
  partitions: partitions.csv
  framework:
    type: esp-idf
    advanced:
      execute_from_psram: true
```

```
nvs,      data, nvs,      0x9000,  0x5000
app,      app,  factory,  0x10000, 0x800000
packages, data, 0x40,     ,        0x600000
coredump, data, coredump, ,        0x10000
```

**Safe mode tiers**

```yaml
safe_mode:
  keep_components: [sd_storage, usb_storage, binary_storage, web_server]
  includes: [recovery_ui.yaml]
```

```yaml
safe_mode:
  num_attempts: 5
  wait_for_usb:
    timeout: 30s
```

**Every option, action and interface: [ALL-OPTIONS.md](ALL-OPTIONS.md).**

## Branches

One branch per change, each with a detailed README: open a branch to read what it brings. `main` contains every branch.
Base: ESPHome `dev` at `428883ed80`.

### Foundations

What the package manager builds on.

| Branch | What it brings |
|---|---|
| [`pr/core-runtime-entities`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/core-runtime-entities) | Entities, device classes, units, icons added and removed at runtime |
| [`pr/core-undoable-registrations`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/core-undoable-registrations) | Everything a package registers can be taken back |
| [`pr/core-safe-mode-tiers`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/core-safe-mode-tiers) | Code generation and startup for one firmware in tiers |
| [`pr/build-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/build-packages) | Build changes around the package build |
| [`pr/storage-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/storage-packages) | Installs and package disks through the storage worker |

### The package system

| Branch | What it brings |
|---|---|
| [`pr/package-manager`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/package-manager) | `package_manager`: build, install, run, stop, remove; repositories, signatures, stores |
| [`pr/package-manager-web`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/package-manager-web) | Packages card and REST interface |
| [`pr/package-handler-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/package-handler-packages) | Named firmware functions a package can call |

### Updates and safe mode

| Branch | What it brings |
|---|---|
| [`pr/esp32-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/esp32-packages) | Firmware runs from PSRAM; partition tables with one app |
| [`pr/ota-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/ota-packages) | OTA received into PSRAM, one app partition |
| [`pr/esphome-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/esphome-packages) | OTA write progress for the client |
| [`pr/firmware-update-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/firmware-update-packages) | Flash a firmware from a storage |
| [`pr/esp32-hosted-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/esp32-hosted-packages) | C6 firmware from a storage or over serial |
| [`pr/improv-serial-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/improv-serial-packages) | Repair and identity over a cable |
| [`pr/http-request-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/http-request-packages) | Update manifests with several builds |
| [`pr/safe-mode-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/safe-mode-packages) | Safe mode in tiers, in place |

### Storage and settings

| Branch | What it brings |
|---|---|
| [`pr/binary-storage-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/binary-storage-packages) | External NVS for package settings |
| [`pr/preferences-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/preferences-packages) | Core and package settings separated |
| [`pr/sd-storage-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/sd-storage-packages) | Package disks on SD |
| [`pr/usb-storage-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/usb-storage-packages) | Package disks on USB |
| [`pr/nfs-client-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/nfs-client-packages) | Package disks on a share |

### Components that packages extend

What a package registers in these is removed when it stops.

| Branch | Component |
|---|---|
| [`pr/api-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/api-packages) | `api` |
| [`pr/mqtt-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/mqtt-packages) | `mqtt` |
| [`pr/lvgl-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/lvgl-packages) | `lvgl` |
| [`pr/web-server-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/web-server-packages) | `web_server` |
| [`pr/web-server-idf-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/web-server-idf-packages) | `web_server_idf` |
| [`pr/script-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/script-packages) | `script` |
| [`pr/interval-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/interval-packages) | `interval` |
| [`pr/wifi-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/wifi-packages) | `wifi` |
| [`pr/ethernet-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/ethernet-packages) | `ethernet` |
| [`pr/network-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/network-packages) | `network` |
| [`pr/camera-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/camera-packages) | `camera` |
| [`pr/esp32-camera-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/esp32-camera-packages) | `esp32_camera` |
| [`pr/mipi-csi-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/mipi-csi-packages) | `mipi_csi` |
| [`pr/usb-uvc-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/usb-uvc-packages) | `usb_uvc` |
| [`pr/runtime-language-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/runtime-language-packages) | `runtime_language` |

Bluetooth, and the core system with safe mode and partitions, are documentation topics of their own:
[esphome-bluetooth](https://github.com/p1ngb4ck/esphome-bluetooth).

## License

- ESPHome's own files, also where this repository changes them: the [ESPHome License](LICENSE) (MIT for the Python
  code and everything else, GPLv3 for the C++ runtime files).
- New files written for this repository (new components, their code, tests and documentation): MIT,
  [LICENSE-MIT](LICENSE-MIT).

## Thanks

Package code is loaded through Espressif's elf_loader (Apache-2.0); signatures are checked with libsodium (ISC).
Everyone this project builds on: [ATTRIBUTIONS.md](https://github.com/p1ngb4ck/esphome/blob/dev/ATTRIBUTIONS.md).

## Branch structure

Each `pr/` branch holds one part of this topic on top of upstream and says in its `BRANCH.md` what it is based on. `main` holds all of them.

| Branch | Based on |
|---|---|
| `pr/api-packages` | `pr/package-manager` |
| `pr/binary-storage-packages` | `pr/package-manager` |
| `pr/build-packages` | upstream only |
| `pr/camera-packages` | `pr/package-manager` |
| `pr/core-runtime-entities` | upstream only |
| `pr/core-safe-mode-tiers` | upstream only |
| `pr/core-undoable-registrations` | upstream only |
| `pr/esp32-camera-packages` | `pr/package-manager` |
| `pr/esp32-hosted-packages` | `pr/package-manager` |
| `pr/esp32-packages` | `pr/package-manager` |
| `pr/esphome-packages` | `pr/package-manager` |
| `pr/ethernet-packages` | `pr/package-manager` |
| `pr/firmware-update-packages` | `pr/package-manager` |
| `pr/http-request-packages` | `pr/package-manager` |
| `pr/improv-serial-packages` | `pr/package-manager` |
| `pr/interval-packages` | `pr/package-manager` |
| `pr/lvgl-packages` | `pr/package-manager` |
| `pr/mipi-csi-packages` | `pr/package-manager` |
| `pr/mqtt-packages` | `pr/package-manager` |
| `pr/network-packages` | `pr/package-manager` |
| `pr/nfs-client-packages` | `pr/package-manager` |
| `pr/ota-packages` | `pr/package-manager` |
| `pr/package-handler-packages` | `pr/package-manager` |
| `pr/package-manager` | `pr/build-packages`, `pr/core-runtime-entities`, `pr/core-safe-mode-tiers`, `pr/core-undoable-registrations`, `pr/storage-packages` |
| `pr/package-manager-web` | `pr/package-manager` |
| `pr/preferences-packages` | `pr/package-manager` |
| `pr/runtime-language-packages` | `pr/package-manager` |
| `pr/safe-mode-packages` | `pr/package-manager` |
| `pr/script-packages` | `pr/package-manager` |
| `pr/sd-storage-packages` | `pr/package-manager` |
| `pr/storage-packages` | upstream only |
| `pr/usb-storage-packages` | `pr/package-manager` |
| `pr/usb-uvc-packages` | `pr/package-manager` |
| `pr/web-server-idf-packages` | `pr/package-manager` |
| `pr/web-server-packages` | `pr/package-manager` |
| `pr/wifi-packages` | `pr/package-manager` |
