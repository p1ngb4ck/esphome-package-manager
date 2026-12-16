from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
from typing import Any

from esphome.const import CONF_ANY, CONF_DEFAULT, CONF_FILE, CONF_ICON, CONF_PLATFORM
from esphome.config_helpers import defined_in as _defined_in, range_document as _range_document
from esphome.core import CORE, ID, EsphomeError, Lambda

GLUE_DIR = "component_libs"
PASS_ENV = "ESPHOME_PACKAGE_PASS"
CORE_ENV = "ESPHOME_PACKAGE_CORE"
TOOLCHAIN_ENV = "ESPHOME_PACKAGE_TOOLCHAIN"
CONF_DEPENDS = "depends"
CONF_FEATURES = "features"
CONF_REQUIRES = "requires"
CONF_TITLE = "title"
CONF_SECTION = "section"
CONF_ON_DEMAND = "on_demand"
SECTIONS = ("Apps", "Emulators", "Sensors", "Libraries", "Developer")
FEATURES_MAX = 480


def package_title(name: str, entry: dict[str, Any]) -> str:
    title = entry.get(CONF_TITLE) or name.replace("_", " ")
    return title[:1].upper() + title[1:]
CORE_SUFFIX = "__core"
EXTEND = {"api", "esphome", "lvgl"}
LOOKUP = {"script"}

_REGISTER_COMPONENT = re.compile(r"\bApp\.register_component_\(\s*(\w+)\s*(?:,\s*(\d+)\s*)?\);")
_REGISTER_ENTITY = re.compile(r"\bApp\.register_(\w+)\(\s*(\w+)\s*(,.*)?\);\s*$", re.S)
_CONFIGURE_ENTITY = re.compile(r"\b(\w+)->configure_entity_\((.*)\);\s*$", re.S)
_ENTITY_HASH = re.compile(
    r'(\s*(?:ESPHOME_PSTR\(\s*"(?:[^"\\]|\\.)*"\s*\)|"(?:[^"\\]|\\.)*"|[\w:]+)\s*,\s*)(\d+)(?:[uU][lL]?|[lL][uU]?)?(\s*,)',
    re.S,
)
_PACKED = re.compile(r"(,\s*)(\d+)(?:[uU][lL]?|[lL][uU]?)?(\s*\)\s*;\s*)$", re.S)
_TRAILING_COMMENT = re.compile(r";[ \t]*//[^\n]*$")
_ENTITY_TYPE = re.compile(r"ENTITY_(?:CONTROLLER_)?TYPE_\(\s*[^,]+,\s*(\w+)\s*,")
_ENTITY_COMPONENT = re.compile(r"ENTITY_(?:CONTROLLER_)?TYPE_\(\s*(\w+)::")
_CATEGORIES = (("device_classes", 0, 0), ("units", 1, 8), ("icons", 2, 16))
_INCLUDE = re.compile(r"^\s*(#include\b|using\s+namespace\b|using\s+[\w:]+\s*;)")
_CORE_ONLY_INCLUDES = ("esphome/core/controller_dispatch.h",)
_LOCAL_NAMES = re.compile(
    r"(?:^[ \t]*|[;{(,]\s*)(?:const\s+)?(?:auto|[A-Za-z_][\w:]*(?:<[^;={}]*?>)?)\s*(?:const\s*)?(?:[*&]+\s*|(?<=\s))([A-Za-z_]\w*)\s*(?=[=;{(\[,)])",
    re.M,
)
_LV_CREATE = re.compile(r"^\s*(\w+)\s*=\s*lv_\w+_create\((.*)\)\s*;\s*$", re.S)
_CREATES = re.compile(r"^\s*(?:new\b|[^()=]*=(?!=))")


def package_pass() -> bool:
    return PASS_ENV in os.environ


KEY_FILE_PACKAGES = "package_manager_file_packages"


def add_file_package(item: dict[str, Any]) -> None:
    items = CORE.data.setdefault(KEY_FILE_PACKAGES, [])
    if all(known["package"] != item["package"] for known in items):
        items.append(item)


def file_package_items(abi: int) -> list[dict[str, Any]]:
    return [
        {"ids": [], "options": [], "depends": [], **item, "kind": "file", "abi": abi}
        for item in CORE.data.get(KEY_FILE_PACKAGES, [])
    ]


def _entity_header() -> str:
    import esphome.core as esphome_core

    return (Path(esphome_core.__file__).parent / "entity_types.h").read_text(encoding="utf-8")


def entity_domains() -> list[str]:
    components = Path(__file__).resolve().parent.parent
    names = {name.rstrip("_") for name in _ENTITY_COMPONENT.findall(_entity_header())}
    return sorted(name for name in names if (components / name / "__init__.py").is_file())


def _entity_singulars() -> set[str]:
    return set(_ENTITY_TYPE.findall(_entity_header()))


def depend_names(depends: list[Any]) -> list[str]:
    names: list[str] = []
    for dep in depends:
        names += dep[CONF_ANY] if isinstance(dep, dict) else [dep]
    return names


def all_depends(entry: dict[str, Any]) -> list[str]:
    names = depend_names(entry[CONF_DEPENDS])
    for feature in entry.get(CONF_FEATURES, {}).values():
        names += depend_names(feature[CONF_DEPENDS])
    return names


def dependencies(packages: dict[str, Any], name: str) -> list[str]:
    ordered: list[str] = []

    def visit(current: str) -> None:
        for dep in all_depends(packages[current]):
            if dep not in ordered:
                visit(dep)
                ordered.append(dep)

    visit(name)
    return ordered


def required_dependencies(packages: dict[str, Any], name: str) -> list[str]:
    ordered: list[str] = []

    def visit(current: str) -> None:
        for dep in packages[current][CONF_DEPENDS]:
            if not isinstance(dep, dict) and dep not in ordered:
                visit(dep)
                ordered.append(dep)

    visit(name)
    return ordered


def optional_dependencies(packages: dict[str, Any], name: str) -> list[str]:
    required = set(required_dependencies(packages, name))
    return [dep for dep in dependencies(packages, name) if dep not in required]


def _depend_token(dep: Any) -> str:
    return "|".join(dep[CONF_ANY]) if isinstance(dep, dict) else dep


def control_depends(packages: dict[str, Any], name: str) -> list[str]:
    groups = [_depend_token(dep) for dep in packages[name][CONF_DEPENDS] if isinstance(dep, dict)]
    return list(dict.fromkeys([*required_dependencies(packages, name), *groups]))


def feature_text(entry: dict[str, Any]) -> str:
    return ";".join(
        f"{feature}={int(conf[CONF_DEFAULT])}={package_title(feature, conf)}="
        + ",".join(_depend_token(dep) for dep in conf[CONF_DEPENDS])
        + ("=" + ",".join(conf[CONF_REQUIRES]) if conf.get(CONF_REQUIRES) else "")
        for feature, conf in entry.get(CONF_FEATURES, {}).items()
    )


def _feature_plan(entry: dict[str, Any]) -> dict[str, Any] | None:
    features = entry.get(CONF_FEATURES, {})
    if not features:
        return None
    return {
        "ids": list(features),
        "defaults": ",".join(feature for feature, conf in features.items() if conf[CONF_DEFAULT]),
        "requires": {
            feature: list(conf[CONF_REQUIRES]) for feature, conf in features.items() if conf.get(CONF_REQUIRES)
        },
    }


PACKAGE_DOCUMENTS: set[str] = set()


def _mine(found: set[str], target: str) -> bool:
    return target in found and not (found & (PACKAGE_DOCUMENTS - {target}))


def _whole_domain(domain: str, target: str) -> bool:
    found = _defined_in(CORE.config.get(domain))
    return bool(found) and found <= {target}


