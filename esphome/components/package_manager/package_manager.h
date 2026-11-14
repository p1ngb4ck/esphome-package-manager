#pragma once

#include "esphome/core/defines.h"

#if defined(USE_ESP_IDF) && defined(USE_PACKAGE_MANAGER)

#include "ids.h"
#include "module_abi.h"
#include "package_loader.h"
#include "package_store.h"
#include "package_store_file.h"
#include "esphome/components/storage/storage.h"
#include "esphome/components/storage/storage_worker.h"
#include "esphome/components/sha256/sha256.h"
#include "ipk_reader.h"
#ifdef USE_PACKAGE_MANAGER_HTTP
#include "esphome/components/http_request/http_request.h"
#endif
#ifdef USE_JSON
#include "esphome/components/json/json_util.h"
#endif
#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/preferences.h"
#include "esphome/core/static_task.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

namespace esphome::package_manager {

class PackageManager;

static constexpr size_t SELECTION_MAX = 255;

struct PackageFeature {
  const char *id;
  size_t id_len;
  bool on;
  const char *title;
  size_t title_len;
  const char *depends;
  size_t depends_len;
  const char *needs;
  size_t needs_len;
};

template<typename F> void each_feature(const char *text, F &&fn) {
  for (const char *p = text; p != nullptr && *p != '\0';) {
    const char *end = std::strchr(p, ';');
    if (end == nullptr)
      end = p + std::strlen(p);
    const char *on = static_cast<const char *>(std::memchr(p, '=', end - p));
    const char *title = on != nullptr ? static_cast<const char *>(std::memchr(on + 1, '=', end - on - 1)) : nullptr;
    const char *depends = title != nullptr ? static_cast<const char *>(std::memchr(title + 1, '=', end - title - 1)) : nullptr;
    if (depends != nullptr) {
      const char *needs = static_cast<const char *>(std::memchr(depends + 1, '=', end - depends - 1));
      const char *depends_end = needs != nullptr ? needs : end;
      const PackageFeature feature{p,
                                   static_cast<size_t>(on - p),
                                   on[1] == '1',
                                   title + 1,
                                   static_cast<size_t>(depends - title - 1),
                                   depends + 1,
                                   static_cast<size_t>(depends_end - depends - 1),
                                   needs != nullptr ? needs + 1 : end,
                                   needs != nullptr ? static_cast<size_t>(end - needs - 1) : 0};
      if (!fn(feature))
        return;
    }
    p = *end == ';' ? end + 1 : end;
  }
}

template<typename F> bool each_group(const char *list, size_t list_len, F &&fn) {
  bool soft = false;
  size_t start = 0;
  for (size_t i = 0; i <= list_len; i++) {
    if (i < list_len && list[i] != ',' && list[i] != ';')
      continue;
    if (i > start && !fn(list + start, i - start, soft))
      return false;
    soft = soft || (i < list_len && list[i] == ';');
    start = i + 1;
  }
  return true;
}

template<typename F> bool each_alternative(const char *group, size_t len, F &&fn) {
  char name[sizeof(StoreEntry::name)];
  size_t n = 0;
  for (size_t i = 0; i <= len; i++) {
    if (i == len || group[i] == '|') {
      name[n] = '\0';
      if (n > 0 && !fn(static_cast<const char *>(name)))
        return false;
      n = 0;
    } else if (n + 1 < sizeof(name)) {
      name[n++] = group[i];
    }
  }
  return true;
}

inline bool name_listed(const char *list, size_t list_len, const char *name, size_t name_len) {
  size_t start = 0;
  for (size_t i = 0; i <= list_len; i++) {
    if (i < list_len && list[i] != ',')
      continue;
    if (i - start == name_len && std::memcmp(list + start, name, name_len) == 0)
      return true;
    start = i + 1;
  }
  return false;
}

inline bool feature_selected(const PackageFeature &feature, const char *selection) {
  if (selection == nullptr)
    return feature.on;
  const char *end = std::strchr(selection, ';');
  return name_listed(selection, end != nullptr ? static_cast<size_t>(end - selection) : std::strlen(selection), feature.id,
                     feature.id_len);
}

inline bool feature_active(const char *definition, const PackageFeature &feature, const char *selection,
                           uint8_t depth = 0) {
  if (!feature_selected(feature, selection))
    return false;
  if (feature.needs_len == 0 || depth >= 12)
    return true;
  bool met = true;
  each_feature(definition, [&](const PackageFeature &other) {
    if (name_listed(feature.needs, feature.needs_len, other.id, other.id_len))
      met = feature_active(definition, other, selection, depth + 1);
    return met;
  });
  return met;
}

inline uint32_t features_allowed(const char *definition, uint32_t mask) {
  for (uint8_t pass = 0; pass < 12; pass++) {
    const uint32_t before = mask;
    uint8_t bit = 0;
    each_feature(definition, [&](const PackageFeature &feature) {
      uint8_t other_bit = 0;
      each_feature(definition, [&](const PackageFeature &other) {
        if (name_listed(feature.needs, feature.needs_len, other.id, other.id_len) && ((before >> other_bit) & 1) == 0)
          mask &= ~(static_cast<uint32_t>(1) << bit);
        other_bit++;
        return true;
      });
      bit++;
      return true;
    });
    if (mask == before)
      break;
  }
  return mask;
}

inline std::string feature_needs_missing(const char *definition, const PackageFeature &feature, uint32_t mask) {
  std::string titles;
  uint8_t bit = 0;
  each_feature(definition, [&](const PackageFeature &other) {
    if (name_listed(feature.needs, feature.needs_len, other.id, other.id_len) && ((mask >> bit) & 1) == 0) {
      if (!titles.empty())
        titles += ", ";
      titles.append(other.title, other.title_len);
    }
    bit++;
    return true;
  });
  return titles;
}

inline const char *selection_prefer(const char *selection) {
  const char *end = selection != nullptr ? std::strchr(selection, ';') : nullptr;
  return end != nullptr ? end + 1 : "";
}

enum class AfterStop : uint8_t { NONE, DISABLE, REMOVE, REPLACE, RESTART };

static const uint8_t RECOVERY_BIT = 0x01;
static const uint8_t HOLD_BIT = 0x02;
static const uint8_t FILE_BIT = 0x04;
static const uint8_t DEMAND_BIT = 0x08;
static const uint8_t DISK_RECORD_MASK = 0x30;
static const uint8_t DISK_RECORD_SHIFT = 4;
static constexpr uint32_t SLOT_UNPLACED = 0xFFFFFF;
static constexpr uint32_t DEFAULT_STORE_WAIT_MS = 30000;
static constexpr uint32_t DEFAULT_STORE_WAIT_ID = 0x50444653;

struct PackageRegistration {
  RegistrationUndo undo;
  void *target;
  void *first;
  void *second;
};

struct PackageMetaRead;

struct Package : StoreEntry {
  LoadedPackage module;
  module_loop_fn loop;
  module_stop_fn stop;
  module_deinit_fn deinit;
  PackageRegistration *registrations;
  uint16_t registration_count;
  uint16_t registration_capacity;
  module_host_api_t api;
  PackageManager *manager;
  AfterStop after;
  bool stopping;
  bool stop_done;
  uint8_t store;
  uint32_t slot;
  uint8_t *code;
  bool code_loading;
  bool start_failed;
  bool prepared;
  bool demanded;
  char title_cache[64];
  char section_cache[16];
  char icon_cache[8];
  uint8_t meta_known;
};

static constexpr size_t DISK_MAX = 3;

struct PackageUnpack {
  IpkReader ipk;
  sha256::SHA256 sha;
  storage::StreamHandle in_stream{};
  StoreEntry entry{};
  size_t read_len{0};
  size_t control_len{0};
  size_t sums_len{0};
  size_t options_len{0};
  bool read_end{false};
  bool data_open{false};
  bool data_done{false};
  bool file_kind{false};
  bool out_open{false};
  storage::StreamHandle out_stream{};
  char section[16]{};
  char icon[8]{};
  char out_path[storage::STORAGE_VFS_PATH_MAX]{};
  uint8_t line_kind{0};
  size_t line_len{0};
  uint32_t missing{0};
  uint32_t written{0};
  const uint8_t *chunk{nullptr};
  size_t chunk_left{0};
  const char *features{nullptr};
  char line[512];
  char control[2048];
  char sums[4096];
  char options[4000];
  uint8_t read_buf[32 * 1024];
};

struct InstallTail {
  Package *pkg{nullptr};
  char *files{nullptr};
  char *options{nullptr};
  size_t options_len{0};
  char *features{nullptr};
  size_t features_size{0};
  const char *selection{nullptr};
  char title[64]{};
  char section[16]{};
  char icon[8]{};
  char dir[storage::STORAGE_VFS_PATH_MAX]{};
  bool held{false};
  bool file_kind{false};
  uint8_t store{0};
  uint8_t count{0};
  storage::KvItem items[8]{};
  uint32_t offset{0};
  uint32_t size{0};
};

struct InstallChoice {
  char name[sizeof(StoreEntry::name)];
  char text[SELECTION_MAX + 1];
  bool apply;
};

#ifdef USE_PACKAGE_MANAGER_HTTP
static const size_t REPO_MAX = 8;
static const size_t AVAILABLE_STEP = 16;
static const size_t INDEX_IN_SIZE = 1536;
static const size_t INDEX_LINE_SIZE = 512;

enum class RepoState : uint8_t { NONE, OK, FAILED };

struct Repository {
  char name[24];
  char url[128];
  uint8_t key[40];
  uint8_t has_key;
  uint8_t signed_ok;
  uint8_t used;
  uint8_t enabled;
  uint8_t builtin;
  RepoState state;
  uint16_t count;
};

struct IndexInflate;
struct IndexSignature;

struct IndexReader {
  uint8_t in[INDEX_IN_SIZE];
  char line[INDEX_LINE_SIZE];
  size_t in_len;
  size_t line_len;
  IndexInflate *inflate;
  IndexSignature *signature;
  uint8_t gz_state;
  bool arch_ok;
  bool reading_signature;
  bool checking;
  uint8_t fetching;
};

struct AvailablePackage {
  char name[sizeof(StoreEntry::name)];
  char version[sizeof(StoreEntry::version)];
  char depends[sizeof(StoreEntry::depends)];
  char filename[64];
  char description[64];
  char section[16];
  char *features;
  uint8_t file;
  uint8_t sha256[32];
  uint32_t size;
  uint32_t flash;
  uint32_t psram;
  uint32_t abi;
  uint8_t repo;
  uint8_t has_sha256;
};

struct PlanList;

struct PackageDownload {
  sha256::SHA256 sha;
  uint8_t expected[32]{};
  bool check{false};
  uint8_t chunk[32 * 1024];
};
#endif

class PackageManager : public Component {
 public:
  void set_directory(const char *directory) { this->directory_ = directory; }
  bool set_download_folder(const std::string &folder);
  const char *download_folder() const {
    return this->download_folder_ != nullptr ? this->download_folder_ : this->directory_;
  }
#ifdef USE_PACKAGE_MANAGER_HTTP
  void set_http_request_parent(http_request::HttpRequestComponent *http) { this->http_ = http; }
#endif
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::LATE; }

