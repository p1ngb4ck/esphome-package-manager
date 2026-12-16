import base64
import binascii
import logging
from pathlib import Path
import re

from esphome import automation
import esphome.codegen as cg
from esphome.components.esp32 import add_idf_component
from esphome.components.storage import request_storage_device, request_storage_worker
import esphome.config_validation as cv
import esphome.final_validate as fv
from esphome.const import (
    CONF_API,
    CONF_FILE,
    CONF_ID,
    CONF_MQTT,
    CONF_NAME,
    CONF_NUMBER,
    CONF_PACKAGES,
    CONF_SOURCE,
    CONF_TARGET,
    CONF_TEXT,
    CONF_URL,
    CONF_VERSION,
)
from esphome.core import CORE
from esphome.coroutine import CoroPriority, coroutine_with_priority

from . import build

_LOGGER = logging.getLogger(__name__)

CODEOWNERS = ["@p1ngb4ck"]
DEPENDENCIES = ["storage"]

LIB_BUILDER_NAME = "package_manager_lib_builder"
LIB_BUILDER_PATH = Path(__file__).parent / LIB_BUILDER_NAME


def AUTO_LOAD(config):
    loads = ["sha256"]
    if not config or config.get(CONF_API, True) or config.get(CONF_MQTT, True):
        loads += ["json"]
    if config and config.get(CONF_PACKAGES):
        loads += build.entity_domains()
    if config and config.get(CONF_HTTP_REQUEST_ID):
        loads += ["noise"]
    return loads


package_manager_ns = cg.esphome_ns.namespace("package_manager")
PackageManager = package_manager_ns.class_("PackageManager", cg.Component)
SettingsTarget = package_manager_ns.enum("SettingsTarget", is_class=True)

LoadAction = package_manager_ns.class_("LoadAction", automation.Action, cg.Parented.template(PackageManager))
InstallAction = package_manager_ns.class_("InstallAction", automation.Action, cg.Parented.template(PackageManager))
EnableAction = package_manager_ns.class_("EnableAction", automation.Action, cg.Parented.template(PackageManager))
RecoveryAction = package_manager_ns.class_("RecoveryAction", automation.Action, cg.Parented.template(PackageManager))
RemoveAction = package_manager_ns.class_("RemoveAction", automation.Action, cg.Parented.template(PackageManager))
CallAction = package_manager_ns.class_("CallAction", automation.Action)

http_request_ns = cg.esphome_ns.namespace("http_request")
HttpRequestComponent = http_request_ns.class_("HttpRequestComponent", cg.Component)

CONF_ABI = "abi"
CONF_DIRECTORY = "directory"
CONF_HTTP_REQUEST_ID = "http_request_id"
CONF_PUBLIC_KEY = "public_key"
CONF_REPOSITORIES = "repositories"
CONF_REQUIRED = "required"
REPO_MAX = 8


def _directory(value):
    value = cv.string_strict(value)
    if not value.startswith("/") or value.endswith("/") or len(value) > 63:
        raise cv.Invalid("directory must be a full path without a trailing '/', at most 63 characters")
    return value


PACKAGE_NAME = cv.All(cv.string_strict, cv.Length(min=1, max=23))
_BUILD_NAME = re.compile(r"^[a-z][a-z0-9_]{0,22}$")


def _build_name(value):
    value = cv.string_strict(value)
    if not _BUILD_NAME.match(value):
        raise cv.Invalid("a package name starts with a-z and has only a-z, 0-9 and _ (at most 23 characters)")
    return value


def _depend(value):
    if isinstance(value, dict):
        return cv.Schema({cv.Required(build.CONF_ANY): cv.All(cv.ensure_list(_build_name), cv.Length(min=2))})(value)
    return _build_name(value)


_FEATURE_ID = re.compile(r"^[a-z][a-z0-9_]{0,15}$")


def _feature_id(value):
    value = cv.string_strict(value)
    if not _FEATURE_ID.match(value):
        raise cv.Invalid("a feature id starts with a-z and has only a-z, 0-9 and _ (at most 16 characters)")
    return value


def _feature_title(value):
    value = cv.All(cv.string_strict, cv.Length(min=1, max=47))(value)
    if not value.isascii() or any(char in value for char in ";=\n"):
        raise cv.Invalid("a feature title is ASCII without ';', '=' and line breaks")
    return value