def _owned(declared: Any, path: list[Any], target: str) -> bool:
    if declared.is_manual:
        document = _range_document(declared.id)
        if document is not None:
            return document == target
    for depth in range(len(path) - 1, 0, -1):
        if depth == 1 and path[0] in EXTEND and not _whole_domain(path[0], target):
            return False
        try:
            node = CORE.config.get_nested_item(path[:depth])
        except Exception:
            return False
        documents = _defined_in(node)
        if documents:
            return _mine(documents, target)
    return False


def _order(packages: dict[str, Any]) -> list[str]:
    order: list[str] = []
    for name in packages:
        for dep in [*dependencies(packages, name), name]:
            if dep not in order:
                order.append(dep)
    return order


def lib_package(component: str) -> str:
    return "lib_" + re.sub(r"\W", "_", component.split("/")[-1])[:19]


def build_packages(packages: dict[str, Any]) -> list[dict[str, Any]]:
    from esphome.components.esp32.const import KEY_COMPONENTS, KEY_ESP32

    from . import exports

    base_components = set(CORE.data[KEY_ESP32].get(KEY_COMPONENTS, {}))
    libs = Path(CORE.relative_build_path(GLUE_DIR))
    for stale in [*libs.glob("*.item.json"), *libs.glob("*.exports.json")]:
        stale.unlink()
    ids = exports.core_ids()
    exports.manifest(ids)
    language = CORE.data.get("runtime_language", {}).get("keys", [])
    (libs / "language_keys.json").write_text(json.dumps(language), encoding="utf-8")
    by_document = {str(Path(packages[name][CONF_FILE]).resolve()): name for name in packages}
    shared: dict[str, list[str]] = {}
    for component, documents in CORE.data.get(KEY_PLACEMENT, {}).get("users", {}).items():
        users = [by_document[document] for document in documents if document in by_document]
        if users:
            shared[component] = users
    current = {comp_package(component) for component in shared}
    for folder in libs.glob("comp_*"):
        if folder.is_dir() and folder.suffix != ".obj" and folder.name not in current:
            shutil.rmtree(folder)
    for component in shared:
        _copy_component(component, libs / comp_package(component) / "src")
        (libs / f"{comp_package(component)}.exports.json").write_text("{}\n", encoding="utf-8")
    plan = [
        {
            "name": name,
            "document": str(Path(packages[name][CONF_FILE]).resolve()),
            "depends": [
                *(comp_package(component) for component, users in sorted(shared.items()) if name in users),
                *dependencies(packages, name),
            ],
            "optional": optional_dependencies(packages, name),
            "control": control_depends(packages, name),
            "features": _feature_plan(packages[name]),
            "components": sorted(component for component, users in shared.items() if name in users),
        }
        for name in _order(packages)
    ]
    (libs / "passes.json").write_text(json.dumps(plan), encoding="utf-8")
    _report(plan, shared)
    if _pass_host is not None:
        _run_pass_host()
    else:
        for index in range(len(plan)):
            _run_pass(libs, index)
    items = []
    lib_items: dict[str, dict[str, Any]] = {}
    for entry in plan:
        name = entry["name"]
        item = json.loads((libs / f"{name}.item.json").read_text(encoding="utf-8"))
        properties = item.pop("properties")
        for file_item in item.pop("file_packages", []):
            add_file_package(file_item)
        needed = sorted(set(properties.get("idf_components", {})) - base_components)
        for component in needed:
            spec = properties["idf_components"][component]
            lib_items.setdefault(component, {
                "package": lib_package(component),
                "version": "0+" + hashlib.sha256(json.dumps([component, spec], sort_keys=True).encode()).hexdigest()[:8],
                "lib": component,
                "override_path": spec.get("override_path"),
                "components": [],
                "ids": [],
                "depends": [],
            })
        exports.apply_properties(properties)
        texts = item.pop("language_keys")
        if texts:
            from esphome.components import runtime_language

            for text in texts:
                runtime_language.register_text(text)
        for platform, count in item.pop("platform_counts").items():
            CORE.platform_counts[platform] += count
        item["title"] = package_title(name, packages[name])
        if CONF_SECTION in packages[name]:
            item["section"] = packages[name][CONF_SECTION]
        if packages[name].get(CONF_ON_DEMAND):
            item["on_demand"] = True
        if CONF_ICON in packages[name]:
            item["icon"] = packages[name][CONF_ICON]
        item["depends"] = [
            dep.replace("_", "-") for dep in [*(comp_package(c) for c in entry["components"]), *entry["control"]]
        ] + [lib_package(component).replace("_", "-") for component in needed]
        item["optional"] = entry["optional"]
        features = feature_text(packages[name])
        if features:
            item["features"] = features
        items.append(item)
    comp_items = [_comp_item(component, users, shared, libs) for component, users in sorted(shared.items())]
    for comp_item, users in zip(comp_items, (users for _component, users in sorted(shared.items()))):
        if all(packages[user].get(CONF_ON_DEMAND) for user in users):
            comp_item["on_demand"] = True
    items = [*lib_items.values(), *comp_items, *items]
    for platform in _entity_singulars():
        if platform != "singular" and not CORE.platform_counts[platform]:
            CORE.platform_counts[platform] = 1
    imported = {line.split()[0] for item in items for line in item.get("ids", [])}
    abi = exports.emit({name: text for name, text in ids.items() if name in imported})
    for item in items:
        item["abi"] = abi
    items += file_package_items(abi)
    write_manifest(libs, items)
    return items


def write_manifest(libs: Path, items: list[dict[str, Any]]) -> None:
    (libs / "manifest.json").write_text(json.dumps(items, indent=1) + "\n", encoding="utf-8")
    key = [{field: value for field, value in item.items() if field != "abi"} for item in items]
    _write_if_changed(libs / "manifest.key", (json.dumps(key, indent=1) + "\n").encode("utf-8"))


def _filter_list(config: Any, path: list[Any], items: list[Any], owned) -> list[Any]:
    removed = [index for index, item in enumerate(items) if owned(item)]
    if not removed:
        return items
    gone = set(removed)
    size = len(path)
    declared = []
    for declared_id, id_path in config.declare_ids:
        if len(id_path) > size and list(id_path[:size]) == path and isinstance(id_path[size], int):
            index = id_path[size]
            if index in gone:
                continue
            shift = sum(1 for item in removed if item < index)
            if shift:
                id_path = [*id_path[:size], index - shift, *id_path[size + 1 :]]
        declared.append((declared_id, id_path))
    config.declare_ids[:] = declared
    return [item for index, item in enumerate(items) if index not in gone]


KEY_PLACEMENT = "package_manager_placement"
COMP_DEPS_FILE = "comp_deps.txt"


def comp_package(component: str) -> str:
    return "comp_" + component


def _copy_component(
    component: str, source_root: Path, headers_only: bool = False, kept: set[Path] | None = None
) -> list[str]:
    from esphome import loader

    platforms = CORE.data.get(KEY_PLACEMENT, {}).get("platforms", {}).get(component, [])
    manifests = [loader.get_component(component), *(loader.get_platform(domain, component) for domain in platforms)]
    headers: list[str] = []
    for manifest in manifests:
        for resource in manifest.resources if manifest is not None else []:
            target = Path(resource.package.replace(".", "/")) / resource.resource
            if headers_only and target.suffix not in (".h", ".hpp"):
                continue
            with resource.path() as source:
                _write_if_changed(source_root / target, Path(source).read_bytes())
            if kept is not None:
                kept.add(source_root / target)
            if target.suffix in (".h", ".hpp"):
                headers.append(f'#include "{target.as_posix()}"')
    return headers


