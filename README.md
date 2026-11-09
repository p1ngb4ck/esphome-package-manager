# esphome OTA platform: write progress

With the update from PSRAM the slow part is no longer the transfer but writing the flash. Without this change a client
sees 100 % and then waits.

## What it brings

- The client shows a second bar, `Writing at flash`, per percent of the flash write. `espota2` understands it; a client
  that does not ask for it sees the protocol as before.
- The device reports the received bytes and marks the write phase (`get_update_size()`, `is_writing()`), so a UI can show
  both phases.

## Options

None.

---

Needs: `pr/ota-packages`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
