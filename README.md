# esphome-package-manager

## Purpose
ESPHome as a base system with installable packages: a pre-built firmware flashed from a web page, apps and drivers
installed on the device later, plain ESPHome underneath. Packages are built with the firmware and match it exactly;
updates go into PSRAM and safe mode runs in tiers.

## How it works
- Every document named under `package_manager: packages:` is built as its own package next to the firmware and
  published with each build; a data partition `packages` and storages hold the installed packages.
- `package_manager` installs, runs, stops and removes packages from repositories (signatures checked) and loads their
  code, `package_handler` gives packages named firmware functions, `api_core` and `commands` one list of commands for
  every interface, `web_packages`, `web_settings` and `web_publishing` are its pages in the web server.
- Core changes make registrations undoable and entities addable at runtime, so a stopped package leaves nothing
  behind in `api`, `mqtt`, `lvgl`, `web_server`, `script`, `interval` and the other extended components.
- OTA is received into PSRAM and written from there (one app partition); safe mode runs in tiers in place.
- The firmware can update itself from its repositories (an `update` entity), or from one update file: on a storage, over
  OTA, from the web page, and also on a device that runs official ESPHome.
- `io_expander` makes the pins of an IO expander chip usable as pins of other packages.
- The changes to the ESPHome core and to components of ESPHome and of the other topics are in [`patches/`](patches).
- The core changes cannot come through `external_components`: install
  [`p1ngb4ck/esphome`](https://github.com/p1ngb4ck/esphome) `dev`, which contains all of it.

## Quick start
Chips: ESP32, ESP32-S2, ESP32-S3, ESP32-P4
Needs: `p1ngb4ck/esphome` `dev` as the whole ESPHome install (the core changes cannot come through
`external_components`): `pip install https://github.com/p1ngb4ck/esphome/archive/dev.zip`.
```yaml
storage:
http_request:
  id: http_client
package_manager:
  http_request_id: http_client
  repositories:
    - name: main
      url: https://example.org/esphome-packages
```
Packages built with the firmware: `packages: {my_sensor: my_sensor.yaml}` and a data partition named `packages`.

## Main options

| Option | What it does | Default |
|---|---|---|
| [`package_manager: packages`](ALL-OPTIONS.md) | documents built as packages: a file, or `file`, `title` ... | - |
| [`repositories`](ALL-OPTIONS.md) | package repositories: `name`, `url` | - |
| [`http_request_id`](ALL-OPTIONS.md) | the `http_request` used for downloads | - |
| [`update: platform: package_manager`](ALL-OPTIONS.md#update-of-the-firmware) | the firmware's own update | - |
| [`io_expander`](ALL-OPTIONS.md#io_expander) | an IO expander chip as a pin source for packages | - |
| [`esp32: ... execute_from_psram`](ALL-OPTIONS.md) | firmware runs from PSRAM; one app partition | - |
| [`safe_mode: keep_components`](ALL-OPTIONS.md) | components kept in the safe mode tier | - |
| [`safe_mode: includes`](ALL-OPTIONS.md) | documents built into safe mode (e.g. a recovery UI) | - |
| [`safe_mode: wait_for_usb`](ALL-OPTIONS.md) | wait for USB storage before safe mode decides | - |

Every option, action and interface: [ALL-OPTIONS.md](ALL-OPTIONS.md).

## Catalog
- Components: `package_manager`
  ([folder](https://github.com/p1ngb4ck/esphome-package-manager/tree/main/components/package_manager)),
  `package_handler`
  ([folder](https://github.com/p1ngb4ck/esphome-package-manager/tree/main/components/package_handler)),
  `api_core`, `commands`, `io_expander`, `web_packages`, `web_settings`, `web_publishing`
  ([folders](https://github.com/p1ngb4ck/esphome-package-manager/tree/main/components)).
- Patches ([folder](https://github.com/p1ngb4ck/esphome-package-manager/tree/main/patches)): `core.patch` changes the
  ESPHome core, `components/<name>.patch` one component each (see [Patches](#patches)).
- Branches: [main][main], [pr/core-runtime-entities][core-runtime-entities],
  [pr/core-undoable-registrations][core-undoable-registrations], [pr/core-safe-mode-tiers][core-safe-mode-tiers],
  [pr/build-packages][build-packages], [pr/storage-packages][storage-packages], [pr/package-manager][pm],
  [pr/package-manager-web][package-manager-web], [pr/package-handler-packages][package-handler-packages],
  [pr/esp32-packages][esp32-packages], [pr/ota-packages][ota-packages], [pr/esphome-packages][esphome-packages],
  [pr/firmware-update-packages][firmware-update-packages], [pr/esp32-hosted-packages][esp32-hosted-packages],
  [pr/improv-serial-packages][improv-serial-packages], [pr/http-request-packages][http-request-packages],
  [pr/safe-mode-packages][safe-mode-packages], [pr/binary-storage-packages][binary-storage-packages],
  [pr/preferences-packages][preferences-packages], [pr/sd-storage-packages][sd-storage-packages],
  [pr/usb-storage-packages][usb-storage-packages], [pr/nfs-client-packages][nfs-client-packages],
  [pr/api-packages][api-packages], [pr/mqtt-packages][mqtt-packages], [pr/lvgl-packages][lvgl-packages],
  [pr/web-server-packages][web-server-packages], [pr/web-server-idf-packages][web-server-idf-packages],
  [pr/script-packages][script-packages], [pr/interval-packages][interval-packages],
  [pr/wifi-packages][wifi-packages], [pr/ethernet-packages][ethernet-packages], [pr/network-packages][network-packages],
  [pr/camera-packages][camera-packages], [pr/esp32-camera-packages][esp32-camera-packages],
  [pr/mipi-csi-packages][mipi-csi-packages], [pr/usb-uvc-packages][usb-uvc-packages],
  [pr/runtime-language-packages][runtime-language-packages].
- Needed: the whole install `p1ngb4ck/esphome` `dev`; it contains the topic repos this system uses:
  [esphome-storage-interface](https://github.com/p1ngb4ck/esphome-storage-interface) (`storage`, `web_server`),
  [esphome-storage-drivers](https://github.com/p1ngb4ck/esphome-storage-drivers) (`preferences`, `binary_storage`),
  [esphome-network](https://github.com/p1ngb4ck/esphome-network) (`network`, `mqtt`),
  [esphome-esp32-platform](https://github.com/p1ngb4ck/esphome-esp32-platform) (`esp32`),
  [esphome-uart-tcp](https://github.com/p1ngb4ck/esphome-uart-tcp) (`noise`).
- All topics together: [`p1ngb4ck/esphome`](https://github.com/p1ngb4ck/esphome) `dev`.

[main]: https://github.com/p1ngb4ck/esphome-package-manager/tree/main
[core-runtime-entities]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/core-runtime-entities
[cre]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/core-runtime-entities
[core-undoable-registrations]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/core-undoable-registrations
[core-safe-mode-tiers]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/core-safe-mode-tiers
[build-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/build-packages
[storage-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/storage-packages
[pm]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/package-manager
[package-manager-web]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/package-manager-web
[package-handler-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/package-handler-packages
[esp32-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/esp32-packages
[ota-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/ota-packages
[esphome-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/esphome-packages
[firmware-update-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/firmware-update-packages
[esp32-hosted-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/esp32-hosted-packages
[improv-serial-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/improv-serial-packages
[http-request-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/http-request-packages
[safe-mode-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/safe-mode-packages
[binary-storage-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/binary-storage-packages
[preferences-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/preferences-packages
[sd-storage-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/sd-storage-packages
[usb-storage-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/usb-storage-packages
[nfs-client-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/nfs-client-packages
[api-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/api-packages
[mqtt-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/mqtt-packages
[lvgl-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/lvgl-packages
[web-server-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/web-server-packages
[web-server-idf-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/web-server-idf-packages
[script-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/script-packages
[interval-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/interval-packages
[wifi-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/wifi-packages
[ethernet-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/ethernet-packages
[network-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/network-packages
[camera-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/camera-packages
[esp32-camera-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/esp32-camera-packages
[mipi-csi-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/mipi-csi-packages
[usb-uvc-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/usb-uvc-packages
[runtime-language-packages]: https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/runtime-language-packages

---

# Detailed version

ESPHome as a base system with installable packages: a firmware that is pre-built and flashed from a web page, apps and
drivers installed on the device later, and still plain ESPHome underneath. Every configuration keeps working,
everything stays modifiable.

## Why

- **Pre-built firmware as the goal.** A device can be set up without a build environment and without writing YAML.
- **Installing every component, hopefully, in the future.** What works as a package today shows the way for the rest.
- **Finished projects for end users.** Installing apps, together with a web flasher and pre-built firmwares, makes
  really end-user-ready projects possible.
- **Still a completely modifiable and extendable base**, fully compatible with ESPHome.

## How

- **Away from splitting the flash for OTA.** An update is received completely into PSRAM and written from there, with
  progress in the UI, from storages too (`execute_from_psram`, [OTA][ota-packages],
  [firmware_update][firmware-update-packages]).
- **The C6 can always be flashed.** Serial flashing of the coprocessor and updates from a storage extend the ways to
  reach it ([esp32_hosted][esp32-hosted-packages]).
- **An extra partition for packages, the package manager and build changes** allow packages from repositories
  ([package_manager][pm], [build][build-packages]).
- **Packages are built together with the firmware** and published automatically for every build. A package matches
  exactly the firmware it was built with, so what a device is offered always fits.

## What

Beyond the package system itself, this is the base a device can be built on:

- **Broad hardware drivers**: USB drivers beyond upstream
  ([esphome-usb-host](https://github.com/p1ngb4ck/esphome-usb-host),
  [esphome-usb-drivers](https://github.com/p1ngb4ck/esphome-usb-drivers)), Bluetooth including offloading to the C6
  ([esphome-bluetooth](https://github.com/p1ngb4ck/esphome-bluetooth)), new displays
  ([esphome-mipi-display](https://github.com/p1ngb4ck/esphome-mipi-display)), `usb_hid` completed on NonaSuomy's base
  with our layout additions ([esphome-hid](https://github.com/p1ngb4ck/esphome-hid)), `usb_ethernet`.
- **Apps**: SIP phone ([esphome-phone](https://github.com/p1ngb4ck/esphome-phone)), messenger
  ([esphome-messenger](https://github.com/p1ngb4ck/esphome-messenger)), games
  ([esphome-emulator](https://github.com/p1ngb4ck/esphome-emulator)), camera app, settings UI with assistants, and the
  apps one expects: editor, file manager, log viewer.

## When

Close to the first public beta. Most of the features above work well; the page with the installer follows once the few
remaining points are done.

## Examples

Chips: ESP32, ESP32-S2, ESP32-S3, ESP32-P4 (`package_manager` is ESP-IDF only; `execute_from_psram` needs a chip with
PSRAM).

The package system needs its own core: install ESPHome from `p1ngb4ck/esphome` `dev` as a whole
(`external_components` brings components only, the core and build changes ([foundations](#foundations)) come with the
ESPHome install). That install contains every topic repo; `storage` and `web_server` are those of
[esphome-storage-interface](https://github.com/p1ngb4ck/esphome-storage-interface), `preferences` that of
[esphome-storage-drivers](https://github.com/p1ngb4ck/esphome-storage-drivers), the `mqtt` publish ways those of
[esphome-network](https://github.com/p1ngb4ck/esphome-network). This repository's own `main` does not build as a
whole install.

```yaml
storage:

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
`packages`.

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

## Patches

ESPHome `dev` at `d09d54a773`, with the components of every topic repo's `main` in place and all patches applied, is
`p1ngb4ck/esphome` `dev`. A patch holds only what the package system changes: unload registrations and hooks, code
generation per package, entities added at runtime, safe mode in tiers, the command list.

```
git apply patches/core.patch patches/components/*.patch
```

The patches of ESPHome's own components `debug`, `esp32_camera`, `esphome`, `http_request`, `interval`, `microphone_http_stream`, `ota`, `output`,
`prometheus`, `remote_base`, `safe_mode` and `script` apply to ESPHome's version, all others to the version in their
topic repo.

## Branches

One branch per change, each with a detailed README: open a branch to read what it brings. The branches show how each
change started; the current state is `main`. Base: ESPHome `dev` at `d09d54a773`.

### Foundations

What the package manager builds on.

| Branch | What it brings |
|---|---|
| [`pr/core-runtime-entities`][cre] | Entities, device classes, units, icons added and removed at runtime |
| [`pr/core-undoable-registrations`][core-undoable-registrations] | Everything a package registers can be taken back |
| [`pr/core-safe-mode-tiers`][core-safe-mode-tiers] | Code generation and startup for one firmware in tiers |
| [`pr/build-packages`][build-packages] | Build changes around the package build |
| [`pr/storage-packages`][storage-packages] | Installs and package disks through the storage worker |

### The package system

| Branch | What it brings |
|---|---|
| [`pr/package-manager`][pm] | `package_manager`: build, install, run, stop, remove; repositories, signatures, stores |
| [`pr/package-manager-web`][package-manager-web] | Packages card and REST interface |
| [`pr/package-handler-packages`][package-handler-packages] | Named firmware functions a package can call |

### Updates and safe mode

| Branch | What it brings |
|---|---|
| [`pr/esp32-packages`][esp32-packages] | Firmware runs from PSRAM; partition tables with one app |
| [`pr/ota-packages`][ota-packages] | OTA received into PSRAM, one app partition |
| [`pr/esphome-packages`][esphome-packages] | OTA write progress for the client |
| [`pr/firmware-update-packages`][firmware-update-packages] | Flash a firmware from a storage |
| [`pr/esp32-hosted-packages`][esp32-hosted-packages] | C6 firmware from a storage or over serial |
| [`pr/improv-serial-packages`][improv-serial-packages] | Repair and identity over a cable |
| [`pr/http-request-packages`][http-request-packages] | Update manifests with several builds |
| [`pr/safe-mode-packages`][safe-mode-packages] | Safe mode in tiers, in place |

### Storage and settings

| Branch | What it brings |
|---|---|
| [`pr/binary-storage-packages`][binary-storage-packages] | External NVS for package settings |
| [`pr/preferences-packages`][preferences-packages] | Core and package settings separated |
| [`pr/sd-storage-packages`][sd-storage-packages] | Package disks on SD |
| [`pr/usb-storage-packages`][usb-storage-packages] | Package disks on USB |
| [`pr/nfs-client-packages`][nfs-client-packages] | Package disks on a share |

### Components that packages extend

What a package registers in these is removed when it stops.

| Branch | Component |
|---|---|
| [`pr/api-packages`][api-packages] | `api` |
| [`pr/mqtt-packages`][mqtt-packages] | `mqtt` |
| [`pr/lvgl-packages`][lvgl-packages] | `lvgl` |
| [`pr/web-server-packages`][web-server-packages] | `web_server` |
| [`pr/web-server-idf-packages`][web-server-idf-packages] | `web_server_idf` |
| [`pr/script-packages`][script-packages] | `script` |
| [`pr/interval-packages`][interval-packages] | `interval` |
| [`pr/wifi-packages`][wifi-packages] | `wifi` |
| [`pr/ethernet-packages`][ethernet-packages] | `ethernet` |
| [`pr/network-packages`][network-packages] | `network` |
| [`pr/camera-packages`][camera-packages] | `camera` |
| [`pr/esp32-camera-packages`][esp32-camera-packages] | `esp32_camera` |
| [`pr/mipi-csi-packages`][mipi-csi-packages] | `mipi_csi` |
| [`pr/usb-uvc-packages`][usb-uvc-packages] | `usb_uvc` |
| [`pr/runtime-language-packages`][runtime-language-packages] | `runtime_language` |

Bluetooth is a documentation topic of its own: [esphome-bluetooth](https://github.com/p1ngb4ck/esphome-bluetooth).
The core system with safe mode and partitions is described in this repository's branches
[`pr/core-safe-mode-tiers`][core-safe-mode-tiers], [`pr/safe-mode-packages`][safe-mode-packages] and
[`pr/esp32-packages`][esp32-packages].

## License

- ESPHome's own files, also where this repository changes them: the [ESPHome License](LICENSE) (MIT for the Python
  code and everything else, GPLv3 for the C++ runtime files).
- New files written for this repository (new components, their code, tests and documentation): MIT,
  [LICENSE-MIT](LICENSE-MIT).

## Thanks

Signatures are checked with libsodium (ISC).
Everyone this project builds on: [ATTRIBUTIONS.md](https://github.com/p1ngb4ck/esphome/blob/dev/ATTRIBUTIONS.md).

## Branch structure

`main` holds this topic's own components in `components/` and its changes to everything else in `patches/`. Each `pr/`
branch holds one part of this topic and says in its `BRANCH.md` what it is based on.

The foundations `pr/core-runtime-entities`, `pr/core-undoable-registrations`, `pr/core-safe-mode-tiers`,
`pr/build-packages` and `pr/storage-packages` change the ESPHome core, the build and `storage`, no component of this
topic: these branches hold no `components/`; their change is in `patches/core.patch` of `main`. A `*-packages` branch
holds the component it names whole, with the package system's part in it.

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
| `pr/package-manager` | the five foundations (below) |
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

`pr/package-manager` is based on `pr/build-packages`, `pr/core-runtime-entities`, `pr/core-safe-mode-tiers`,
`pr/core-undoable-registrations`, `pr/storage-packages`.