def _comp_item(component: str, users: list[str], shared: dict[str, list[str]], libs: Path) -> dict[str, Any]:
    name = comp_package(component)
    root = libs / name
    kept: set[Path] = set()
    headers = _copy_component(component, root / "src", kept=kept)
    loads = _component_deps(component)
    _write_if_changed(root / COMP_DEPS_FILE, "\n".join(sorted(comp_package(c) for c in loads if c in shared)).encode("utf-8"))
    for other in sorted(set(shared) - {component}):
        _copy_component(other, root / "src", headers_only=True, kept=kept)
    for stale in [path for path in (root / "src").rglob("*") if path.is_file() and path not in kept]:
        stale.unlink()
    include = root / "include"
    (include / "esphome" / "core").mkdir(parents=True, exist_ok=True)
    _drop_stale_include(include)
    _write_if_changed(
        include / "esphome" / "core" / "defines.h",
        (libs / users[0] / "include" / "esphome" / "core" / "defines.h").read_bytes(),
    )
    core_header = Path(CORE.relative_src_path("esphome.h")).resolve().as_posix()
    _write_if_changed(
        include / "esphome.h",
        ("#pragma once\n" + f'#include "{core_header}"\n' + "\n".join(headers) + "\n").encode("utf-8"),
    )
    glue = libs / f"{name}.lib.cpp"
    tables_file = libs / f"{name}.tables.cpp"
    tables = tables_file.read_text(encoding="utf-8") if tables_file.is_file() else ""
    _write_if_changed(
        glue,
        "\n".join(
            [
                '#include "esphome.h"',
                '#include "esphome/components/package_manager/module_abi.h"',
                '__attribute__((visibility("hidden"))) void *__dso_handle = &__dso_handle;',
                tables,
                'extern "C" MODULE_EXPORT uint32_t module_init(const module_host_api_t *host) {',
                "  return host != nullptr && host->abi_version == ESPHOME_MODULE_ABI_VERSION ? ESPHOME_MODULE_ABI_VERSION : 0;",
                "}",
                'extern "C" MODULE_EXPORT uint32_t module_stop(void) { return 1; }',
                'extern "C" MODULE_EXPORT void module_deinit(void) {}',
                "",
            ]
        ).encode("utf-8"),
    )
    digest = hashlib.sha256()
    digest.update(tables.encode("utf-8"))
    for path in sorted((root / "src").rglob("*")):
        if path.is_file():
            digest.update(path.read_bytes())
    return {
        "package": name,
        "version": "0+" + digest.hexdigest()[:8],
        "title": f"Component {component}",
        "glue": str(glue),
        "include": str(include),
        "sources": str(root / "src"),
        "components": [component],
        "ids": [],
        "options": [],
        "depends": [comp_package(other).replace("_", "-") for other in sorted(loads) if other in shared],
        "manager_api": False,
    }


def _report(plan: list[dict[str, Any]], shared: dict[str, list[str]]) -> None:
    import logging

    log = logging.getLogger(__name__)
    for entry in plan:
        log.info(
            "package_manager: package %s - components it uses: %s; depends: %s",
            entry["name"],
            ", ".join(entry["components"]) or "none",
            ", ".join(entry["depends"]) or "none",
        )
    for component, users in sorted(shared.items()):
        log.info("package_manager: component %s used by %s: package %s", component, ", ".join(users), comp_package(component))


def _component_loads(name: str, conf: Any) -> list[str]:
    import inspect

    from esphome import loader

    domain, _, platform = name.partition(".")
    manifest = loader.get_platform(domain, platform) if platform else loader.get_component(domain)
    if manifest is None:
        return []
    auto_load = manifest.auto_load
    if callable(auto_load):
        try:
            auto_load = auto_load(conf) if inspect.signature(auto_load).parameters else auto_load()
        except (KeyError, TypeError, AttributeError):
            auto_load = []
    return [*manifest.dependencies, *auto_load]


def _closure(config: Any, roots: list[tuple[str, Any]], edges: dict[str, set[str]] | None = None) -> set[str]:
    seen: set[str] = set()
    found: set[str] = set()
    stack = list(roots)
    while stack:
        name, conf = stack.pop()
        if name in seen:
            continue
        seen.add(name)
        domain, _, platform = name.partition(".")
        found.add(domain)
        if platform:
            found.add(platform)
            stack.append((platform, config.get(platform)))
        loads = _component_loads(name, conf)
        if edges is not None:
            targets = edges.setdefault(platform or domain, set())
            for load in loads:
                load_domain, _, load_platform = load.partition(".")
                targets.add(load_platform or load_domain)
        stack.extend((load, config.get(load.partition(".")[0])) for load in loads)
    return found


def place_components(config: Any, targets: set[str]) -> dict[str, Any]:
    def owner_of(node: Any) -> str | None:
        found = _defined_in(node)
        mine = found & targets
        return next(iter(mine)) if len(mine) == 1 and not (found - targets) else None

    roots: dict[str | None, list[tuple[str, Any]]] = {None: []}
    for domain, conf in config.items():
        if isinstance(conf, list):
            for entry in conf:
                part = roots.setdefault(owner_of(entry), [])
                part.append((domain, None))
                if isinstance(entry, dict) and CONF_PLATFORM in entry:
                    part.append((f"{domain}.{entry[CONF_PLATFORM]}", entry))
        elif _defined_in(conf):
            roots.setdefault(owner_of(conf), []).append((domain, conf))
    from esphome import loader

    def has_sources(component: str) -> bool:
        manifest = loader.get_component(component)
        return manifest is not None and any(
            resource.resource.endswith((".c", ".cpp", ".h", ".hpp")) for resource in manifest.resources
        )

    edges: dict[str, set[str]] = {}
    core_needed = _closure(config, roots.pop(None), edges)
    users: dict[str, list[str]] = {}
    for document, found in roots.items():
        for component in sorted(_closure(config, found, edges) - core_needed):
            if has_sources(component):
                users.setdefault(component, []).append(document)
    platforms: dict[str, set[str]] = {}
    for found in roots.values():
        for name, _conf in found:
            domain, _, platform = name.partition(".")
            if platform in users:
                platforms.setdefault(platform, set()).add(domain)
    return {
        "core": sorted(core_needed),
        "users": users,
        "edges": {name: sorted(loads) for name, loads in edges.items()},
        "platforms": {name: sorted(domains) for name, domains in platforms.items()},
    }


def _component_deps(component: str) -> set[str]:
    edges = CORE.data.get(KEY_PLACEMENT, {}).get("edges", {})
    found: set[str] = set()
    stack = list(edges.get(component, []))
    while stack:
        name = stack.pop()
        if name in found or name == component:
            continue
        found.add(name)
        stack.extend(edges.get(name, []))
    return found


def remove_package_nodes(config: Any, documents: list[Path]) -> None:
    targets = {str(document) for document in documents}

    def owned(node: Any) -> bool:
        found = _defined_in(node)
        return bool(found & targets)

    placement = place_components(config, targets)
    CORE.data[KEY_PLACEMENT] = placement
    before = {declared.id for declared, _path in config.declare_ids}
    _remove_nodes(config, owned, lambda document: document in targets)
    moved = set(placement["users"])
    for domain in [domain for domain in config if domain in moved and not _defined_in(config[domain])]:
        config.declare_ids[:] = [item for item in config.declare_ids if not item[1] or item[1][0] != domain]
        del config[domain]
    CORE.loaded_integrations.difference_update(moved)
    CORE.loaded_platforms.difference_update(
        {platform for platform in CORE.loaded_platforms if platform.rpartition("/")[2] in moved}
    )
    removed = before - {declared.id for declared, _path in config.declare_ids}
    if "lvgl" in config:
        from esphome.components.lvgl.defines import get_lv_images_used

        images = get_lv_images_used()
        images.difference_update({image for image in images if image.id in removed})
    mqtt = config.get("mqtt")
    if isinstance(mqtt, dict) and mqtt.get("_publish"):
        mqtt["_publish"] = [entry for entry in mqtt["_publish"] if str(entry[0]) not in removed]
    references: list[str] = []
    stack: list[tuple[Any, list[Any]]] = [(config, [])]
    while stack:
        node, path = stack.pop()
        if isinstance(node, ID):
            if not node.is_declaration and node.id in removed:
                references.append(f"{node.id} at {'->'.join(str(part) for part in path)}")
        elif isinstance(node, dict):
            stack.extend((value, [*path, key]) for key, value in node.items())
        elif isinstance(node, (list, tuple)):
            stack.extend((value, [*path, index]) for index, value in enumerate(node))
    if references:
        raise EsphomeError(
            "package_manager: the core config names package objects (the core may not use them; it calls a package "
            "through package_manager.call / package_manager::call, the package answers with package_handler): "
            + "; ".join(sorted(references))
        )


