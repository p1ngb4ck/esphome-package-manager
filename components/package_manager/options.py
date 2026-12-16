from __future__ import annotations

import logging
from typing import Any

import voluptuous as vol

from esphome.core import CORE, ID, Lambda, TimePeriod

ENTITY_KEYS = {
    "internal", "disabled_by_default", "icon", "entity_category", "device_class", "state_class", "unit_of_measurement",
    "force_update", "expire_after", "web_server", "device_id", "mqtt_id",
}
SKIP_KEYS = {"id", "platform", "setup_priority"} | ENTITY_KEYS
MAX_GPIO = 64


def _extract(validator: Any) -> list[str] | None:
    from esphome.schema_extractors import SCHEMA_EXTRACT

    candidates = [validator]
    if isinstance(validator, vol.All):
        candidates += list(validator.validators)
    for candidate in candidates:
        if not callable(candidate) or isinstance(candidate, vol.Schema):
            continue
        try:
            found = candidate(SCHEMA_EXTRACT)
        except Exception:
            continue
        if isinstance(found, dict) and found:
            return [str(key) for key in found]
        if isinstance(found, (list, tuple)) and found and all(isinstance(v, (str, int, float)) for v in found):
            return [str(v) for v in found]
    return None


def _range(validator: Any) -> list[str] | None:
    if not isinstance(validator, vol.All):
        return None
    for candidate in validator.validators:
        if isinstance(candidate, vol.Range) and (candidate.min is not None or candidate.max is not None):
            return [f"{'' if candidate.min is None else candidate.min}..{'' if candidate.max is None else candidate.max}"]
    return None


def _pin_numbers(node: Any, skip: set[int], found: set[int]) -> None:
    if id(node) in skip:
        return
    if isinstance(node, dict):
        if "number" in node and isinstance(node.get("number"), int) and "mode" in node:
            found.add(node["number"])
        for value in node.values():
            _pin_numbers(value, skip, found)
    elif isinstance(node, list):
        for value in node:
            _pin_numbers(value, skip, found)


def free_pins(package_confs: list[Any]) -> list[str]:
    from esphome import pins

    used: set[int] = set()
    _pin_numbers(CORE.config, {id(conf) for conf in package_confs}, used)
    logger = logging.getLogger("esphome")
    level = logger.level
    logger.setLevel(logging.ERROR)
    valid = []
    try:
        for number in range(MAX_GPIO):
            if number in used:
                continue
            try:
                pins.internal_gpio_output_pin_schema(number)
            except Exception:
                continue
            valid.append(f"GPIO{number}")
    finally:
        logger.setLevel(level)
    return valid


def _clean(text: str) -> str:
    return text.replace("\t", " ").replace("\n", " ").replace("\r", " ")


def _enum_map(validator: Any) -> dict[str, str] | None:
    from esphome.schema_extractors import SCHEMA_EXTRACT

    candidates = [validator]
    if isinstance(validator, vol.All):
        candidates += list(validator.validators)
    for candidate in candidates:
        if not callable(candidate) or isinstance(candidate, vol.Schema):
            continue
        try:
            found = candidate(SCHEMA_EXTRACT)
        except Exception:
            continue
        if isinstance(found, dict) and found:
            return {str(key): str(value) for key, value in found.items()}
    return None


def _walk(schema: Any, conf: dict, prefix: str, var: str | None, pin_list: list[str], options: list[dict],
          outer: str | None = None, parent: str | None = None) -> None:
    if isinstance(schema, vol.All):
        schema = next((item for item in schema.validators if isinstance(item, vol.Schema)), None)
    if not isinstance(schema, vol.Schema) or not isinstance(schema.schema, dict):
        return
    if isinstance(conf.get("id"), ID):
        var = conf["id"].id
    for key, validator in schema.schema.items():
        name = str(getattr(key, "schema", key))
        if name in SKIP_KEYS or name not in conf:
            continue
        value = conf[name]
        path = f"{prefix}{name}"
        if isinstance(value, ID):
            if not value.is_declaration:
                options.append({"path": path, "kind": "ref", "value": value.id, "allowed": [], "var": var, "key": name,
                                "outer": outer, "parent": parent, "enum": None})
            continue
        if isinstance(value, (Lambda, list)):
            continue
        if isinstance(value, dict):
            if isinstance(value.get("number"), int) and "mode" in value:
                pin = value["id"].id if isinstance(value.get("id"), ID) else None
                options.append({"path": path, "kind": "pin", "value": f"GPIO{value['number']}", "allowed": pin_list,
                                "var": pin, "key": "pin"})
            else:
                inner = value["id"].id if isinstance(value.get("id"), ID) else None
                if inner is not None and var is not None:
                    options.append({"path": f"{path}.enabled", "kind": "bool", "value": "true",
                                    "allowed": ["true", "false"], "var": inner, "key": "enabled", "outer": var,
                                    "parent": name, "enum": None})
                _walk(validator, value, f"{path}.", var, pin_list, options, var, name)
            continue
        enum = None
        if isinstance(value, bool):
            kind, allowed = "bool", ["true", "false"]
        elif isinstance(value, TimePeriod):
            kind, allowed = "time", []
            value = f"{value.total_milliseconds}ms"
        elif isinstance(value, int):
            kind, allowed = "int", _range(validator) or []
        elif isinstance(value, float):
            kind, allowed = "float", _range(validator) or []
        else:
            choices = _extract(validator)
            enum = _enum_map(validator)
            kind, allowed = ("enum", choices) if choices else ("string", [])
        if name == "address" and kind == "int":
            value = f"0x{value:02X}"
        options.append({"path": path, "kind": kind, "value": str(value), "allowed": allowed, "var": var, "key": name,
                        "enum": enum, "outer": outer, "parent": parent})


def option_line(option: dict) -> str:
    return "\t".join((option["path"], option["kind"], _clean(option["value"]), _clean(",".join(option["allowed"])),
                      "1" if option.get("editable") else "0"))


def package_options(jobs: list[tuple[str, Any, Any]]) -> list[dict]:
    confs = [conf for _name, _component, conf in jobs if isinstance(conf, dict)]
    pin_list = free_pins(confs)
    options: list[dict] = []
    counts: dict[str, int] = {}
    for name, component, conf in jobs:
        if not isinstance(conf, dict):
            continue
        index = counts.get(name, 0)
        counts[name] = index + 1
        _walk(component.config_schema, conf, f"{name}.{index}.", None, pin_list, options)
    return options
