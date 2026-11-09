# package_handler: named functions a package can call

A package is compiled once and cannot know a function its own configuration has not declared. `package_handler` is the
small bridge: the firmware names a function, any package can call it by name.

```yaml
package_handler:
  - name: show_message
    lambda: |-
      ESP_LOGI("handler", "%s", text.c_str());
      return true;
```

From a package, or from the firmware:

```yaml
- package_manager.call:
    name: show_message
    text: Hello
```

```yaml
- package_manager.call:
    name: set_level
    number: 128
```

`text` and `number` are both optional. The lambda gets `text` (`std::string`) and `number` (`int`) and returns `bool`.

---

Needs: `pr/package-manager`.

Part of [esphome-package-manager](https://github.com/p1ngb4ck/esphome-package-manager): the whole topic and every branch are in its README, every option in [ALL-OPTIONS.md](https://github.com/p1ngb4ck/esphome-package-manager/blob/main/ALL-OPTIONS.md).