  bool load();
  bool install(const std::string &source, const std::string &name, const std::string &version, uint32_t abi,
               SettingsTarget settings, const std::string &target);
  bool set_enabled(const std::string &name, bool enabled);
  void hold_start(const std::string &name);
  std::string title(const Package &pkg);
  std::string section(const Package &pkg);
  bool set_install_dir(const std::string &dir);
  const char *install_dir() const { return this->install_dir_ != nullptr ? this->install_dir_ : this->download_folder(); }
  bool installed_file(const char *name, const char *file, char *out, size_t len);
  bool load_image(uint8_t *block, size_t size, size_t capacity, LoadedPackage &pkg) {
    return this->loader_.load_block(block, size, capacity, pkg);
  }
  void unload_image(LoadedPackage &pkg) { this->loader_.unload(pkg); }
  bool disk_add(const std::string &path);
  bool disk_create(const std::string &path, uint32_t size_mb);
  bool disk_forget(const std::string &path);
  bool set_default_store(uint8_t store);
  void set_install_store(uint8_t store) { this->install_store_ = store; }
  uint8_t default_store() const { return this->default_store_; }
  bool store_open(uint8_t store) const {
    return store == 0 ? this->store_.is_open() : store <= DISK_MAX && this->disks_[store - 1] != nullptr &&
                                                     this->disks_[store - 1]->is_open();
  }
  const char *store_path(uint8_t store) const {
    return store == 0 ? "internal" : store <= DISK_MAX && this->disks_[store - 1] != nullptr ? this->disks_[store - 1]->path() : "";
  }
  bool set_recovery(const std::string &name, bool recovery);
  bool set_hold(const std::string &name, bool hold);
  bool remove(const std::string &name);
  uint32_t firmware_id() const;
  const char *last_error() const { return this->last_error_; }
  bool is_installing() const { return this->installing_; }
  bool boot_settled() const { return this->boot_settled_; }
  uint8_t boot_progress() const;
  bool boot_complete() const;
  void blob_load(const char *name, std::function<void(const uint8_t *, uint32_t)> &&done);
  void blob_store(const char *name, const uint8_t *data, uint32_t len, std::function<void(bool)> &&done);
  void set_required(const char *names) { this->required_ = names; }
  bool reset_manager();
  bool format_internal();
  bool is_formatting() const { return this->formatting_; }
  bool store_space(uint8_t store, uint32_t &free_bytes, uint32_t &total_bytes);
  void restore_note(const char *name);
  size_t restore_count() const { return this->restore_count_; }
  const char *restore_name(size_t index) const;
  bool is_restoring() const { return this->restoring_; }
  uint16_t restore_total() const;
  uint16_t restore_done() const;
  void restore_dismiss();
  uint8_t install_store() const { return this->install_store_; }
  const char *installing_name() const { return this->installing_ ? this->pending_name_ : ""; }
  template<typename F> void add_on_change_callback(F &&callback) { this->on_change_.add(std::forward<F>(callback)); }
  bool on_demand(const Package &pkg) const { return (pkg.recovery & DEMAND_BIT) != 0; }
  std::string icon(const Package &pkg);
  bool app_open(const std::string &name);
  void apps_close();
#ifdef USE_JSON
  void dump_installed(JsonObject root);
  void dump_info(const std::string &name, JsonObject root);
  void dump_files(const std::string &name, JsonObject root);
  void dump_options(const std::string &name, JsonObject root);
  void dump_features(const std::string &name, JsonObject root);
  void dump_find(const std::string &query, JsonObject root);
  void dump_depends(const std::string &name, bool reverse, bool recursive, JsonObject root);
  void dump_architecture(JsonObject root);
#ifdef USE_PACKAGE_MANAGER_HTTP
  void dump_available(JsonObject root);
#endif
#endif
#ifdef USE_PACKAGE_MANAGER_API
  void register_api_actions();
#endif
#ifdef USE_PACKAGE_MANAGER_MQTT
  void start_mqtt();
#endif
#ifdef USE_PACKAGE_MANAGER_HTTP
  void add_repository(const char *name, const char *url, const char *public_key_hex);
  bool refresh();
  bool install_from_repo(const std::string &name);
  bool install_selected(const std::string &name, const std::string &features, const std::string &prefer);
  std::string plan_install(const std::string &depends, const std::string &prefer, bool *unavailable = nullptr);
  bool restore(const std::string &names);
  const char *last_chain() const { return this->chain_ != nullptr ? this->chain_ : ""; }
  void clear_chain();
  bool download(const std::string &name, const std::string &folder);
  bool repo_add(const std::string &name, const std::string &url, const std::string &public_key);
  bool repo_delete(const std::string &name);
  bool repo_enable(const std::string &name, bool enabled);
  bool is_refreshing() const { return this->refreshing_; }
  int download_progress() const;
  template<typename F> void add_on_progress_callback(F &&callback) {
    this->on_progress_.add(std::forward<F>(callback));
  }
  bool cancel_install();
  uint16_t queue_left() const { return this->queue_count_ - this->queue_pos_; }