FEATURE_SCHEMA = cv.Schema(
    {
        cv.Optional(build.CONF_TITLE): _feature_title,
        cv.Optional(build.CONF_DEPENDS, default=[]): cv.ensure_list(_depend),
        cv.Optional(build.CONF_REQUIRES, default=[]): cv.ensure_list(_feature_id),
        cv.Optional(build.CONF_DEFAULT, default=False): cv.boolean,
    }
)


def _feature_loop(features, start, current, seen):
    for other in features[current][build.CONF_REQUIRES]:
        if other == start:
            return True
        if other in features and other not in seen:
            seen.add(other)
            if _feature_loop(features, start, other, seen):
                return True
    return False


def _package_entry(value):
    if isinstance(value, dict):
        return cv.Schema(
            {
                cv.Required(CONF_FILE): cv.file_,
                cv.Optional(build.CONF_DEPENDS, default=[]): cv.ensure_list(_depend),
                cv.Optional(build.CONF_FEATURES, default={}): cv.All(
                    cv.Schema({_feature_id: FEATURE_SCHEMA}), cv.Length(max=12)
                ),
                cv.Optional(build.CONF_TITLE): cv.All(cv.string_strict, cv.Length(min=1, max=63)),
                cv.Optional(build.CONF_SECTION): cv.one_of(*build.SECTIONS),
                cv.Optional(build.CONF_ON_DEMAND, default=False): cv.boolean,
                cv.Optional(build.CONF_ICON): cv.All(cv.string_strict, cv.Length(min=1, max=1)),
                cv.Optional(CONF_REQUIRED, default=False): cv.boolean,
            }
        )(value)
    return {CONF_FILE: cv.file_(value), build.CONF_DEPENDS: [], CONF_REQUIRED: False}


def _validate_packages(config):
    for name, entry in config[CONF_PACKAGES].items():
        for dep in build.all_depends(entry):
            if dep not in config[CONF_PACKAGES] or dep == name:
                raise cv.Invalid(
                    f"'{name}' depends on '{dep}', which is not another package",
                    path=[CONF_PACKAGES, name, build.CONF_DEPENDS],
                )
        features = entry.get(build.CONF_FEATURES, {})
        for feature, conf in features.items():
            path = [CONF_PACKAGES, name, build.CONF_FEATURES, feature, build.CONF_REQUIRES]
            for other in conf[build.CONF_REQUIRES]:
                if other not in features or other == feature:
                    raise cv.Invalid(
                        f"feature '{feature}' of '{name}' requires '{other}', which is not another feature of it",
                        path=path,
                    )
                if conf[build.CONF_DEFAULT] and not features[other][build.CONF_DEFAULT]:
                    raise cv.Invalid(
                        f"feature '{feature}' of '{name}' is on by default, the feature '{other}' it requires is not",
                        path=path,
                    )
            if _feature_loop(features, feature, feature, set()):
                raise cv.Invalid(f"feature '{feature}' of '{name}' requires itself through other features", path=path)
        if len(build.feature_text(entry)) > build.FEATURES_MAX:
            raise cv.Invalid(
                f"the features of '{name}' are too long for the package index (at most {build.FEATURES_MAX} characters)",
                path=[CONF_PACKAGES, name, build.CONF_FEATURES],
            )
    return config


def _repo_url(value):
    value = cv.url(value).rstrip("/")
    if not value.startswith(("http://", "https://")) or len(value) > 127:
        raise cv.Invalid("a repository URL starts with http:// or https://, at most 127 characters")
    return value


def _public_key(value):
    value = cv.string_strict(value).strip()
    line = value.splitlines()[-1].strip() if value else ""
    try:
        raw = base64.b64decode(line, validate=True)
    except binascii.Error as err:
        raise cv.Invalid("public_key must be a usign / signify Ed25519 public key") from err
    if len(raw) != 42 or raw[:2] != b"Ed":
        raise cv.Invalid("public_key must be a usign / signify Ed25519 public key")
    return raw[2:].hex()


REPOSITORY_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_NAME): cv.All(cv.string_strict, cv.Length(min=1, max=23)),
        cv.Required(CONF_URL): _repo_url,
        cv.Optional(CONF_PUBLIC_KEY): _public_key,
    }
)