def _remove_nodes(config: Any, owned, owned_by) -> None:
    for domain in list(config):
        conf = config[domain]
        found = _defined_in(conf)
        if domain == "api" and isinstance(conf, dict) and found and all(owned_by(document) for document in found):
            config.declare_ids[:] = [item for item in config.declare_ids if not item[1] or item[1][0] != domain]
            del config[domain]
        elif domain == "api" and isinstance(conf, dict) and "actions" in conf:
            conf["actions"] = _filter_list(config, [domain, "actions"], conf["actions"], owned)
        elif domain == "esphome":
            for key in ("on_boot", "on_shutdown"):
                if key in conf:
                    conf[key] = _filter_list(config, [domain, key], conf[key], owned)
        elif domain == "lvgl" and isinstance(conf, list):
            for index, entry in enumerate(conf):
                if "pages" in entry:
                    entry["pages"] = _filter_list(config, [domain, index, "pages"], entry["pages"], owned)
                top = entry.get("top_layer")
                if top and "widgets" in top:
                    top["widgets"] = _filter_list(
                        config, [domain, index, "top_layer", "widgets"], top["widgets"], owned
                    )
        elif isinstance(conf, list):
            config[domain] = _filter_list(config, [domain], conf, owned)
        elif owned(conf):
            config.declare_ids[:] = [item for item in config.declare_ids if not item[1] or item[1][0] != domain]
            del config[domain]


def removal_step(documents: list[Path]) -> Any:
    from esphome.config import ConfigValidationStep

    class RemovePackagesStep(ConfigValidationStep):
        priority = -30.0

        def run(self, result: Any) -> None:
            _start_pass_host(result)
            remove_package_nodes(result, documents)

    return RemovePackagesStep()


_pass_host: tuple[int, int, Any] | None = None


def _close_pass_host() -> None:
    global _pass_host
    if _pass_host is not None:
        os.close(_pass_host[1])
        _pass_host = None


def _start_pass_host(result: Any) -> None:
    global _pass_host
    import traceback

    _close_pass_host()
    if result.errors or not hasattr(os, "fork"):
        return
    sys.stdout.flush()
    sys.stderr.flush()
    output = tempfile.TemporaryFile()
    release, trigger = os.pipe()
    pid = os.fork()
    if pid != 0:
        os.close(release)
        _pass_host = (pid, trigger, output)
        return
    os.close(trigger)
    if not os.read(release, 1):
        os._exit(0)
    os.dup2(output.fileno(), 1)
    os.dup2(output.fileno(), 2)
    os.environ.update({
        PASS_ENV: "1",
        CORE_ENV: str(Path(CORE.build_path).resolve()),
        TOOLCHAIN_ENV: str(CORE.toolchain or ""),
    })
    CORE.config = result
    try:
        result.run_validation_steps()
        if result.errors:
            print(*result.errors, sep="\n")
            rc = 2
        else:
            rc = _pass_run(Path(os.environ[CORE_ENV]) / GLUE_DIR, None)
    except BaseException:
        traceback.print_exc()
        rc = 1
    sys.stdout.flush()
    sys.stderr.flush()
    os._exit(rc)


def _run_pass_host() -> None:
    global _pass_host
    pid, trigger, output = _pass_host
    _pass_host = None
    os.write(trigger, b"1")
    os.close(trigger)
    _, status = os.waitpid(pid, 0)
    if os.waitstatus_to_exitcode(status) != 0:
        output.seek(0)
        text = output.read().decode("utf-8", "replace")
        raise EsphomeError(f"package_manager: package pass failed:\n{text[-8000:]}")


def _run_pass(libs: Path, index: int | None) -> None:
    env = {
        **os.environ,
        PASS_ENV: "1",
        CORE_ENV: str(Path(CORE.build_path).resolve()),
        TOOLCHAIN_ENV: str(CORE.toolchain or ""),
    }
    args = [sys.executable, "-m", __name__, str(Path(CORE.config_path).resolve())]
    if index is not None:
        args.append(str(index))
    result = subprocess.run(args, env=env, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        raise EsphomeError(f"package_manager: package pass failed:\n{(result.stdout + result.stderr)[-8000:]}")


def _extend_part(domain: str, conf: Any, target: str) -> Any:
    def own(item: Any) -> bool:
        return _mine(_defined_in(item), target)

    if domain == "api":
        actions = [action for action in conf.get("actions", []) if own(action)]
        return {**conf, "actions": actions} if actions else None
    if domain == "esphome":
        parts = {key: [entry for entry in conf.get(key, []) if own(entry)] for key in ("on_boot", "on_shutdown")}
        return parts if any(parts.values()) else None
    configs = []
    for config in conf:
        pages = [page for page in config.get("pages", []) if own(page)]
        top = config.get("top_layer") or {}
        widgets = [widget for widget in top.get("widgets", []) if own(widget)]
        if not pages and not widgets:
            continue
        part = {key: value for key, value in config.items() if key not in ("pages", "top_layer", "bottom_layer", "widgets")}
        part["pages"] = pages
        if widgets:
            part["top_layer"] = {**top, "widgets": widgets}
        configs.append(part)
    return configs or None


def _select(target: str, core_domains: set[str]) -> tuple[set[str], dict[str, Any], list[tuple[str, Any, Any]]]:
    from esphome.config import iter_component_configs

    extend = {domain for domain in EXTEND if domain in CORE.config and not (domain not in core_domains and _whole_domain(domain, target))}
    domains = {
        domain
        for domain, conf in CORE.config.items()
        if domain not in core_domains and domain not in extend and (not _defined_in(conf) or _mine(_defined_in(conf), target))
    }
    parts = {domain: _extend_part(domain, CORE.config[domain], target) for domain in extend}
    for domain in LOOKUP:
        if isinstance(CORE.config.get(domain), list):
            parts[domain] = [entry for entry in CORE.config[domain] if _mine(_defined_in(entry), target)] or None
    jobs: list[tuple[str, Any, Any]] = []
    for name, component, conf in iter_component_configs(CORE.config):
        if component.to_code is None:
            continue
        domain = name.split(".")[0]
        if domain == "esphome":
            continue
        if name in parts:
            if parts[name] is not None:
                jobs.append((name, component, parts[name]))
            continue
        if domain in parts:
            continue
        if domain in domains or _mine(_defined_in(conf), target):
            jobs.append((name, component, conf))
    return domains, parts.get("esphome") or {}, jobs


async def _package_manager_api(manager_id: Any) -> None:
    import esphome.codegen as cg

    from . import _add_api_actions

    await _add_api_actions(await cg.get_variable(manager_id))


async def _package_manager_mqtt(manager_id: Any) -> None:
    import esphome.codegen as cg

    cg.add_define("USE_PACKAGE_MANAGER_MQTT")
    var = await cg.get_variable(manager_id)
    cg.add(var.start_mqtt())


async def _triggers_to_code(parts: dict[str, Any]) -> None:
    from esphome import automation
    import esphome.codegen as cg

    for key in ("on_boot", "on_shutdown"):
        for conf in parts.get(key, []):
            trigger = cg.new_Pvariable(conf["trigger_id"], conf.get("priority"))
            await cg.register_component(trigger, conf)
            await automation.build_automation(trigger, [], conf)


async def _publish_to_code(client_id: Any, entries: list[tuple[Any, Any, str]]) -> None:
    from esphome.components.mqtt import PUBLISH_WAY_ENUM
    import esphome.codegen as cg

    client = await cg.get_variable(client_id)
    for entity_id, mqtt_id, way in entries:
        entity = await cg.get_variable(entity_id)
        component = await cg.get_variable(mqtt_id)
        cg.add(client.add_publish_entry(entity, component, PUBLISH_WAY_ENUM[way]))


def _remap_packed(packed: int, core_pools: dict[str, list[str]], strings: list[tuple[int, str]]) -> str:
    from esphome.core.entity_helpers import _get_pool

    pool = _get_pool()
    expression = str(packed & ~0xFFFFFF)
    for attr, category, shift in _CATEGORIES:
        index = (packed >> shift) & 0xFF
        if index == 0:
            continue
        reverse = {value: text for text, value in getattr(pool, attr).items()}
        text = reverse.get(index)
        if text is None:
            continue
        core_list = core_pools.get(attr, [])
        if text in core_list:
            expression += f" | ({core_list.index(text) + 1}u << {shift})"
            continue
        slot = len(strings)
        strings.append((category, text))
        expression += f" | (uint32_t(package_strings_[{slot}]) << {shift})"
    return expression


def _entity(text: str, core_pools, strings, entities: list[tuple[str, str]], singulars: set[str]) -> tuple[str, str | None]:
    register = _REGISTER_ENTITY.search(text)
    if register is not None and register.group(1) not in singulars:
        register = None
    configure = _CONFIGURE_ENTITY.search(text)
    if register is not None:
        entities.append((register.group(1), register.group(2)))
    if register is not None and register.group(3):
        start = register.start(3) + 1
        target = register.group(2)
    elif configure is not None:
        start = configure.start(2)
        target = configure.group(1)
    else:
        return text, None
    hashed = _ENTITY_HASH.match(text, start)
    if hashed is not None:
        text = text[: hashed.start(2)] + "0" + text[hashed.end(2) :]
    packed = _PACKED.search(text)
    if packed is not None:
        remapped = _remap_packed(int(packed.group(2)), core_pools, strings)
        text = text[: packed.start()] + packed.group(1) + remapped + packed.group(3)
    if register is None:
        text = _CONFIGURE_ENTITY.sub(lambda found: f"package_configure_entity_({found.group(1)}, {found.group(2)});", text)
    return text, target


def _write_if_changed(path: Path, data: bytes) -> None:
    if path.is_file() and path.read_bytes() == data:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)


