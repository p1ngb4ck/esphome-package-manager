# firmware_update: flash a firmware from a storage

An update does not have to come over the network: a file on an SD card, a USB stick or a share is enough, so a device can
be repaired without a computer.

## What it brings

- The OTA platform `firmware_update` flashes an image from any mounted storage, through the storage worker.
- It reads an ESPHome manifest (path and MD5) from the storage, checks the MD5 through the OTA backend and optionally the
  project name in the image head.
- It reports progress like any OTA platform and updates the running firmware from PSRAM like every other update.

## Most important options

```yaml
ota:
  - platform: firmware_update
    id: fw_file
    path: /sdcard/firmware.bin
```

```yaml
ota:
  - platform: firmware_update
    id: fw_file
    allow_partition_access: true
```

```yaml
button:
  - platform: template
    name: Flash firmware
    on_press:
      - firmware_update.flash:
          id: fw_file
          path: /usb/firmware.bin
```

[All options](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md#firmware_update).

---

Needs: `pr/package-manager` for the storage worker.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