def _validate_repositories(config):
    repos = config.get(CONF_REPOSITORIES, [])
    if repos and CONF_HTTP_REQUEST_ID not in config:
        raise cv.Invalid("repositories need http_request_id", path=[CONF_REPOSITORIES])
    names = [repo[CONF_NAME] for repo in repos]
    for index, name in enumerate(names):
        if name in names[:index]:
            raise cv.Invalid(f"repository '{name}' is listed twice", path=[CONF_REPOSITORIES, index])
    return config

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(PackageManager),
            cv.Optional(CONF_DIRECTORY): _directory,
            cv.Optional(CONF_HTTP_REQUEST_ID): cv.use_id(HttpRequestComponent),
            cv.Optional(CONF_PACKAGES, default={}): cv.Schema({_build_name: _package_entry}),
            cv.Optional(CONF_REPOSITORIES): cv.All(cv.ensure_list(REPOSITORY_SCHEMA), cv.Length(max=REPO_MAX)),
            cv.Optional(CONF_API): cv.boolean,
            cv.Optional(CONF_MQTT): cv.boolean,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _validate_packages,
    _validate_repositories,
    cv.only_with_framework("esp-idf"),
)


def _api_enabled(config):
    return config.get(CONF_API, CONF_API in CORE.config)


def _mqtt_enabled(config):
    return config.get(CONF_MQTT, CONF_MQTT in CORE.config)


def _final_validate(config):
    if config.get(CONF_API) and CONF_API not in fv.full_config.get():
        raise cv.Invalid("api: true needs the api component", path=[CONF_API])
    if config.get(CONF_MQTT) and CONF_MQTT not in fv.full_config.get():
        raise cv.Invalid("mqtt: true needs the mqtt component", path=[CONF_MQTT])
    if config[CONF_PACKAGES] and not build.package_pass():
        documents = [Path(entry[CONF_FILE]).resolve() for entry in config[CONF_PACKAGES].values()]
        fv.full_config.get().add_validation_step(build.removal_step(documents))
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add_define("USE_PACKAGE_MANAGER")
    if CONF_DIRECTORY in config:
        cg.add(var.set_directory(config[CONF_DIRECTORY]))
    if CONF_HTTP_REQUEST_ID in config:
        cg.add_define("USE_PACKAGE_MANAGER_HTTP")
        cg.add(var.set_http_request_parent(await cg.get_variable(config[CONF_HTTP_REQUEST_ID])))
        for repo in config.get(CONF_REPOSITORIES, []):
            cg.add(var.add_repository(repo[CONF_NAME], repo[CONF_URL], repo.get(CONF_PUBLIC_KEY, "")))
    required = [name for name, entry in config[CONF_PACKAGES].items() if entry[CONF_REQUIRED]]
    if required and not build.package_pass():
        cg.add(var.set_required(",".join(required)))
    request_storage_worker(task_safe=True)
    request_storage_device()
    add_idf_component(name=LIB_BUILDER_NAME, path=str(LIB_BUILDER_PATH.resolve()))
    if _api_enabled(config) and not build.package_pass():
        CORE.add_job(_add_api_actions, var)
    if _mqtt_enabled(config) and not build.package_pass():
        cg.add_define("USE_PACKAGE_MANAGER_MQTT")
    CORE.add_job(_finish, config)


@coroutine_with_priority(CoroPriority.FINAL)
async def _add_api_actions(var):
    cg.add_define("USE_PACKAGE_MANAGER_API")
    cg.add_define("USE_API_USER_DEFINED_ACTIONS")
    cg.add_define("USE_API_CUSTOM_SERVICES")
    cg.add_define("USE_API_USER_DEFINED_ACTION_RESPONSES")
    cg.add_define("USE_API_USER_DEFINED_ACTION_RESPONSES_JSON")
    await cg.get_variable(CORE.config[CONF_API][CONF_ID])
    cg.add(var.register_api_actions())


@coroutine_with_priority(CoroPriority.FINAL + 0.5)
async def _finish(config):
    manifest = Path(CORE.relative_build_path(build.GLUE_DIR, "manifest.json"))
    if config[CONF_PACKAGES]:
        for item in build.build_packages(config[CONF_PACKAGES]):
            if "version" in item:
                _LOGGER.info("package_manager: package '%s' %s built", item["package"], item["version"])
        return
    from . import exports

    files = build.file_package_items(exports.emit({}))
    if files:
        manifest.parent.mkdir(parents=True, exist_ok=True)
        build.write_manifest(manifest.parent, files)
    elif manifest.is_file():
        manifest.unlink()


