# LVGL with packages

Packages add whole apps to the display: their own pages, widgets and actions.

## What it brings

- Pages, widgets and event callbacks of a package are removed when it stops; another page is shown if its page was
  open, and the page indices follow.
- With packages configured, every widget type is available to packages, also the ones the firmware itself does not use.
- `add_on_resume_callback`: code that refreshes its UI after LVGL was paused.
- While LVGL is paused nothing of LVGL may be touched, so package stops are refused meanwhile.
- `config_cache`: the computed widget state is generated once, kept in the default package store and loaded at boot.

## Most important options

```yaml
lvgl:
  config_cache: true
```

```yaml
package_manager:
  packages:
    my_app:
      file: apps/my_app.yaml
      title: My app
      section: Apps
```

`config_cache` defaults to `false`.

---

Needs: `pr/package-manager`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
