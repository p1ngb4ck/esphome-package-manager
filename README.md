# safe_mode: one firmware, in tiers

Instead of a second recovery firmware, the same firmware starts through tiers and stays at the last one that came up.
The core system, safe mode and partitions are a documentation topic of their own; this page covers the options and what
they mean for packages.

## The tiers

| Tier | What runs |
|---|---|
| core | connection and reflash only: network, API with the coredump actions, OTA, mDNS, logger, improv serial, plus `core_components` |
| recovery | `keep_components`, `keep_ids` and everything from `includes`: storages, UI, backup, flashing from storages |
| normal | everything, then the packages |

Packages do not start in a safe tier. A tier that fails to start is retried `num_attempts` times, then the device stays
at the last tier that came up. Going safe and going back to normal happen in place, without a reboot.

## Most important options

```yaml
safe_mode:
  keep_components: [sd_storage, usb_storage, binary_storage, web_server]
  includes: [recovery_ui.yaml]
```

```yaml
safe_mode:
  core_components: [status_led]
  keep_ids: [recovery_page]
  wait_for_usb:
    timeout: 30s
```

```yaml
safe_mode:
  num_attempts: 5
  boot_is_good_after: 2min
  on_safe_mode:
    - logger.log: "safe mode"
  on_normal_mode:
    - logger.log: "normal mode"
```

Without `keep_components`, `keep_ids` and `includes` there is no split and `safe_mode` behaves as in ESPHome.

Actions: `safe_mode.enter`, `safe_mode.leave`, `safe_mode.mark_successful`.

[All options](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md#safe_mode).

---

Needs: `pr/core-safe-mode-tiers`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