  template<typename F> void for_each_repository(F &&f) {
    if (this->repos_ == nullptr)
      return;
    for (size_t i = 0; i < REPO_MAX; i++) {
      if (this->repos_[i].used)
        f(static_cast<const Repository &>(this->repos_[i]));
    }
  }

  template<typename F> void for_each_available(F &&f) {
    if (this->available_ == nullptr)
      return;
    this->keep_available_();
    for (size_t i = 0; i < this->available_count_; i++) {
      const AvailablePackage &p = this->available_[i];
      f(p, static_cast<const Repository &>(this->repos_[p.repo]));
    }
  }
#endif

  template<typename F> void for_each(F &&f) {
    if (!this->open_())
      return;
    for (size_t i = 0; i < this->package_count_; i++) {
      if (this->packages_[i]->used)
        f(static_cast<const Package &>(*this->packages_[i]));
    }
  }

  int setting_get(const Package &pkg, const char *key, char *out, size_t len);
  int setting_set(const Package &pkg, const char *key, const char *value);
  bool set_option(const std::string &name, const std::string &path, const std::string &value);
  bool set_features(const std::string &name, const std::string &features, const std::string &prefer);
  bool features_text(const std::string &name, std::string &definition, std::string &selection);
  uintptr_t find_symbol(const char *name);
  void forget_registrations(void *target);
  Package *code_owner(const void *address);
  Package *data_owner(const void *address);
  void meta_fetch_();
  void meta_done_(storage::StorageError err);
#ifdef USE_SAFE_MODE_SPLIT
  bool go_safe();
  const char *safe_refusal();
#endif

