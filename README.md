# esp32_hosted update: the C6 can always be reflashed

A P4 reaches its Wi-Fi and Bluetooth through a C6 coprocessor. If that firmware is broken there is no network to repair
it over, so the update path may not depend on the coprocessor working.

## What it brings

- **Firmware from a storage** (`type: storage`): a plain file or a manifest, next to `embedded` and `http`.
- **Serial as a second route** (`serial:`): the P4 flashes the C6 over UART with the boot pin under its control, even if
  the C6 no longer boots. It can be turned on at runtime.
- **Every image goes to PSRAM first and is verified** before the C6 is touched; a wrong image is refused before Wi-Fi
  or safe mode are affected.
- **Safe mode around the flash** (`safe_mode_id`): the device goes safe with the network it still has, and back to normal
  after a good flash.
- **Progress** for a UI (`on_progress`).

## Most important options

```yaml
update:
  - platform: esp32_hosted
    id: c6_update
    type: storage
    source: /sdcard/c6/manifest.json
```

```yaml
update:
  - platform: esp32_hosted
    id: c6_update
    type: http
    source: https://example.org/c6/manifest.json
    safe_mode_id: my_safe_mode
    on_progress:
      - logger.log:
          format: "C6 update %.0f%%"
          args: [x]
```

```yaml
update:
  - platform: esp32_hosted
    id: c6_update
    type: storage
    source: /sdcard/c6/factory.bin
    sha256: 0000000000000000000000000000000000000000000000000000000000000000
    serial:
      uart_num: 1
      tx_pin: GPIO14
      rx_pin: GPIO15
      boot_pin: GPIO16
      enabled: true
```

The serial route writes from address 0, so it takes a factory image with its partition table.

[All options](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md#esp32_hosted-update).

---

Needs: `pr/package-manager` for the storage worker.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
