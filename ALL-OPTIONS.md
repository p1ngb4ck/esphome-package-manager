# All options

Every option, action and interface of the package system. The overview is in the [README](README.md).

ESP-IDF only. Package code runs from PSRAM, so `psram:` must be configured.

## `package_manager`

| Option | Default | Description |
|---|---|---|
| `directory` | - | Full path of a storage folder, without a trailing `/`, at most 63 characters. The default download folder. |
| `http_request_id` | - | An `http_request` component. Needed for `repositories` and for installs from repositories. |
| `packages` | `{}` | `name: file` or `name: {...}` (below). Each document is built as its own package with the firmware. |
| `repositories` | - | Up to 8 repositories, below. |
| `api` | on when `api:` exists | The Home Assistant API actions. `true` without `api:` is an error. |
| `mqtt` | on when `mqtt:` exists | The MQTT interface. `true` without `mqtt:` is an error. |

Package names: a-z first, then a-z, 0-9, `_`, at most 23 characters.

Long form of a package:

| Option | Default | Description |
|---|---|---|
| `file` | required | The YAML document of the package. |
| `depends` | `[]` | Packages it needs; they must be other entries of `packages`. |
| `after` | `[]` | Packages it starts after when they are installed; it needs none of them. |
| `title` | the name made readable | Shown in the lists, 1 to 63 characters. |
| `section` | `Apps` | `Apps`, `Emulators`, `Sensors` or `Libraries`. |
| `required` | `false` | A required package that cannot start enters safe mode. |

Repository:

| Option | Default | Description |
|---|---|---|
| `name` | required | 1 to 23 characters, unique. |
| `url` | required | `http://` or `https://`, at most 127 characters. |
| `public_key` | - | A usign / signify Ed25519 public key, used instead of the repository's own `signing.pub`. |

### Actions