 protected:
  void changed_();
#ifdef USE_PACKAGE_MANAGER_MQTT
  void setup_mqtt_();
  void mqtt_command_(JsonObject root);
  void mqtt_state_();
#endif
  bool install_(const std::string &source, const std::string &name, const std::string &version, uint32_t abi,
                SettingsTarget settings, const std::string &target, const uint8_t *sha256);
  void install_ended_(bool ok);
  bool refuse_(const char *format, ...) __attribute__((format(printf, 2, 3)));
  Package *installed_or_refuse_(const std::string &name);
  bool open_();
  Package *add_package_(uint8_t store, uint32_t slot);
  Package *slot_package_(uint8_t store, uint32_t slot);
  Package *disk_package_(uint8_t store, uint32_t slot, const char *name);
  void record_update_(const Package &pkg);
  void record_remove_(const char *name);
  void default_store_check_();
  bool default_disk_pending_() const;
  Package *find_(const char *name);
  void files_save_(const Package &pkg, const char *files, const char *key);
  bool kv_batch_(const char *ns, const storage::KvItem *items, size_t count,
                 std::function<void(storage::StorageError)> &&done);
  void install_tail_(InstallTail *tail);
  void install_done_(InstallTail *tail);
  void files_erase_(const Package &pkg, bool with_dir);
  bool files_read_(const Package &pkg, const char *key, storage::RamBuffer &data, size_t *size);
  bool text_read_(const char *name, const char *key, storage::RamBuffer &data, size_t *size);
  const char *selection_text_(const char *name, storage::RamBuffer &stored, size_t *size);
  bool group_installed_(const char *group, size_t len);
  bool features_merge_(const char *name, const char *features, const char *selection, char *depends, size_t cap);
  void features_commit_();
  bool choice_set_(const std::string &name, const std::string &features, const std::string &prefer);
  void choice_free_();
  int option_line_(const Package &pkg, const char *path, char *line, size_t len);
  bool write_entry_(Package &pkg);
  bool start_(Package &pkg);
  void enable_with_depends_(Package &pkg, uint8_t depth);
  void demand_(Package &pkg, uint8_t depth);
  void apps_close_pass_();
  bool closing_apps_{false};
  void default_wait_arm_();
  void enter_safe_mode_();
  bool is_required_(const char *name, uint8_t depth);
  const char *required_{""};
  bool formatting_{false};
  bool request_stop_(Package &pkg, AfterStop after);
  const Package *needed_by_(const Package &pkg) const;
#ifdef USE_SAFE_MODE_SPLIT
  void safe_stop_pass_();
  bool going_safe_{false};
#endif
  void finish_stop_(Package &pkg);
  void after_stop_(Package &pkg);
  bool undo_registrations_(Package &pkg, bool retry);
  storage::PathStorage *storage_at_(const char *dir, char *rel, size_t len, const char *file);
  void installed_(storage::StorageError err, const char *why = nullptr);
  void unpack_start_(storage::PathStorage *ps, const char *rel);
  void unpack_read_();
  void unpack_step_();
  void unpack_event_(IpkReader::Event event);
  static void unpack_run_(void *arg);
  StaticTask unpack_worker_;
  void load_done_(bool loaded);
  static void load_run_(void *arg);
  StaticTask load_worker_;
  bool crash_checked_{false};
  Package *load_pkg_{nullptr};
  const uint8_t *load_image_{nullptr};
  void unpack_write_();
  void unpack_finish_(storage::StorageError err, const char *why);
  void file_open_();
  void file_begin_();
  void file_write_();
  void file_close_();
  void commit_install_();
  bool control_check_();
  void need_lines_(const uint8_t *data, size_t len, bool end);

