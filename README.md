# improv_serial: repair over a cable

When nothing else works, a USB cable still does. Improv serial answers recovery commands for tools and installers.

## What it brings

- Serial recovery commands: system state (running and boot partition, version, NVS usage, NVS guard result), NVS list,
  erase, guard request and reset, reboot.
- Which way each entity reaches Home Assistant, per entity or for all, over serial (`both`, `api`, `mqtt`).
- `identity`: device name, friendly name and MQTT broker read and set over serial and stored in NVS, so a pre-built
  firmware gets its identity at first setup.

## Most important options

```yaml
improv_serial:
```

```yaml
improv_serial:
  identity:
    namespace: identity
```

[All options](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md#improv_serial).

---

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
