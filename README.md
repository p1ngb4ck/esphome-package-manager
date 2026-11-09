# Storage for packages

Package installs, package disks and package settings go through the storage interface and its worker task, so that none
of it blocks the main loop.

## What it brings

- **Installs never stop the device.** Flash erases, writes and NVS commits of an install run on the storage worker, one
  at a time, with their results delivered back on the main loop.
- **File and NVS work is queued, not refused.** Callers do not have to retry.
- **Package disks on any path storage**: raw store files on SD, USB or a network share, opened on demand.
- **Removable media are known**: `Storage::removable_media` and a registry event when the removable scans are done, so a
  default store on removable media is waited for instead of failing at boot.

## Options

The storage component itself is documented in
[esphome-storage-interface](https://github.com/p1ngb4ck/esphome-storage-interface). `package_manager` requests the
worker it needs; nothing has to be configured for it.

---

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
