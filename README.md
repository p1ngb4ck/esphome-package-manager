# Home Assistant API with packages

## What it brings

Packages register user-defined actions and entities at runtime. API clients are told to relist when that set changes,
the actions of a stopped package disappear again, and clients are accepted only once the tier the device is heading for
is up, so a client never sees a half-started device. Objects that do not exist yet in a safe tier are checked before use.

## Options

None specific to packages.

---

Needs: `pr/package-manager`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