  PackageStore store_;
  FileStore *disks_[DISK_MAX]{};
  uint8_t default_store_{0};
  Package *install_wait_{nullptr};
  bool disks_waited_{false};
  bool boot_settling_{false};
  bool boot_settled_{false};
  uint8_t install_store_{0xFF};
  uint8_t pending_store_{0};
  ESPPreferenceObject disks_pref_;
  void disks_load_();
  void disks_save_();
  void disk_opened_(uint8_t store, bool ok);
  void disk_lost_(uint8_t store);
  void storage_changed_(storage::Storage *storage, bool registered);
  PackageLoader loader_;
  Package **packages_{nullptr};
  uint32_t package_count_{0};
  uint32_t package_cap_{0};
  PackageUnpack *up_{nullptr};
  InstallChoice *choice_{nullptr};
  void restore_load_();
  void restore_save_();
  void restore_free_();
  using RestoreName = char[sizeof(StoreEntry::name)];
  RestoreName *restore_list_{nullptr};
  char *restore_text_{nullptr};
  size_t restore_text_size_{0};
  storage::KvItem restore_item_{};
  PackageMetaRead *meta_read_{nullptr};
  uint16_t restore_count_{0};
  bool restore_loading_{false};
  bool restoring_{false};
  bool installing_{false};
#ifdef USE_PACKAGE_MANAGER_HTTP
  storage::StorageError download_(const std::string &url, storage::PathStorage *dst, const char *rel,
                                  const uint8_t *sha256);
  void read_download_();
  void download_done_(storage::StorageError err);
  bool repos_alloc_();
  Repository *find_repo_(const char *name);
  Repository *free_repo_();
  void load_repositories_();
  bool save_repositories_();
  void refresh_next_();
  void open_repo_index_();
  bool open_signature_();
  bool open_small_(const std::string &url, uint8_t what);
  bool signature_read_();
  bool signature_ok_();
  bool open_index_(const std::string &url, bool gz);
  void read_index_();
  bool index_input_(bool final);
  void index_bytes_(const uint8_t *data, size_t len);
  void index_line_();
  void index_read_(bool ok);
  void free_reader_();
  AvailablePackage *index_slot_();
  void end_paragraph_(bool arch_ok, uint8_t repo);
  void refresh_done_();
  void drop_available_(uint8_t repo);
  void keep_available_();
  void release_available_();
  AvailablePackage *find_available_(const char *name);
  bool queued_(const char *name);
  bool queue_add_(const char *name, uint16_t depth);
  bool queue_group_(const char *owner, const char *group, size_t len, const char *selection, uint16_t depth);
  bool queue_open_(const char *name);
  void plan_group_(const char *group, size_t len, const char *prefer, PlanList &plan, uint16_t depth);
  void plan_add_(const char *name, PlanList &plan, uint16_t depth);
  bool queue_next_();
  void queue_end_();
  void restore_next_();
  void restore_finish_();
  char *chain_{nullptr};
  size_t chain_size_{0};
  char *restore_queue_{nullptr};
  size_t restore_queue_len_{0};
  size_t restore_pos_{0};
  uint16_t restore_total_{0};
  uint16_t restore_installed_{0};
  bool restore_busy_{false};

