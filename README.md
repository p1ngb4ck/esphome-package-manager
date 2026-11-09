# sd_storage: package disks on SD

A package disk on SD works only if the card is really up when the packages load.

## What it brings

- The card is mounted on the storage worker, never on the main loop.
- The removable-media event: a default package store on SD is waited for during boot.
- A card that comes up as standard capacity is power-cycled once and mounted again.

## Options

No package-specific options.

---

Needs: `pr/package-manager`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
