# esp32: the firmware runs from PSRAM

The switch that makes everything else possible: a firmware executing from PSRAM can overwrite its own flash, and flash
work no longer turns the PSRAM cache off.

## What it brings

- `execute_from_psram`: the application runs from PSRAM on chips that support it.
- `components_in_psram`: the component objects, often 100 KB and more, go to PSRAM instead of internal RAM.
- Partition tables without an `otadata` partition work without errors at every boot.
- Core settings stay in the internal NVS, package settings can go to an external NVS.
- A coredump partition in a custom table is recognised.

## Most important options

```yaml
esp32:
  variant: esp32p4
  framework:
    type: esp-idf
    advanced:
      execute_from_psram: true
```

```yaml
esp32:
  variant: esp32p4
  framework:
    type: esp-idf
    advanced:
      execute_from_psram: true
      components_in_psram: true
```

```yaml
esp32:
  variant: esp32p4
  partitions: partitions.csv
  framework:
    type: esp-idf
    advanced:
      execute_from_psram: true
```

A partition table with one app partition and the package partition:

```
nvs,      data, nvs,      0x9000,  0x5000
app,      app,  factory,  0x10000, 0x800000
packages, data, 0x40,     ,        0x600000
coredump, data, coredump, ,        0x10000
```

The label `packages` is what the package manager looks for, the subtype is free.

[All options](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md#esp32).

---

Needs: `psram:` configured for `execute_from_psram`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