  http_request::HttpRequestComponent *http_{nullptr};
  std::shared_ptr<http_request::HttpContainer> container_;
  storage::StreamHandle stream_{};
  PackageDownload *dl_{nullptr};
  uint32_t last_data_time_{0};
  Repository *repos_{nullptr};
  AvailablePackage *available_{nullptr};
  IndexReader *reader_{nullptr};
  ESPPreferenceObject repos_pref_;
  uint16_t available_count_{0};
  uint16_t available_cap_{0};
  uint8_t refresh_repo_{0};
  bool refreshing_{false};
  bool cancel_{false};
  bool download_only_{false};
  int8_t progress_shown_{-1};
  LazyCallbackManager<void(int)> on_progress_;
  uint16_t queue_count_{0};
  uint16_t queue_pos_{0};
  uint16_t queue_cap_{0};
  char (*queue_)[sizeof(StoreEntry::name)]{nullptr};
#endif

  const char *directory_{nullptr};
  char *download_folder_{nullptr};
  char *install_dir_{nullptr};
  ESPPreferenceObject folder_pref_;
  uint8_t running_{0};
  uint8_t stopping_{0};
  char pending_name_[sizeof(StoreEntry::name)]{};
  char held_name_[sizeof(StoreEntry::name)]{};
  char pending_version_[sizeof(StoreEntry::version)]{};
  char pending_file_[storage::STORAGE_VFS_PATH_MAX]{};
  uint32_t pending_abi_{0};
  char last_error_[96]{};
  SettingsTarget pending_settings_{SettingsTarget::PREFERENCES};
  LazyCallbackManager<void()> on_change_;
};