def _drop_stale_include(include: Path) -> None:
    stale = include / "esphome" / "components"
    if stale.is_dir():
        shutil.rmtree(stale)


def _copy_sources(name: str, domains: set[str], libs: Path) -> list[str]:
    from esphome.config import iter_components

    source_root = libs / name / "src"
    headers: list[str] = []
    kept: set[Path] = set()
    for component_name, component in iter_components(CORE.config):
        if component_name.split(".")[0] not in domains and component_name.split(".")[-1] not in domains:
            continue
        for resource in component.resources:
            target = Path(resource.package.replace(".", "/")) / resource.resource
            destination = source_root / target
            with resource.path() as source:
                _write_if_changed(destination, Path(source).read_bytes())
            kept.add(destination)
            if target.suffix in (".h", ".hpp"):
                headers.append(f'#include "{target.as_posix()}"')
    api = CORE.data.get("package_manager_api_in_package")
    mqtt = CORE.data.get("package_manager_mqtt_in_package")
    if api or mqtt:
        own = Path(__file__).parent
        sources = [*own.glob("*.h"), *([own / "api_actions.cpp"] if api else []), *([own / "mqtt_link.cpp"] if mqtt else [])]
        for source in sources:
            destination = source_root / "esphome" / "components" / "package_manager" / source.name
            _write_if_changed(destination, source.read_bytes())
            kept.add(destination)
    if source_root.exists():
        for stale in [path for path in source_root.rglob("*") if path.is_file() and path not in kept]:
            stale.unlink()
    return headers


SETTER_ALIASES = {"address": ("i2c_address",), "i2c_id": ("i2c_bus",), "spi_id": ("spi_parent",),
                  "uart_id": ("uart_parent",)}
SETTER_LITERALS = {"bool": r"(?:true|false)\)", "int": r"-?\d", "float": r"-?[\d.]", "time": r"\d"}


def _option_value(option: dict) -> str | None:
    kind = option["kind"]
    if kind == "bool":
        return 'std::strcmp(v, "true") == 0'
    if kind == "int":
        return "std::strtol(v, nullptr, 0)"
    if kind == "float":
        return "std::strtof(v, nullptr)"
    if kind == "time":
        return "esphome::package_manager::option_ms(v)"
    if kind == "pin":
        return "static_cast<gpio_num_t>(std::atoi(v + 4))"
    return None


def _setter(option: dict, main_texts: list[str]) -> str | None:
    var = option.get("var")
    keys = (option["key"], *SETTER_ALIASES.get(option["key"], ()))
    candidates = [f"{var}->set_{key}(" for key in keys] if var else []
    if option.get("outer") and option.get("parent"):
        candidates += [f"{option['outer']}->set_{option['parent']}_{key}(" for key in keys]
    literal = SETTER_LITERALS.get(option["kind"], "")
    return next((c for c in candidates if any(re.search(re.escape(c) + literal, text) for text in main_texts)), None)


def _option_apply(options: list[dict], main_texts: list[str],
                  external: dict[str, str]) -> tuple[list[str], list[str], dict[str, int]]:
    from . import exports
    from .options import option_line

    lines: list[str] = []
    code: list[str] = []
    names: dict[str, int] = {}
    hashes: dict[str, int] = {}
    for option in options:
        var = option.get("var")
        index = len(lines)
        body = None
        if option["kind"] == "ref":
            target = option["value"]
            if target in external:
                wanted = hashes.setdefault(target, exports.type_hash(external[target]))
                option["allowed"] = sorted(
                    item for item, text in external.items() if hashes.setdefault(item, exports.type_hash(text)) == wanted
                )
                prefix = next(
                    (text[: text.index(f"({target})") + 1] for text in main_texts
                     if var and f"{var}->set_" in text and f"({target})" in text),
                    None,
                )
                if prefix is not None:
                    body = (f"auto *found = reinterpret_cast<decltype({target}{CORE_SUFFIX})>("
                            f"package_manager_query_id(v, {wanted}u)); if (found != nullptr) {prefix.strip()}(*found));")
        elif option["key"] == "enabled" and option.get("outer") and option.get("parent"):
            prefix = f"{option['outer']}->set_{option['parent']}_sensor("
            if not any(f"{prefix}{var})" in text for text in main_texts):
                continue
            body = f'if (std::strcmp(v, "false") == 0) {prefix}nullptr);'
        elif option["key"] == "name" and option["kind"] == "string":
            if any(re.search(rf"\bApp\.register_\w+\(\s*{re.escape(var or '')}\s*,", text) for text in main_texts):
                names[var] = index
                body = ""
        else:
            setter = _setter(option, main_texts)
            if setter is not None and option["kind"] == "enum" and option.get("enum"):
                body = " ".join(
                    f'{"if" if i == 0 else "else if"} (std::strcmp(v, "{key}") == 0) {setter}{value});'
                    for i, (key, value) in enumerate(option["enum"].items())
                )
            elif setter is not None and _option_value(option) is not None:
                body = f"{setter}{_option_value(option)});"
        option["editable"] = body is not None
        if body:
            code.append(f'  if (host->setting_get(host->ctx, "o{index}", v, sizeof(v)) > 0) {{ {body} }}')
        lines.append(option_line(option))
    return lines, code, names


