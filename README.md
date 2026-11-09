# nfs_client: package disks on a share

## What it brings

- The mount runs on the storage worker, actions only request it; nothing network-related blocks the boot.
- A package disk file on a share is usable like one on SD.

## Options

No package-specific options.

---

Needs: `pr/package-manager`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