PM_ACTION_SCHEMA = cv.Schema({cv.GenerateID(): cv.use_id(PackageManager)})
PM_NAME_SCHEMA = PM_ACTION_SCHEMA.extend({cv.Required(CONF_NAME): cv.templatable(PACKAGE_NAME)})


@automation.register_action("package_manager.load", LoadAction, PM_ACTION_SCHEMA, synchronous=True)
async def load_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    return var


@automation.register_action(
    "package_manager.install",
    InstallAction,
    PM_NAME_SCHEMA.extend(
        {
            cv.Required(CONF_SOURCE): cv.templatable(cv.string_strict),
            cv.Required(CONF_VERSION): cv.templatable(cv.All(cv.string_strict, cv.Length(max=15))),
            cv.Optional(CONF_ABI): cv.templatable(cv.int_range(min=1, max=0xFFFFFFFF)),
            cv.Optional(CONF_TARGET): cv.templatable(_directory),
        }
    ),
    synchronous=True,
)
async def install_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    cg.add(var.set_source(await cg.templatable(config[CONF_SOURCE], args, cg.std_string)))
    cg.add(var.set_name(await cg.templatable(config[CONF_NAME], args, cg.std_string)))
    cg.add(var.set_version(await cg.templatable(config[CONF_VERSION], args, cg.std_string)))
    if CONF_ABI in config:
        cg.add(var.set_abi(await cg.templatable(config[CONF_ABI], args, cg.uint32)))
    if CONF_TARGET in config:
        cg.add(var.set_target(await cg.templatable(config[CONF_TARGET], args, cg.std_string)))
    return var


async def _enable_action(config, action_id, template_arg, args, enabled):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    cg.add(var.set_name(await cg.templatable(config[CONF_NAME], args, cg.std_string)))
    cg.add(var.set_enabled(enabled))
    return var


@automation.register_action("package_manager.enable", EnableAction, PM_NAME_SCHEMA, synchronous=True)
async def enable_to_code(config, action_id, template_arg, args):
    return await _enable_action(config, action_id, template_arg, args, True)


@automation.register_action("package_manager.disable", EnableAction, PM_NAME_SCHEMA, synchronous=True)
async def disable_to_code(config, action_id, template_arg, args):
    return await _enable_action(config, action_id, template_arg, args, False)


async def _recovery_action(config, action_id, template_arg, args, recovery):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    cg.add(var.set_name(await cg.templatable(config[CONF_NAME], args, cg.std_string)))
    cg.add(var.set_recovery(recovery))
    return var


@automation.register_action("package_manager.recovery_enable", RecoveryAction, PM_NAME_SCHEMA, synchronous=True)
async def recovery_enable_to_code(config, action_id, template_arg, args):
    return await _recovery_action(config, action_id, template_arg, args, True)


@automation.register_action("package_manager.recovery_disable", RecoveryAction, PM_NAME_SCHEMA, synchronous=True)
async def recovery_disable_to_code(config, action_id, template_arg, args):
    return await _recovery_action(config, action_id, template_arg, args, False)


@automation.register_action("package_manager.remove", RemoveAction, PM_NAME_SCHEMA, synchronous=True)
async def remove_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    cg.add(var.set_name(await cg.templatable(config[CONF_NAME], args, cg.std_string)))
    return var


@automation.register_action(
    "package_manager.call",
    CallAction,
    cv.Schema(
        {
            cv.Required(CONF_NAME): cv.All(cv.string_strict, cv.Length(min=1, max=63)),
            cv.Optional(CONF_TEXT): cv.templatable(cv.string),
            cv.Optional(CONF_NUMBER): cv.templatable(cv.int_range(min=-(2**31), max=2**31 - 1)),
        }
    ),
    synchronous=True,
)
async def call_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg, config[CONF_NAME])
    if CONF_TEXT in config:
        cg.add(var.set_text(await cg.templatable(config[CONF_TEXT], args, cg.std_string)))
    if CONF_NUMBER in config:
        cg.add(var.set_number(await cg.templatable(config[CONF_NUMBER], args, cg.int_)))
    return var