def _optional_guard(text: str, optional: set[str]) -> str:
    from . import cpp

    if not optional or _CREATES.match(text):
        return ""
    names = sorted(cpp.identifiers(cpp.outside_braces(text)) & optional)
    return " && ".join(f"(*{item}{CORE_SUFFIX}) != nullptr" for item in names)


def _feature_code(features: dict[str, Any] | None) -> tuple[list[str], list[str]]:
    if features is None:
        return [], []
    size = len(",".join(features["ids"])) + 1
    code = [
        f"static char package_features_[{size}];",
        "[[maybe_unused]] static bool package_feature_listed_(const char *id) {",
        "  const size_t len = std::strlen(id);",
        "  for (const char *p = package_features_; *p != '\\0';) {",
        "    const char *end = p;",
        "    while (*end != '\\0' && *end != ',')",
        "      end++;",
        "    if (static_cast<size_t>(end - p) == len && std::strncmp(p, id, len) == 0)",
        "      return true;",
        "    p = *end == ',' ? end + 1 : end;",
        "  }",
        "  return false;",
        "}",
        "[[maybe_unused]] static bool package_feature_(const char *id) {",
        "  if (!package_feature_listed_(id))",
        "    return false;",
        *(
            f"  if (std::strcmp(id, {json.dumps(feature)}) == 0)\n    return "
            + " && ".join(f"package_feature_({json.dumps(other)})" for other in needed)
            + ";"
            for feature, needed in features.get("requires", {}).items()
        ),
        "  return true;",
        "}",
        "static void package_features_load_(const module_host_api_t *host) {",
        "  char selection[256];",
        f"  const char *text = {json.dumps(features['defaults'])};",
        '  if (host->setting_get != nullptr && host->setting_get(host->ctx, ".sel", selection, sizeof(selection)) >= 0)',
        "    text = selection;",
        "  size_t i = 0;",
        "  for (; text[i] != '\\0' && text[i] != ';' && i + 1 < sizeof(package_features_); i++)",
        "    package_features_[i] = text[i];",
        "  package_features_[i] = '\\0';",
        "}",
    ]
    return code, ["  package_features_load_(host);"]


