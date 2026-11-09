# Packages in the web server

With `package_manager` in the configuration and `web_server` at `version: 3`, the page gets a **Packages card** and a
REST interface, so everything works from a browser, without Home Assistant or a display.

## What it brings

- The card: installed packages, install from repositories with progress, upload of an `.ipk`, hold, the recovery mark,
  repositories, package settings, package stores with their free space.
- REST under `/api/packages/`, behind the web server's authentication: every function also available on the API and
  MQTT ([table](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md#interfaces)).

## Options

None: there is no switch, the card appears when both components are configured.

```yaml
web_server:
  version: 3

package_manager:
  directory: /sdcard/packages
```

---

Needs: `pr/package-manager`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
