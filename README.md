# preferences: settings live where they should

Core settings stay in the internal NVS and package settings go to an external NVS, so a broken or removed package cannot
damage the system's own settings.

## What it brings

- `external_nvs` routes flash-backed preferences to an external NVS store; `keep_early` names the components that read
  theirs before the storages are up; `use_internal_nvs: false` closes the internal namespace once everything is external.
- Package installs write their settings through the storage worker, with no flash erase or commit on the main loop.
- `nvs_backup_dir`: where the NVS backup is kept.

## Most important options

```yaml
preferences:
  external_nvs: settings_nvs
```

```yaml
preferences:
  external_nvs: settings_nvs
  keep_early: [wifi_component]
```

```yaml
preferences:
  external_nvs: settings_nvs
  use_internal_nvs: false
  nvs_backup_dir: /sdcard/backup
```

[All options](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md#preferences).

---

Needs: `pr/binary-storage-packages` for `external_nvs`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