template<typename... Ts> class LoadAction : public Action<Ts...>, public Parented<PackageManager> {
 public:
  void play(const Ts &...x) override { this->parent_->load(); }
};

template<typename... Ts> class InstallAction : public Action<Ts...>, public Parented<PackageManager> {
 public:
  TEMPLATABLE_VALUE(std::string, source)
  TEMPLATABLE_VALUE(std::string, name)
  TEMPLATABLE_VALUE(std::string, version)
  TEMPLATABLE_VALUE(uint32_t, abi)
  TEMPLATABLE_VALUE(std::string, target)
  void play(const Ts &...x) override {
    this->parent_->install(this->source_.value(x...), this->name_.value(x...), this->version_.value(x...),
                           this->abi_.value_or(x..., 0), SettingsTarget::PREFERENCES,
                           this->target_.value_or(x..., ""));
  }
};

template<typename... Ts> class EnableAction : public Action<Ts...>, public Parented<PackageManager> {
 public:
  TEMPLATABLE_VALUE(std::string, name)
  void set_enabled(bool enabled) { this->enabled_ = enabled; }
  void play(const Ts &...x) override { this->parent_->set_enabled(this->name_.value(x...), this->enabled_); }

 protected:
  bool enabled_{true};
};

template<typename... Ts> class RecoveryAction : public Action<Ts...>, public Parented<PackageManager> {
 public:
  TEMPLATABLE_VALUE(std::string, name)
  void set_recovery(bool recovery) { this->recovery_ = recovery; }
  void play(const Ts &...x) override { this->parent_->set_recovery(this->name_.value(x...), this->recovery_); }

 protected:
  bool recovery_{true};
};

template<typename... Ts> class CallAction : public Action<Ts...> {
 public:
  explicit CallAction(const char *name) : name_(name) {}
  TEMPLATABLE_VALUE(std::string, text)
  TEMPLATABLE_VALUE(int, number)
  void play(const Ts &...x) override {
    call(this->name_, this->text_.value_or(x..., ""), this->number_.value_or(x..., 0));
  }

 protected:
  const char *name_;
};

template<typename... Ts> class RemoveAction : public Action<Ts...>, public Parented<PackageManager> {
 public:
  TEMPLATABLE_VALUE(std::string, name)
  void play(const Ts &...x) override { this->parent_->remove(this->name_.value(x...)); }
};

}

#endif
