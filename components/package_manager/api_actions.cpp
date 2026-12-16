#include "api_actions.h"

#if defined(USE_ESP_IDF) && defined(USE_PACKAGE_MANAGER) && defined(USE_PACKAGE_MANAGER_API)

#include "esphome/core/helpers.h"

#include <cstdlib>

namespace esphome::package_manager {

static constexpr ApiActionStrings<0> LIST_STRINGS("package_list", {});
static constexpr ApiActionStrings<5> INSTALL_STRINGS("package_install",
                                                     {"source", "name", "package_version", "abi", "target"});
static constexpr ApiActionStrings<1> ENABLE_STRINGS("package_enable", {"name"});
static constexpr ApiActionStrings<1> DISABLE_STRINGS("package_disable", {"name"});
static constexpr ApiActionStrings<1> REMOVE_STRINGS("package_remove", {"name"});
static constexpr ApiActionStrings<2> RECOVERY_STRINGS("package_recovery", {"name", "recovery"});
static constexpr ApiActionStrings<2> HOLD_STRINGS("package_hold", {"name", "hold"});
static constexpr ApiActionStrings<1> INFO_STRINGS("package_info", {"name"});
static constexpr ApiActionStrings<1> FIND_STRINGS("package_find", {"query"});
static constexpr ApiActionStrings<1> FILES_STRINGS("package_files", {"name"});
static constexpr ApiActionStrings<1> OPTIONS_STRINGS("package_options", {"name"});
static constexpr ApiActionStrings<1> FOLDER_STRINGS("package_download_folder", {"folder"});
static constexpr ApiActionStrings<3> OPTION_SET_STRINGS("package_option_set", {"name", "path", "value"});
static constexpr ApiActionStrings<1> FEATURES_STRINGS("package_features", {"name"});
static constexpr ApiActionStrings<3> FEATURES_SET_STRINGS("package_features_set", {"name", "features", "prefer"});
static constexpr ApiActionStrings<1> DEPENDS_STRINGS("package_depends", {"name"});
static constexpr ApiActionStrings<1> WHATDEPENDS_STRINGS("package_whatdepends", {"name"});
static constexpr ApiActionStrings<1> WHATDEPENDSREC_STRINGS("package_whatdependsrec", {"name"});
static constexpr ApiActionStrings<0> ARCH_STRINGS("package_architecture", {});
static constexpr ApiActionStrings<2> DISK_CREATE_STRINGS("package_disk_create", {"path", "size_mb"});
static constexpr ApiActionStrings<1> DISK_ADD_STRINGS("package_disk_add", {"path"});
static constexpr ApiActionStrings<1> DISK_FORGET_STRINGS("package_disk_forget", {"path"});
static constexpr ApiActionStrings<1> DEFAULT_STORE_STRINGS("package_default_store", {"store"});
static constexpr ApiActionStrings<1> INSTALL_STORE_STRINGS("package_install_store", {"store"});
static constexpr ApiActionStrings<0> RESET_STRINGS("package_manager_reset", {});
static constexpr ApiActionStrings<0> FORMAT_STRINGS("package_partition_format", {});
#ifdef USE_PACKAGE_MANAGER_HTTP
static constexpr ApiActionStrings<0> AVAILABLE_STRINGS("package_available", {});
static constexpr ApiActionStrings<0> REFRESH_STRINGS("package_refresh", {});
static constexpr ApiActionStrings<3> REPO_ADD_STRINGS("package_repo_add", {"name", "url", "public_key"});
static constexpr ApiActionStrings<1> REPO_DELETE_STRINGS("package_repo_delete", {"name"});
static constexpr ApiActionStrings<2> REPO_ENABLE_STRINGS("package_repo_enable", {"name", "enabled"});
static constexpr ApiActionStrings<2> DOWNLOAD_STRINGS("package_download", {"name", "folder"});
static constexpr ApiActionStrings<3> INSTALL_FEATURES_STRINGS("package_install_features",
                                                              {"name", "features", "prefer"});
static constexpr ApiActionStrings<1> RESTORE_STRINGS("package_restore", {"names"});
#endif

void PackageManager::register_api_actions() {
  api::APIServer *server = api::global_api_server;
  server->register_user_service(
      new PackageDataAction(LIST_STRINGS.table.data(), fnv1_hash("package_list"), this,
                            +[](PackageManager &pm, JsonObject root) { pm.dump_installed(root); }));
  server->register_user_service(new PackageStatusAction<std::string, std::string, std::string, std::string, std::string>(
      INSTALL_STRINGS.table.data(), fnv1_hash("package_install"), this,
      +[](PackageManager &pm, std::string source, std::string name, std::string version, std::string abi,
          std::string target) {
#ifdef USE_PACKAGE_MANAGER_HTTP
        if (source.empty())
          return pm.install_from_repo(name);
#endif
        return pm.install(source, name, version, static_cast<uint32_t>(strtoul(abi.c_str(), nullptr, 10)),
                          SettingsTarget::PREFERENCES, target);
      }));
  server->register_user_service(new PackageStatusAction<std::string>(
      ENABLE_STRINGS.table.data(), fnv1_hash("package_enable"), this,
      +[](PackageManager &pm, std::string name) { return pm.set_enabled(name, true); }));
  server->register_user_service(new PackageStatusAction<std::string>(
      DISABLE_STRINGS.table.data(), fnv1_hash("package_disable"), this,
      +[](PackageManager &pm, std::string name) { return pm.set_enabled(name, false); }));
  server->register_user_service(
      new PackageStatusAction<std::string>(REMOVE_STRINGS.table.data(), fnv1_hash("package_remove"), this,
                                           +[](PackageManager &pm, std::string name) { return pm.remove(name); }));
  server->register_user_service(new PackageStatusAction<>(RESET_STRINGS.table.data(), fnv1_hash("package_manager_reset"),
                                                          this, +[](PackageManager &pm) { return pm.reset_manager(); }));
  server->register_user_service(
      new PackageStatusAction<>(FORMAT_STRINGS.table.data(), fnv1_hash("package_partition_format"), this,
                                +[](PackageManager &pm) { return pm.format_internal(); }));
  server->register_user_service(new PackageStatusAction<std::string, bool>(
      RECOVERY_STRINGS.table.data(), fnv1_hash("package_recovery"), this,
      +[](PackageManager &pm, std::string name, bool recovery) { return pm.set_recovery(name, recovery); }));
  server->register_user_service(new PackageStatusAction<std::string, bool>(
      HOLD_STRINGS.table.data(), fnv1_hash("package_hold"), this,
      +[](PackageManager &pm, std::string name, bool hold) { return pm.set_hold(name, hold); }));
  server->register_user_service(new PackageQueryAction(
      INFO_STRINGS.table.data(), fnv1_hash("package_info"), this,
      +[](PackageManager &pm, const std::string &name, JsonObject root) { pm.dump_info(name, root); }));
  server->register_user_service(new PackageQueryAction(
      FILES_STRINGS.table.data(), fnv1_hash("package_files"), this,
      +[](PackageManager &pm, const std::string &name, JsonObject root) { pm.dump_files(name, root); }));
  server->register_user_service(new PackageQueryAction(
      OPTIONS_STRINGS.table.data(), fnv1_hash("package_options"), this,
      +[](PackageManager &pm, const std::string &name, JsonObject root) { pm.dump_options(name, root); }));
  server->register_user_service(new PackageStatusAction<std::string>(
      FOLDER_STRINGS.table.data(), fnv1_hash("package_download_folder"), this,
      +[](PackageManager &pm, std::string folder) { return pm.set_download_folder(folder); }));
  server->register_user_service(new PackageStatusAction<std::string, std::string, std::string>(
      OPTION_SET_STRINGS.table.data(), fnv1_hash("package_option_set"), this,
      +[](PackageManager &pm, std::string name, std::string path, std::string value) {
        return pm.set_option(name, path, value);
      }));
  server->register_user_service(new PackageQueryAction(
      FEATURES_STRINGS.table.data(), fnv1_hash("package_features"), this,
      +[](PackageManager &pm, const std::string &name, JsonObject root) { pm.dump_features(name, root); }));
  server->register_user_service(new PackageStatusAction<std::string, std::string, std::string>(
      FEATURES_SET_STRINGS.table.data(), fnv1_hash("package_features_set"), this,
      +[](PackageManager &pm, std::string name, std::string features, std::string prefer) {
        return pm.set_features(name, features, prefer);
      }));
  server->register_user_service(new PackageQueryAction(
      FIND_STRINGS.table.data(), fnv1_hash("package_find"), this,
      +[](PackageManager &pm, const std::string &query, JsonObject root) { pm.dump_find(query, root); }));
  server->register_user_service(new PackageQueryAction(
      DEPENDS_STRINGS.table.data(), fnv1_hash("package_depends"), this,
      +[](PackageManager &pm, const std::string &name, JsonObject root) { pm.dump_depends(name, false, false, root); }));
  server->register_user_service(new PackageQueryAction(
      WHATDEPENDS_STRINGS.table.data(), fnv1_hash("package_whatdepends"), this,
      +[](PackageManager &pm, const std::string &name, JsonObject root) { pm.dump_depends(name, true, false, root); }));
  server->register_user_service(new PackageQueryAction(
      WHATDEPENDSREC_STRINGS.table.data(), fnv1_hash("package_whatdependsrec"), this,
      +[](PackageManager &pm, const std::string &name, JsonObject root) { pm.dump_depends(name, true, true, root); }));
  server->register_user_service(
      new PackageDataAction(ARCH_STRINGS.table.data(), fnv1_hash("package_architecture"), this,
                            +[](PackageManager &pm, JsonObject root) { pm.dump_architecture(root); }));
  server->register_user_service(new PackageStatusAction<std::string, std::string>(
      DISK_CREATE_STRINGS.table.data(), fnv1_hash("package_disk_create"), this,
      +[](PackageManager &pm, std::string path, std::string size_mb) {
        return pm.disk_create(path, static_cast<uint32_t>(strtoul(size_mb.c_str(), nullptr, 10)));
      }));
  server->register_user_service(new PackageStatusAction<std::string>(
      DISK_ADD_STRINGS.table.data(), fnv1_hash("package_disk_add"), this,
      +[](PackageManager &pm, std::string path) { return pm.disk_add(path); }));
  server->register_user_service(new PackageStatusAction<std::string>(
      DISK_FORGET_STRINGS.table.data(), fnv1_hash("package_disk_forget"), this,
      +[](PackageManager &pm, std::string path) { return pm.disk_forget(path); }));
  server->register_user_service(new PackageStatusAction<std::string>(
      DEFAULT_STORE_STRINGS.table.data(), fnv1_hash("package_default_store"), this,
      +[](PackageManager &pm, std::string store) {
        return pm.set_default_store(static_cast<uint8_t>(strtoul(store.c_str(), nullptr, 10)));
      }));
  server->register_user_service(new PackageStatusAction<std::string>(
      INSTALL_STORE_STRINGS.table.data(), fnv1_hash("package_install_store"), this,
      +[](PackageManager &pm, std::string store) {
        pm.set_install_store(static_cast<uint8_t>(strtoul(store.c_str(), nullptr, 10)));
        return true;
      }));
#ifdef USE_PACKAGE_MANAGER_HTTP
  server->register_user_service(
      new PackageDataAction(AVAILABLE_STRINGS.table.data(), fnv1_hash("package_available"), this,
                            +[](PackageManager &pm, JsonObject root) { pm.dump_available(root); }));
  server->register_user_service(new PackageStatusAction<>(REFRESH_STRINGS.table.data(), fnv1_hash("package_refresh"),
                                                          this, +[](PackageManager &pm) { return pm.refresh(); }));
  server->register_user_service(new PackageStatusAction<std::string, std::string, std::string>(
      REPO_ADD_STRINGS.table.data(), fnv1_hash("package_repo_add"), this,
      +[](PackageManager &pm, std::string name, std::string url, std::string public_key) {
        return pm.repo_add(name, url, public_key);
      }));
  server->register_user_service(new PackageStatusAction<std::string>(
      REPO_DELETE_STRINGS.table.data(), fnv1_hash("package_repo_delete"), this,
      +[](PackageManager &pm, std::string name) { return pm.repo_delete(name); }));
  server->register_user_service(new PackageStatusAction<std::string, bool>(
      REPO_ENABLE_STRINGS.table.data(), fnv1_hash("package_repo_enable"), this,
      +[](PackageManager &pm, std::string name, bool enabled) { return pm.repo_enable(name, enabled); }));
  server->register_user_service(new PackageStatusAction<std::string, std::string>(
      DOWNLOAD_STRINGS.table.data(), fnv1_hash("package_download"), this,
      +[](PackageManager &pm, std::string name, std::string folder) { return pm.download(name, folder); }));
  server->register_user_service(new PackageStatusAction<std::string, std::string, std::string>(
      INSTALL_FEATURES_STRINGS.table.data(), fnv1_hash("package_install_features"), this,
      +[](PackageManager &pm, std::string name, std::string features, std::string prefer) {
        return pm.install_selected(name, features, prefer);
      }));
  server->register_user_service(new PackageStatusAction<std::string>(
      RESTORE_STRINGS.table.data(), fnv1_hash("package_restore"), this, +[](PackageManager &pm, std::string names) {
        if (names.empty()) {
          for (size_t i = 0; i < pm.restore_count(); i++) {
            if (i > 0)
              names += ',';
            names += pm.restore_name(i);
          }
        }
        return pm.restore(names);
      }));
#endif
}

}

#endif
