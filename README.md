# binary_storage: package settings and stores

## What it brings

- **The NVS store is ready early enough.** Entities restore their values at hardware priority; the external NVS is set
  up before that, so settings are never read as defaults.
- **NVS writes never block**: settings and erases are queued as batches on the storage worker.

## Options

An external NVS is a `format: nvs` region of a `binary_storage` device, used with
[`preferences: external_nvs:`](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md#preferences).

---

Needs: `pr/package-manager`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