| Action | Options | What it does |
|---|---|---|
| `package_manager.load` | - | Starts every enabled installed package. |
| `package_manager.install` | `name`, `source`, `version` (at most 15 characters), `abi` (1 to 0xFFFFFFFF, optional), `target` (full path, optional) | Installs the `.ipk` at `source` (full path on any storage). |
| `package_manager.enable` / `package_manager.disable` | `name` | Starts / stops the package and keeps the state. |
| `package_manager.recovery_enable` / `package_manager.recovery_disable` | `name` | Sets or clears the recovery mark kept with the package. Packages do not start in a safe tier. |
| `package_manager.remove` | `name` | Stops the package and frees its slot; refused while another package needs it. |
| `package_manager.call` | `name`, `text`, `number` | Calls a named function ([`package_handler`](#package_handler)). |

### Update of the firmware

`update:` platform `package_manager`: finds a newer build in `updates.json` of the repositories and installs it: check,
safe mode, load into PSRAM, write, restart. The corepackages and the list of the installed packages come along; the
packages are installed again for the new build.

It writes the firmware only in a build with `execute_from_psram`, `http_request_id` at `package_manager`,
`allow_partition_access: true` at `ota: platform: esphome` or `firmware_update`, and safe mode in tiers. It checks
daily and takes stable builds until these settings are changed.

| Option | Default | Description |
|---|---|---|
| `package_manager_id`, `http_request_id` | the only ones | The components it uses. |
| `time_id` | the `time:` if there is one | The clock for daily and weekly checks. |
| `on_change` / `on_progress` / `on_error` | - | Something changed; `x` percent; the update failed. |

| Action | Options | What it does |
|---|---|---|
| `package_manager.update_read` | `on_read` | The state, for a settings page. |
| `package_manager.update_set` | `check` (`0` never, `1` at start, `2` daily, `3` weekly), `channel` (`0` stable, `1` beta, `2` dev), `automatic` | Settings, kept on the device. |
| `package_manager.update_check` | - | Checks now. |
| `package_manager.update_start` | `file` (optional) | Installs the offer, or the update file at this path. |
| `package_manager.update_file_read` | `file`, `on_read` (`firmware_id`, `revision`, `size_kb`, `packages`, `problem`) | Reads what an update file holds; an empty `problem` = it fits. |

An update file holds the firmware and the corepackages of one board in one file. It is also taken by `ota:` (ESPHome
and web server) and `firmware_update`, and by a device with official ESPHome: there the firmware moves itself to its own
partition table at its first start.

### Firmware id

Every compile gets its own firmware id. A package carries the id of the firmware it was built with and is installed only
into exactly that firmware. Repositories hold one directory per firmware id.

### Stores

The `packages` partition is store 0. Up to 3 package disks (raw files on SD, USB or a share) are further stores, created
with `disk_create` and added with `disk_add`. `default_store` chooses the default store, `install_store` where installs
go. A store on removable media is waited for at boot. A default store that cannot be loaded once the storages are up
enters safe mode; a non-default store only makes its packages unavailable.

## Interfaces

Every function on each interface:

| Function | HA API action | MQTT `op` | REST |
|---|---|---|---|
| installed list | `package_list` | `list` | `GET /api/packages/list` |
| install (`source` empty: from the repositories) | `package_install` (`source`, `name`, `package_version`, `abi`, `target`) | `install` (`source`, `name`, `version`, `abi`, `target`) | `POST /api/packages/install` |
| enable / disable / remove | `package_enable` / `package_disable` / `package_remove` (`name`) | `enable` / `disable` / `remove` | `POST /api/packages/<op>` |
| recovery mark | `package_recovery` (`name`, `recovery`) | `recovery` | `POST /api/packages/recovery` |
| hold | `package_hold` (`name`, `hold`) | `hold` / `unhold` | `POST /api/packages/hold`, `unhold` |
| info | `package_info` (`name`) | `info` | `GET /api/packages/info?name=` |
| files | `package_files` (`name`) | `files` | `GET /api/packages/files?name=` |
| options | `package_options` (`name`) | `options` | `GET /api/packages/options?name=` |
| set option | `package_option_set` (`name`, `path`, `value`) | `option_set` | `POST /api/packages/option_set` |
| find | `package_find` (`query`) | `find` (`query`) | `GET /api/packages/find?q=` |
| depends / whatdepends / whatdependsrec | `package_depends` / `package_whatdepends` / `package_whatdependsrec` (`name`) | same names | `GET /api/packages/<op>?name=` |
| architecture | `package_architecture` | `architecture` | `GET /api/packages/architecture` |
| available | `package_available` | `available` | `GET /api/packages/available` |
| refresh | `package_refresh` | `refresh` | `POST /api/packages/refresh` |
| repositories | `package_repo_add` (`name`, `url`, `public_key`), `package_repo_delete` (`name`), `package_repo_enable` (`name`, `enabled`) | `repo_add`, `repo_delete`, `repo_enable` | `POST /api/packages/repo_add`, ... |
| download | `package_download` (`name`, `folder`) | `download` | `POST /api/packages/download` |
| download folder | `package_download_folder` (`folder`) | `download_folder` | `POST /api/packages/download_folder` |
| package disks | `package_disk_create` (`path`, `size_mb`), `package_disk_add` (`path`), `package_disk_forget` (`path`) | `disk_create`, `disk_add`, `disk_forget` | `POST /api/packages/disk_create`, ... |
| default / install store | `package_default_store` (`store`), `package_install_store` (`store`) | `default_store`, `install_store` | `POST /api/packages/default_store`, ... |
| reset (only in safe mode) | `package_manager_reset` | - | - |
| format the partition (only in safe mode) | `package_partition_format` | - | - |

MQTT: commands as JSON on `<prefix>/package/cmd`, results on `<prefix>/package/result`, the installed list on
`<prefix>/package/state`. The HA actions answer with JSON. REST sits behind the web server's authentication.

## `io_expander`

Gives the pins of an IO expander chip to the packages: a pin option that takes any pin then accepts `<name>:<pin>`
beside a GPIO, and a pin with one user is refused to a second one.

| Option | Default | Description |
|---|---|---|
| `chip` | required | `xl9535`, `tca9555`, `pca9554`, `pca6416a`, `pca9505`, `pcf8574`, `pcf8575`, `mcp23008`, `mcp23016`, `mcp23017`, `mcp23s08`, `mcp23s17`, `pi4ioe5v6408`, `ch422g`, `ch423`, `sx1509`, `max6956` or `waveshare_io_ch32v003`. |
| `expander_id` | required | The expander component of ESPHome. |
| `name` | required | The name of its package, at most 23 characters. |
| `levels` | - | Set at the start, in this order, separated by commas: `2:1` = pin 2 high, `~10` = wait 10 ms (at most 100), a pin alone = wired on the board, not offered. |

Actions for a settings page: `package_manager.pin_hubs_read`, `package_manager.pin_hub_wiring_read`,
`package_manager.pin_hub_wiring_save`.

## `package_handler`

```yaml
package_handler:
  - name: my_function
    lambda: |-
      return true;
```

| Option | Default | Description |
|---|---|---|
| `name` | required | 1 to 63 characters. |
| `lambda` | required | Arguments `text` (`std::string`) and `number` (`int`), returns `bool`. |

## `safe_mode`

| Option | Default | Description |
|---|---|---|
| `boot_is_good_after` | `1min` | A boot counts as good after this time. |
| `boot_is_good_on_shutdown` | `true` | An orderly shutdown counts as a good boot. |
| `disabled` | `false` | No safe mode. |
| `num_attempts` | `10` | Failed boots before safe mode. |
| `reboot_timeout` | `5min` | Reboot out of safe mode after this time. |
| `core_components` | `[]` | Components added to the core tier. |
| `keep_components` | `[]` | Components of the recovery tier. |
| `keep_ids` | `[]` | IDs of the recovery tier. |
| `includes` | `[]` | YAML documents that make up the recovery tier. |
| `wait_for_usb` | - | `timeout` (default `30s`): the normal tier waits for the removable scans. |
| `on_safe_mode` / `on_normal_mode` | - | Automations when the mode changes. |

The split into tiers needs `keep_components`, `keep_ids` or `includes`. Actions: `safe_mode.enter`, `safe_mode.leave`,
`safe_mode.mark_successful`. Condition, only with the split: `safe_mode.is_active`.

## `firmware_update`

OTA platform.

| Option | Default | Description |
|---|---|---|
| `path` | - | Absolute path of the image on a storage. |
| `allow_partition_access` | `false` | Partition table and combined pre-fill images. |

Plus the triggers of every OTA platform: `on_begin`, `on_progress`, `on_end`, `on_error`, `on_abort`, `on_state_change`.
Action `firmware_update.flash` (`id`, optional `path`). In a build that can write its own
firmware with `update: platform: package_manager` it takes an [update file](#update-of-the-firmware); a plain app image
is refused then.

## `esp32`

Under `framework: advanced:`:

| Option | Default | Description |
|---|---|---|
| `execute_from_psram` | `false` | The firmware runs from PSRAM; needs PSRAM and a chip that supports it. Enables the update from PSRAM. |
| `components_in_psram` | `false` | The component objects in PSRAM; needs `execute_from_psram`. |
| `nvs_cache_in_psram` | - | The NVS cache in PSRAM. |

`partitions: <file>` takes a CSV. `packages` is the label the package manager looks for, with any data subtype.

## `esp32_hosted` update

`update:` platform `esp32_hosted`, by `type`:

| `type` | Options |
|---|---|
| `embedded` | `path` or `url` (http / https), `sha256` (required) |
| `http` | `source` (URL), `http_request_id`; `releases: true`: the list `coprocessor-updates.json` of the repositories, stock or Bluetooth offload ([esphome-network](https://github.com/p1ngb4ck/esphome-network/blob/main/CONFIGURATION.md#released-firmware-stock-or-bluetooth-offload)) |
| `storage` | `source` (a storage path), `sha256` (required unless `source` is a `.json` manifest) |

For every type:

| Option | Default | Description |
|---|---|---|
| `serial` | - | The serial route, below. |
| `safe_mode_id` | - | Safe mode around the update, with `safe_mode` configured. |
| `on_progress` | - | Automation with `x`. |

`serial`:

| Option | Default | Description |
|---|---|---|
| `baud_rate` | `460800` | 115200 to 2000000. |
| `enabled` | `false` | Whether the serial route is on; port and boot pin are chosen on the device. |

ESP32-H2 and ESP32-P4.

## `improv_serial`

| Option | Default | Description |
|---|---|---|
| `identity` | - | `namespace` (required, 1 to 15 characters): the NVS namespace of the identity. ESP32 only. |

## `preferences`

| Option | Default | Description |
|---|---|---|
| `flash_write_interval` | `60s` | Unchanged from ESPHome. |
| `storage_backend` | - | Through the storage KeyValueStorage interface, same format. ESP32 only. |
| `external_nvs` | - | The id of a `format: nvs` region of `binary_storage`. ESP32 only. |
| `keep_early` | - | Components whose preferences are read before the storage stage. ESP32 only. |
| `use_internal_nvs` | - | `false` only with `external_nvs`. ESP32 only. |
| `nvs_backup_dir` | - | Where the NVS backup is kept, 2 to 96 characters. ESP32 only. |

## `lvgl`

| Option | Default | Description |
|---|---|---|
| `config_cache` | `false` | Computed widget state generated once, kept in the default store and loaded at boot. |

## `web_server`

No new option. The Packages card and REST interface appear with `version: 3` and `package_manager`.

## Repositories

```
index.json                                 every firmware: id, board, device, version, date, packages
<firmware id>/Packages                     opkg index of that firmware's packages
<firmware id>/Packages.gz                  the same, gzip
<firmware id>/Packages.sig                 Ed25519 signature (usign format) of the SHA-256 of Packages
<firmware id>/<name>_<version>_<arch>.ipk  the packages
```

Refresh reads the repository's `signing.pub` (its root) and `<firmware id>/Packages.sig`, then `Packages.gz`, else
`Packages`, as it streams in; only this firmware's entries are kept. The signature only marks the repository and its
packages signed or unsigned (`signed` in the lists); an unsigned index loads as well, and no key is in the firmware.
Install from a repository downloads the `.ipk` with progress, checks its SHA-256 from the index and installs what it
needs first.

Publishing: the device builder publishes after every compile on a host where `~/.config/esphome-packages/` holds
`repository` (the repository's git URL), `deploy_key` (push access) and optionally `signing.sec`: only the packages of
that compile's firmware id go into `<firmware id>/`, signed, then pushed. The publisher
(`python -m esphome_device_builder.helpers.package_publish`) has `keygen --out NAME` and `publish`.

## `files`

At install the `.ipk`'s data entries (from its `sha256sums`) are kept with the package and removed with it. Package
settings are stored in the NVS.
