# OTA from PSRAM

ESPHome keeps two app partitions so that the running firmware can write the other one, which splits the flash in half.
Here the firmware updates itself: the flash holds one large app partition, and the space saved is free for packages.

## What it brings

- **The whole image is received into PSRAM first.** The flash is touched only after a complete, valid image has arrived;
  an aborted download changes nothing.
- **Progress in the UI**: the write phase is reported per percent through the OTA state listeners, on the device as well
  as to the client.
- **The same path for every OTA platform**: the `esphome` platform, and `firmware_update` from a storage.

## Requirements

`execute_from_psram: true` (see [`pr/esp32-packages`](https://github.com/p1ngb4ck/esphome-package-manager/tree/pr/esp32-packages)): the firmware runs from PSRAM, so
it can overwrite its own flash. Without it, ESPHome's normal OTA stays as it is.

## Options

None of its own. `on_begin`, `on_progress`, `on_end`, `on_error`, `on_abort` and `on_state_change` work as before and
also see the write phase.

```yaml
ota:
  - platform: esphome
    on_progress:
      - lvgl.bar.update:
          id: update_bar
          value: !lambda return x;
```

---

Needs: `pr/esp32-packages`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
