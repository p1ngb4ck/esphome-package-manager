# usb_storage: package disks on USB

## What it brings

- A scan-done event after a quiet window restarted by every USB device event, so a package store on USB is waited for
  exactly as long as it takes.
- The free space of the stick itself is reported.

## Options

No package-specific options.

---

Needs: `pr/package-manager`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