def _write_package(name: str, target: str, owned: set[str], external: dict[str, str], core: dict[str, Any],
                   domains: set[str], depends: list[str], core_language: list[str],
                   components: list[str] | None = None, optional_ids: set[str] | None = None,
                   features: dict[str, Any] | None = None) -> None:
    from esphome.cpp_generator import ExternProgmemAssignmentExpression, LineComment

    from . import cpp, exports

    libs = Path(os.environ[CORE_ENV]) / GLUE_DIR
    tables: dict[str, list[str]] = {}
    moved = set()
    for statement in CORE.global_statements:
        expression = getattr(statement, "expression", statement)
        if not isinstance(expression, ExternProgmemAssignmentExpression):
            continue
        owner = next((c for c in components or [] if str(expression.name).startswith(f"esphome::{c}::")), None)
        if owner is not None:
            tables.setdefault(owner, []).append(str(statement))
            moved.add(id(statement))
    for component, texts in tables.items():
        _write_if_changed(libs / f"{comp_package(component)}.tables.cpp", ("\n".join(texts) + "\n").encode("utf-8"))
    global_texts = [
        str(statement)
        for statement in CORE.global_statements
        if not isinstance(statement, LineComment) and id(statement) not in moved
    ]
    main_texts = [
        _TRAILING_COMMENT.sub(";", str(statement))
        for statement in CORE.main_statements
        if not isinstance(statement, LineComment)
    ]
    head = [
        text
        for text in global_texts
        if _INCLUDE.match(text) and "\n" not in text.strip() and not any(i in text for i in _CORE_ONLY_INCLUDES)
    ]
    definitions = [text for text in global_texts if not _INCLUDE.match(text)]
    definitions += [
        str(statement)
        for statement in CORE.global_statements_after_includes
        if not isinstance(statement, LineComment)
    ]
    declared: dict[str, str] = {}
    for text in definitions:
        decl = cpp.declaration(text)
        if decl is not None:
            declared.setdefault(decl.group("name"), text)
    used: set[str] = set()
    for text in [*definitions, *main_texts]:
        used |= cpp.identifiers(text)
    imports = sorted(item for item in used if item in external and item not in declared)
    shared = {item: declared[item] for item in sorted(owned) if item in declared}
    replace = {item: f"(*{item}{CORE_SUFFIX})" for item in imports}

    def rename(text: str) -> str:
        local = set(_LOCAL_NAMES.findall(text))
        return cpp.replace_identifiers(text, lambda found: None if found in local else replace.get(found))

    pointers = [cpp.pointer_declaration(external[item], item, f"{item}{CORE_SUFFIX}") for item in imports]
    if None in pointers:
        bad = [imports[i] for i, value in enumerate(pointers) if value is None]
        raise EsphomeError(f"package_manager: package '{name}' cannot import {', '.join(bad)}")
    optional_imports = {item for item in imports if item in (optional_ids or set())}
    null_objects = [cpp.null_declaration(external[item], item, f"{item}__none") for item in sorted(optional_imports)]
    if None in null_objects:
        bad = [item for item, value in zip(sorted(optional_imports), null_objects) if value is None]
        raise EsphomeError(
            f"package_manager: package '{name}' cannot import {', '.join(bad)} optionally: not a pointer to an object"
        )
    singulars = _entity_singulars()
    pool = CORE.data.get("component_source_pool")
    source_names = {index: source for source, index in pool.sources.items()} if pool is not None else {}
    strings: list[tuple[int, str]] = []
    entities: list[tuple[str, str]] = []
    widgets: list[str] = []
    sourced: list[str] = []
    construct: list[str] = []
    components = 0
    for text in main_texts:
        component = _REGISTER_COMPONENT.search(text)
        if component is not None:
            source = source_names.get(int(component.group(2) or 0))
            if source is not None:
                construct.append(f"  esphome::component_source_add({rename(component.group(1))}, {json.dumps(source)});")
                sourced.append(component.group(1))
            construct.append(f"  package_add_component_({component.group(1)});")
            components += 1
            continue
        created = _LV_CREATE.match(text)
        if created is not None and not (cpp.identifiers(created.group(2)) & set(declared)):
            widgets.append(created.group(1))
        text, entity = _entity(text, core["pools"], strings, entities, singulars)
        guard = _optional_guard(text, optional_imports)
        construct.append(f"  if ({guard}) {{ {rename(text).strip()} }}" if guard else rename(text))
        if entity is not None:
            construct.append(f"  if (!esphome::package_manager::entity_key_free({rename(entity)}))\n    return false;")
    objects = []
    for text in main_texts:
        placed = re.match(r"^\s*new\s*\(\s*(\w+)\s*\)", text)
        if placed is None or placed.group(1) not in declared:
            continue
        decl = cpp.declaration(declared[placed.group(1)])
        kind = re.sub(r"\s*\*\s*(const\s*)?$", "", decl.group("type").strip()) if decl is not None else ""
        if kind:
            objects.append((placed.group(1), kind))
    imports_code = "\n".join(
        f"  {item}{CORE_SUFFIX} = reinterpret_cast<decltype({item}{CORE_SUFFIX})>("
        f'package_manager_query_id("{item}", {exports.type_hash(external[item])}u));\n'
        f"  if ({item}{CORE_SUFFIX} == nullptr)\n"
        + (f"    {item}{CORE_SUFFIX} = &{item}__none;" if item in optional_imports else "    return false;")
        for item in imports
    )
    strings_code = "\n".join(
        f"  package_strings_[{slot}] = esphome::entity_string_add({category}, {json.dumps(text)});"
        for slot, (category, text) in enumerate(strings)
    )
    release_code = "\n".join(
        [f"  esphome::component_source_release({rename(var)});" for var in reversed(sourced)]
        + [
            f"  esphome::entity_string_release({category}, package_strings_[{slot}]);"
            for slot, (category, _text) in enumerate(strings)
        ]
    )
    unregister_code = "\n".join(f"  App.unregister_{singular}({rename(var)});" for singular, var in reversed(entities))
    destroy_code = "\n".join(
        f"  std::destroy_at(reinterpret_cast<{kind} *>({var}));" for var, kind in reversed(objects)
    )
    ids_table = (
        [
            "static const esphome::package_manager::IdEntry package_ids_[] = {",
            *(
                f'    {{"{item}", (void *) &{item}, {exports.type_hash(text)}u}},'
                for item, text in sorted(shared.items())
            ),
            "};",
        ]
        if shared
        else ["static const esphome::package_manager::IdEntry *const package_ids_ = nullptr;"]
    )
    option_lines, option_code, option_names = _option_apply(
        CORE.data.get("package_manager_option_list", []), main_texts, external
    )
    for i, text in enumerate(construct):
        for var, index in option_names.items():
            register = re.search(rf"\bApp\.register_\w+\(\s*{re.escape(var)}\s*,\s*", text)
            literal = register and re.match(r'ESPHOME_PSTR\(\s*"(?:[^"\\]|\\.)*"\s*\)|"(?:[^"\\]|\\.)*"',
                                            text[register.end():])
            if literal:
                end = register.end() + literal.end()
                construct[i] = (
                    text[: register.end()]
                    + f'package_text_("o{index}", package_name_{index}_, sizeof(package_name_{index}_), '
                    + text[register.end():end] + ")" + text[end:]
                )
                break
    name_buffers = [f"static char package_name_{index}_[64];" for index in option_names.values()]
    feature_code, feature_init = _feature_code(features)
    glue = "\n".join(
        [
            '#include "esphome.h"',
            "#include <memory>",
            "using namespace esphome;",
            *dict.fromkeys([*core.get("head", []), *head]),
            '#include "esphome/components/package_manager/ids.h"',
            '#include "esphome/components/package_manager/module_abi.h"',
            '#include "esphome/components/package_manager/options.h"',
            "",
            '__attribute__((visibility("hidden"))) void *__dso_handle = &__dso_handle;',
            *pointers,
            *null_objects,
            *feature_code,
            "",
            *(rename(text) for text in definitions),
            "",
            f"static esphome::Component *package_components_[{max(1, components)}];",
            "static size_t package_component_count_ = 0;",
            f"static uint8_t package_strings_[{max(1, len(strings))}];",
            *ids_table,
            "static void package_add_component_(esphome::Component *component) {",
            "  package_components_[package_component_count_++] = component;",
            "}",
            "static const module_host_api_t *package_host_ = nullptr;",
            *name_buffers,
            "[[maybe_unused]] static const char *package_text_(const char *key, char *buf, size_t len, const char *fallback) {",
            "  if (package_host_ != nullptr && package_host_->setting_get != nullptr &&",
            "      package_host_->setting_get(package_host_->ctx, key, buf, len) > 0)",
            "    return buf;",
            "  return fallback;",
            "}",
            "static bool package_import_() {",
            imports_code,
            "  return true;",
            "}",
            "static bool package_construct_() {",
            strings_code,
            *construct,
            "  return true;",
            "}",
            "static void package_options_(const module_host_api_t *host) {",
            "  if (host->setting_get == nullptr)",
            "    return;",
            "  char v[256];",
            *option_code,
            "}",
            'extern "C" MODULE_EXPORT uint32_t module_init(const module_host_api_t *host) {',
            "  if (host == nullptr || host->abi_version != ESPHOME_MODULE_ABI_VERSION || !package_import_())",
            "    return 0;",
            "  package_host_ = host;",
            *feature_init,
            "  if (!package_construct_())",
            "    return 0;",
            "  package_options_(host);",
            f"  if (!esphome::package_manager::register_ids(package_ids_, package_ids_, {len(shared)}))",
            "    return 0;",
            "  for (size_t i = 1; i < package_component_count_; i++) {",
            "    esphome::Component *component = package_components_[i];",
            "    size_t j = i;",
            "    for (; j > 0 && package_components_[j - 1]->get_actual_setup_priority() <",
            "                       component->get_actual_setup_priority();",
            "         j--)",
            "      package_components_[j] = package_components_[j - 1];",
            "    package_components_[j] = component;",
            "  }",
            "  return ESPHOME_MODULE_ABI_VERSION;",
            "}",
            'extern "C" MODULE_EXPORT void module_loop(void) {',
            "  for (size_t i = 0; i < package_component_count_; i++) {",
            "    package_components_[i]->enable_pending_loop();",
            "    package_components_[i]->call();",
            "    if (!package_components_[i]->can_proceed())",
            "      break;",
            "  }",
            "}",
            "static bool package_shut_down_ = false;",
            'extern "C" MODULE_EXPORT uint32_t module_stop(void) {',
            "  if (!package_shut_down_) {",
            "    for (size_t i = package_component_count_; i > 0; i--)",
            "      package_components_[i - 1]->on_shutdown();",
            "    package_shut_down_ = true;",
            "  }",
            "  bool done = true;",
            "  for (size_t i = package_component_count_; i > 0; i--)",
            "    done = package_components_[i - 1]->teardown() && done;",
            "  if (!done)",
            "    return 0;",
            "  for (size_t i = 0; i < package_component_count_; i++)",
            "    App.scheduler.cancel_component(package_components_[i]);",
            "  package_shut_down_ = false;",
            "  return 1;",
            "}",
            'extern "C" MODULE_EXPORT void module_deinit(void) {',
            "  esphome::package_manager::unregister_ids(package_ids_);",
            unregister_code,
            *(f"  lv_obj_delete({widget});" for widget in reversed(widgets)),
            release_code,
            destroy_code,
            "  package_component_count_ = 0;",
            "}",
            "",
        ]
    )
    _write_if_changed(libs / f"{name}.lib.cpp", glue.encode("utf-8"))
    headers = _copy_sources(name, domains, libs)
    allowed = {dep for dep in depends if dep.startswith("comp_")}
    for dep in depends:
        if (libs / dep / COMP_DEPS_FILE).is_file():
            allowed |= set((libs / dep / COMP_DEPS_FILE).read_text(encoding="utf-8").split())
    _write_if_changed(libs / name / COMP_DEPS_FILE, "\n".join(sorted(allowed)).encode("utf-8"))
    for dep in depends:
        dep_root = libs / dep / "src"
        for header in dep_root.rglob("*"):
            if header.suffix in (".h", ".hpp"):
                destination = libs / name / "src" / header.relative_to(dep_root)
                _write_if_changed(destination, header.read_bytes())
                parts = header.relative_to(dep_root).parts
                other = comp_package(parts[2]) if len(parts) > 3 and parts[:2] == ("esphome", "components") else None
                if other is None or other in allowed or not (libs / other).is_dir():
                    headers.append(f'#include "{header.relative_to(dep_root).as_posix()}"')
    include = libs / name / "include"
    (include / "esphome" / "core").mkdir(parents=True, exist_ok=True)
    _drop_stale_include(include)
    core_defines = set(core["defines"])
    core_defines_h = (Path(os.environ[CORE_ENV]) / "src" / "esphome" / "core" / "defines.h").as_posix()
    extra = []
    for line in exports.define_lines():
        if line in core_defines:
            continue
        macro = line.split()[1].split("(")[0]
        extra += [f"#ifndef {macro}", line, "#endif"]
    _write_if_changed(
        include / "esphome" / "core" / "defines.h",
        "\n".join(
            [
                "#pragma once",
                f'#include "{core_defines_h}"',
                *(
                    f'#include "{(libs / dep / "include" / "esphome" / "core" / "defines.h").as_posix()}"'
                    for dep in depends
                    if (libs / dep / "include" / "esphome" / "core" / "defines.h").is_file()
                ),
                *extra,
                "",
            ]
        ).encode("utf-8"),
    )
    core_header = (Path(os.environ[CORE_ENV]) / "src" / "esphome.h").as_posix()
    _write_if_changed(
        include / "esphome.h",
        ("#pragma once\n" + f'#include "{core_header}"\n' + "\n".join(dict.fromkeys(headers)) + "\n").encode("utf-8"),
    )
    (libs / f"{name}.exports.json").write_text(json.dumps(shared, indent=1) + "\n", encoding="utf-8")
    item = {
        "package": name,
        "version": "0+" + hashlib.sha256(Path(target).read_bytes()).hexdigest()[:8],
        "glue": str(libs / f"{name}.lib.cpp"),
        "include": str(include),
        "sources": str(libs / name / "src"),
        "components": sorted(domains),
        "ids": [f"{item} {exports.type_hash(external[item])}" for item in imports],
        "optional_ids": sorted(optional_imports),
        "properties": exports.properties(),
        "language_keys": CORE.data["runtime_language"]["keys"][len(core_language):],
        "platform_counts": dict(CORE.platform_counts),
        "file_packages": CORE.data.get(KEY_FILE_PACKAGES, []),
        "options": option_lines,
        "manager_api": bool(
            CORE.data.get("package_manager_api_in_package") or CORE.data.get("package_manager_mqtt_in_package")
        ),
    }
    (libs / f"{name}.item.json").write_text(json.dumps(item, indent=1) + "\n", encoding="utf-8")


def _pass_main(pass_yaml: str, only: str | None) -> int:
    import logging

    from esphome.config import read_config
    from esphome.const import Toolchain

    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")
    libs = Path(os.environ[CORE_ENV]) / GLUE_DIR
    CORE.config_path = Path(pass_yaml)
    if os.environ.get(TOOLCHAIN_ENV):
        CORE.toolchain = Toolchain(os.environ[TOOLCHAIN_ENV])
    config = read_config({}, skip_external_update=True)
    if config is None:
        return 2
    CORE.config = config
    return _pass_run(libs, only)


def _pass_run(libs: Path, only: str | None) -> int:
    plan = json.loads((libs / "passes.json").read_text(encoding="utf-8"))
    if only is not None:
        entry = plan[int(only)]
        return _generate(entry["name"], entry["document"], entry["depends"], libs, entry.get("components", []),
                         entry.get("optional", []), entry.get("features"))
    for entry in plan:
        sys.stdout.flush()
        sys.stderr.flush()
        pid = os.fork()
        if pid == 0:
            try:
                rc = _generate(entry["name"], entry["document"], entry["depends"], libs, entry.get("components", []),
                               entry.get("optional", []), entry.get("features"))
            except BaseException:
                import traceback

                traceback.print_exc()
                rc = 1
            sys.stdout.flush()
            sys.stderr.flush()
            os._exit(rc)
        _, status = os.waitpid(pid, 0)
        rc = os.waitstatus_to_exitcode(status)
        if rc != 0:
            return rc
        item = json.loads((libs / f"{entry['name']}.item.json").read_text(encoding="utf-8"))
        language = json.loads((libs / "language_keys.json").read_text(encoding="utf-8"))
        language.extend(item["language_keys"])
        (libs / "language_keys.json").write_text(json.dumps(language), encoding="utf-8")
    return 0


def _generate(name: str, document: str, depends: list[str], libs: Path, components: list[str],
              optional: list[str] | None = None, features: dict[str, Any] | None = None) -> int:
    import logging

    from esphome import yaml_util
    from esphome.__main__ import _wrap_to_code
    from esphome.cpp_generator import MockObj

    from . import cpp

    core = json.loads((libs / "core.json").read_text(encoding="utf-8"))
    external: dict[str, str] = dict(core["ids"])
    certain = set(external)
    for dep in depends:
        exported = json.loads((libs / f"{dep}.exports.json").read_text(encoding="utf-8"))
        external.update(exported)
        if dep not in (optional or []):
            certain.update(exported)
    optional_ids = set(external) - certain
    target = str(Path(document).resolve())
    PACKAGE_DOCUMENTS.update(
        str(Path(entry[CONF_FILE]).resolve())
        for entry in (CORE.config.get("package_manager") or {}).get("packages", {}).values()
    )
    owned = {declared.id for declared, path in CORE.config.declare_ids if _owned(declared, path, target)}
    if not owned:
        logging.error("package '%s' declares nothing (%s)", name, target)
        return 3
    mqtt = CORE.config.get("mqtt") or {}
    publish = [entry for entry in mqtt.get("_publish", []) if entry[0].id in owned]
    CORE.data["package_manager_owned"] = {ID(item) for item in owned}
    language = json.loads((libs / "language_keys.json").read_text(encoding="utf-8"))
    CORE.data["runtime_language"] = {"keys": list(language), "index": {text: i for i, text in enumerate(language)}}
    domains, triggers, jobs = _select(target, set(core["domains"]))
    plan = json.loads((libs / "passes.json").read_text(encoding="utf-8"))
    foreign = {component for entry in plan for component in entry["components"]} - set(components)
    domains -= foreign
    jobs = [job for job in jobs if job[0].split(".")[0] not in foreign and job[0].split(".")[-1] not in foreign]
    manager = CORE.config.get("package_manager") or {}
    if "api" in domains and "package_manager" in core["domains"] and manager.get("api", True):
        CORE.data["package_manager_api_in_package"] = True
        CORE.add_job(_package_manager_api, manager["id"])
    if "mqtt" in domains and "package_manager" in core["domains"] and manager.get("mqtt", True):
        CORE.data["package_manager_mqtt_in_package"] = True
        CORE.add_job(_package_manager_mqtt, manager["id"])
    CORE.build_path = libs / name / "pass"
    for declared, _path in CORE.config.declare_ids:
        if declared.id in owned or declared.id not in external:
            continue
        decl = cpp.declaration(external[declared.id])
        pointer = decl is not None and decl.group("type").replace("const", "").strip().endswith("*")
        CORE.register_variable(declared, MockObj(declared.id, "->" if pointer else "."))
    if triggers:
        CORE.add_job(_triggers_to_code, triggers)
    if publish:
        CORE.add_job(_publish_to_code, mqtt["id"], publish)
    waited: set[Any] = set()
    generators = {}
    for attribute in ("_get_variable_generator", "_get_variable_with_full_id_generator"):
        generators[attribute] = getattr(CORE, attribute)

        def tracking(id_, original=generators[attribute]):
            waited.add(id_)
            return original(id_)

        setattr(CORE, attribute, tracking)
    try:
        for job_name, component, conf in jobs:
            CORE.add_job(_wrap_to_code(job_name, component, yaml_util), conf)
        CORE.flush_tasks()
    except EsphomeError:
        missing = sorted({item.id for item in waited if item not in CORE.variables})
        for item in missing:
            reason = "owned by the package, never created" if item in owned else (
                "declared in the core without an exported declaration" if item not in external else "external"
            )
            logging.error("package '%s': id '%s' never resolved (%s)", name, item, reason)
        raise
    from .options import package_options

    CORE.data["package_manager_option_list"] = package_options(jobs)
    _write_package(name, target, owned, external, core, domains - set(components), depends, language, components,
                   optional_ids, features)
    return 0


if __name__ == "__main__":
    sys.exit(_pass_main(sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else None))
