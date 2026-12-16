#include "package_manager.h"

#if defined(USE_ESP_IDF) && defined(USE_PACKAGE_MANAGER)

#include "ids.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/components/storage/storage_worker.h"
#include "esphome/components/storage/browse.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#ifdef USE_ESP32_PREFERENCES_STORAGE
#include "esphome/components/preferences/preferences_store.h"
#endif
#ifdef USE_SAFE_MODE_SPLIT
#include "esphome/components/safe_mode/safe_mode.h"
#endif
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_idf_version.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#ifdef USE_PACKAGE_MANAGER_HTTP
#include <miniz.h>
#include <sodium.h>
#endif
#include <sdkconfig.h>
#include <strings.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cctype>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>
#include <nvs.h>

extern "C" __attribute__((weak)) uintptr_t component_as_lib_find_symbol(const char *name);
extern "C" __attribute__((weak)) const uint32_t component_as_lib_abi_id;

namespace esphome::package_manager {

using storage::StorageError;

static const char *const TAG = "package_manager";
static const size_t REL_LEN = 160;
static const size_t SETTING_KEY_MAX = 15;
static const size_t SETTING_VALUE_MAX = 255;
static const uint32_t DATA_PAGE = 0x10000;
static const size_t FILES_MAX = 1024;
static const char *const FILES_KEY = ".files";
static const char *const OPTIONS_KEY = ".options";
static const char *const TITLE_KEY = ".title";
static const char *const SECTION_KEY = ".section";
static const char *const ICON_KEY = ".icon";
static const char *const DIR_KEY = ".dir";
static const char *const FEATURES_KEY = ".feat";
static const char *const SELECTION_KEY = ".sel";
static const size_t FOLDER_MAX = 63;
static const size_t OPTIONS_MAX = 4000;
static constexpr uint8_t DEPEND_DEPTH_MAX = 16;
#ifdef USE_PACKAGE_MANAGER_HTTP
static const uint32_t AVAILABLE_KEEP_MS = 10 * 60 * 1000;
static const uint8_t GZ_NONE = 0;
static const uint8_t GZ_HEADER = 1;
static const uint8_t GZ_INFLATE = 2;
static const uint8_t GZ_DONE = 3;

struct IndexInflate {
  tinfl_decompressor decompressor;
  uint8_t window[TINFL_LZ_DICT_SIZE];
  size_t window_pos;
};

static const uint8_t FETCH_KEY = 1;
static const uint8_t FETCH_SIGNATURE = 2;

struct IndexSignature {
  sha256::SHA256 sha;
  uint8_t key[40]{};
  bool has_key{false};
  uint8_t signature[64]{};
  char text[200]{};
  size_t len{0};
};
static const char *const AVAILABLE_TIMEOUT = "available";

struct SavedRepository {
  char name[sizeof(Repository::name)];
  char url[sizeof(Repository::url)];
  uint8_t key[sizeof(Repository::key)];
  uint8_t has_key;
  uint8_t enabled;
};

struct SavedRepositories {
  SavedRepository items[REPO_MAX];
};
#endif

static void host_log(const char *msg) { ESP_LOGI("package", "%s", msg); }
static uint32_t host_millis() { return millis(); }
static int host_no_setting_get(void *ctx, const char *key, char *out, size_t len) { return -1; }
static int host_no_setting_set(void *ctx, const char *key, const char *value) { return -1; }
static const module_host_api_t HOST_API = {
    ESPHOME_MODULE_ABI_VERSION, host_log, host_millis, nullptr, host_no_setting_get, host_no_setting_set,
};

static uint32_t core_abi_id() {
  return &component_as_lib_abi_id != nullptr ? component_as_lib_abi_id : ESPHOME_MODULE_ABI_VERSION;
}

static size_t clean_other_firmware(StoreIndex &index, PackageManager *manager) {
  const uint32_t abi = core_abi_id();
  size_t removed = 0;
  for (auto &entry : index.entries) {
    if (!entry.used || entry.abi == abi)
      continue;
    ESP_LOGI(TAG, "%s %s removed: built for another firmware", entry.name, entry.version);
    manager->restore_note(entry.name);
    entry = StoreEntry{};
    removed++;
  }
  return removed;
}

static constexpr uint32_t STARTING = 0x57A27ED0;
static RTC_NOINIT_ATTR uint32_t s_starting[2];

static void mark_starting(const Package *pkg) {
  s_starting[1] = pkg != nullptr ? (static_cast<uint32_t>(pkg->store) << 24) | pkg->slot : 0;
  s_starting[0] = pkg != nullptr ? STARTING : 0;
}

static bool safe_mode_active() {
#ifdef USE_SAFE_MODE_SPLIT
  return safe_mode::global_safe_level < safe_mode::LEVEL_NORMAL;
#else
  return false;
#endif
}

static void name_namespace(const char *name, char *out, size_t len) {
  snprintf(out, len, "pk%08" PRIx32, fnv1_hash(name));
}

#ifdef USE_SAFE_MODE_SPLIT
static PackageManager *global_manager{nullptr};

static void settings_namespace(const Package &pkg, char *out, size_t len) {
  snprintf(out, len, "pk%08" PRIx32, fnv1_hash(pkg.name));
}

bool go_safe() { return global_manager == nullptr || global_manager->go_safe(); }

const char *safe_refusal() { return global_manager != nullptr ? global_manager->safe_refusal() : nullptr; }

void go_normal() {
  if (global_manager != nullptr)
    global_manager->load();
}
#endif

static int package_setting_get(void *ctx, const char *key, char *out, size_t len) {
  auto *pkg = static_cast<Package *>(ctx);
  return pkg->manager->setting_get(*pkg, key, out, len);
}

static int package_setting_set(void *ctx, const char *key, const char *value) {
  auto *pkg = static_cast<Package *>(ctx);
  return pkg->manager->setting_set(*pkg, key, value);
}

static uintptr_t package_symbol(const char *name, void *ctx) {
  return static_cast<PackageManager *>(ctx)->find_symbol(name);
}

static Package *recording = nullptr;
static PackageManager *registration_owner{nullptr};
static TaskHandle_t registration_task{nullptr};

static Mutex call_gate;
static SemaphoreHandle_t calls_idle{nullptr};
static std::atomic<uint32_t> calls_running{0};
static std::atomic<bool> calls_held{false};
static std::atomic<bool> calls_waiting{false};

static void call_leave() {
  if (calls_running.fetch_sub(1) == 1 && calls_waiting.load())
    xSemaphoreGive(calls_idle);
}

static bool call_enter() {
  if (xPortInIsrContext() || xTaskGetCurrentTaskHandle() == registration_task)
    return false;
  for (;;) {
    calls_running.fetch_add(1);
    if (!calls_held.load())
      return true;
    call_leave();
    call_gate.lock();
    call_gate.unlock();
  }
}

static bool calls_hold() {
  if (!call_gate.try_lock())
    return false;
  calls_held.store(true);
  if (calls_running.load() == 0)
    return true;
  calls_held.store(false);
  call_gate.unlock();
  return false;
}

static void calls_hold_wait() {
  calls_waiting.store(true);
  for (;;) {
    call_gate.lock();
    calls_held.store(true);
    if (calls_running.load() == 0)
      break;
    calls_held.store(false);
    call_gate.unlock();
    xSemaphoreTake(calls_idle, portMAX_DELAY);
  }
  calls_waiting.store(false);
}

static void calls_release() {
  calls_held.store(false);
  call_gate.unlock();
}

static bool undo_retries{false};
static bool undo_refused{false};
static uint8_t change_depth{0};

static bool change_begin(bool wait) {
  if (xTaskGetCurrentTaskHandle() != registration_task)
    return true;
  if (change_depth == 0 && !calls_hold()) {
    if (!wait && undo_retries) {
      undo_refused = true;
      return false;
    }
    calls_hold_wait();
  }
  change_depth++;
  return true;
}

static void change_end() {
  if (xTaskGetCurrentTaskHandle() != registration_task)
    return;
  if (--change_depth == 0)
    calls_release();
}

static void record_registration(RegistrationUndo undo, void *target, void *first, void *second) {
  Package *pkg = nullptr;
  const bool on_loop = registration_owner != nullptr && xTaskGetCurrentTaskHandle() == registration_task;
  if (on_loop) {
    pkg = registration_owner->data_owner(second);
    if (pkg == nullptr)
      pkg = registration_owner->data_owner(first);
  }
  if (pkg == nullptr)
    pkg = recording;
  if (pkg == nullptr && on_loop)
    pkg = registration_owner->code_owner(first);
  if (pkg == nullptr)
    return;
  if (pkg->registration_count == pkg->registration_capacity) {
    const uint16_t capacity = pkg->registration_capacity == 0 ? 16 : pkg->registration_capacity * 2;
    RAMAllocator<PackageRegistration> allocator(RAMAllocator<PackageRegistration>::ALLOC_EXTERNAL);
    PackageRegistration *grown = allocator.allocate(capacity);
    if (grown == nullptr) {
      ESP_LOGE(TAG, "%s: no PSRAM to note a registration", pkg->name);
      return;
    }
    if (pkg->registrations != nullptr) {
      std::memcpy(grown, pkg->registrations, pkg->registration_count * sizeof(PackageRegistration));
      allocator.deallocate(pkg->registrations, pkg->registration_capacity);
    }
    pkg->registrations = grown;
    pkg->registration_capacity = capacity;
  }
  pkg->registrations[pkg->registration_count++] = PackageRegistration{undo, target, first, second};
}

static void record_into(Package *pkg) { recording = pkg; }

static void forget_registration_target(void *target) {
  if (registration_owner != nullptr)
    registration_owner->forget_registrations(target);
}

void PackageManager::forget_registrations(void *target) {
  if (this->packages_ == nullptr)
    return;
  for (size_t i = 0; i < this->package_count_; i++) {
    Package &pkg = *this->packages_[i];
    uint16_t kept = 0;
    for (uint16_t j = 0; j < pkg.registration_count; j++) {
      if (pkg.registrations[j].target != target)
        pkg.registrations[kept++] = pkg.registrations[j];
    }
    pkg.registration_count = kept;
  }
}

Package *PackageManager::code_owner(const void *address) {
  if (this->packages_ == nullptr || address == nullptr)
    return nullptr;
  for (size_t i = 0; i < this->package_count_; i++) {
    Package *pkg = this->packages_[i];
    if (pkg != nullptr && !pkg->stopping && pkg->module.runs(address))
      return pkg;
  }
  return nullptr;
}

Package *PackageManager::data_owner(const void *address) {
  if (this->packages_ == nullptr || address == nullptr)
    return nullptr;
  for (size_t i = 0; i < this->package_count_; i++) {
    Package *pkg = this->packages_[i];
    if (pkg != nullptr && !pkg->stopping && pkg->module.owns(address))
      return pkg;
  }
  return nullptr;
}

static void copy_field(char *dst, size_t len, const char *src) {
  std::strncpy(dst, src, len - 1);
  dst[len - 1] = '\0';
}

struct SavedFolder {
  char path[FOLDER_MAX + 1];
};

void PackageManager::setup() {
#ifdef USE_SAFE_MODE_SPLIT
  global_manager = this;
#endif
  registration_owner = this;
  registration_task = xTaskGetCurrentTaskHandle();
  registration_hook = record_registration;
  registration_target_gone = forget_registration_target;
  calls_idle = xSemaphoreCreateBinary();
  if (calls_idle != nullptr) {
    callback_call_enter = call_enter;
    callback_call_leave = call_leave;
    callback_change_begin = change_begin;
    callback_change_end = change_end;
  }
  this->restore_load_();
  this->folder_pref_ = global_preferences->make_preference<SavedFolder>(fnv1_hash("package_manager.download_folder"), true);
  SavedFolder saved{};
  if (this->folder_pref_.load(&saved) && saved.path[0] == '/') {
    saved.path[FOLDER_MAX] = '\0';
    this->set_download_folder(saved.path);
  }
  this->disks_load_();
#ifdef USE_PACKAGE_MANAGER_HTTP
  this->load_repositories_();
#endif
#ifdef USE_PACKAGE_MANAGER_MQTT
  this->setup_mqtt_();
#endif
  if (this->running_ == 0 && this->stopping_ == 0)
    this->disable_loop();
}

void PackageManager::loop() {
  if (this->packages_ == nullptr) {
    this->disable_loop();
    return;
  }
  for (size_t i = 0; i < this->package_count_; i++) {
    Package &pkg = *this->packages_[i];
    if (pkg.stopping) {
      if (this->load_pkg_ != nullptr)
        continue;
      if (!pkg.stop_done) {
        record_into(&pkg);
        pkg.stop_done = pkg.stop() != 0;
        record_into(nullptr);
      }
      if (pkg.stop_done && (package_stop_blocked == nullptr || !package_stop_blocked()) &&
          this->undo_registrations_(pkg, true)) {
        pkg.stop_done = false;
        this->finish_stop_(pkg);
      }
      continue;
    }
    if (pkg.loop == nullptr)
      continue;
    record_into(&pkg);
    pkg.loop();
    record_into(nullptr);
  }
  if (this->boot_settling_) {
    this->boot_settling_ = false;
    this->boot_settled_ = true;
    this->changed_();
  }
  if (this->running_ == 0 && this->stopping_ == 0)
    this->disable_loop();
}

bool PackageManager::undo_registrations_(Package &pkg, bool retry) {
  undo_retries = retry;
  while (pkg.registration_count > 0) {
    const PackageRegistration entry = pkg.registrations[--pkg.registration_count];
    undo_refused = false;
    entry.undo(entry.target, entry.first, entry.second);
    if (undo_refused) {
      pkg.registration_count++;
      undo_retries = false;
      return false;
    }
  }
  undo_retries = false;
  if (pkg.registrations != nullptr) {
    RAMAllocator<PackageRegistration>(RAMAllocator<PackageRegistration>::ALLOC_EXTERNAL)
        .deallocate(pkg.registrations, pkg.registration_capacity);
  }
  pkg.registrations = nullptr;
  pkg.registration_count = 0;
  pkg.registration_capacity = 0;
  return true;
}

void PackageManager::dump_config() {
  ESP_LOGCONFIG(TAG, "Package manager:\n  Packages partition: %" PRIu32 " bytes", this->store_.size());
  if (this->packages_ == nullptr)
    return;
  for (size_t i = 0; i < this->package_count_; i++) {
    const Package &p = *this->packages_[i];
    if (!p.used)
      continue;
    ESP_LOGCONFIG(TAG,
                  "  %s %s: %s%s\n"
                  "    Flash: %" PRIu32 ", PSRAM: %" PRIu32 ", IRAM: %" PRIu32,
                  p.name, p.version, p.module.ok() ? "running" : (p.enabled ? "enabled" : "disabled"),
                  (p.recovery & RECOVERY_BIT) ? ", recovery" : "", p.size, p.psram, p.iram);
  }
}

storage::PathStorage *PackageManager::storage_at_(const char *dir, char *rel, size_t len, const char *file) {
  const char *base = nullptr;
  storage::PathStorage *ps = storage::global_storage_registry->resolve_path(dir, &base);
  if (ps == nullptr || base == nullptr || storage::global_storage_worker->has_active_task_io(ps))
    return nullptr;
  int n = snprintf(rel, len, "%s/%s", base, file);
  return n > 0 && static_cast<size_t>(n) < len ? ps : nullptr;
}

bool PackageManager::refuse_(const char *format, ...) {
  va_list args;
  va_start(args, format);
  vsnprintf(this->last_error_, sizeof(this->last_error_), format, args);
  va_end(args);
  ESP_LOGW(TAG, "%s", this->last_error_);
  return false;
}

Package *PackageManager::installed_or_refuse_(const std::string &name) {
  this->last_error_[0] = '\0';
  if (!this->open_())
    return nullptr;
  Package *pkg = this->find_(name.c_str());
  if (pkg == nullptr)
    this->refuse_("%s is not installed", name.c_str());
  return pkg;
}

bool PackageManager::open_() {
  if (this->packages_ != nullptr)
    return true;
  if (!this->store_.open()) {
    this->enter_safe_mode_();
    return this->refuse_("The package store is not available");
  }
  if (storage::global_storage_registry != nullptr)
    storage::global_storage_registry->register_storage(this->store_.raw());
  if (clean_other_firmware(this->store_.index(), this) > 0)
    this->store_.commit([](bool) {});
  const uint32_t count = this->store_.index().entries.count;
  Package **table = RAMAllocator<Package *>(RAMAllocator<Package *>::ALLOC_EXTERNAL).allocate(count > 0 ? count : 1);
  if (table == nullptr)
    return this->refuse_("No PSRAM for the package table");
  this->packages_ = table;
  this->package_cap_ = count > 0 ? count : 1;
  this->package_count_ = 0;
  for (uint32_t s = 0; s < count; s++) {
    const StoreEntry &entry = this->store_.index().entries[s];
    if (entry.used && entry.name[0] == '.')
      continue;
    const uint8_t disk = (entry.recovery & DISK_RECORD_MASK) >> DISK_RECORD_SHIFT;
    Package *pkg = disk != 0 ? this->add_package_(disk, SLOT_UNPLACED) : this->add_package_(0, s);
    if (pkg == nullptr)
      return this->refuse_("No PSRAM for the package table");
    static_cast<StoreEntry &>(*pkg) = entry;
    pkg->recovery &= static_cast<uint8_t>(~DISK_RECORD_MASK);
  }
  for (uint8_t d = 0; d < DISK_MAX; d++) {
    if (this->disks_[d] == nullptr || !this->disks_[d]->is_open())
      continue;
    if (clean_other_firmware(this->disks_[d]->index(), this) > 0)
      this->disks_[d]->commit([](bool) {});
    for (uint32_t s = 0; s < this->disks_[d]->index().entries.count; s++) {
      if (this->disks_[d]->index().entries[s].used && this->disks_[d]->index().entries[s].name[0] == '.')
        continue;
      Package *pkg = this->disk_package_(d + 1, s, this->disks_[d]->index().entries[s].name);
      if (pkg == nullptr)
        return this->refuse_("No PSRAM for the package table");
      static_cast<StoreEntry &>(*pkg) = this->disks_[d]->index().entries[s];
    }
  }
  return true;
}

Package *PackageManager::add_package_(uint8_t store, uint32_t slot) {
  if (this->package_count_ == this->package_cap_) {
    RAMAllocator<Package *> tables(RAMAllocator<Package *>::ALLOC_EXTERNAL);
    const uint32_t cap = this->package_cap_ * 2;
    Package **table = tables.allocate(cap);
    if (table == nullptr)
      return nullptr;
    std::memcpy(table, this->packages_, this->package_count_ * sizeof(Package *));
    tables.deallocate(this->packages_, this->package_cap_);
    this->packages_ = table;
    this->package_cap_ = cap;
  }
  Package *pkg = RAMAllocator<Package>(RAMAllocator<Package>::ALLOC_EXTERNAL).allocate(1);
  if (pkg == nullptr)
    return nullptr;
  new (pkg) Package{};
  pkg->store = store;
  pkg->slot = slot;
  pkg->manager = this;
  this->packages_[this->package_count_++] = pkg;
  return pkg;
}

Package *PackageManager::slot_package_(uint8_t store, uint32_t slot) {
  for (size_t i = 0; i < this->package_count_; i++) {
    if (this->packages_[i]->store == store && this->packages_[i]->slot == slot)
      return this->packages_[i];
  }
  return this->add_package_(store, slot);
}

Package *PackageManager::disk_package_(uint8_t store, uint32_t slot, const char *name) {
  for (size_t i = 0; i < this->package_count_; i++) {
    Package *pkg = this->packages_[i];
    if (pkg->store == store && pkg->slot == SLOT_UNPLACED && std::strncmp(pkg->name, name, sizeof(pkg->name)) == 0) {
      pkg->slot = slot;
      return pkg;
    }
  }
  return this->slot_package_(store, slot);
}

void PackageManager::record_update_(const Package &pkg) {
  if (pkg.store == 0 || !pkg.used)
    return;
  StoreIndex &index = this->store_.index();
  StoreEntry record = static_cast<const StoreEntry &>(pkg);
  record.offset = 0;
  record.size = 0;
  record.length = 0;
  record.recovery = static_cast<uint8_t>((record.recovery & ~DISK_RECORD_MASK) | (pkg.store << DISK_RECORD_SHIFT));
  int slot = -1;
  for (uint32_t s = 0; s < index.entries.count && slot < 0; s++) {
    const StoreEntry &entry = index.entries[s];
    if (entry.used && (entry.recovery & DISK_RECORD_MASK) != 0 &&
        std::strncmp(entry.name, record.name, sizeof(entry.name)) == 0)
      slot = static_cast<int>(s);
  }
  if (slot >= 0 && std::memcmp(&index.entries[slot], &record, sizeof(record)) == 0)
    return;
  if (slot < 0)
    slot = index.add();
  if (slot < 0) {
    this->refuse_("%s: no room to record where it is installed", pkg.name);
    return;
  }
  index.entries[slot] = record;
  this->store_.commit([](bool) {});
}

void PackageManager::record_remove_(const char *name) {
  StoreIndex &index = this->store_.index();
  for (uint32_t s = 0; s < index.entries.count; s++) {
    StoreEntry &entry = index.entries[s];
    if (!entry.used || (entry.recovery & DISK_RECORD_MASK) == 0 || std::strncmp(entry.name, name, sizeof(entry.name)) != 0)
      continue;
    entry = StoreEntry{};
    this->store_.commit([](bool) {});
    return;
  }
}

bool PackageManager::default_disk_pending_() const {
  const uint8_t store = this->default_store_;
  if (store == 0 || store > DISK_MAX || this->disks_[store - 1] == nullptr || this->disks_[store - 1]->is_open() ||
      storage::global_storage_registry == nullptr)
    return false;
  const char *rel = nullptr;
  const storage::PathStorage *ps = storage::global_storage_registry->resolve_path(this->disks_[store - 1]->path(), &rel);
  return ps == nullptr || ps->removable_media();
}

void PackageManager::default_store_check_() {
  const uint8_t store = this->default_store_;
  if (store == 0 || store > DISK_MAX || this->store_open(store) || safe_mode_active())
    return;
  FileStore *disk = this->disks_[store - 1];
  if (disk != nullptr && storage::global_storage_registry != nullptr) {
    const char *rel = nullptr;
    const storage::PathStorage *ps = storage::global_storage_registry->resolve_path(disk->path(), &rel);
    if (ps == nullptr && !storage::global_storage_registry->removable_scans_done())
      return;
    if (disk->busy() || (ps != nullptr && !ps->mount_settled())) {
      this->set_timeout(DEFAULT_STORE_WAIT_ID, DEFAULT_STORE_WAIT_MS, [this]() { this->default_store_check_(); });
      return;
    }
  }
  snprintf(this->last_error_, sizeof(this->last_error_), "Default packages cannot be loaded: %s is not available",
           this->store_path(store));
  ESP_LOGE(TAG, "%s", this->last_error_);
#ifdef USE_SAFE_MODE_SPLIT
  if (safe_mode::global_safe_mode_component != nullptr)
    safe_mode::global_safe_mode_component->switch_to_safe_mode();
#endif
}

template<typename F> static bool each_depend(const char *list, F &&fn) {
  char name[sizeof(StoreEntry::name)];
  const char *p = list;
  while (*p != '\0') {
    size_t n = 0;
    for (; *p != '\0' && *p != ',' && *p != ';' && *p != '|'; p++) {
      if (n + 1 < sizeof(name))
        name[n++] = *p;
    }
    name[n] = '\0';
    if (*p != '\0')
      p++;
    if (n > 0 && !fn(name))
      return false;
  }
  return true;
}

Package *PackageManager::find_(const char *name) {
  for (size_t i = 0; i < this->package_count_; i++) {
    if (this->packages_[i]->used && std::strncmp(this->packages_[i]->name, name, sizeof(StoreEntry::name)) == 0)
      return this->packages_[i];
  }
  return nullptr;
}

bool PackageManager::write_entry_(Package &pkg) {
  if (pkg.store == 0) {
    this->store_.index().entries[pkg.slot] = static_cast<const StoreEntry &>(pkg);
    const std::string name = pkg.name;
    this->store_.commit([this, name](bool ok) {
      if (!ok)
        this->refuse_("%s: package index not written", name.c_str());
      this->changed_();
    });
    return true;
  }
  FileStore *disk = pkg.store <= DISK_MAX ? this->disks_[pkg.store - 1] : nullptr;
  if (disk == nullptr || !disk->is_open() || pkg.slot == SLOT_UNPLACED)
    return this->refuse_("%s: its package disk is not available", pkg.name);
  disk->index().entries[pkg.slot] = static_cast<const StoreEntry &>(pkg);
  this->record_update_(pkg);
  const std::string name = pkg.name;
  disk->commit([this, name](bool ok) {
    if (!ok)
      this->refuse_("%s: package index on its disk not written", name.c_str());
    this->changed_();
  });
  return true;
}

uintptr_t PackageManager::find_symbol(const char *name) {
  for (size_t i = 0; i < this->package_count_; i++) {
    if (!this->packages_[i]->module.ok())
      continue;
    void *found = this->packages_[i]->module.symbol(name);
    if (found != nullptr)
      return reinterpret_cast<uintptr_t>(found);
  }
  return 0;
}

bool PackageManager::start_(Package &pkg) {
  if (pkg.module.ok() || (pkg.recovery & FILE_BIT))
    return true;
  if (package_stop_blocked != nullptr && package_stop_blocked())
    return false;
  const uint32_t core_abi = core_abi_id();
  if (pkg.abi != core_abi) {
    pkg.start_failed = true;
    return this->refuse_("%s: built for ABI %" PRIu32 ", core has %" PRIu32, pkg.name, pkg.abi, core_abi);
  }
  char missing[sizeof(StoreEntry::name)] = "";
  bool missing_installed = false;
  if (!each_group(pkg.depends, std::strlen(pkg.depends), [this, &missing, &missing_installed](const char *group, size_t len, bool soft) {
        bool running = false;
        bool waiting = false;
        bool installed = false;
        missing[0] = '\0';
        each_alternative(group, len, [&](const char *alt) {
          if (missing[0] == '\0')
            copy_field(missing, sizeof(missing), alt);
          const Package *dep = this->find_(alt);
          if (dep == nullptr)
            return true;
          installed = true;
          if (dep->module.ok()) {
            running = true;
          } else if (dep->enabled && !dep->start_failed && this->store_open(dep->store)) {
            waiting = true;
          }
          return true;
        });
        if (waiting) {
          missing_installed = true;
          return false;
        }
        if (running || soft)
          return true;
        missing_installed = installed;
        return false;
      })) {
    if (missing_installed)
      return false;
    return this->refuse_("%s: needs %s, which is not installed", pkg.name, missing);
  }
  const uint8_t *image = nullptr;
  if (pkg.store == 0) {
    image = this->store_.code_base() + pkg.offset;
  } else {
    FileStore *disk = pkg.store <= DISK_MAX ? this->disks_[pkg.store - 1] : nullptr;
    if (disk == nullptr || !disk->is_open())
      return false;
    if (pkg.code == nullptr) {
      if (pkg.code_loading)
        return true;
      Package *target = &pkg;
      pkg.code_loading = true;
      if (!disk->code(pkg, [this, target](uint8_t *code) {
            target->code_loading = false;
            if (code != nullptr && !this->store_open(target->store)) {
              FileStore::free_code(code, target->length);
              code = nullptr;
            }
            target->code = code;
            if (code == nullptr) {
              this->refuse_("%s: code not read from its package disk", target->name);
              this->changed_();
            } else {
              this->load();
            }
            if (this->install_wait_ == target && !target->code_loading) {
              this->install_wait_ = nullptr;
              this->install_ended_(target->module.ok());
            }
          })) {
        pkg.code_loading = false;
        return false;
      }
      return true;
    }
    image = pkg.code;
  }
  if (this->load_pkg_ != nullptr && this->load_pkg_ != &pkg)
    return true;
  if (!pkg.prepared) {
    mark_starting(&pkg);
    if (!this->load_worker_.create(PackageManager::load_run_, "pkg_load", 8192, this, 1, false, xPortGetCoreID())) {
      mark_starting(nullptr);
      FileStore::free_code(pkg.code, pkg.length);
      pkg.code = nullptr;
      pkg.start_failed = true;
      return this->refuse_("%s: no memory for its load task", pkg.name);
    }
    this->load_pkg_ = &pkg;
    this->load_image_ = image;
    pkg.code_loading = true;
    xTaskNotifyGive(this->load_worker_.get_handle());
    return true;
  }
  this->load_pkg_ = nullptr;
  pkg.prepared = false;
  this->loader_.finish(pkg.module);
  FileStore::free_code(pkg.code, pkg.length);
  pkg.code = nullptr;
  pkg.api = HOST_API;
  pkg.api.ctx = &pkg;
  pkg.api.setting_get = package_setting_get;
  pkg.api.setting_set = package_setting_set;
  auto init = reinterpret_cast<module_init_fn>(pkg.module.symbol(MODULE_SYM_INIT));
  pkg.stop = reinterpret_cast<module_stop_fn>(pkg.module.symbol(MODULE_SYM_STOP));
  pkg.deinit = reinterpret_cast<module_deinit_fn>(pkg.module.symbol(MODULE_SYM_DEINIT));
  bool ok = init != nullptr && pkg.stop != nullptr && pkg.deinit != nullptr;
  if (ok) {
    record_into(&pkg);
    ok = init(&pkg.api) == ESPHOME_MODULE_ABI_VERSION;
    record_into(nullptr);
  }
  mark_starting(nullptr);
  if (!ok) {
    this->undo_registrations_(pkg, false);
    this->loader_.unload(pkg.module);
    pkg.stop = nullptr;
    pkg.deinit = nullptr;
    pkg.start_failed = true;
    return this->refuse_("%s: init failed", pkg.name);
  }
  pkg.loop = reinterpret_cast<module_loop_fn>(pkg.module.symbol(MODULE_SYM_LOOP));
  if (pkg.loop != nullptr && this->running_++ == 0)
    this->enable_loop();
  ESP_LOGI(TAG, "%s %s started", pkg.name, pkg.version);
  this->meta_fetch_();
  if (pkg.loop != nullptr) {
    record_into(&pkg);
    pkg.loop();
    record_into(nullptr);
  }
  return true;
}

void PackageManager::load_run_(void *arg) {
  auto *self = static_cast<PackageManager *>(arg);
  while (true) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    Package *pkg = self->load_pkg_;
    const bool loaded = self->loader_.prepare(self->load_image_, pkg->length, pkg->module, package_symbol, self);
    self->defer([self, loaded]() { self->load_done_(loaded); });
  }
}

void PackageManager::load_done_(bool loaded) {
  this->load_worker_.deallocate();
  Package *pkg = this->load_pkg_;
  pkg->code_loading = false;
  if (loaded) {
    pkg->prepared = true;
  } else {
    this->load_pkg_ = nullptr;
    mark_starting(nullptr);
    FileStore::free_code(pkg->code, pkg->length);
    pkg->code = nullptr;
    pkg->start_failed = true;
    const char *e = this->loader_.last_error();
    this->refuse_("%s: load failed: %s", pkg->name, e != nullptr ? e : "unknown");
  }
  this->load();
  if (this->install_wait_ == pkg && !pkg->code_loading) {
    this->install_wait_ = nullptr;
    this->install_ended_(pkg->module.ok());
  }
}

bool PackageManager::request_stop_(Package &pkg, AfterStop after) {
  if (!pkg.module.ok()) {
    pkg.after = after;
    this->after_stop_(pkg);
    return true;
  }
  if (pkg.stopping) {
    pkg.after = after;
    return true;
  }
  if (const Package *other = this->needed_by_(pkg); other != nullptr)
    return this->refuse_("%s: not stopped, %s needs it", pkg.name, other->name);
  if (!this->going_safe_ && package_stop_blocked != nullptr && package_stop_blocked())
    return this->refuse_("%s: not stopped while the display is paused", pkg.name);
  pkg.after = after;
  pkg.stopping = true;
  this->stopping_++;
  this->enable_loop();
  return true;
}

const Package *PackageManager::needed_by_(const Package &pkg) const {
  for (size_t i = 0; i < this->package_count_; i++) {
    const Package &other = *this->packages_[i];
    if (&other != &pkg && other.module.ok() && !each_depend(other.depends, [&pkg](const char *dep_name) {
          return std::strncmp(dep_name, pkg.name, sizeof(StoreEntry::name)) != 0;
        }))
      return &other;
  }
  return nullptr;
}

#ifdef USE_SAFE_MODE_SPLIT
bool PackageManager::go_safe() {
  if (this->packages_ == nullptr)
    return true;
  this->going_safe_ = true;
  this->safe_stop_pass_();
  return !this->going_safe_;
}

const char *PackageManager::safe_refusal() {
  if (this->installing_) {
    this->refuse_("Safe mode refused: %s is being installed", this->pending_name_);
    return this->last_error_;
  }
  if (this->restoring_) {
    this->refuse_("Safe mode refused: the package restore is running");
    return this->last_error_;
  }
  return nullptr;
}

void PackageManager::safe_stop_pass_() {
  bool left = false;
  for (size_t i = 0; i < this->package_count_; i++) {
    Package &pkg = *this->packages_[i];
    if (!pkg.module.ok())
      continue;
    left = true;
    if (pkg.stopping) {
      pkg.after = AfterStop::NONE;
    } else if (this->needed_by_(pkg) == nullptr) {
      this->request_stop_(pkg, AfterStop::NONE);
    }
  }
  this->going_safe_ = left;
}
#endif

void PackageManager::finish_stop_(Package &pkg) {
  pkg.stopping = false;
  this->stopping_--;
  pkg.deinit();
  if (pkg.loop != nullptr)
    this->running_--;
  pkg.loop = nullptr;
  pkg.stop = nullptr;
  pkg.deinit = nullptr;
  this->loader_.unload(pkg.module);
  ESP_LOGI(TAG, "%s stopped", pkg.name);
  this->after_stop_(pkg);
}

void PackageManager::after_stop_(Package &pkg) {
  const AfterStop after = pkg.after;
  pkg.after = AfterStop::NONE;
  switch (after) {
    case AfterStop::DISABLE:
      pkg.enabled = 0;
      this->write_entry_(pkg);
      break;
    case AfterStop::REMOVE:
      ESP_LOGI(TAG, "%s removed", pkg.name);
      if (pkg.recovery & FILE_BIT) {
        storage::RamBuffer dir;
        size_t size = 0;
        if (this->files_read_(pkg, DIR_KEY, dir, &size) && size > 0 && storage::global_storage_registry != nullptr &&
            storage::global_storage_worker != nullptr) {
          const std::string path(reinterpret_cast<const char *>(dir.get()), size);
          const char *rel = nullptr;
          storage::PathStorage *ps = storage::global_storage_registry->resolve_path(path.c_str(), &rel);
          if (ps != nullptr && rel != nullptr)
            storage::global_storage_worker->async_remove(ps, rel, [](StorageError) {});
        }
      }
      this->files_erase_(pkg, (pkg.recovery & FILE_BIT) != 0);
      if (pkg.store != 0)
        this->record_remove_(pkg.name);
      static_cast<StoreEntry &>(pkg) = StoreEntry{};
      this->write_entry_(pkg);
      break;
    case AfterStop::REPLACE:
      this->commit_install_();
      break;
    case AfterStop::RESTART:
      this->start_(pkg);
      break;
    case AfterStop::NONE:
      break;
  }
  this->changed_();
#ifdef USE_SAFE_MODE_SPLIT
  if (this->going_safe_) {
    this->safe_stop_pass_();
    if (!this->going_safe_ && safe_mode::global_safe_mode_component != nullptr)
      safe_mode::global_safe_mode_component->packages_stopped();
  }
#endif
  if (this->closing_apps_)
    this->apps_close_pass_();
}

void PackageManager::demand_(Package &pkg, uint8_t depth) {
  if (depth > 16)
    return;
  if (this->on_demand(pkg))
    pkg.demanded = true;
  each_depend(pkg.depends, [this, depth](const char *name) {
    Package *dep = this->find_(name);
    if (dep != nullptr)
      this->demand_(*dep, depth + 1);
    return true;
  });
}

bool PackageManager::app_open(const std::string &name) {
  Package *pkg = this->find_(name.c_str());
  if (pkg == nullptr || !this->on_demand(*pkg))
    return false;
  this->closing_apps_ = false;
  this->demand_(*pkg, 0);
  return this->load();
}

void PackageManager::apps_close() {
  this->closing_apps_ = true;
  this->apps_close_pass_();
}

void PackageManager::apps_close_pass_() {
  bool left = false;
  for (size_t i = 0; i < this->package_count_; i++) {
    Package &pkg = *this->packages_[i];
    if (!pkg.demanded)
      continue;
    if (!pkg.module.ok() && !pkg.code_loading) {
      pkg.demanded = false;
      continue;
    }
    left = true;
    if (!pkg.stopping && pkg.module.ok() && this->needed_by_(pkg) == nullptr)
      this->request_stop_(pkg, AfterStop::NONE);
  }
  this->closing_apps_ = left;
}

bool PackageManager::load() {
  if (!this->open_()) {
    if (!this->boot_settled_) {
      this->boot_settled_ = true;
      this->changed_();
    }
    return false;
  }
  const bool crash_check = !this->crash_checked_;
  this->crash_checked_ = true;
  if (crash_check && s_starting[0] == STARTING) {
    const uint32_t id = s_starting[1];
    mark_starting(nullptr);
    for (size_t i = 0; i < this->package_count_; i++) {
      Package &crashed = *this->packages_[i];
      if (crashed.store != (id >> 24) || crashed.slot != (id & 0xFFFFFF) || !crashed.used || !crashed.enabled)
        continue;
      ESP_LOGE(TAG, "%s crashed while starting: disabled", crashed.name);
      crashed.enabled = 0;
      this->write_entry_(crashed);
    }
  }
  for (uint8_t d = 0; d < DISK_MAX; d++) {
    FileStore *disk = this->disks_[d];
    if (disk == nullptr || disk->is_open() || disk->busy())
      continue;
    const uint8_t store = d + 1;
    const std::string path = disk->path();
    disk->open(path.c_str(), [this, store](bool ok) { this->disk_opened_(store, ok); });
  }
  if (!this->disks_waited_) {
    if (this->default_disk_pending_()) {
      this->changed_();
      return true;
    }
    this->disks_waited_ = true;
  }
  auto wanted = [this](const Package &p) {
    return p.used && p.enabled && !p.module.ok() && !p.stopping && !p.code_loading && !p.start_failed &&
           (!this->on_demand(p) || p.demanded) && this->store_open(p.store) && !safe_mode_active();
  };
  bool progress = true;
  while (progress) {
    progress = false;
    for (size_t i = 0; i < this->package_count_; i++) {
      Package &p = *this->packages_[i];
      if (wanted(p) && this->start_(p) && p.module.ok())
        progress = true;
    }
  }
  bool loading = false;
  for (size_t i = 0; i < this->package_count_; i++) {
    const Package &p = *this->packages_[i];
    loading = loading || p.code_loading;
    if (p.used && p.enabled && p.start_failed && this->is_required_(p.name, 0))
      this->enter_safe_mode_();
  }
  if (!loading && !this->boot_settled_) {
    if (this->running_ == 0) {
      this->boot_settled_ = true;
    } else {
      this->boot_settling_ = true;
    }
  }
  this->changed_();
  return true;
}

void PackageManager::changed_() {
  if (this->boot_settled_)
    App.release_boot_dump();
  this->on_change_.call();
}

uint8_t PackageManager::boot_progress() const {
  uint32_t total = 0;
  uint32_t up = 0;
  for (size_t i = 0; i < this->package_count_; i++) {
    const Package &pkg = *this->packages_[i];
    if (!pkg.used || !pkg.enabled || (this->on_demand(pkg) && !pkg.demanded))
      continue;
    total++;
    up += pkg.module.ok() || (pkg.recovery & FILE_BIT) != 0 ? 1 : 0;
  }
  return total == 0 ? 100 : static_cast<uint8_t>(up * 100 / total);
}

bool PackageManager::boot_complete() const {
  for (size_t i = 0; i < this->package_count_; i++) {
    const Package &pkg = *this->packages_[i];
    if (pkg.used && pkg.enabled && !pkg.module.ok() && (pkg.recovery & FILE_BIT) == 0 &&
        (!this->on_demand(pkg) || pkg.demanded))
      return false;
  }
  return this->boot_settled_;
}

void PackageManager::blob_load(const char *name, std::function<void(const uint8_t *, uint32_t)> &&done) {
  if (this->default_store_ == 0) {
    const StoreEntry *entry = this->store_.is_open() ? this->store_.find(name) : nullptr;
    if (entry == nullptr) {
      done(nullptr, 0);
      return;
    }
    done(this->store_.code_base() + entry->offset, entry->length);
    return;
  }
  FileStore *disk = this->default_store_ <= DISK_MAX ? this->disks_[this->default_store_ - 1] : nullptr;
  const StoreEntry *entry = disk != nullptr && disk->is_open() ? disk->find(name) : nullptr;
  if (entry == nullptr) {
    done(nullptr, 0);
    return;
  }
  const uint32_t length = entry->length;
  auto shared = std::make_shared<std::function<void(const uint8_t *, uint32_t)>>(std::move(done));
  if (!disk->code(*entry, [shared, length](uint8_t *code) {
        (*shared)(code, code != nullptr ? length : 0);
        if (code != nullptr)
          FileStore::free_code(code, length);
      }))
    (*shared)(nullptr, 0);
}

template<typename Store> static void blob_write(Store &store, uint32_t abi, const char *name, const uint8_t *data,
                                                uint32_t len, std::function<void(bool)> &&done) {
  uint32_t offset = 0;
  if (!store.allocate(len, offset)) {
    done(false);
    return;
  }
  auto shared = std::make_shared<std::function<void(bool)>>(std::move(done));
  std::function<void(bool)> written = [&store, abi, name, offset, len, shared](bool ok) {
    StoreEntry *entry = ok ? store.free_entry() : nullptr;
    if (entry == nullptr) {
      (*shared)(false);
      return;
    }
    StoreEntry *old = store.find(name);
    *entry = StoreEntry{};
    copy_field(entry->name, sizeof(entry->name), name);
    entry->abi = abi;
    entry->offset = offset;
    entry->size = len;
    entry->length = len;
    entry->used = 1;
    if (old != nullptr)
      *old = StoreEntry{};
    if constexpr (std::is_same_v<Store, FileStore>) {
      if (!store.commit([shared](bool committed) { (*shared)(committed); }))
        (*shared)(false);
    } else {
      store.commit([shared](bool committed) { (*shared)(committed); });
    }
  };
  if constexpr (std::is_same_v<Store, FileStore>) {
    if (!store.write(offset, 0, data, len, std::move(written)))
      (*shared)(false);
  } else {
    store.write(offset, 0, data, len, std::move(written));
  }
}

void PackageManager::blob_store(const char *name, const uint8_t *data, uint32_t len, std::function<void(bool)> &&done) {
  if (this->installing_ || !this->open_()) {
    done(false);
    return;
  }
  if (this->default_store_ == 0) {
    blob_write(this->store_, core_abi_id(), name, data, len, [this, name, done = std::move(done)](bool ok) {
      if (ok) {
        const StoreEntry *entry = this->store_.find(name);
        if (entry != nullptr)
          this->store_.sync_code(entry->offset, entry->length);
      }
      done(ok);
    });
    return;
  }
  FileStore *disk = this->default_store_ <= DISK_MAX ? this->disks_[this->default_store_ - 1] : nullptr;
  if (disk == nullptr || !disk->is_open()) {
    done(false);
    return;
  }
  blob_write(*disk, core_abi_id(), name, data, len, std::move(done));
}

bool PackageManager::set_enabled(const std::string &name, bool enabled) {
  Package *pkg = this->installed_or_refuse_(name);
  if (pkg == nullptr)
    return false;
  if (this->installing_ && std::strncmp(this->pending_name_, pkg->name, sizeof(StoreEntry::name)) == 0)
    return this->refuse_("%s is being installed", pkg->name);
  if (!enabled)
    return this->request_stop_(*pkg, AfterStop::DISABLE);
  pkg->start_failed = false;
  this->enable_with_depends_(*pkg, 0);
  if (!safe_mode_active())
    this->load();
  this->changed_();
  return true;
}

void PackageManager::enable_with_depends_(Package &pkg, uint8_t depth) {
  if (depth > DEPEND_DEPTH_MAX)
    return;
  if (!pkg.enabled) {
    pkg.enabled = 1;
    this->write_entry_(pkg);
  }
  each_group(pkg.depends, std::strlen(pkg.depends), [this, depth](const char *group, size_t len, bool) {
    Package *first = nullptr;
    bool any_on = false;
    each_alternative(group, len, [&](const char *alt) {
      Package *dep = this->find_(alt);
      if (dep == nullptr)
        return true;
      if (first == nullptr)
        first = dep;
      if (dep->enabled) {
        any_on = true;
        this->enable_with_depends_(*dep, depth + 1);
      }
      return true;
    });
    if (!any_on && first != nullptr)
      this->enable_with_depends_(*first, depth + 1);
    return true;
  });
}

bool PackageManager::set_download_folder(const std::string &folder) {
  this->last_error_[0] = '\0';
  if (!folder.empty() && (folder[0] != '/' || folder.size() > FOLDER_MAX || folder.back() == '/'))
    return this->refuse_("'%s' is no download folder (an absolute path without a trailing '/', at most %u characters)",
                         folder.c_str(), static_cast<unsigned>(FOLDER_MAX));
  const bool same = folder.empty() ? this->download_folder_ == nullptr
                                   : this->download_folder_ != nullptr && folder == this->download_folder_;
  if (!folder.empty() && this->download_folder_ == nullptr) {
    this->download_folder_ = RAMAllocator<char>(RAMAllocator<char>::ALLOC_EXTERNAL).allocate(FOLDER_MAX + 1);
    if (this->download_folder_ == nullptr)
      return this->refuse_("No PSRAM for the download folder");
  }
  if (folder.empty() && this->download_folder_ != nullptr) {
    RAMAllocator<char>(RAMAllocator<char>::ALLOC_EXTERNAL).deallocate(this->download_folder_, FOLDER_MAX + 1);
    this->download_folder_ = nullptr;
  }
  if (this->download_folder_ != nullptr)
    copy_field(this->download_folder_, FOLDER_MAX + 1, folder.c_str());
  if (same)
    return true;
  SavedFolder saved{};
  copy_field(saved.path, sizeof(saved.path), folder.c_str());
  this->folder_pref_.save(&saved);
  ESP_LOGI(TAG, "Download folder: %s", this->download_folder() != nullptr ? this->download_folder() : "none");
  this->changed_();
  return true;
}

static constexpr uint8_t META_TITLE = 1;
static constexpr uint8_t META_ICON = 2;
static constexpr uint8_t META_SECTION = 4;
static constexpr uint8_t META_ALL = META_TITLE | META_ICON | META_SECTION;

struct PackageMetaRead {
  char name[sizeof(StoreEntry::name)];
  char ns[16];
  char title[64];
  char section[16];
  char icon[8];
  storage::KvRead items[3];
};

void PackageManager::meta_fetch_() {
#if defined(USE_ESP32_PREFERENCES_STORAGE) && defined(USE_STORAGE_WORKER)
  if (this->meta_read_ != nullptr || this->packages_ == nullptr || storage::global_storage_worker == nullptr)
    return;
  Package *next = nullptr;
  for (size_t i = 0; i < this->package_count_ && next == nullptr; i++) {
    Package *p = this->packages_[i];
    if (p != nullptr && (p->meta_known & META_ALL) != META_ALL)
      next = p;
  }
  if (next == nullptr)
    return;
  RAMAllocator<PackageMetaRead> allocator(RAMAllocator<PackageMetaRead>::ALLOC_EXTERNAL);
  PackageMetaRead *m = allocator.allocate(1);
  if (m == nullptr)
    return;
  new (m) PackageMetaRead{};
  copy_field(m->name, sizeof(m->name), next->name);
  name_namespace(next->name, m->ns, sizeof(m->ns));
  m->items[0] = storage::KvRead{TITLE_KEY, m->title, sizeof(m->title), 0};
  m->items[1] = storage::KvRead{SECTION_KEY, m->section, sizeof(m->section), 0};
  m->items[2] = storage::KvRead{ICON_KEY, m->icon, sizeof(m->icon), 0};
  this->meta_read_ = m;
  if (storage::global_storage_worker->async_kv_read(preferences::settings_store(), m->ns, m->items, 3,
                                                    [this](StorageError err) { this->meta_done_(err); }) !=
      StorageError::STORAGE_ERROR_OK) {
    this->meta_read_ = nullptr;
    allocator.deallocate(m, 1);
  }
#endif
}

void PackageManager::meta_done_(StorageError err) {
  PackageMetaRead *m = this->meta_read_;
  this->meta_read_ = nullptr;
  if (m == nullptr)
    return;
  for (size_t i = 0; this->packages_ != nullptr && i < this->package_count_; i++) {
    Package *p = this->packages_[i];
    if (p == nullptr || std::strcmp(p->name, m->name) != 0)
      continue;
    const bool ok = err == StorageError::STORAGE_ERROR_OK;
    if ((p->meta_known & META_TITLE) == 0 && ok && m->items[0].len > 0)
      copy_field(p->title_cache, sizeof(p->title_cache), m->title);
    if ((p->meta_known & META_SECTION) == 0)
      copy_field(p->section_cache, sizeof(p->section_cache), ok && m->items[1].len > 0 ? m->section : "Apps");
    if ((p->meta_known & META_ICON) == 0 && ok && m->items[2].len > 0)
      copy_field(p->icon_cache, sizeof(p->icon_cache), m->icon);
    p->meta_known = META_ALL;
    break;
  }
  RAMAllocator<PackageMetaRead>(RAMAllocator<PackageMetaRead>::ALLOC_EXTERNAL).deallocate(m, 1);
  this->meta_fetch_();
  if (this->meta_read_ == nullptr)
    this->changed_();
}

std::string PackageManager::title(const Package &pkg) {
#if defined(USE_ESP32_PREFERENCES_STORAGE) && defined(USE_STORAGE_WORKER)
  if ((pkg.meta_known & META_TITLE) == 0)
    this->meta_fetch_();
#else
  if (pkg.title_cache[0] == '\0' && (pkg.meta_known & META_TITLE) == 0) {
    storage::RamBuffer data;
    size_t size = 0;
    if (this->files_read_(pkg, TITLE_KEY, data, &size) && size > 0) {
      std::string stored(reinterpret_cast<const char *>(data.get()), size);
      copy_field(const_cast<Package &>(pkg).title_cache, sizeof(pkg.title_cache), stored.c_str());
    }
    const_cast<Package &>(pkg).meta_known |= META_TITLE;
  }
#endif
  if (pkg.title_cache[0] != '\0')
    return pkg.title_cache;
  std::string text = pkg.name;
  for (char &c : text)
    c = c == '_' ? ' ' : c;
  if (!text.empty())
    text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
  return text;
}

std::string PackageManager::section(const Package &pkg) {
  if (pkg.section_cache[0] != '\0')
    return pkg.section_cache;
#if defined(USE_ESP32_PREFERENCES_STORAGE) && defined(USE_STORAGE_WORKER)
  if ((pkg.meta_known & META_SECTION) == 0)
    this->meta_fetch_();
  return "Apps";
#else
  storage::RamBuffer data;
  size_t size = 0;
  std::string found = "Apps";
  if (this->files_read_(pkg, SECTION_KEY, data, &size) && size > 0)
    found.assign(reinterpret_cast<const char *>(data.get()), size);
  copy_field(const_cast<Package &>(pkg).section_cache, sizeof(pkg.section_cache), found.c_str());
  return found;
#endif
}

std::string PackageManager::icon(const Package &pkg) {
  if (pkg.icon_cache[0] != '\0' || (pkg.meta_known & META_ICON) != 0)
    return pkg.icon_cache;
#if defined(USE_ESP32_PREFERENCES_STORAGE) && defined(USE_STORAGE_WORKER)
  this->meta_fetch_();
  return pkg.icon_cache;
#else
  storage::RamBuffer data;
  size_t size = 0;
  std::string found;
  if (this->files_read_(pkg, ICON_KEY, data, &size) && size > 0)
    found.assign(reinterpret_cast<const char *>(data.get()), size);
  copy_field(const_cast<Package &>(pkg).icon_cache, sizeof(pkg.icon_cache), found.c_str());
  const_cast<Package &>(pkg).meta_known |= META_ICON;
  return found;
#endif
}

bool PackageManager::set_install_dir(const std::string &dir) {
  this->last_error_[0] = '\0';
  if (!dir.empty() && (dir[0] != '/' || dir.size() > FOLDER_MAX || dir.back() == '/'))
    return this->refuse_("'%s' is no install folder (an absolute path without a trailing '/', at most %u characters)",
                         dir.c_str(), static_cast<unsigned>(FOLDER_MAX));
  RAMAllocator<char> chars(RAMAllocator<char>::ALLOC_EXTERNAL);
  if (dir.empty()) {
    if (this->install_dir_ != nullptr)
      chars.deallocate(this->install_dir_, FOLDER_MAX + 1);
    this->install_dir_ = nullptr;
    return true;
  }
  if (this->install_dir_ == nullptr)
    this->install_dir_ = chars.allocate(FOLDER_MAX + 1);
  if (this->install_dir_ == nullptr)
    return this->refuse_("No PSRAM for the install folder");
  copy_field(this->install_dir_, FOLDER_MAX + 1, dir.c_str());
  return true;
}

bool PackageManager::installed_file(const char *name, const char *file, char *out, size_t len) {
  if (!this->open_())
    return false;
  const Package *pkg = this->find_(name);
  if (pkg == nullptr || !(pkg->recovery & FILE_BIT))
    return false;
  storage::RamBuffer dir;
  size_t size = 0;
  if (!this->files_read_(*pkg, DIR_KEY, dir, &size) || size == 0)
    return false;
  const int n = snprintf(out, len, "%.*s/%s", static_cast<int>(size), reinterpret_cast<const char *>(dir.get()), file);
  return n > 0 && static_cast<size_t>(n) < len;
}

struct SavedDisks {
  char paths[DISK_MAX][64];
  uint8_t default_store;
};

void PackageManager::disks_load_() {
  this->disks_pref_ = global_preferences->make_preference<SavedDisks>(fnv1_hash("package_manager.disks"), true);
  SavedDisks saved{};
  if (!this->disks_pref_.load(&saved))
    return;
  for (uint8_t d = 0; d < DISK_MAX; d++) {
    saved.paths[d][sizeof(saved.paths[d]) - 1] = '\0';
    if (saved.paths[d][0] != '/')
      continue;
    void *mem = RAMAllocator<FileStore>(RAMAllocator<FileStore>::ALLOC_EXTERNAL).allocate(1);
    if (mem == nullptr)
      continue;
    this->disks_[d] = new (mem) FileStore();
    const uint8_t store = d + 1;
    const std::string path = saved.paths[d];
    if (!this->disks_[d]->open(path.c_str(), [this, store](bool ok) { this->disk_opened_(store, ok); }))
      ESP_LOGI(TAG, "Package disk %s not available", path.c_str());
  }
  this->default_store_ = saved.default_store <= DISK_MAX ? saved.default_store : 0;
  if (this->default_store_ != 0 && this->disks_[this->default_store_ - 1] == nullptr)
    this->default_store_ = 0;
  if (this->default_store_ != 0)
    this->default_wait_arm_();
  if (storage::global_storage_registry != nullptr) {
    storage::global_storage_registry->add_on_scans_done_callback([this]() {
      if (this->default_store_ == 0)
        return;
      this->disks_waited_ = true;
      this->load();
      this->default_store_check_();
    });
    storage::global_storage_registry->add_on_registered_callback(
        [this](storage::Storage *s) { this->storage_changed_(s, true); });
    storage::global_storage_registry->add_on_quiesce_callback(
        [this](storage::Storage *s) { this->storage_changed_(s, false); });
  }
}

void PackageManager::disks_save_() {
  SavedDisks saved{};
  for (uint8_t d = 0; d < DISK_MAX; d++) {
    if (this->disks_[d] != nullptr)
      copy_field(saved.paths[d], sizeof(saved.paths[d]), this->disks_[d]->path());
  }
  saved.default_store = this->default_store_;
  this->disks_pref_.save(&saved);
}

void PackageManager::default_wait_arm_() {
  this->set_timeout(DEFAULT_STORE_WAIT_ID, DEFAULT_STORE_WAIT_MS, [this]() {
    if (storage::global_storage_registry != nullptr && !storage::global_storage_registry->removable_scans_done())
      return;
    this->disks_waited_ = true;
    this->load();
    this->default_store_check_();
  });
}

void PackageManager::enter_safe_mode_() {
#ifdef USE_SAFE_MODE_SPLIT
  if (safe_mode::global_safe_mode_component != nullptr && !safe_mode_active())
    safe_mode::global_safe_mode_component->switch_to_safe_mode();
#endif
}

bool PackageManager::is_required_(const char *name, uint8_t depth) {
  if (!each_depend(this->required_, [name](const char *required) { return std::strncmp(required, name, sizeof(StoreEntry::name)) != 0; }))
    return true;
  if (depth > DEPEND_DEPTH_MAX)
    return false;
  for (size_t i = 0; i < this->package_count_; i++) {
    const Package &other = *this->packages_[i];
    if (!other.used || each_group(other.depends, std::strlen(other.depends), [name](const char *group, size_t len, bool soft) {
          return soft || len != std::strlen(name) || std::memcmp(group, name, len) != 0;
        }))
      continue;
    if (this->is_required_(other.name, depth + 1))
      return true;
  }
  return false;
}

void PackageManager::disk_opened_(uint8_t store, bool ok) {
  if (!ok && store == this->default_store_ && store != 0) {
    this->cancel_timeout(DEFAULT_STORE_WAIT_ID);
    if (!this->disks_waited_) {
      this->disks_waited_ = true;
      this->load();
    }
    this->default_store_check_();
    return;
  }
  if (!ok || this->packages_ == nullptr || store == 0 || store > DISK_MAX || this->disks_[store - 1] == nullptr)
    return;
  FileStore *disk = this->disks_[store - 1];
  if (clean_other_firmware(disk->index(), this) > 0)
    disk->commit([](bool) {});
  for (uint32_t s = 0; s < disk->index().entries.count; s++) {
    if (disk->index().entries[s].used && disk->index().entries[s].name[0] == '.')
      continue;
    Package *pkg = this->disk_package_(store, s, disk->index().entries[s].name);
    if (pkg == nullptr) {
      this->refuse_("No PSRAM for the package table");
      break;
    }
    if (pkg->module.ok() || pkg->stopping || pkg->code_loading)
      continue;
    static_cast<StoreEntry &>(*pkg) = disk->index().entries[s];
    this->record_update_(*pkg);
  }
  for (size_t i = 0; i < this->package_count_; i++) {
    Package &pkg = *this->packages_[i];
    if (pkg.store != store || pkg.slot != SLOT_UNPLACED || !pkg.used)
      continue;
    this->record_remove_(pkg.name);
    static_cast<StoreEntry &>(pkg) = StoreEntry{};
  }
  this->changed_();
  this->load();
}

void PackageManager::disk_lost_(uint8_t store) {
  if (store == 0 || store > DISK_MAX || this->disks_[store - 1] == nullptr)
    return;
  ESP_LOGI(TAG, "Package disk %s removed", this->disks_[store - 1]->path());
  this->disks_[store - 1]->close();
  if (this->packages_ == nullptr)
    return;
  for (size_t i = 0; i < this->package_count_; i++) {
    Package &pkg = *this->packages_[i];
    if (pkg.store == store && pkg.module.ok() && !pkg.stopping)
      this->request_stop_(pkg, AfterStop::NONE);
  }
  this->changed_();
  if (store == this->default_store_)
    this->default_store_check_();
}

void PackageManager::storage_changed_(storage::Storage *storage, bool registered) {
  if (registered && !this->disks_waited_ && this->default_store_ != 0 && storage->removable_media())
    this->default_wait_arm_();
  for (uint8_t d = 0; d < DISK_MAX; d++) {
    FileStore *disk = this->disks_[d];
    if (disk == nullptr)
      continue;
    const char *rel = nullptr;
    storage::PathStorage *ps = storage::global_storage_registry->resolve_path(disk->path(), &rel);
    if (registered && !disk->is_open() && !disk->busy() && ps == storage) {
      const uint8_t store = d + 1;
      const std::string path = disk->path();
      disk->open(path.c_str(), [this, store](bool ok) { this->disk_opened_(store, ok); });
    } else if (!registered && disk->is_open() && ps == storage) {
      const uint8_t store = d + 1;
      this->defer([this, store]() { this->disk_lost_(store); });
    }
  }
}

bool PackageManager::disk_add(const std::string &path) {
  this->last_error_[0] = '\0';
  if (path.empty() || path[0] != '/' || path.size() >= 64)
    return this->refuse_("'%s' is no package disk path", path.c_str());
  int free_slot = -1;
  for (uint8_t d = 0; d < DISK_MAX; d++) {
    if (this->disks_[d] != nullptr && path == this->disks_[d]->path())
      return this->refuse_("%s is a package disk already", path.c_str());
    if (this->disks_[d] == nullptr && free_slot < 0)
      free_slot = d;
  }
  if (free_slot < 0)
    return this->refuse_("%u package disks at most", static_cast<unsigned>(DISK_MAX));
  void *mem = RAMAllocator<FileStore>(RAMAllocator<FileStore>::ALLOC_EXTERNAL).allocate(1);
  if (mem == nullptr)
    return this->refuse_("No PSRAM for a package disk");
  FileStore *disk = new (mem) FileStore();
  const uint8_t store = static_cast<uint8_t>(free_slot + 1);
  if (!disk->open(path.c_str(), [this, store](bool ok) {
        if (!ok)
          this->refuse_("%s: not a package disk or not readable", this->store_path(store));
        this->disk_opened_(store, ok);
        this->changed_();
      })) {
    disk->~FileStore();
    RAMAllocator<FileStore>(RAMAllocator<FileStore>::ALLOC_EXTERNAL).deallocate(disk, 1);
    return this->refuse_("%s: no storage for this path", path.c_str());
  }
  this->disks_[free_slot] = disk;
  this->disks_save_();
  return true;
}

bool PackageManager::disk_create(const std::string &path, uint32_t size_mb) {
  this->last_error_[0] = '\0';
  if (path.empty() || path[0] != '/' || path.size() >= 64)
    return this->refuse_("'%s' is no package disk path", path.c_str());
  if (size_mb < 1 || size_mb > UINT32_MAX / (1024 * 1024))
    return this->refuse_("A package disk has 1 to %u MB", static_cast<unsigned>(UINT32_MAX / (1024 * 1024)));
  int free_slot = -1;
  for (uint8_t d = 0; d < DISK_MAX; d++) {
    if (this->disks_[d] != nullptr && path == this->disks_[d]->path())
      return this->refuse_("%s is a package disk already", path.c_str());
    if (this->disks_[d] == nullptr && free_slot < 0)
      free_slot = d;
  }
  if (free_slot < 0)
    return this->refuse_("%u package disks at most", static_cast<unsigned>(DISK_MAX));
  void *mem = RAMAllocator<FileStore>(RAMAllocator<FileStore>::ALLOC_EXTERNAL).allocate(1);
  if (mem == nullptr)
    return this->refuse_("No PSRAM for a package disk");
  FileStore *disk = new (mem) FileStore();
  const uint8_t store = static_cast<uint8_t>(free_slot + 1);
  if (!disk->create(path.c_str(), size_mb * 1024 * 1024, [this, store](bool ok) {
        if (!ok)
          this->refuse_("%s: package disk not created", this->store_path(store));
        this->disk_opened_(store, ok);
        this->changed_();
      })) {
    disk->~FileStore();
    RAMAllocator<FileStore>(RAMAllocator<FileStore>::ALLOC_EXTERNAL).deallocate(disk, 1);
    return this->refuse_("%s: no storage for this path", path.c_str());
  }
  this->disks_[free_slot] = disk;
  this->disks_save_();
  return true;
}

bool PackageManager::disk_forget(const std::string &path) {
  this->last_error_[0] = '\0';
  for (uint8_t d = 0; d < DISK_MAX; d++) {
    FileStore *disk = this->disks_[d];
    if (disk == nullptr || path != disk->path())
      continue;
    if (disk->busy())
      return this->refuse_("%s: busy", path.c_str());
    if (this->packages_ != nullptr) {
      for (size_t i = 0; i < this->package_count_; i++) {
        const Package &pkg = *this->packages_[i];
        if (pkg.store == d + 1 && (pkg.module.ok() || pkg.stopping || pkg.code_loading))
          return this->refuse_("%s: stop its packages first (%s)", path.c_str(), pkg.name);
      }
      for (size_t i = 0; i < this->package_count_; i++) {
        Package &pkg = *this->packages_[i];
        if (pkg.store != d + 1)
          continue;
        if (pkg.used)
          this->record_remove_(pkg.name);
        FileStore::free_code(pkg.code, pkg.length);
        pkg.code = nullptr;
        static_cast<StoreEntry &>(pkg) = StoreEntry{};
      }
    }
    disk->close();
    disk->~FileStore();
    RAMAllocator<FileStore>(RAMAllocator<FileStore>::ALLOC_EXTERNAL).deallocate(disk, 1);
    this->disks_[d] = nullptr;
    if (this->default_store_ == d + 1)
      this->default_store_ = 0;
    this->disks_save_();
    ESP_LOGI(TAG, "Package disk %s forgotten (the file stays)", path.c_str());
    this->changed_();
    return true;
  }
  return this->refuse_("%s is no package disk", path.c_str());
}

bool PackageManager::store_space(uint8_t store, uint32_t &free_bytes, uint32_t &total_bytes) {
  const uint8_t target = store == 0xFF ? this->default_store_ : store;
  if (!this->open_() || !this->store_open(target))
    return false;
  total_bytes = target == 0 ? this->store_.size() : this->disks_[target - 1]->size();
  uint64_t used = FIRST_REGION_SECTOR * STORE_SECTOR;
  for (size_t i = 0; i < this->package_count_; i++) {
    const Package &pkg = *this->packages_[i];
    if (pkg.used && pkg.store == target)
      used += static_cast<uint64_t>((pkg.size + STORE_SECTOR - 1) / STORE_SECTOR) * STORE_SECTOR;
  }
  free_bytes = used >= total_bytes ? 0 : static_cast<uint32_t>(total_bytes - used);
  return true;
}

bool PackageManager::reset_manager() {
  this->last_error_[0] = '\0';
  if (!safe_mode_active())
    return this->refuse_("Only in safe mode");
  if (this->installing_)
    return this->refuse_("An install is running");
  for (uint8_t d = 0; d < DISK_MAX; d++) {
    if (this->disks_[d] == nullptr)
      continue;
    const std::string path = this->disks_[d]->path();
    if (!this->disk_forget(path))
      return false;
  }
  this->default_store_ = 0;
  this->disks_waited_ = false;
  this->disks_save_();
  this->set_download_folder("");
  this->set_install_dir("");
  if (this->packages_ != nullptr) {
    for (size_t i = 0; i < this->package_count_; i++)
      this->packages_[i]->start_failed = false;
  }
  ESP_LOGI(TAG, "Package manager reset");
  this->changed_();
  return true;
}

bool PackageManager::format_internal() {
  this->last_error_[0] = '\0';
  if (!safe_mode_active())
    return this->refuse_("Only in safe mode");
  if (this->installing_)
    return this->refuse_("An install is running");
  if (this->packages_ != nullptr) {
    for (size_t i = 0; i < this->package_count_; i++) {
      const Package &pkg = *this->packages_[i];
      if (pkg.store == 0 && (pkg.module.ok() || pkg.stopping || pkg.code_loading))
        return this->refuse_("Stop %s first", pkg.name);
    }
  }
  this->installing_ = true;
  this->formatting_ = true;
  this->changed_();
  this->store_.format([this](bool ok) {
    this->installing_ = false;
    this->formatting_ = false;
    if (!ok) {
      this->refuse_("Formatting the package partition failed");
      this->changed_();
      return;
    }
    if (this->packages_ != nullptr) {
      for (size_t i = 0; i < this->package_count_; i++) {
        Package &pkg = *this->packages_[i];
        if (pkg.store == 0)
          static_cast<StoreEntry &>(pkg) = StoreEntry{};
      }
    }
    ESP_LOGI(TAG, "Package partition formatted");
    this->changed_();
  });
  return true;
}

bool PackageManager::set_default_store(uint8_t store) {
  this->last_error_[0] = '\0';
  if (store > DISK_MAX || (store > 0 && this->disks_[store - 1] == nullptr))
    return this->refuse_("No package store %u", static_cast<unsigned>(store));
  this->default_store_ = store;
  this->disks_save_();
  ESP_LOGI(TAG, "Packages install to %s by default", this->store_path(store));
  this->changed_();
  return true;
}

void PackageManager::hold_start(const std::string &name) { copy_field(this->held_name_, sizeof(this->held_name_), name.c_str()); }

bool PackageManager::set_recovery(const std::string &name, bool recovery) {
  Package *pkg = this->installed_or_refuse_(name);
  if (pkg == nullptr)
    return false;
  pkg->recovery = static_cast<uint8_t>((pkg->recovery & ~RECOVERY_BIT) | (recovery ? RECOVERY_BIT : 0));
  if (!this->write_entry_(*pkg))
    return false;
  this->changed_();
  return true;
}

bool PackageManager::set_hold(const std::string &name, bool hold) {
  Package *pkg = this->installed_or_refuse_(name);
  if (pkg == nullptr)
    return false;
  pkg->recovery = static_cast<uint8_t>((pkg->recovery & ~HOLD_BIT) | (hold ? HOLD_BIT : 0));
  if (!this->write_entry_(*pkg))
    return false;
  this->changed_();
  return true;
}

uint32_t PackageManager::firmware_id() const { return core_abi_id(); }

bool PackageManager::remove(const std::string &name) {
  Package *pkg = this->installed_or_refuse_(name);
  if (pkg == nullptr)
    return false;
  if (this->installing_ && std::strncmp(this->pending_name_, pkg->name, sizeof(StoreEntry::name)) == 0)
    return this->refuse_("%s is being installed", pkg->name);
  return this->request_stop_(*pkg, AfterStop::REMOVE);
}

bool PackageManager::install(const std::string &source, const std::string &name, const std::string &version,
                             uint32_t abi, SettingsTarget settings, const std::string &target) {
#ifdef USE_PACKAGE_MANAGER_HTTP
  if (this->queue_count_ > 0) {
    this->last_error_[0] = '\0';
    return this->refuse_("%s: not installed, %s is still being installed", name.c_str(), this->pending_name_);
  }
#endif
  return this->install_(source, name, version, abi, settings, target, nullptr);
}

bool PackageManager::install_(const std::string &source, const std::string &name, const std::string &version,
                              uint32_t abi, SettingsTarget settings, const std::string &target, const uint8_t *sha256) {
  this->last_error_[0] = '\0';
  if (this->installing_)
    return this->refuse_("%s: not installed, %s is still being installed", name.c_str(), this->pending_name_);
#ifdef USE_PACKAGE_MANAGER_HTTP
  if (this->refreshing_)
    return this->refuse_("%s: not installed, the repositories are being refreshed", name.c_str());
#endif
  if (name.empty() || name.size() >= sizeof(StoreEntry::name) || name.find_first_of("/\t\r\n") != std::string::npos)
    return this->refuse_("Install refused: invalid package name '%s'", name.c_str());
  if (version.size() >= sizeof(StoreEntry::version))
    return this->refuse_("%s: install refused, version '%s' too long", name.c_str(), version.c_str());
  if (!target.empty() && target[0] != '/')
    return this->refuse_("%s: install refused, target '%s' is not an absolute path", name.c_str(), target.c_str());
  if (source.empty())
    return this->refuse_("%s: install refused, no source", name.c_str());
  if (!this->open_())
    return false;
  char canonical[sizeof(StoreEntry::name)];
  copy_field(canonical, sizeof(canonical), name.c_str());
  for (char *c = canonical; *c != '\0'; c++)
    *c = *c == '-' ? '_' : *c;
  const Package *held = this->find_(canonical);
  if (held != nullptr && (held->recovery & HOLD_BIT))
    return this->refuse_("%s is held, not installed again", name.c_str());
  copy_field(this->pending_name_, sizeof(this->pending_name_), canonical);
  copy_field(this->pending_version_, sizeof(this->pending_version_), version.c_str());
  this->pending_abi_ = abi != 0 ? abi : core_abi_id();
  this->pending_settings_ = settings;
  if (source.rfind("http://", 0) == 0 || source.rfind("https://", 0) == 0) {
#ifdef USE_PACKAGE_MANAGER_HTTP
    const char *dir = target.empty() ? this->download_folder() : target.c_str();
    if (dir == nullptr)
      return this->refuse_("%s: no directory for the download", name.c_str());
    char file[sizeof(StoreEntry::name) + 4];
    snprintf(file, sizeof(file), "%s.ipk", name.c_str());
    char rel[REL_LEN];
    storage::PathStorage *dst = this->storage_at_(dir, rel, sizeof(rel), file);
    int n = snprintf(this->pending_file_, sizeof(this->pending_file_), "%s/%s", dir, file);
    if (dst == nullptr || n <= 0 || static_cast<size_t>(n) >= sizeof(this->pending_file_))
      return this->refuse_("%s: install refused, no storage for %s/%s", name.c_str(), dir, file);
    StorageError err = this->download_(source, dst, rel, sha256);
    if (err != StorageError::STORAGE_ERROR_OK)
      return this->refuse_("%s: download not started: %s", name.c_str(), storage::error_to_string(err));
    this->installing_ = true;
    this->changed_();
    return true;
#else
    return this->refuse_("%s: no http_request for a URL source", name.c_str());
#endif
  }
  if (source.size() >= sizeof(this->pending_file_))
    return this->refuse_("%s: install refused, source path too long", name.c_str());
  copy_field(this->pending_file_, sizeof(this->pending_file_), source.c_str());
  this->installing_ = true;
  this->changed_();
  this->defer([this]() { this->installed_(StorageError::STORAGE_ERROR_OK); });
  return true;
}

#ifdef USE_PACKAGE_MANAGER_HTTP
StorageError PackageManager::download_(const std::string &url, storage::PathStorage *dst, const char *rel,
                                       const uint8_t *sha256) {
  this->container_ = this->http_->get(url);
  if (this->container_ == nullptr || this->container_->status_code != 200) {
    if (this->container_ != nullptr) {
      ESP_LOGE(TAG, "Download HTTP %d", this->container_->status_code);
      this->container_->end();
      this->container_.reset();
    }
    return StorageError::STORAGE_ERROR_NOT_FOUND;
  }
  void *mem = RAMAllocator<PackageDownload>(RAMAllocator<PackageDownload>::ALLOC_EXTERNAL).allocate(1);
  if (mem != nullptr) {
    this->dl_ = new (mem) PackageDownload();
    if (sha256 != nullptr) {
      std::memcpy(this->dl_->expected, sha256, sizeof(this->dl_->expected));
      this->dl_->check = true;
      this->dl_->sha.init();
    }
  } else {
    ESP_LOGE(TAG, "No PSRAM for the %u B download chunk", static_cast<unsigned>(sizeof(PackageDownload)));
  }
  StorageError err = this->dl_ == nullptr ? StorageError::STORAGE_ERROR_NO_SPACE
                                             : storage::global_storage_worker->begin_write(
                                                   dst, rel, &this->stream_, [this](StorageError e) {
                                                     if (e != StorageError::STORAGE_ERROR_OK) {
                                                       this->stream_ = storage::StreamHandle{};
                                                       this->download_done_(e);
                                                       return;
                                                     }
                                                     this->last_data_time_ = millis();
                                                     this->defer([this]() { this->read_download_(); });
                                                   });
  if (err != StorageError::STORAGE_ERROR_OK) {
    if (this->dl_ != nullptr) {
      this->dl_->~PackageDownload();
      RAMAllocator<PackageDownload>(RAMAllocator<PackageDownload>::ALLOC_EXTERNAL).deallocate(this->dl_, 1);
    }
    this->dl_ = nullptr;
    this->container_->end();
    this->container_.reset();
  }
  return err;
}

void PackageManager::read_download_() {
  if (this->cancel_) {
    this->download_done_(StorageError::STORAGE_ERROR_NOT_READY);
    return;
  }
  size_t want = sizeof(this->dl_->chunk);
  if (this->container_->content_length > 0) {
    const size_t left = this->container_->content_length - this->container_->get_bytes_read();
    if (left == 0) {
      this->download_done_(StorageError::STORAGE_ERROR_OK);
      return;
    }
    want = std::min<size_t>(want, left);
  }
  const int n = this->container_->read(this->dl_->chunk, want);
  const auto result = http_request::http_read_loop_result(n, this->last_data_time_, this->http_->get_timeout(),
                                                          this->container_->is_read_complete());
  if (result == http_request::HttpReadLoopResult::RETRY) {
    this->defer([this]() { this->read_download_(); });
    return;
  }
  if (result == http_request::HttpReadLoopResult::COMPLETE) {
    this->download_done_(StorageError::STORAGE_ERROR_OK);
    return;
  }
  if (result != http_request::HttpReadLoopResult::DATA) {
    this->download_done_(result == http_request::HttpReadLoopResult::TIMEOUT ? StorageError::STORAGE_ERROR_TIMEOUT
                                                                             : StorageError::STORAGE_ERROR_READ_ERROR);
    return;
  }
  if (this->dl_->check)
    this->dl_->sha.add(this->dl_->chunk, static_cast<size_t>(n));
  const int percent = this->download_progress();
  if (percent >= 0 && percent != this->progress_shown_) {
    this->progress_shown_ = static_cast<int8_t>(percent);
    this->on_progress_.call(percent);
  }
  StorageError err = storage::global_storage_worker->write_chunk(
      this->stream_, this->dl_->chunk, static_cast<size_t>(n), [this](StorageError e) {
        if (e != StorageError::STORAGE_ERROR_OK) {
          this->download_done_(e);
          return;
        }
        this->defer([this]() { this->read_download_(); });
      });
  if (err != StorageError::STORAGE_ERROR_OK)
    this->download_done_(err);
}

void PackageManager::download_done_(StorageError err) {
  if (this->container_ != nullptr) {
    this->container_->end();
    this->container_.reset();
  }
  const char *why = nullptr;
  this->progress_shown_ = -1;
  if (this->cancel_) {
    why = "cancelled";
    err = StorageError::STORAGE_ERROR_NOT_READY;
    this->cancel_ = false;
  }
  if (this->dl_ != nullptr) {
    if (err == StorageError::STORAGE_ERROR_OK && this->dl_->check) {
      this->dl_->sha.calculate();
      if (!this->dl_->sha.equals_bytes(this->dl_->expected)) {
        why = "checksum differs from the repository index";
        err = StorageError::STORAGE_ERROR_READ_ERROR;
      }
    }
    this->dl_->~PackageDownload();
    RAMAllocator<PackageDownload>(RAMAllocator<PackageDownload>::ALLOC_EXTERNAL).deallocate(this->dl_, 1);
    this->dl_ = nullptr;
  }
  if (this->stream_.generation == 0) {
    this->installed_(err, why);
    return;
  }
  StorageError closed = storage::global_storage_worker->end_write(this->stream_, [this, err, why](StorageError e) {
    this->installed_(err != StorageError::STORAGE_ERROR_OK ? err : e, why);
  });
  this->stream_ = storage::StreamHandle{};
  if (closed != StorageError::STORAGE_ERROR_OK)
    this->installed_(err != StorageError::STORAGE_ERROR_OK ? err : closed, why);
}
#endif

void PackageManager::installed_(StorageError err, const char *why) {
#ifdef USE_PACKAGE_MANAGER_HTTP
  if (this->download_only_) {
    this->download_only_ = false;
    this->installing_ = false;
    if (err != StorageError::STORAGE_ERROR_OK) {
      snprintf(this->last_error_, sizeof(this->last_error_), "%s: download failed: %s", this->pending_name_,
               why != nullptr ? why : storage::error_to_string(err));
      ESP_LOGW(TAG, "%s", this->last_error_);
    } else {
      ESP_LOGI(TAG, "%s saved to %s", this->pending_name_, this->pending_file_);
    }
    this->changed_();
    return;
  }
#endif
  const char *rel = nullptr;
  storage::PathStorage *ps = err == StorageError::STORAGE_ERROR_OK
                                 ? storage::global_storage_registry->resolve_path(this->pending_file_, &rel)
                                 : nullptr;
  if (ps == nullptr || rel == nullptr) {
    if (why == nullptr && err == StorageError::STORAGE_ERROR_OK)
      why = "package file not readable";
    this->unpack_finish_(err != StorageError::STORAGE_ERROR_OK ? err : StorageError::STORAGE_ERROR_NOT_FOUND, why);
    return;
  }
  this->unpack_start_(ps, rel);
}

void PackageManager::unpack_start_(storage::PathStorage *ps, const char *rel) {
  void *mem = RAMAllocator<PackageUnpack>(RAMAllocator<PackageUnpack>::ALLOC_EXTERNAL).allocate(1);
  if (mem != nullptr)
    this->up_ = new (mem) PackageUnpack();
  if (this->up_ == nullptr || !this->up_->ipk.begin()) {
    this->unpack_finish_(StorageError::STORAGE_ERROR_NO_SPACE, "no PSRAM to unpack");
    return;
  }
  if (!this->unpack_worker_.create(PackageManager::unpack_run_, "pkg_unpack", 8192, this, 1, true, xPortGetCoreID())) {
    this->unpack_finish_(StorageError::STORAGE_ERROR_NO_SPACE, "no memory for the unpack task");
    return;
  }
  StoreEntry &entry = this->up_->entry;
  copy_field(entry.name, sizeof(entry.name), this->pending_name_);
  copy_field(entry.version, sizeof(entry.version), this->pending_version_);
  entry.abi = this->pending_abi_;
  entry.settings = this->pending_settings_;
  entry.used = 1;
  entry.enabled = 1;
  StorageError err = storage::global_storage_worker->begin_read(ps, rel, &this->up_->in_stream, [this](StorageError e) {
    if (e != StorageError::STORAGE_ERROR_OK) {
      this->up_->in_stream = storage::StreamHandle{};
      this->unpack_finish_(e, "package not readable");
      return;
    }
    this->defer([this]() { this->unpack_read_(); });
  });
  if (err != StorageError::STORAGE_ERROR_OK) {
    this->up_->in_stream = storage::StreamHandle{};
    this->unpack_finish_(err, "package not readable");
  }
}

void PackageManager::unpack_read_() {
  PackageUnpack *up = this->up_;
  StorageError err = storage::global_storage_worker->read_chunk(
      up->in_stream, up->read_buf, sizeof(up->read_buf), &up->read_len, [this](StorageError e) {
        if (e != StorageError::STORAGE_ERROR_OK) {
          this->unpack_finish_(e, "package read failed");
          return;
        }
        this->up_->read_end = this->up_->read_len < sizeof(this->up_->read_buf);
        this->up_->ipk.feed(this->up_->read_buf, this->up_->read_len, this->up_->read_end);
        this->defer([this]() { this->unpack_step_(); });
      });
  if (err != StorageError::STORAGE_ERROR_OK)
    this->unpack_finish_(err, "package read failed");
}

static const char *data_file_name(const char *path) {
  if (std::strncmp(path, "./", 2) == 0)
    path += 2;
  if (path[0] == '\0' || std::strchr(path, '/') != nullptr || std::strstr(path, "..") != nullptr)
    return nullptr;
  return path;
}

static void files_from_sums(const char *sums, char *out, size_t cap) {
  size_t len = 0;
  out[0] = '\0';
  for (const char *line = sums; *line != '\0';) {
    const char *end = std::strchr(line, '\n');
    const size_t line_len = end != nullptr ? static_cast<size_t>(end - line) : std::strlen(line);
    const char *name = static_cast<const char *>(std::memchr(line, ' ', line_len));
    while (name != nullptr && name < line + line_len && *name == ' ')
      name++;
    if (name != nullptr && name < line + line_len) {
      if (std::strncmp(name, "./", 2) == 0)
        name += 2;
      const size_t n = static_cast<size_t>(line + line_len - name);
      if (n > 0 && len + n + 2 <= cap) {
        std::memcpy(out + len, name, n);
        len += n;
        out[len++] = '\n';
        out[len] = '\0';
      }
    }
    if (end == nullptr)
      break;
    line = end + 1;
  }
}

static bool is_shared_object(const char *path) {
  const char *name = data_file_name(path);
  const size_t len = name != nullptr ? std::strlen(name) : 0;
  return len > 3 && std::strcmp(name + len - 3, ".so") == 0;
}

void PackageManager::unpack_run_(void *arg) {
  auto *self = static_cast<PackageManager *>(arg);
  while (true) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    const IpkReader::Event event = self->up_->ipk.next();
    self->defer([self, event]() { self->unpack_event_(event); });
  }
}

void PackageManager::unpack_step_() {
  if (this->up_ != nullptr && this->unpack_worker_.is_created())
    xTaskNotifyGive(this->unpack_worker_.get_handle());
}

void PackageManager::unpack_event_(IpkReader::Event event) {
  if (this->up_ == nullptr)
    return;
  do {
    switch (event) {
      case IpkReader::Event::NEED_INPUT:
        this->unpack_read_();
        return;
      case IpkReader::Event::ERROR:
        this->unpack_finish_(StorageError::STORAGE_ERROR_CORRUPT, this->up_->ipk.error());
        return;
      case IpkReader::Event::DONE: {
        if (!this->up_->data_done) {
          this->unpack_finish_(StorageError::STORAGE_ERROR_INVALID_ARGS, "no package code in the .ipk");
          return;
        }
        StorageError err = storage::global_storage_worker->end_read(this->up_->in_stream, [this](StorageError) {
          this->up_->in_stream = storage::StreamHandle{};
          this->unpack_finish_(StorageError::STORAGE_ERROR_OK, nullptr);
        });
        if (err != StorageError::STORAGE_ERROR_OK) {
          this->up_->in_stream = storage::StreamHandle{};
          this->unpack_finish_(StorageError::STORAGE_ERROR_OK, nullptr);
        }
        return;
      }
      case IpkReader::Event::FILE_DATA:
        if (this->up_->ipk.member() == IpkReader::Member::CONTROL) {
          char *dst = nullptr;
          size_t *len = nullptr;
          size_t cap = 0;
          if (std::strcmp(this->up_->ipk.path(), "./control") == 0) {
            dst = this->up_->control;
            len = &this->up_->control_len;
            cap = sizeof(this->up_->control);
          } else if (std::strcmp(this->up_->ipk.path(), "./sha256sums") == 0) {
            dst = this->up_->sums;
            len = &this->up_->sums_len;
            cap = sizeof(this->up_->sums);
          } else if (std::strcmp(this->up_->ipk.path(), "./options") == 0) {
            dst = this->up_->options;
            len = &this->up_->options_len;
            cap = sizeof(this->up_->options);
          }
          if (dst == nullptr) {
            const bool needs = std::strcmp(this->up_->ipk.path(), "./needs") == 0;
            if (needs || std::strcmp(this->up_->ipk.path(), "./ids") == 0) {
              this->up_->line_kind = needs ? 1 : 2;
              this->need_lines_(this->up_->ipk.chunk(), this->up_->ipk.chunk_len(), false);
            }
            break;
          }
          if (*len + this->up_->ipk.chunk_len() >= cap) {
            this->unpack_finish_(StorageError::STORAGE_ERROR_TRANSFER_TOO_LARGE, "control file too large");
            return;
          }
          std::memcpy(dst + *len, this->up_->ipk.chunk(), this->up_->ipk.chunk_len());
          *len += this->up_->ipk.chunk_len();
          dst[*len] = '\0';
          break;
        }
        if (this->up_->ipk.member() == IpkReader::Member::DATA && this->up_->file_kind) {
          if (data_file_name(this->up_->ipk.path()) == nullptr)
            break;
          if (this->up_->missing != 0) {
            this->unpack_finish_(StorageError::STORAGE_ERROR_INVALID_ARGS, "the core lacks what the package needs");
            return;
          }
          this->up_->chunk = this->up_->ipk.chunk();
          this->up_->chunk_left = this->up_->ipk.chunk_len();
          if (!this->up_->out_open) {
            this->file_open_();
          } else {
            this->file_write_();
          }
          return;
        }
        if (this->up_->ipk.member() != IpkReader::Member::DATA || !is_shared_object(this->up_->ipk.path()))
          break;
        if (this->up_->entry.size == 0) {
          this->unpack_finish_(StorageError::STORAGE_ERROR_INVALID_ARGS, "data before control");
          return;
        }
        if (this->up_->missing != 0) {
          this->unpack_finish_(StorageError::STORAGE_ERROR_INVALID_ARGS, "the core lacks what the package needs");
          return;
        }
        if (this->up_->data_open && this->up_->data_done) {
          this->unpack_finish_(StorageError::STORAGE_ERROR_INVALID_ARGS, "more than one package code file");
          return;
        }
        if (!this->up_->data_open) {
          this->up_->sha.init();
          this->up_->data_open = true;
        }
        this->up_->chunk = this->up_->ipk.chunk();
        this->up_->chunk_left = this->up_->ipk.chunk_len();
        this->unpack_write_();
        return;
      case IpkReader::Event::FILE_END:
        if (this->up_->ipk.member() == IpkReader::Member::CONTROL) {
          if (std::strcmp(this->up_->ipk.path(), "./control") == 0 && !this->control_check_()) {
            this->unpack_finish_(StorageError::STORAGE_ERROR_INVALID_ARGS, "package does not fit this device");
            return;
          }
          if (this->up_->line_kind != 0) {
            this->need_lines_(nullptr, 0, true);
            this->up_->line_kind = 0;
          }
          break;
        }
        if (this->up_->ipk.member() == IpkReader::Member::DATA && this->up_->file_kind) {
          if (!this->up_->out_open)
            break;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
          this->up_->sha.calculate();
          char want[80];
          int n = snprintf(want, sizeof(want), "  ./%s\n", data_file_name(this->up_->ipk.path()));
          const char *line = n > 0 ? std::strstr(this->up_->sums, want) : nullptr;
          if (line == nullptr || line - this->up_->sums < 64 || !this->up_->sha.equals_hex(line - 64)) {
            this->unpack_finish_(StorageError::STORAGE_ERROR_VERIFY_MISMATCH, "checksum mismatch");
            return;
          }
#endif
          this->file_close_();
          return;
        }
        if (this->up_->ipk.member() != IpkReader::Member::DATA || !this->up_->data_open || this->up_->data_done)
          break;
        {
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
          this->up_->sha.calculate();
          char want[80];
          int n = snprintf(want, sizeof(want), "  ./%s\n", data_file_name(this->up_->ipk.path()));
          const char *line = n > 0 ? std::strstr(this->up_->sums, want) : nullptr;
          if (line == nullptr || line - this->up_->sums < 64 || !this->up_->sha.equals_hex(line - 64)) {
            this->unpack_finish_(StorageError::STORAGE_ERROR_VERIFY_MISMATCH, "checksum mismatch");
            return;
          }
#endif
          this->up_->entry.length = this->up_->written;
          this->up_->data_done = true;
        }
        break;
    }
  } while (false);
  this->unpack_step_();
}

void PackageManager::unpack_write_() {
  PackageUnpack *up = this->up_;
  const size_t n = std::min<size_t>(up->chunk_left, STORE_SECTOR);
  if (up->written + n > up->entry.size) {
    this->unpack_finish_(StorageError::STORAGE_ERROR_TRANSFER_TOO_LARGE, "package code larger than it reports");
    return;
  }
  auto advance = [this, up, n]() {
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    up->sha.add(up->chunk, n);
#endif
    up->chunk += n;
    up->chunk_left -= n;
    up->written += n;
    if (up->chunk_left > 0) {
      this->defer([this]() { this->unpack_write_(); });
      return;
    }
    this->defer([this]() { this->unpack_step_(); });
  };
  if (this->pending_store_ != 0) {
    FileStore *disk = this->disks_[this->pending_store_ - 1];
    if (disk == nullptr || !disk->write(up->entry.offset, up->written, up->chunk, n, [this, advance](bool ok) {
          if (this->up_ == nullptr)
            return;
          if (!ok) {
            this->unpack_finish_(StorageError::STORAGE_ERROR_WRITE_ERROR, "package disk write failed");
            return;
          }
          advance();
        }))
      this->unpack_finish_(StorageError::STORAGE_ERROR_WRITE_ERROR, "package disk not writable");
    return;
  }
  this->store_.write(up->entry.offset, up->written, up->chunk, n, [this, advance](bool ok) {
    if (this->up_ == nullptr)
      return;
    if (!ok) {
      this->unpack_finish_(StorageError::STORAGE_ERROR_WRITE_ERROR, "packages partition write failed");
      return;
    }
    advance();
  });
}

void PackageManager::need_lines_(const uint8_t *data, size_t len, bool end) {
  PackageUnpack *up = this->up_;
  auto check = [this, up]() {
    up->line[up->line_len] = '\0';
    up->line_len = 0;
    if (up->line[0] == '\0')
      return;
    bool found;
    if (up->line_kind == 1) {
      found = (component_as_lib_find_symbol != nullptr && component_as_lib_find_symbol(up->line) != 0) ||
              this->find_symbol(up->line) != 0;
    } else {
      char *type = std::strchr(up->line, ' ');
      if (type != nullptr)
        *type++ = '\0';
      found = type != nullptr && query(up->line, strtoul(type, nullptr, 10)) != nullptr;
    }
    if (!found && up->missing++ < 8)
      ESP_LOGE(TAG, "%s: the core has no %s %s", this->pending_name_, up->line_kind == 1 ? "symbol" : "id", up->line);
  };
  for (size_t i = 0; i < len; i++) {
    const char ch = static_cast<char>(data[i]);
    if (ch == '\n') {
      check();
    } else if (up->line_len + 1 < sizeof(up->line)) {
      up->line[up->line_len++] = ch;
    }
  }
  if (end && up->line_len > 0)
    check();
}

bool PackageManager::control_check_() {
  StoreEntry &entry = this->up_->entry;
  char package[sizeof(StoreEntry::name)];
  size_t i = 0;
  for (; this->pending_name_[i] != '\0' && i + 1 < sizeof(package); i++) {
    const char c = this->pending_name_[i];
    package[i] = c == '_' ? '-' : static_cast<char>(tolower(static_cast<unsigned char>(c)));
  }
  package[i] = '\0';
  bool package_ok = false;
  bool arch_ok = false;
  uint32_t flash = 0;
  char *save = nullptr;
  for (char *line = strtok_r(this->up_->control, "\n", &save); line != nullptr; line = strtok_r(nullptr, "\n", &save)) {
    char *value = std::strchr(line, ':');
    if (value == nullptr)
      continue;
    *value++ = '\0';
    while (*value == ' ')
      value++;
    if (std::strcmp(line, "Package") == 0) {
      package_ok = std::strcmp(value, package) == 0;
    } else if (std::strcmp(line, "Architecture") == 0) {
      arch_ok = std::strcmp(value, CONFIG_IDF_TARGET) == 0;
    } else if (std::strcmp(line, "Version") == 0) {
      copy_field(entry.version, sizeof(entry.version), value);
    } else if (std::strcmp(line, "Depends") == 0) {
      size_t j = 0;
      for (; *value != '\0' && j + 1 < sizeof(entry.depends); value++) {
        if (*value != ' ')
          entry.depends[j++] = *value == '-' ? '_' : *value;
      }
      entry.depends[j] = '\0';
    } else if (std::strcmp(line, "ESPHome-ABI") == 0) {
      entry.abi = strtoul(value, nullptr, 10);
    } else if (std::strcmp(line, "ESPHome-Flash") == 0) {
      flash = strtoul(value, nullptr, 10);
    } else if (std::strcmp(line, "ESPHome-PSRAM") == 0) {
      entry.psram = strtoul(value, nullptr, 10);
    } else if (std::strcmp(line, "ESPHome-IRAM") == 0) {
      entry.iram = strtoul(value, nullptr, 10);
    } else if (std::strcmp(line, "ESPHome-Install") == 0) {
      this->up_->file_kind = std::strcmp(value, "file") == 0;
    } else if (std::strcmp(line, "Section") == 0) {
      copy_field(this->up_->section, sizeof(this->up_->section), value);
    } else if (std::strcmp(line, "ESPHome-Load") == 0) {
      if (std::strcmp(value, "on-demand") == 0)
        entry.recovery |= DEMAND_BIT;
    } else if (std::strcmp(line, "ESPHome-Icon") == 0) {
      const uint32_t code = strtoul(value, nullptr, 16);
      if (code >= 0x10000 && code <= 0x10FFFF) {
        this->up_->icon[0] = static_cast<char>(0xF0 | (code >> 18));
        this->up_->icon[1] = static_cast<char>(0x80 | ((code >> 12) & 0x3F));
        this->up_->icon[2] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        this->up_->icon[3] = static_cast<char>(0x80 | (code & 0x3F));
      }
    } else if (std::strcmp(line, "ESPHome-Features") == 0) {
      this->up_->features = value;
    }
  }
  const char *name = this->pending_name_;
  if (!package_ok || !arch_ok) {
    ESP_LOGE(TAG, "%s: package %s, architecture %s", name, package_ok ? "ok" : "differs", arch_ok ? "ok" : "differs");
    return false;
  }
  if (entry.abi != core_abi_id()) {
    ESP_LOGE(TAG, "%s: built for ABI %" PRIu32 ", core has %" PRIu32, name, entry.abi, core_abi_id());
    return false;
  }
  if (flash == 0 && !this->up_->file_kind) {
    ESP_LOGE(TAG, "%s: the package reports no flash size", name);
    return false;
  }
  if (entry.iram != 0) {
    ESP_LOGE(TAG, "%s: needs %" PRIu32 " bytes of internal RAM sections, the loader places none", name, entry.iram);
    return false;
  }
  const size_t psram = ((entry.psram + DATA_PAGE - 1) / DATA_PAGE + 1) * DATA_PAGE;
  if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < psram) {
    ESP_LOGE(TAG, "%s: needs %u bytes of PSRAM, %u free", name, static_cast<unsigned>(psram),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    return false;
  }
  if (!each_group(entry.depends, std::strlen(entry.depends), [this, name](const char *group, size_t len, bool) {
        if (this->group_installed_(group, len))
          return true;
        ESP_LOGE(TAG, "%s: needs %.*s installed first", name, static_cast<int>(len), group);
        return false;
      }))
    return false;
  if (this->up_->features != nullptr) {
    storage::RamBuffer stored;
    size_t stored_size = 0;
    const char *selection = this->selection_text_(name, stored, &stored_size);
    if (!this->features_merge_(name, this->up_->features, selection, entry.depends, sizeof(entry.depends)))
      return false;
  }
  if (this->up_->file_kind) {
    if (this->install_dir() == nullptr) {
      ESP_LOGE(TAG, "%s: no folder to install its files into", name);
      return false;
    }
    entry.offset = 0;
    entry.size = 0;
    entry.recovery |= FILE_BIT;
    this->pending_store_ = 0;
    return true;
  }
  uint8_t store = this->install_store_ != 0xFF ? this->install_store_ : this->default_store_;
  if (!this->store_open(store))
    store = 0;
  this->pending_store_ = store;
  uint32_t offset = 0;
  const bool room = store == 0 ? this->store_.allocate(flash, offset) : this->disks_[store - 1]->allocate(flash, offset);
  if (!room) {
    ESP_LOGE(TAG, "%s: needs %" PRIu32 " bytes, no room in %s", name, flash, this->store_path(store));
    return false;
  }
  entry.offset = offset;
  entry.size = (flash + STORE_SECTOR - 1) / STORE_SECTOR * STORE_SECTOR;
  return true;
}

void PackageManager::file_open_() {
  PackageUnpack *up = this->up_;
  const StorageError err = storage::browse::make_dir(this->install_dir(), up->entry.name, [this](StorageError) {
    if (this->up_ != nullptr)
      this->file_begin_();
  });
  if (err != StorageError::STORAGE_ERROR_OK)
    this->file_begin_();
}

void PackageManager::file_begin_() {
  PackageUnpack *up = this->up_;
  const char *dir = this->install_dir();
  const char *file = data_file_name(up->ipk.path());
  const int n = snprintf(up->out_path, sizeof(up->out_path), "%s/%s/%s", dir, up->entry.name, file);
  const char *rel = nullptr;
  storage::PathStorage *ps = n > 0 && static_cast<size_t>(n) < sizeof(up->out_path)
                                 ? storage::global_storage_registry->resolve_path(up->out_path, &rel)
                                 : nullptr;
  if (ps == nullptr || rel == nullptr) {
    this->unpack_finish_(StorageError::STORAGE_ERROR_NOT_FOUND, "no storage for the package files");
    return;
  }
  up->sha.init();
  const StorageError err = storage::global_storage_worker->begin_write(ps, rel, &up->out_stream, [this](StorageError e) {
    if (this->up_ == nullptr)
      return;
    if (e != StorageError::STORAGE_ERROR_OK) {
      this->up_->out_stream = storage::StreamHandle{};
      this->unpack_finish_(e, "package file not writable");
      return;
    }
    this->up_->out_open = true;
    this->defer([this]() { this->file_write_(); });
  });
  if (err != StorageError::STORAGE_ERROR_OK) {
    up->out_stream = storage::StreamHandle{};
    this->unpack_finish_(err, "package file not writable");
  }
}

void PackageManager::file_write_() {
  PackageUnpack *up = this->up_;
  if (up->chunk_left == 0) {
    this->defer([this]() { this->unpack_step_(); });
    return;
  }
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
  up->sha.add(up->chunk, up->chunk_left);
#endif
  const StorageError err =
      storage::global_storage_worker->write_chunk(up->out_stream, up->chunk, up->chunk_left, [this](StorageError e) {
        if (this->up_ == nullptr)
          return;
        if (e != StorageError::STORAGE_ERROR_OK) {
          this->unpack_finish_(e, "package file write failed");
          return;
        }
        this->up_->written += this->up_->chunk_left;
        this->up_->chunk_left = 0;
        this->defer([this]() { this->unpack_step_(); });
      });
  if (err != StorageError::STORAGE_ERROR_OK)
    this->unpack_finish_(err, "package file write failed");
}

void PackageManager::file_close_() {
  const StorageError err = storage::global_storage_worker->end_write(this->up_->out_stream, [this](StorageError e) {
    if (this->up_ == nullptr)
      return;
    this->up_->out_open = false;
    this->up_->out_stream = storage::StreamHandle{};
    if (e != StorageError::STORAGE_ERROR_OK) {
      this->unpack_finish_(e, "package file not closed");
      return;
    }
    this->up_->data_done = true;
    this->defer([this]() { this->unpack_step_(); });
  });
  if (err != StorageError::STORAGE_ERROR_OK) {
    this->up_->out_open = false;
    this->up_->out_stream = storage::StreamHandle{};
    this->unpack_finish_(err, "package file not closed");
  }
}

void PackageManager::unpack_finish_(StorageError err, const char *why) {
  if (this->pending_store_ != 0 && this->pending_store_ <= DISK_MAX && this->disks_[this->pending_store_ - 1] != nullptr)
    this->disks_[this->pending_store_ - 1]->release_stream();
  if (this->up_ != nullptr && this->up_->out_open) {
    storage::global_storage_worker->end_write(this->up_->out_stream, [](StorageError) {});
    this->up_->out_open = false;
    this->up_->out_stream = storage::StreamHandle{};
  }
  if (this->up_ != nullptr && this->up_->in_stream.generation != 0) {
    storage::global_storage_worker->end_read(this->up_->in_stream, [](StorageError) {});
    this->up_->in_stream = storage::StreamHandle{};
  }
  if (this->up_ != nullptr && err == StorageError::STORAGE_ERROR_OK && this->up_->data_done) {
    Package *old = this->find_(this->up_->entry.name);
    if (old != nullptr && (old->module.ok() || old->stopping)) {
      if (this->request_stop_(*old, AfterStop::REPLACE))
        return;
      why = "the installed version keeps running";
      err = StorageError::STORAGE_ERROR_NOT_READY;
    } else {
      this->commit_install_();
      return;
    }
  }
  snprintf(this->last_error_, sizeof(this->last_error_), "%s: install failed: %s", this->pending_name_,
           why != nullptr ? why : storage::error_to_string(err));
  ESP_LOGE(TAG, "%s", this->last_error_);
  this->unpack_worker_.deallocate();
  if (this->up_ != nullptr) {
    this->up_->ipk.end();
    this->up_->~PackageUnpack();
    RAMAllocator<PackageUnpack>(RAMAllocator<PackageUnpack>::ALLOC_EXTERNAL).deallocate(this->up_, 1);
    this->up_ = nullptr;
  }
  this->installing_ = false;
  this->install_ended_(false);
}

void PackageManager::commit_install_() {
  if (this->up_ == nullptr)
    return;
  StoreEntry entry = this->up_->entry;
  RAMAllocator<char> chars(RAMAllocator<char>::ALLOC_EXTERNAL);
  char *files = chars.allocate(FILES_MAX);
  if (files != nullptr)
    files_from_sums(this->up_->sums, files, FILES_MAX);
  char title_text[64] = "";
  if (const char *found = std::strstr(this->up_->control, "\nDescription: ")) {
    found += std::strlen("\nDescription: ");
    size_t n = 0;
    while (found[n] != '\0' && found[n] != '\n' && found[n] != '\r' && n + 1 < sizeof(title_text))
      n++;
    std::memcpy(title_text, found, n);
    title_text[n] = '\0';
  }
  const size_t options_len = this->up_->options_len;
  char *options = options_len > 0 ? chars.allocate(options_len + 1) : nullptr;
  if (options != nullptr) {
    std::memcpy(options, this->up_->options, options_len);
    options[options_len] = '\0';
  }
  const char *features_source = this->up_->features;
  const bool chosen = features_source != nullptr && this->choice_ != nullptr &&
                      std::strncmp(this->choice_->name, entry.name, sizeof(entry.name)) == 0;
  const size_t features_len = features_source != nullptr ? std::strlen(features_source) : 0;
  const size_t selection_len = chosen ? std::strlen(this->choice_->text) : 0;
  const size_t features_size = features_source != nullptr ? features_len + selection_len + 2 : 0;
  char *features = features_size > 0 ? chars.allocate(features_size) : nullptr;
  if (features != nullptr) {
    std::memcpy(features, features_source, features_len + 1);
    std::memcpy(features + features_len + 1, chosen ? this->choice_->text : "", selection_len + 1);
  }
  char section[sizeof(PackageUnpack::section)];
  copy_field(section, sizeof(section), this->up_->section);
  char icon[sizeof(PackageUnpack::icon)];
  copy_field(icon, sizeof(icon), this->up_->icon);
  const bool file_kind = this->up_->file_kind;
  this->unpack_worker_.deallocate();
  this->up_->ipk.end();
  this->up_->~PackageUnpack();
  RAMAllocator<PackageUnpack>(RAMAllocator<PackageUnpack>::ALLOC_EXTERNAL).deallocate(this->up_, 1);
  this->up_ = nullptr;
  Package *pkg = this->find_(entry.name);
  const uint8_t store = this->pending_store_;
  if (pkg != nullptr && pkg->store != store) {
    entry.recovery = pkg->recovery;
    if (pkg->store != 0)
      this->record_remove_(pkg->name);
    static_cast<StoreEntry &>(*pkg) = StoreEntry{};
    this->write_entry_(*pkg);
    pkg = nullptr;
  } else if (pkg != nullptr) {
    entry.recovery = pkg->recovery;
  }
  if (pkg == nullptr) {
    for (size_t i = 0; i < this->package_count_ && pkg == nullptr; i++) {
      if (this->packages_[i]->store == store && !this->packages_[i]->used && this->packages_[i]->slot != SLOT_UNPLACED)
        pkg = this->packages_[i];
    }
  }
  if (pkg == nullptr) {
    StoreIndex *index = store == 0                                               ? &this->store_.index()
                        : store <= DISK_MAX && this->disks_[store - 1] != nullptr ? &this->disks_[store - 1]->index()
                                                                                  : nullptr;
    const int slot = index != nullptr ? index->add() : -1;
    if (slot >= 0)
      pkg = this->slot_package_(store, static_cast<uint32_t>(slot));
  }
  if (pkg == nullptr) {
    ESP_LOGE(TAG, "%s: no PSRAM for its package entry", entry.name);
    if (files != nullptr)
      chars.deallocate(files, FILES_MAX);
    if (options != nullptr)
      chars.deallocate(options, options_len + 1);
    if (features != nullptr)
      chars.deallocate(features, features_size);
    this->install_ended_(false);
    return;
  }
  const bool named = this->held_name_[0] != '\0' && std::strncmp(this->held_name_, entry.name, sizeof(entry.name)) == 0;
  bool editable = options_len > 0 && options == nullptr;
  for (size_t i = 1; options != nullptr && !editable && i < options_len; i++)
    editable = options[i] == '1' && options[i - 1] == '\t' && (i + 1 == options_len || options[i + 1] == '\n');
  const bool held = named && editable;
  if (named)
    this->held_name_[0] = '\0';
  if (held)
    entry.enabled = 0;
  static_cast<StoreEntry &>(*pkg) = entry;
  if (!this->write_entry_(*pkg)) {
    if (files != nullptr)
      chars.deallocate(files, FILES_MAX);
    if (options != nullptr)
      chars.deallocate(options, options_len + 1);
    if (features != nullptr)
      chars.deallocate(features, features_size);
    this->install_ended_(false);
    return;
  }
  InstallTail *tail = RAMAllocator<InstallTail>(RAMAllocator<InstallTail>::ALLOC_EXTERNAL).allocate(1);
  if (tail == nullptr) {
    if (files != nullptr)
      chars.deallocate(files, FILES_MAX);
    if (options != nullptr)
      chars.deallocate(options, options_len + 1);
    if (features != nullptr)
      chars.deallocate(features, features_size);
    ESP_LOGE(TAG, "%s: no PSRAM to finish the install", entry.name);
    this->install_ended_(false);
    return;
  }
  new (tail) InstallTail();
  tail->pkg = pkg;
  tail->files = files;
  tail->options = options;
  tail->options_len = options_len;
  tail->features = features;
  tail->features_size = features_size;
  tail->selection = features != nullptr && chosen ? features + features_len + 1 : nullptr;
  copy_field(tail->title, sizeof(tail->title), title_text);
  copy_field(tail->section, sizeof(tail->section), section);
  copy_field(tail->icon, sizeof(tail->icon), icon);
  if (file_kind)
    snprintf(tail->dir, sizeof(tail->dir), "%s/%s", this->install_dir(), pkg->name);
  tail->held = held;
  tail->file_kind = file_kind;
  tail->store = store;
  tail->offset = entry.offset;
  tail->size = entry.size;
  this->install_store_ = 0xFF;
  this->install_tail_(tail);
}

void PackageManager::install_tail_(InstallTail *tail) {
  const char *values[] = {tail->files, tail->options, tail->title, tail->section, tail->dir, tail->features, tail->selection, tail->icon};
  const char *keys[] = {FILES_KEY, OPTIONS_KEY, TITLE_KEY, SECTION_KEY, DIR_KEY, FEATURES_KEY, SELECTION_KEY, ICON_KEY};
  for (size_t i = 0; i < 8; i++) {
    if (values[i] != nullptr && values[i][0] != '\0')
      tail->items[tail->count++] = storage::KvItem{keys[i], values[i]};
  }
  if (tail->count == 0) {
    this->install_done_(tail);
    return;
  }
  char ns[NVS_NS_NAME_MAX_SIZE];
  settings_namespace(*tail->pkg, ns, sizeof(ns));
  if (this->kv_batch_(ns, tail->items, tail->count, [this, tail](StorageError) { this->install_done_(tail); }))
    return;
  for (uint8_t i = 0; i < tail->count; i++)
    this->files_save_(*tail->pkg, tail->items[i].value, tail->items[i].key);
  this->install_done_(tail);
}

void PackageManager::install_done_(InstallTail *tail) {
  RAMAllocator<char> chars(RAMAllocator<char>::ALLOC_EXTERNAL);
  Package *pkg = tail->pkg;
  copy_field(pkg->title_cache, sizeof(pkg->title_cache), tail->title);
  copy_field(pkg->section_cache, sizeof(pkg->section_cache), tail->section);
  copy_field(pkg->icon_cache, sizeof(pkg->icon_cache), tail->icon);
  pkg->meta_known = META_ALL;
  if (tail->files != nullptr)
    chars.deallocate(tail->files, FILES_MAX);
  if (tail->options != nullptr)
    chars.deallocate(tail->options, tail->options_len + 1);
  if (tail->features != nullptr)
    chars.deallocate(tail->features, tail->features_size);
  if (!tail->file_kind && tail->store == 0)
    this->store_.sync_code(tail->offset, tail->size);
  ESP_LOGI(TAG, "%s %s installed on %s%s", pkg->name, pkg->version, this->store_path(tail->store),
           tail->held ? ", starts when enabled" : "");
  if (!tail->held && !safe_mode_active()) {
    pkg->start_failed = false;
    this->enable_with_depends_(*pkg, 0);
    this->load();
  }
  tail->~InstallTail();
  RAMAllocator<InstallTail>(RAMAllocator<InstallTail>::ALLOC_EXTERNAL).deallocate(tail, 1);
  if (pkg->code_loading) {
    this->install_wait_ = pkg;
    return;
  }
  this->install_ended_(true);
}

void PackageManager::install_ended_(bool ok) {
  this->installing_ = false;
  if (ok && this->restoring_)
    this->restore_installed_++;
  this->changed_();
#ifdef USE_PACKAGE_MANAGER_HTTP
  if (this->queue_count_ == 0)
    return;
  if (!ok) {
    this->queue_end_();
    return;
  }
  this->defer([this]() { this->queue_next_(); });
#endif
}

#ifdef USE_PACKAGE_MANAGER_HTTP
static void free_features(AvailablePackage &e) {
  if (e.features != nullptr)
    RAMAllocator<char>(RAMAllocator<char>::ALLOC_EXTERNAL).deallocate(e.features, std::strlen(e.features) + 1);
  e.features = nullptr;
}

bool PackageManager::repos_alloc_() {
  if (this->repos_ != nullptr)
    return true;
  Repository *repos = RAMAllocator<Repository>(RAMAllocator<Repository>::ALLOC_EXTERNAL).allocate(REPO_MAX);
  if (repos == nullptr)
    return this->refuse_("No PSRAM for the repository list");
  for (size_t i = 0; i < REPO_MAX; i++)
    repos[i] = Repository{};
  this->repos_ = repos;
  return true;
}

Repository *PackageManager::find_repo_(const char *name) {
  for (size_t i = 0; this->repos_ != nullptr && i < REPO_MAX; i++) {
    if (this->repos_[i].used && std::strncmp(this->repos_[i].name, name, sizeof(Repository::name)) == 0)
      return &this->repos_[i];
  }
  return nullptr;
}

Repository *PackageManager::free_repo_() {
  for (size_t i = 0; this->repos_ != nullptr && i < REPO_MAX; i++) {
    if (!this->repos_[i].used)
      return &this->repos_[i];
  }
  return nullptr;
}

static bool parse_public_key(const std::string &text, uint8_t *key) {
  size_t end = text.find_last_not_of(" \t\r\n");
  if (end == std::string::npos)
    return false;
  size_t start = text.find_last_of('\n', end);
  start = start == std::string::npos ? 0 : start + 1;
  uint8_t raw[2 + 40];
  if (base64_decode(reinterpret_cast<const uint8_t *>(text.data() + start), end + 1 - start, raw, sizeof(raw)) !=
          sizeof(raw) ||
      raw[0] != 'E' || raw[1] != 'd')
    return false;
  std::memcpy(key, raw + 2, 40);
  return true;
}

void PackageManager::add_repository(const char *name, const char *url, const char *public_key_hex) {
  Repository *repo = this->repos_alloc_() ? this->free_repo_() : nullptr;
  if (repo == nullptr)
    return;
  copy_field(repo->name, sizeof(repo->name), name);
  copy_field(repo->url, sizeof(repo->url), url);
  repo->has_key = public_key_hex[0] != '\0' && parse_hex(public_key_hex, repo->key, sizeof(repo->key)) ? 1 : 0;
  repo->used = 1;
  repo->enabled = 1;
  repo->builtin = 1;
}

void PackageManager::load_repositories_() {
  this->repos_pref_ =
      global_preferences->make_preference<SavedRepositories>(fnv1_hash("package_manager.repositories"), true);
  if (!this->repos_alloc_())
    return;
  void *mem = RAMAllocator<SavedRepositories>(RAMAllocator<SavedRepositories>::ALLOC_EXTERNAL).allocate(1);
  if (mem == nullptr)
    return;
  SavedRepositories *saved = static_cast<SavedRepositories *>(mem);
  std::memset(saved, 0, sizeof(SavedRepositories));
  if (this->repos_pref_.load(saved)) {
    for (const SavedRepository &item : saved->items) {
      if (item.name[0] == '\0' || this->find_repo_(item.name) != nullptr)
        continue;
      Repository *repo = this->free_repo_();
      if (repo == nullptr)
        break;
      copy_field(repo->name, sizeof(repo->name), item.name);
      copy_field(repo->url, sizeof(repo->url), item.url);
      std::memcpy(repo->key, item.key, sizeof(repo->key));
      repo->has_key = item.has_key;
      repo->used = 1;
      repo->enabled = item.enabled;
    }
  }
  RAMAllocator<SavedRepositories>(RAMAllocator<SavedRepositories>::ALLOC_EXTERNAL).deallocate(saved, 1);
}

bool PackageManager::save_repositories_() {
  void *mem = RAMAllocator<SavedRepositories>(RAMAllocator<SavedRepositories>::ALLOC_EXTERNAL).allocate(1);
  if (mem == nullptr)
    return this->refuse_("No PSRAM to save the repositories");
  SavedRepositories *saved = static_cast<SavedRepositories *>(mem);
  std::memset(saved, 0, sizeof(SavedRepositories));
  size_t n = 0;
  for (size_t i = 0; i < REPO_MAX; i++) {
    const Repository &repo = this->repos_[i];
    if (!repo.used || repo.builtin)
      continue;
    SavedRepository &item = saved->items[n++];
    copy_field(item.name, sizeof(item.name), repo.name);
    copy_field(item.url, sizeof(item.url), repo.url);
    std::memcpy(item.key, repo.key, sizeof(item.key));
    item.has_key = repo.has_key;
    item.enabled = repo.enabled;
  }
  const bool ok = this->repos_pref_.save(saved);
  RAMAllocator<SavedRepositories>(RAMAllocator<SavedRepositories>::ALLOC_EXTERNAL).deallocate(saved, 1);
  return ok || this->refuse_("The repositories were not saved");
}

bool PackageManager::repo_add(const std::string &name, const std::string &url, const std::string &public_key) {
  this->last_error_[0] = '\0';
  if (name.empty() || name.size() >= sizeof(Repository::name) || name.find_first_of("\t\r\n") != std::string::npos)
    return this->refuse_("Repository refused: invalid name '%s'", name.c_str());
  size_t len = url.size();
  while (len > 0 && url[len - 1] == '/')
    len--;
  if ((url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) || len >= sizeof(Repository::url))
    return this->refuse_("%s: repository refused, the URL must start with http:// or https:// (at most %u characters)",
                         name.c_str(), static_cast<unsigned>(sizeof(Repository::url) - 1));
  uint8_t key[sizeof(Repository::key)];
  const bool has_key = public_key.find_first_not_of(" \t\r\n") != std::string::npos;
  if (has_key && !parse_public_key(public_key, key))
    return this->refuse_("%s: repository refused, the public key is not a usign / signify Ed25519 key", name.c_str());
  if (this->refreshing_)
    return this->refuse_("%s: not added, the repositories are being refreshed", name.c_str());
  if (!this->repos_alloc_())
    return false;
  if (this->find_repo_(name.c_str()) != nullptr)
    return this->refuse_("Repository %s exists already", name.c_str());
  Repository *repo = this->free_repo_();
  if (repo == nullptr)
    return this->refuse_("%s: not added, %u repositories at most", name.c_str(), static_cast<unsigned>(REPO_MAX));
  *repo = Repository{};
  copy_field(repo->name, sizeof(repo->name), name.c_str());
  std::memcpy(repo->url, url.data(), len);
  repo->url[len] = '\0';
  if (has_key)
    std::memcpy(repo->key, key, sizeof(repo->key));
  repo->has_key = has_key ? 1 : 0;
  repo->used = 1;
  repo->enabled = 1;
  if (!this->save_repositories_()) {
    *repo = Repository{};
    return false;
  }
  ESP_LOGI(TAG, "Repository %s added", repo->name);
  this->changed_();
  return true;
}

bool PackageManager::repo_delete(const std::string &name) {
  this->last_error_[0] = '\0';
  Repository *repo = this->find_repo_(name.c_str());
  if (repo == nullptr)
    return this->refuse_("Repository %s does not exist", name.c_str());
  if (repo->builtin)
    return this->refuse_("Repository %s is built in, it can only be disabled", name.c_str());
  if (this->refreshing_)
    return this->refuse_("%s: not deleted, the repositories are being refreshed", name.c_str());
  *repo = Repository{};
  this->drop_available_(static_cast<uint8_t>(repo - this->repos_));
  if (!this->save_repositories_())
    return false;
  ESP_LOGI(TAG, "Repository %s deleted", name.c_str());
  this->changed_();
  return true;
}

bool PackageManager::repo_enable(const std::string &name, bool enabled) {
  this->last_error_[0] = '\0';
  Repository *repo = this->find_repo_(name.c_str());
  if (repo == nullptr)
    return this->refuse_("Repository %s does not exist", name.c_str());
  if (this->refreshing_)
    return this->refuse_("%s: not changed, the repositories are being refreshed", name.c_str());
  repo->enabled = enabled ? 1 : 0;
  if (!enabled) {
    repo->state = RepoState::NONE;
    repo->count = 0;
    this->drop_available_(static_cast<uint8_t>(repo - this->repos_));
  }
  if (!repo->builtin && !this->save_repositories_())
    return false;
  this->changed_();
  return true;
}

bool PackageManager::refresh() {
  this->last_error_[0] = '\0';
  if (this->http_ == nullptr)
    return this->refuse_("No http_request for the repositories");
  if (this->refreshing_)
    return this->refuse_("The repositories are being refreshed");
  if (this->installing_ || this->queue_count_ > 0)
    return this->refuse_("Not refreshed, %s is being installed", this->pending_name_);
  bool any = false;
  for (size_t i = 0; this->repos_ != nullptr && i < REPO_MAX; i++)
    any = any || (this->repos_[i].used && this->repos_[i].enabled);
  if (!any)
    return this->refuse_("No repository enabled");
  if (this->available_ == nullptr) {
    AvailablePackage *list =
        RAMAllocator<AvailablePackage>(RAMAllocator<AvailablePackage>::ALLOC_EXTERNAL).allocate(AVAILABLE_STEP);
    if (list == nullptr)
      return this->refuse_("No PSRAM for the package list");
    for (size_t i = 0; i < AVAILABLE_STEP; i++)
      list[i] = AvailablePackage{};
    this->available_ = list;
    this->available_cap_ = AVAILABLE_STEP;
  }
  void *mem = RAMAllocator<IndexReader>(RAMAllocator<IndexReader>::ALLOC_EXTERNAL).allocate(1);
  if (mem == nullptr) {
    this->keep_available_();
    return this->refuse_("No PSRAM for the repository index");
  }
  this->reader_ = static_cast<IndexReader *>(mem);
  std::memset(this->reader_, 0, sizeof(IndexReader));
  for (size_t i = 0; i < this->available_cap_; i++)
    free_features(this->available_[i]);
  this->available_count_ = 0;
  this->available_[0] = AvailablePackage{};
  for (size_t i = 0; i < REPO_MAX; i++) {
    this->repos_[i].state = RepoState::NONE;
    this->repos_[i].count = 0;
  }
  this->cancel_timeout(AVAILABLE_TIMEOUT);
  this->refreshing_ = true;
  this->refresh_repo_ = 0;
  this->changed_();
  this->defer([this]() { this->refresh_next_(); });
  return true;
}

void PackageManager::refresh_next_() {
  while (this->refresh_repo_ < REPO_MAX &&
         !(this->repos_[this->refresh_repo_].used && this->repos_[this->refresh_repo_].enabled))
    this->refresh_repo_++;
  if (this->refresh_repo_ >= REPO_MAX) {
    this->refresh_done_();
    return;
  }
  this->reader_->reading_signature = false;
  this->reader_->checking = false;
  const Repository &repo = this->repos_[this->refresh_repo_];
  if (this->reader_->signature == nullptr) {
    void *mem = RAMAllocator<IndexSignature>(RAMAllocator<IndexSignature>::ALLOC_EXTERNAL).allocate(1);
    if (mem != nullptr)
      this->reader_->signature = new (mem) IndexSignature();
  }
  IndexSignature *s = this->reader_->signature;
  if (s == nullptr) {
    this->open_repo_index_();
    return;
  }
  s->has_key = repo.has_key != 0;
  if (s->has_key)
    std::memcpy(s->key, repo.key, sizeof(s->key));
  if (s->has_key ? this->open_signature_() : this->open_small_(std::string(repo.url) + "/signing.pub", FETCH_KEY))
    return;
  this->open_repo_index_();
}

bool PackageManager::open_signature_() {
  char build[12];
  snprintf(build, sizeof(build), "/%08" PRIx32, core_abi_id());
  std::string url = this->repos_[this->refresh_repo_].url;
  url += build;
  url += "/Packages.sig";
  return this->open_small_(url, FETCH_SIGNATURE);
}

void PackageManager::open_repo_index_() {
  char build[12];
  snprintf(build, sizeof(build), "/%08" PRIx32, core_abi_id());
  std::string url = this->repos_[this->refresh_repo_].url;
  url += build;
  url += "/Packages";
  if (!this->open_index_(url + ".gz", true) && !this->open_index_(url, false)) {
    this->index_read_(false);
    return;
  }
  this->last_data_time_ = millis();
  this->defer([this]() { this->read_index_(); });
}

bool PackageManager::open_small_(const std::string &url, uint8_t what) {
  IndexReader *r = this->reader_;
  r->signature->len = 0;
  this->container_ = this->http_->get(url);
  if (this->container_ == nullptr || this->container_->status_code != 200) {
    if (this->container_ != nullptr) {
      this->container_->end();
      this->container_.reset();
    }
    return false;
  }
  r->reading_signature = true;
  r->fetching = what;
  this->last_data_time_ = millis();
  this->defer([this]() { this->read_index_(); });
  return true;
}

bool PackageManager::signature_read_() {
  IndexSignature *s = this->reader_->signature;
  const Repository &repo = this->repos_[this->refresh_repo_];
  s->text[s->len] = '\0';
  const char *line = std::strchr(s->text, '\n');
  if (line == nullptr)
    return false;
  line++;
  size_t len = 0;
  while (line[len] != '\0' && line[len] != '\n' && line[len] != '\r')
    len++;
  if (!s->has_key)
    return false;
  uint8_t raw[2 + 8 + 64];
  if (base64_decode(reinterpret_cast<const uint8_t *>(line), len, raw, sizeof(raw)) != sizeof(raw) || raw[0] != 'E' ||
      raw[1] != 'd' || std::memcmp(raw + 2, s->key, 8) != 0)
    return false;
  std::memcpy(s->signature, raw + 10, sizeof(s->signature));
  s->sha.init();
  return true;
}

bool PackageManager::signature_ok_() {
  IndexSignature *s = this->reader_->signature;
  uint8_t digest[32];
  s->sha.calculate();
  s->sha.get_bytes(digest);
  return crypto_sign_ed25519_verify_detached(s->signature, digest, sizeof(digest), s->key + 8) == 0;
}

bool PackageManager::open_index_(const std::string &url, bool gz) {
  IndexReader *r = this->reader_;
  r->in_len = 0;
  r->line_len = 0;
  r->arch_ok = false;
  r->gz_state = gz ? GZ_HEADER : GZ_NONE;
  this->container_ = this->http_->get(url);
  if (this->container_ == nullptr || this->container_->status_code != 200) {
    if (this->container_ != nullptr) {
      this->container_->end();
      this->container_.reset();
    }
    return false;
  }
  if (gz && r->inflate == nullptr) {
    void *mem = RAMAllocator<IndexInflate>(RAMAllocator<IndexInflate>::ALLOC_EXTERNAL).allocate(1);
    if (mem == nullptr) {
      this->refuse_("No PSRAM to inflate the repository index");
      this->container_->end();
      this->container_.reset();
      return false;
    }
    r->inflate = static_cast<IndexInflate *>(mem);
  }
  if (gz) {
    tinfl_init(&r->inflate->decompressor);
    r->inflate->window_pos = 0;
  }
  return true;
}

void PackageManager::read_index_() {
  IndexReader *r = this->reader_;
  if (r->reading_signature) {
    IndexSignature *s = r->signature;
    const bool all = this->container_->content_length > 0 &&
                     this->container_->get_bytes_read() >= this->container_->content_length;
    bool readable = true;
    if (!all) {
      const size_t room = sizeof(s->text) - 1 - s->len;
      const int n = room > 0 ? this->container_->read(reinterpret_cast<uint8_t *>(s->text + s->len), room) : -1;
      const auto result = room > 0 ? http_request::http_read_loop_result(n, this->last_data_time_,
                                                                         this->http_->get_timeout(),
                                                                         this->container_->is_read_complete())
                                   : http_request::HttpReadLoopResult::ERROR;
      if (result == http_request::HttpReadLoopResult::RETRY || result == http_request::HttpReadLoopResult::DATA) {
        if (result == http_request::HttpReadLoopResult::DATA)
          s->len += static_cast<size_t>(n);
        this->defer([this]() { this->read_index_(); });
        return;
      }
      readable = result == http_request::HttpReadLoopResult::COMPLETE;
    }
    this->container_->end();
    this->container_.reset();
    r->reading_signature = false;
    if (r->fetching == FETCH_KEY) {
      s->text[s->len] = '\0';
      s->has_key = readable && parse_public_key(s->text, s->key);
      if (s->has_key && this->open_signature_())
        return;
      this->open_repo_index_();
      return;
    }
    r->checking = readable && this->signature_read_();
    this->open_repo_index_();
    return;
  }
  if (this->container_->content_length > 0 &&
      this->container_->get_bytes_read() >= this->container_->content_length) {
    this->index_read_(this->index_input_(true));
    return;
  }
  const int n = this->container_->read(r->in + r->in_len, INDEX_IN_SIZE - r->in_len);
  const auto result = http_request::http_read_loop_result(n, this->last_data_time_, this->http_->get_timeout(),
                                                          this->container_->is_read_complete());
  if (result == http_request::HttpReadLoopResult::RETRY) {
    this->defer([this]() { this->read_index_(); });
    return;
  }
  if (result == http_request::HttpReadLoopResult::COMPLETE) {
    this->index_read_(this->index_input_(true));
    return;
  }
  if (result != http_request::HttpReadLoopResult::DATA) {
    this->index_read_(false);
    return;
  }
  r->in_len += static_cast<size_t>(n);
  if (!this->index_input_(false)) {
    this->index_read_(false);
    return;
  }
  this->defer([this]() { this->read_index_(); });
}

static size_t gzip_header_length(const uint8_t *data, size_t len) {
  if (len < 10)
    return 0;
  if (data[0] != 0x1F || data[1] != 0x8B || data[2] != 8)
    return SIZE_MAX;
  const uint8_t flags = data[3];
  size_t pos = 10;
  if (flags & 0x04) {
    if (pos + 2 > len)
      return 0;
    pos += 2 + (data[pos] | (data[pos + 1] << 8));
  }
  for (const uint8_t text : {static_cast<uint8_t>(0x08), static_cast<uint8_t>(0x10)}) {
    if (!(flags & text))
      continue;
    while (pos < len && data[pos] != 0)
      pos++;
    if (pos >= len)
      return 0;
    pos++;
  }
  if (flags & 0x02)
    pos += 2;
  return pos <= len ? pos : 0;
}

bool PackageManager::index_input_(bool final) {
  IndexReader *r = this->reader_;
  if (r->gz_state == GZ_NONE) {
    this->index_bytes_(r->in, r->in_len);
    r->in_len = 0;
  } else {
    size_t pos = 0;
    if (r->gz_state == GZ_HEADER) {
      const size_t header = gzip_header_length(r->in, r->in_len);
      if (header == SIZE_MAX)
        return false;
      if (header == 0)
        return !final && r->in_len < INDEX_IN_SIZE;
      pos = header;
      r->gz_state = GZ_INFLATE;
    }
    IndexInflate *z = r->inflate;
    while (r->gz_state == GZ_INFLATE) {
      size_t in_size = r->in_len - pos;
      size_t out_size = TINFL_LZ_DICT_SIZE - z->window_pos;
      const tinfl_status status =
          tinfl_decompress(&z->decompressor, r->in + pos, &in_size, z->window, z->window + z->window_pos, &out_size,
                           final ? 0 : TINFL_FLAG_HAS_MORE_INPUT);
      pos += in_size;
      this->index_bytes_(z->window + z->window_pos, out_size);
      z->window_pos = (z->window_pos + out_size) & (TINFL_LZ_DICT_SIZE - 1);
      if (status == TINFL_STATUS_DONE) {
        r->gz_state = GZ_DONE;
        pos = r->in_len;
      } else if (status < 0) {
        return false;
      } else if (status == TINFL_STATUS_NEEDS_MORE_INPUT || (in_size == 0 && out_size == 0)) {
        break;
      }
    }
    std::memmove(r->in, r->in + pos, r->in_len - pos);
    r->in_len -= pos;
  }
  if (final) {
    if (r->line_len > 0)
      this->index_line_();
    this->end_paragraph_(r->arch_ok, this->refresh_repo_);
    r->arch_ok = false;
  }
  return true;
}

void PackageManager::index_bytes_(const uint8_t *data, size_t len) {
  IndexReader *r = this->reader_;
  if (len > 0 && r->checking)
    r->signature->sha.add(data, len);
  for (size_t i = 0; i < len; i++) {
    if (data[i] == '\n') {
      this->index_line_();
    } else if (r->line_len + 1 < INDEX_LINE_SIZE) {
      r->line[r->line_len++] = static_cast<char>(data[i]);
    }
  }
}

void PackageManager::index_read_(bool ok) {
  if (this->container_ != nullptr) {
    this->container_->end();
    this->container_.reset();
  }
  Repository &repo = this->repos_[this->refresh_repo_];
  repo.signed_ok = ok && this->reader_->checking && this->signature_ok_() ? 1 : 0;
  if (ok) {
    repo.state = RepoState::OK;
  } else {
    repo.state = RepoState::FAILED;
    this->refuse_("Repository %s: index not loaded", repo.name);
  }
  this->refresh_repo_++;
  this->defer([this]() { this->refresh_next_(); });
}

void PackageManager::free_reader_() {
  if (this->reader_ == nullptr)
    return;
  if (this->reader_->inflate != nullptr)
    RAMAllocator<IndexInflate>(RAMAllocator<IndexInflate>::ALLOC_EXTERNAL).deallocate(this->reader_->inflate, 1);
  if (this->reader_->signature != nullptr) {
    this->reader_->signature->~IndexSignature();
    RAMAllocator<IndexSignature>(RAMAllocator<IndexSignature>::ALLOC_EXTERNAL).deallocate(this->reader_->signature, 1);
  }
  RAMAllocator<IndexReader>(RAMAllocator<IndexReader>::ALLOC_EXTERNAL).deallocate(this->reader_, 1);
  this->reader_ = nullptr;
}

static bool copy_whole(char *dst, size_t len, const char *src) {
  if (std::strlen(src) >= len) {
    dst[0] = '\0';
    return false;
  }
  std::strcpy(dst, src);
  return true;
}

static void index_field(AvailablePackage &e, bool &arch_ok, char *line) {
  char *value = std::strchr(line, ':');
  if (value == nullptr)
    return;
  *value++ = '\0';
  while (*value == ' ')
    value++;
  if (std::strcmp(line, "Package") == 0) {
    if (copy_whole(e.name, sizeof(e.name), value)) {
      for (char *c = e.name; *c != '\0'; c++)
        *c = *c == '-' ? '_' : *c;
    }
  } else if (std::strcmp(line, "Version") == 0) {
    copy_whole(e.version, sizeof(e.version), value);
  } else if (std::strcmp(line, "Architecture") == 0) {
    arch_ok = std::strcmp(value, CONFIG_IDF_TARGET) == 0;
  } else if (std::strcmp(line, "Depends") == 0) {
    size_t j = 0;
    for (; *value != '\0' && j + 1 < sizeof(e.depends); value++) {
      if (*value != ' ')
        e.depends[j++] = *value == '-' ? '_' : *value;
    }
    e.depends[j] = '\0';
  } else if (std::strcmp(line, "Section") == 0) {
    copy_whole(e.section, sizeof(e.section), value);
  } else if (std::strcmp(line, "ESPHome-Features") == 0) {
    free_features(e);
    const size_t size = std::strlen(value) + 1;
    e.features = RAMAllocator<char>(RAMAllocator<char>::ALLOC_EXTERNAL).allocate(size);
    if (e.features != nullptr)
      std::memcpy(e.features, value, size);
  } else if (std::strcmp(line, "ESPHome-Install") == 0) {
    e.file = std::strcmp(value, "file") == 0 ? 1 : 0;
  } else if (std::strcmp(line, "Filename") == 0) {
    copy_whole(e.filename, sizeof(e.filename), value);
  } else if (std::strcmp(line, "Size") == 0) {
    e.size = strtoul(value, nullptr, 10);
  } else if (std::strcmp(line, "SHA256sum") == 0) {
    e.has_sha256 = std::strlen(value) == 2 * sizeof(e.sha256) && parse_hex(value, e.sha256, sizeof(e.sha256)) ? 1 : 0;
  } else if (std::strcmp(line, "Description") == 0) {
    copy_field(e.description, sizeof(e.description), value);
  } else if (std::strcmp(line, "ESPHome-ABI") == 0) {
    e.abi = strtoul(value, nullptr, 10);
  } else if (std::strcmp(line, "ESPHome-Flash") == 0) {
    e.flash = strtoul(value, nullptr, 10);
  } else if (std::strcmp(line, "ESPHome-PSRAM") == 0) {
    e.psram = strtoul(value, nullptr, 10);
  }
}

void PackageManager::index_line_() {
  IndexReader *r = this->reader_;
  size_t len = r->line_len;
  r->line_len = 0;
  if (len > 0 && r->line[len - 1] == '\r')
    len--;
  r->line[len] = '\0';
  if (len == 0) {
    this->end_paragraph_(r->arch_ok, this->refresh_repo_);
    r->arch_ok = false;
    return;
  }
  if (r->line[0] == ' ' || r->line[0] == '\t')
    return;
  AvailablePackage *slot = this->index_slot_();
  if (slot != nullptr)
    index_field(*slot, r->arch_ok, r->line);
}

AvailablePackage *PackageManager::index_slot_() {
  if (this->available_count_ < this->available_cap_)
    return &this->available_[this->available_count_];
  const size_t cap = this->available_cap_ + AVAILABLE_STEP;
  AvailablePackage *grown = RAMAllocator<AvailablePackage>(RAMAllocator<AvailablePackage>::ALLOC_EXTERNAL)
                                .reallocate(this->available_, cap);
  if (grown == nullptr)
    return nullptr;
  for (size_t i = this->available_cap_; i < cap; i++)
    grown[i] = AvailablePackage{};
  this->available_ = grown;
  this->available_cap_ = static_cast<uint16_t>(cap);
  return &this->available_[this->available_count_];
}

void PackageManager::end_paragraph_(bool arch_ok, uint8_t repo) {
  if (this->available_count_ >= this->available_cap_)
    return;
  AvailablePackage &e = this->available_[this->available_count_];
  if (arch_ok && e.name[0] != '\0' && e.filename[0] != '\0' && this->find_available_(e.name) == nullptr) {
    e.repo = repo;
    this->available_count_++;
    this->repos_[repo].count++;
    if (this->available_count_ < this->available_cap_)
      this->available_[this->available_count_] = AvailablePackage{};
    return;
  }
  free_features(e);
  e = AvailablePackage{};
}

void PackageManager::refresh_done_() {
  this->free_reader_();
  this->refreshing_ = false;
  ESP_LOGI(TAG, "Repositories refreshed: %u packages", static_cast<unsigned>(this->available_count_));
  this->keep_available_();
  this->changed_();
  if (this->restoring_ && !this->restore_busy_)
    this->defer([this]() { this->restore_next_(); });
}

void PackageManager::clear_chain() {
  if (this->chain_ != nullptr)
    RAMAllocator<char>(RAMAllocator<char>::ALLOC_EXTERNAL).deallocate(this->chain_, this->chain_size_);
  this->chain_ = nullptr;
  this->chain_size_ = 0;
}

bool PackageManager::restore(const std::string &names) {
  if (this->restoring_ || this->installing_ || this->queue_count_ > 0 || this->refreshing_)
    return this->refuse_("Restore refused: the package manager is busy");
  RAMAllocator<char> chars(RAMAllocator<char>::ALLOC_EXTERNAL);
  this->restore_queue_len_ = names.size() + 1;
  this->restore_queue_ = chars.allocate(this->restore_queue_len_);
  if (this->restore_queue_ == nullptr)
    return this->refuse_("Restore refused: no PSRAM");
  std::memcpy(this->restore_queue_, names.c_str(), this->restore_queue_len_);
  this->restore_pos_ = 0;
  this->restore_total_ = 0;
  this->restore_installed_ = 0;
  this->restoring_ = true;
  this->changed_();
  if (!this->refresh()) {
    this->restore_finish_();
    return false;
  }
  return true;
}

uint16_t PackageManager::restore_total() const { return std::max(this->restore_total_, this->restore_installed_); }

uint16_t PackageManager::restore_done() const { return this->restore_installed_; }

void PackageManager::restore_next_() {
  if (!this->restoring_ || this->restore_busy_)
    return;
  if (this->restore_pos_ == 0 && this->restore_total_ == 0) {
    const std::string plan = this->plan_install(this->restore_queue_, "", nullptr);
    this->restore_total_ = plan.empty() ? 0 : static_cast<uint16_t>(std::count(plan.begin(), plan.end(), ',') + 1);
  }
  char *text = this->restore_queue_ + this->restore_pos_;
  if (*text == '\0') {
    this->restore_finish_();
    return;
  }
  char *comma = std::strchr(text, ',');
  const std::string name = comma != nullptr ? std::string(text, comma - text) : std::string(text);
  this->restore_pos_ += name.size() + (comma != nullptr ? 1 : 0);
  this->restore_busy_ = true;
  if (!this->install_from_repo(name) && this->restore_busy_) {
    this->restore_busy_ = false;
    this->defer([this]() { this->restore_next_(); });
  }
}

void PackageManager::restore_finish_() {
  RAMAllocator<char> chars(RAMAllocator<char>::ALLOC_EXTERNAL);
  if (this->restore_queue_ != nullptr)
    chars.deallocate(this->restore_queue_, this->restore_queue_len_);
  this->restore_queue_ = nullptr;
  this->restoring_ = false;
  this->restore_dismiss();
}

AvailablePackage *PackageManager::find_available_(const char *name) {
  for (size_t i = 0; this->available_ != nullptr && i < this->available_count_; i++) {
    if (std::strncmp(this->available_[i].name, name, sizeof(AvailablePackage::name)) == 0)
      return &this->available_[i];
  }
  return nullptr;
}

void PackageManager::drop_available_(uint8_t repo) {
  if (this->available_ == nullptr)
    return;
  size_t kept = 0;
  for (size_t i = 0; i < this->available_count_; i++) {
    if (this->available_[i].repo != repo) {
      if (kept != i)
        this->available_[kept] = this->available_[i];
      kept++;
    } else {
      free_features(this->available_[i]);
    }
  }
  for (size_t i = kept; i < this->available_count_; i++)
    this->available_[i] = AvailablePackage{};
  this->available_count_ = static_cast<uint16_t>(kept);
}

void PackageManager::keep_available_() {
  if (this->available_ == nullptr || this->refreshing_ || this->queue_count_ > 0)
    return;
  this->set_timeout(AVAILABLE_TIMEOUT, AVAILABLE_KEEP_MS, [this]() { this->release_available_(); });
}

void PackageManager::release_available_() {
  if (this->available_ == nullptr || this->refreshing_ || this->queue_count_ > 0)
    return;
  for (size_t i = 0; i < this->available_cap_; i++)
    free_features(this->available_[i]);
  RAMAllocator<AvailablePackage>(RAMAllocator<AvailablePackage>::ALLOC_EXTERNAL).deallocate(this->available_,
                                                                                              this->available_cap_);
  this->available_ = nullptr;
  this->available_count_ = 0;
  this->available_cap_ = 0;
}

bool PackageManager::queued_(const char *name) {
  for (size_t i = 0; i < this->queue_count_; i++) {
    if (std::strncmp(this->queue_[i], name, sizeof(this->queue_[i])) == 0)
      return true;
  }
  return false;
}

enum class GroupPick : uint8_t { PRESENT, PICK, MISSING };

template<typename P, typename A>
static GroupPick pick_alternative(const char *group, size_t len, const char *prefer, P &&present, A &&available,
                                  char *pick, size_t pick_size) {
  bool found = false;
  bool preferred = false;
  pick[0] = '\0';
  each_alternative(group, len, [&](const char *alt) {
    if (present(alt)) {
      found = true;
      return false;
    }
    if (!preferred && available(alt)) {
      const bool wanted = name_listed(prefer, std::strlen(prefer), alt, std::strlen(alt));
      if (pick[0] == '\0' || wanted) {
        copy_field(pick, pick_size, alt);
        preferred = wanted;
      }
    }
    return true;
  });
  if (found)
    return GroupPick::PRESENT;
  return pick[0] != '\0' ? GroupPick::PICK : GroupPick::MISSING;
}

bool PackageManager::queue_group_(const char *owner, const char *group, size_t len, const char *selection,
                                  uint16_t depth) {
  char pick[sizeof(StoreEntry::name)];
  const GroupPick found = pick_alternative(
      group, len, selection_prefer(selection),
      [this](const char *alt) { return this->find_(alt) != nullptr || this->queued_(alt); },
      [this](const char *alt) { return this->find_available_(alt) != nullptr; }, pick, sizeof(pick));
  if (found == GroupPick::PRESENT)
    return true;
  if (found == GroupPick::MISSING)
    return this->refuse_("%s needs %.*s, which is not in the repositories", owner, static_cast<int>(len), group);
  return this->queue_add_(pick, depth + 1);
}

bool PackageManager::queue_add_(const char *name, uint16_t depth) {
  if (depth >= this->queue_cap_)
    return this->refuse_("%s: dependency loop", name);
  const AvailablePackage *pkg = this->find_available_(name);
  if (pkg == nullptr)
    return this->refuse_("%s is not in the repositories", name);
  storage::RamBuffer stored;
  size_t stored_size = 0;
  const char *selection = pkg->features != nullptr ? this->selection_text_(name, stored, &stored_size) : nullptr;
  if (!each_group(pkg->depends, std::strlen(pkg->depends), [this, name, selection, depth](const char *group, size_t len, bool) {
        return this->queue_group_(name, group, len, selection, depth);
      }))
    return false;
  bool ok = true;
  each_feature(pkg->features, [&](const PackageFeature &feature) {
    if (!feature_active(pkg->features, feature, selection))
      return true;
    ok = each_group(feature.depends, feature.depends_len, [&](const char *group, size_t len, bool) {
      return this->queue_group_(name, group, len, selection, depth);
    });
    return ok;
  });
  if (!ok)
    return false;
  if (this->queue_count_ >= this->queue_cap_)
    return this->refuse_("%s: dependency loop", name);
  copy_field(this->queue_[this->queue_count_++], sizeof(this->queue_[0]), name);
  return true;
}

struct PlanList {
  char (*names)[sizeof(StoreEntry::name)]{nullptr};
  size_t count{0};
  size_t cap{0};
  bool missing{false};
};

void PackageManager::plan_group_(const char *group, size_t len, const char *prefer, PlanList &plan, uint16_t depth) {
  char pick[sizeof(StoreEntry::name)];
  const GroupPick found = pick_alternative(
      group, len, prefer,
      [this, &plan](const char *alt) {
        for (size_t i = 0; i < plan.count; i++) {
          if (std::strncmp(plan.names[i], alt, sizeof(plan.names[i])) == 0)
            return true;
        }
        return this->find_(alt) != nullptr;
      },
      [this](const char *alt) { return this->find_available_(alt) != nullptr; }, pick, sizeof(pick));
  if (found == GroupPick::MISSING)
    plan.missing = true;
  if (found == GroupPick::PICK)
    this->plan_add_(pick, plan, depth + 1);
}

void PackageManager::plan_add_(const char *name, PlanList &plan, uint16_t depth) {
  if (depth >= plan.cap)
    return;
  const AvailablePackage *pkg = this->find_available_(name);
  if (pkg == nullptr) {
    plan.missing = true;
    return;
  }
  each_group(pkg->depends, std::strlen(pkg->depends), [&](const char *group, size_t len, bool) {
    this->plan_group_(group, len, "", plan, depth);
    return true;
  });
  each_feature(pkg->features, [&](const PackageFeature &feature) {
    if (feature.on) {
      each_group(feature.depends, feature.depends_len, [&](const char *group, size_t len, bool) {
        this->plan_group_(group, len, "", plan, depth);
        return true;
      });
    }
    return true;
  });
  if (plan.count < plan.cap)
    copy_field(plan.names[plan.count++], sizeof(plan.names[0]), name);
}

std::string PackageManager::plan_install(const std::string &depends, const std::string &prefer, bool *unavailable) {
  if (unavailable != nullptr)
    *unavailable = false;
  std::string out;
  if (this->available_ == nullptr || !this->open_())
    return out;
  using PlanName = char[sizeof(StoreEntry::name)];
  RAMAllocator<PlanName> names(RAMAllocator<PlanName>::ALLOC_EXTERNAL);
  PlanList plan;
  plan.cap = this->available_count_ > 0 ? this->available_count_ : 1;
  plan.names = names.allocate(plan.cap);
  if (plan.names == nullptr)
    return out;
  each_group(depends.c_str(), depends.size(), [&](const char *group, size_t len, bool) {
    this->plan_group_(group, len, prefer.c_str(), plan, 0);
    return true;
  });
  for (size_t i = 0; i < plan.count; i++) {
    if (i > 0)
      out += ',';
    out += plan.names[i];
  }
  names.deallocate(plan.names, plan.cap);
  if (unavailable != nullptr)
    *unavailable = plan.missing;
  return out;
}

bool PackageManager::queue_open_(const char *name) {
  using QueueName = char[sizeof(StoreEntry::name)];
  this->queue_cap_ = this->available_count_ > 0 ? this->available_count_ : 1;
  this->queue_ = RAMAllocator<QueueName>(RAMAllocator<QueueName>::ALLOC_EXTERNAL).allocate(this->queue_cap_);
  if (this->queue_ == nullptr)
    return this->refuse_("%s: no PSRAM for the install queue", name);
  this->clear_chain();
  this->chain_size_ = this->queue_cap_ * sizeof(QueueName);
  this->chain_ = RAMAllocator<char>(RAMAllocator<char>::ALLOC_EXTERNAL).allocate(this->chain_size_);
  if (this->chain_ != nullptr) {
    this->chain_[0] = '\0';
  } else {
    this->chain_size_ = 0;
  }
  return true;
}

bool PackageManager::install_selected(const std::string &name, const std::string &features, const std::string &prefer) {
  if (!this->choice_set_(name, features, prefer))
    return false;
  const bool ok = this->install_from_repo(name);
  if (!ok)
    this->choice_free_();
  return ok;
}

bool PackageManager::install_from_repo(const std::string &name) {
  this->last_error_[0] = '\0';
  if (this->installing_ || this->queue_count_ > 0)
    return this->refuse_("%s: not installed, %s is still being installed", name.c_str(), this->pending_name_);
  if (this->refreshing_)
    return this->refuse_("%s: not installed, the repositories are being refreshed", name.c_str());
  if (this->available_ == nullptr)
    return this->refuse_("%s: no repository index loaded, refresh first", name.c_str());
  if (name.empty() || name.size() >= sizeof(AvailablePackage::name))
    return this->refuse_("Install refused: invalid package name '%s'", name.c_str());
  if (!this->open_())
    return false;
  if (!this->queue_open_(name.c_str()))
    return false;
  if (!this->queue_add_(name.c_str(), 0)) {
    this->queue_end_();
    return false;
  }
  this->queue_pos_ = 0;
  this->cancel_timeout(AVAILABLE_TIMEOUT);
  return this->queue_next_();
}

bool PackageManager::download(const std::string &name, const std::string &requested) {
  this->last_error_[0] = '\0';
  const std::string folder =
      requested.empty() && this->download_folder() != nullptr ? std::string(this->download_folder()) : requested;
  if (this->installing_ || this->queue_count_ > 0)
    return this->refuse_("%s: not downloaded, %s is being installed", name.c_str(), this->pending_name_);
  if (this->refreshing_)
    return this->refuse_("%s: not downloaded, the repositories are being refreshed", name.c_str());
  if (folder.empty() || folder[0] != '/')
    return this->refuse_("%s: download refused, '%s' is not an absolute folder", name.c_str(), folder.c_str());
  const AvailablePackage *pkg = this->find_available_(name.c_str());
  if (pkg == nullptr)
    return this->refuse_("%s is not in the repositories", name.c_str());
  char rel[REL_LEN];
  storage::PathStorage *dst = this->storage_at_(folder.c_str(), rel, sizeof(rel), pkg->filename);
  const int n = snprintf(this->pending_file_, sizeof(this->pending_file_), "%s/%s", folder.c_str(), pkg->filename);
  if (dst == nullptr || n <= 0 || static_cast<size_t>(n) >= sizeof(this->pending_file_))
    return this->refuse_("%s: no storage for %s", name.c_str(), folder.c_str());
  char build[12];
  snprintf(build, sizeof(build), "/%08" PRIx32 "/", core_abi_id());
  std::string url = this->repos_[pkg->repo].url;
  url += build;
  url += pkg->filename;
  copy_field(this->pending_name_, sizeof(this->pending_name_), name.c_str());
  StorageError err = this->download_(url, dst, rel, pkg->has_sha256 ? pkg->sha256 : nullptr);
  if (err != StorageError::STORAGE_ERROR_OK)
    return this->refuse_("%s: download not started: %s", name.c_str(), storage::error_to_string(err));
  this->download_only_ = true;
  this->installing_ = true;
  this->changed_();
  return true;
}

bool PackageManager::queue_next_() {
  if (this->queue_pos_ >= this->queue_count_) {
    if (this->choice_ != nullptr && this->choice_->apply)
      this->features_commit_();
    this->queue_end_();
    return true;
  }
  const char *name = this->queue_[this->queue_pos_++];
  const AvailablePackage *pkg = this->find_available_(name);
  if (pkg == nullptr) {
    this->refuse_("%s is not in the repositories", name);
    this->queue_end_();
    return false;
  }
  if (this->chain_ != nullptr) {
    const size_t used = std::strlen(this->chain_);
    snprintf(this->chain_ + used, this->chain_size_ - used, "%s%s", used == 0 ? "" : ",", name);
  }
  char build[12];
  snprintf(build, sizeof(build), "/%08" PRIx32 "/", core_abi_id());
  std::string url = this->repos_[pkg->repo].url;
  url += build;
  url += pkg->filename;
  if (!this->install_(url, name, pkg->version, pkg->abi, SettingsTarget::PREFERENCES, "",
                      pkg->has_sha256 ? pkg->sha256 : nullptr)) {
    this->queue_end_();
    return false;
  }
  return true;
}

int PackageManager::download_progress() const {
  if (!this->installing_ || this->container_ == nullptr || this->container_->content_length == 0)
    return -1;
  return static_cast<int>(static_cast<uint64_t>(this->container_->get_bytes_read()) * 100 /
                          this->container_->content_length);
}

bool PackageManager::cancel_install() {
  this->last_error_[0] = '\0';
  if (!this->installing_ && this->queue_count_ == 0)
    return this->refuse_("Nothing is being installed");
  this->queue_count_ = this->queue_pos_;
  if (this->container_ == nullptr || this->dl_ == nullptr)
    return this->refuse_("%s: being written, it finishes", this->pending_name_);
  this->cancel_ = true;
  return true;
}

void PackageManager::queue_end_() {
  this->queue_count_ = 0;
  this->queue_pos_ = 0;
  if (this->queue_ != nullptr) {
    using QueueName = char[sizeof(StoreEntry::name)];
    RAMAllocator<QueueName>(RAMAllocator<QueueName>::ALLOC_EXTERNAL).deallocate(this->queue_, this->queue_cap_);
    this->queue_ = nullptr;
  }
  this->choice_free_();
  this->keep_available_();
  if (this->restoring_ && this->restore_busy_) {
    this->restore_busy_ = false;
    this->defer([this]() { this->restore_next_(); });
  }
}
#endif

static esp_err_t settings_open(const char *ns, bool write, nvs_handle_t *handle) {
#ifdef USE_ESP32_PREFERENCES_STORAGE
  return preferences::open_namespace(ns, write, handle);
#else
  return nvs_open(ns, write ? NVS_READWRITE : NVS_READONLY, handle);
#endif
}

static const char *const RESTORE_NS = "pm_restore";
static const char *const RESTORE_KEY = "list";
static constexpr size_t RESTORE_MAX = 64;

void PackageManager::restore_free_() {
  if (this->restore_list_ != nullptr)
    RAMAllocator<RestoreName>(RAMAllocator<RestoreName>::ALLOC_EXTERNAL).deallocate(this->restore_list_, RESTORE_MAX);
  this->restore_list_ = nullptr;
  this->restore_count_ = 0;
}

const char *PackageManager::restore_name(size_t index) const {
  return index < this->restore_count_ ? this->restore_list_[index] : "";
}

void PackageManager::restore_note(const char *name) {
  if (std::strncmp(name, "lib_", 4) == 0 || std::strncmp(name, "comp_", 5) == 0)
    return;
  if (this->restore_list_ == nullptr)
    this->restore_list_ = RAMAllocator<RestoreName>(RAMAllocator<RestoreName>::ALLOC_EXTERNAL).allocate(RESTORE_MAX);
  if (this->restore_list_ == nullptr || this->restore_count_ >= RESTORE_MAX)
    return;
  for (size_t i = 0; i < this->restore_count_; i++) {
    if (std::strcmp(this->restore_list_[i], name) == 0)
      return;
  }
  snprintf(this->restore_list_[this->restore_count_++], sizeof(RestoreName), "%s", name);
  if (!this->restore_loading_)
    this->restore_save_();
}

void PackageManager::restore_save_() {
  RAMAllocator<char> chars(RAMAllocator<char>::ALLOC_EXTERNAL);
  if (this->restore_text_ != nullptr) {
    chars.deallocate(this->restore_text_, this->restore_text_size_);
    this->restore_text_ = nullptr;
    this->restore_text_size_ = 0;
  }
  if (this->restore_count_ > 0) {
    this->restore_text_size_ = this->restore_count_ * sizeof(RestoreName);
    this->restore_text_ = chars.allocate(this->restore_text_size_);
    if (this->restore_text_ == nullptr) {
      this->restore_text_size_ = 0;
      return;
    }
    size_t used = 0;
    for (size_t i = 0; i < this->restore_count_; i++)
      used += static_cast<size_t>(snprintf(this->restore_text_ + used, this->restore_text_size_ - used, "%s%s",
                                           i == 0 ? "" : ",", this->restore_list_[i]));
  }
  this->restore_item_ = storage::KvItem{RESTORE_KEY, this->restore_text_};
  if (this->kv_batch_(RESTORE_NS, &this->restore_item_, 1, [](StorageError) {}))
    return;
  nvs_handle_t handle = 0;
  if (settings_open(RESTORE_NS, true, &handle) != ESP_OK)
    return;
  if (this->restore_text_ != nullptr) {
    nvs_set_str(handle, RESTORE_KEY, this->restore_text_);
  } else {
    nvs_erase_key(handle, RESTORE_KEY);
  }
  nvs_commit(handle);
  nvs_close(handle);
}

void PackageManager::restore_load_() {
  nvs_handle_t handle = 0;
  if (settings_open(RESTORE_NS, false, &handle) != ESP_OK)
    return;
  size_t length = 0;
  if (nvs_get_str(handle, RESTORE_KEY, nullptr, &length) == ESP_OK && length > 1) {
    RAMAllocator<char> chars(RAMAllocator<char>::ALLOC_EXTERNAL);
    char *text = chars.allocate(length);
    if (text != nullptr) {
      if (nvs_get_str(handle, RESTORE_KEY, text, &length) == ESP_OK) {
        this->restore_loading_ = true;
        for (char *name = text; name != nullptr && *name != '\0';) {
          char *comma = std::strchr(name, ',');
          if (comma != nullptr)
            *comma++ = '\0';
          this->restore_note(name);
          name = comma;
        }
        this->restore_loading_ = false;
      }
      chars.deallocate(text, length);
    }
  }
  nvs_close(handle);
}

void PackageManager::restore_dismiss() {
  this->restore_free_();
  this->restore_save_();
  this->changed_();
}

bool PackageManager::kv_batch_(const char *ns, const storage::KvItem *items, size_t count,
                               std::function<void(StorageError)> &&done) {
#ifdef USE_ESP32_PREFERENCES_STORAGE
  return storage::global_storage_worker != nullptr &&
         storage::global_storage_worker->async_kv_batch(preferences::settings_store(), ns, items, count,
                                                        std::move(done)) == StorageError::STORAGE_ERROR_OK;
#else
  return false;
#endif
}

void PackageManager::files_save_(const Package &pkg, const char *files, const char *key) {
  char ns[NVS_NS_NAME_MAX_SIZE];
  settings_namespace(pkg, ns, sizeof(ns));
  nvs_handle_t handle = 0;
  if (settings_open(ns, true, &handle) != ESP_OK)
    return;
  if (nvs_set_str(handle, key, files) == ESP_OK)
    nvs_commit(handle);
  nvs_close(handle);
}

static const storage::KvItem ERASED_KEYS[] = {{DIR_KEY, nullptr},
                                              {FILES_KEY, nullptr},
                                              {OPTIONS_KEY, nullptr},
                                              {TITLE_KEY, nullptr},
                                              {SECTION_KEY, nullptr},
                                              {ICON_KEY, nullptr},
                                              {FEATURES_KEY, nullptr},
                                              {SELECTION_KEY, nullptr}};

void PackageManager::files_erase_(const Package &pkg, bool with_dir) {
  char ns[NVS_NS_NAME_MAX_SIZE];
  settings_namespace(pkg, ns, sizeof(ns));
  const storage::KvItem *items = with_dir ? ERASED_KEYS : ERASED_KEYS + 1;
  const size_t count = sizeof(ERASED_KEYS) / sizeof(ERASED_KEYS[0]) - (with_dir ? 0 : 1);
  if (this->kv_batch_(ns, items, count, [](StorageError) {}))
    return;
  nvs_handle_t handle = 0;
  if (settings_open(ns, true, &handle) != ESP_OK)
    return;
  for (size_t i = 0; i < count; i++)
    nvs_erase_key(handle, items[i].key);
  nvs_commit(handle);
  nvs_close(handle);
}

bool PackageManager::files_read_(const Package &pkg, const char *key, storage::RamBuffer &data, size_t *size) {
  return this->text_read_(pkg.name, key, data, size);
}

bool PackageManager::text_read_(const char *name, const char *key, storage::RamBuffer &data, size_t *size) {
  *size = 0;
  char ns[NVS_NS_NAME_MAX_SIZE];
  name_namespace(name, ns, sizeof(ns));
  nvs_handle_t handle = 0;
  if (settings_open(ns, false, &handle) != ESP_OK)
    return false;
  size_t len = 0;
  bool ok = nvs_get_str(handle, key, nullptr, &len) == ESP_OK && len > 0;
  if (ok) {
    uint8_t *buf = RAMAllocator<uint8_t>(RAMAllocator<uint8_t>::ALLOC_EXTERNAL).allocate(len);
    data = storage::RamBuffer(buf, storage::RamBufferDeleter{len});
    ok = buf != nullptr && nvs_get_str(handle, key, reinterpret_cast<char *>(buf), &len) == ESP_OK;
  }
  nvs_close(handle);
  if (ok)
    *size = len - 1;
  return ok;
}

static size_t next_line(const char *text, size_t len, size_t pos, size_t *end) {
  const char *nl = static_cast<const char *>(std::memchr(text + pos, '\n', len - pos));
  *end = nl != nullptr ? static_cast<size_t>(nl - text) : len;
  return *end + 1;
}

static size_t split_tabs(const char *line, size_t len, const char **fields, size_t *lens, size_t max) {
  size_t count = 0;
  size_t start = 0;
  for (size_t i = 0; i <= len && count < max; i++) {
    if (i == len || line[i] == '\t') {
      fields[count] = line + start;
      lens[count] = i - start;
      count++;
      start = i + 1;
    }
  }
  return count;
}

int PackageManager::option_line_(const Package &pkg, const char *path, char *line, size_t len) {
  storage::RamBuffer data;
  size_t size = 0;
  if (!this->files_read_(pkg, OPTIONS_KEY, data, &size))
    return -1;
  const char *text = reinterpret_cast<const char *>(data.get());
  const size_t path_len = std::strlen(path);
  int index = 0;
  for (size_t pos = 0, end = 0; pos < size; pos = next_line(text, size, pos, &end), index++) {
    next_line(text, size, pos, &end);
    if (end - pos > path_len && text[pos + path_len] == '\t' && std::memcmp(text + pos, path, path_len) == 0) {
      const size_t n = std::min<size_t>(end - pos, len - 1);
      std::memcpy(line, text + pos, n);
      line[n] = '\0';
      return index;
    }
  }
  return -1;
}

static bool option_allowed(const char *kind, size_t kind_len, const char *allowed, size_t allowed_len,
                           const std::string &value) {
  auto is = [&](const char *name) { return kind_len == std::strlen(name) && std::memcmp(kind, name, kind_len) == 0; };
  if (value.empty() || value.size() > SETTING_VALUE_MAX || value.find('\n') != std::string::npos)
    return false;
  if (is("bool"))
    return value == "true" || value == "false";
  if (is("int") || is("float")) {
    char *stop = nullptr;
    const double number = std::strtod(value.c_str(), &stop);
    if (stop == value.c_str() || *stop != '\0' || (is("int") && value.find('.') != std::string::npos))
      return false;
    const char *dots = allowed_len > 0 ? static_cast<const char *>(std::memchr(allowed, '.', allowed_len)) : nullptr;
    if (dots == nullptr || dots + 1 >= allowed + allowed_len || dots[1] != '.')
      return true;
    if (dots > allowed && number < std::strtod(std::string(allowed, dots - allowed).c_str(), nullptr))
      return false;
    if (dots + 2 < allowed + allowed_len &&
        number > std::strtod(std::string(dots + 2, allowed + allowed_len - dots - 2).c_str(), nullptr))
      return false;
    return true;
  }
  if (is("enum") || is("pin")) {
    size_t start = 0;
    for (size_t i = 0; i <= allowed_len; i++) {
      if (i == allowed_len || allowed[i] == ',') {
        if (i - start == value.size() && std::memcmp(allowed + start, value.data(), value.size()) == 0)
          return true;
        start = i + 1;
      }
    }
    return false;
  }
  return true;
}

bool PackageManager::set_option(const std::string &name, const std::string &path, const std::string &value) {
  Package *pkg = this->installed_or_refuse_(name);
  if (pkg == nullptr)
    return false;
  RAMAllocator<char> chars(RAMAllocator<char>::ALLOC_EXTERNAL);
  char *line = chars.allocate(OPTIONS_MAX);
  if (line == nullptr)
    return this->refuse_("%s: no memory for its options", name.c_str());
  const int index = this->option_line_(*pkg, path.c_str(), line, OPTIONS_MAX);
  const char *fields[5];
  size_t lens[5];
  const size_t count = index < 0 ? 0 : split_tabs(line, std::strlen(line), fields, lens, 5);
  const bool editable = count == 5 && lens[4] == 1 && fields[4][0] == '1';
  bool ok = editable && option_allowed(fields[1], lens[1], fields[3], lens[3], value);
  chars.deallocate(line, OPTIONS_MAX);
  if (index < 0)
    return this->refuse_("%s has no option %s", name.c_str(), path.c_str());
  if (!editable)
    return this->refuse_("%s: %s cannot be changed on the device", name.c_str(), path.c_str());
  if (!ok)
    return this->refuse_("%s: %s is no valid value for %s", name.c_str(), value.c_str(), path.c_str());
  char key[SETTING_KEY_MAX + 1];
  snprintf(key, sizeof(key), "o%d", index);
  if (this->setting_set(*pkg, key, value.c_str()) != 0)
    return this->refuse_("%s: option %s not saved", name.c_str(), path.c_str());
  ESP_LOGI(TAG, "%s: %s = %s", pkg->name, path.c_str(), value.c_str());
  if (pkg->enabled)
    this->request_stop_(*pkg, AfterStop::RESTART);
  return true;
}

bool PackageManager::group_installed_(const char *group, size_t len) {
  bool found = false;
  each_alternative(group, len, [this, &found](const char *alt) {
    found = this->find_(alt) != nullptr;
    return !found;
  });
  return found;
}

const char *PackageManager::selection_text_(const char *name, storage::RamBuffer &stored, size_t *size) {
  if (this->choice_ != nullptr && std::strncmp(this->choice_->name, name, sizeof(this->choice_->name)) == 0)
    return this->choice_->text;
  return this->text_read_(name, SELECTION_KEY, stored, size) ? reinterpret_cast<const char *>(stored.get()) : nullptr;
}

bool PackageManager::features_merge_(const char *name, const char *features, const char *selection, char *depends,
                                     size_t cap) {
  char *soft = std::strchr(depends, ';');
  if (soft != nullptr)
    *soft = '\0';
  const size_t base = std::strlen(depends);
  size_t used = base;
  bool fits = true;
  each_feature(features, [&](const PackageFeature &feature) {
    if (!feature_active(features, feature, selection))
      return true;
    if (!each_group(feature.depends, feature.depends_len,
                    [this](const char *group, size_t len, bool) { return this->group_installed_(group, len); })) {
      ESP_LOGI(TAG, "%s: feature %.*s off, its packages are not installed", name, static_cast<int>(feature.id_len), feature.id);
      return true;
    }
    fits = each_group(feature.depends, feature.depends_len, [&](const char *group, size_t len, bool) {
      const bool listed = !each_group(depends, used, [group, len](const char *known, size_t known_len, bool) {
        return known_len != len || std::memcmp(known, group, len) != 0;
      });
      if (listed)
        return true;
      if (used + 1 + len >= cap)
        return false;
      depends[used] = used == base ? ';' : ',';
      std::memcpy(depends + used + 1, group, len);
      used += 1 + len;
      depends[used] = '\0';
      return true;
    });
    return fits;
  });
  if (!fits)
    ESP_LOGE(TAG, "%s: the selected features need more dependencies than the package store holds", name);
  return fits;
}

void PackageManager::features_commit_() {
  Package *pkg = this->choice_ != nullptr ? this->find_(this->choice_->name) : nullptr;
  if (pkg == nullptr)
    return;
  storage::RamBuffer stored;
  size_t size = 0;
  if (!this->text_read_(pkg->name, FEATURES_KEY, stored, &size)) {
    this->refuse_("%s has no optional features", pkg->name);
    return;
  }
  char depends[sizeof(StoreEntry::depends)];
  copy_field(depends, sizeof(depends), pkg->depends);
  if (!this->features_merge_(pkg->name, reinterpret_cast<const char *>(stored.get()), this->choice_->text, depends,
                             sizeof(depends))) {
    this->refuse_("%s: features not changed, too many dependencies", pkg->name);
    return;
  }
  if (std::strncmp(depends, pkg->depends, sizeof(depends)) != 0) {
    copy_field(pkg->depends, sizeof(pkg->depends), depends);
    this->write_entry_(*pkg);
  }
  if (this->setting_set(*pkg, SELECTION_KEY, this->choice_->text) != 0) {
    this->refuse_("%s: feature selection not saved", pkg->name);
    return;
  }
  ESP_LOGI(TAG, "%s: features %s", pkg->name, this->choice_->text);
  if (pkg->enabled) {
    this->enable_with_depends_(*pkg, 0);
    this->request_stop_(*pkg, AfterStop::RESTART);
    if (!safe_mode_active())
      this->load();
  }
}

bool PackageManager::choice_set_(const std::string &name, const std::string &features, const std::string &prefer) {
  this->last_error_[0] = '\0';
  bool busy = this->installing_ || this->choice_ != nullptr;
#ifdef USE_PACKAGE_MANAGER_HTTP
  busy = busy || this->queue_count_ > 0 || this->refreshing_;
#endif
  if (busy)
    return this->refuse_("%s: not changed, the package manager is busy", name.c_str());
  if (name.empty() || name.size() >= sizeof(StoreEntry::name) || features.size() + prefer.size() + 1 > SELECTION_MAX ||
      features.find_first_of(";\n") != std::string::npos || prefer.find_first_of(";\n") != std::string::npos)
    return this->refuse_("%s: invalid feature selection", name.c_str());
  InstallChoice *choice = RAMAllocator<InstallChoice>(RAMAllocator<InstallChoice>::ALLOC_EXTERNAL).allocate(1);
  if (choice == nullptr)
    return this->refuse_("%s: no PSRAM for the feature selection", name.c_str());
  copy_field(choice->name, sizeof(choice->name), name.c_str());
  for (char *c = choice->name; *c != '\0'; c++)
    *c = *c == '-' ? '_' : *c;
  snprintf(choice->text, sizeof(choice->text), "%s;%s", features.c_str(), prefer.c_str());
  choice->apply = false;
  this->choice_ = choice;
  return true;
}

void PackageManager::choice_free_() {
  if (this->choice_ != nullptr)
    RAMAllocator<InstallChoice>(RAMAllocator<InstallChoice>::ALLOC_EXTERNAL).deallocate(this->choice_, 1);
  this->choice_ = nullptr;
}

bool PackageManager::set_features(const std::string &name, const std::string &features, const std::string &prefer) {
  Package *pkg = this->installed_or_refuse_(name);
  if (pkg == nullptr)
    return false;
  storage::RamBuffer stored;
  size_t size = 0;
  if (!this->text_read_(pkg->name, FEATURES_KEY, stored, &size) || size == 0)
    return this->refuse_("%s has no optional features", pkg->name);
  if (!this->choice_set_(pkg->name, features, prefer))
    return false;
  this->choice_->apply = true;
  const char *definition = reinterpret_cast<const char *>(stored.get());
  bool missing = false;
  each_feature(definition, [&](const PackageFeature &feature) {
    if (!feature_active(definition, feature, this->choice_->text))
      return true;
    missing = !each_group(feature.depends, feature.depends_len,
                          [this](const char *group, size_t len, bool) { return this->group_installed_(group, len); });
    return !missing;
  });
  if (!missing) {
    this->features_commit_();
    this->choice_free_();
    return this->last_error_[0] == '\0';
  }
#ifdef USE_PACKAGE_MANAGER_HTTP
  if (this->available_ == nullptr) {
    this->choice_free_();
    return this->refuse_("%s: no repository index loaded, refresh first", pkg->name);
  }
  if (!this->queue_open_(pkg->name)) {
    this->choice_free_();
    return false;
  }
  bool ok = true;
  each_feature(definition, [&](const PackageFeature &feature) {
    if (!feature_active(definition, feature, this->choice_->text))
      return true;
    ok = each_group(feature.depends, feature.depends_len, [&](const char *group, size_t len, bool) {
      return this->queue_group_(pkg->name, group, len, this->choice_->text, 0);
    });
    return ok;
  });
  if (!ok) {
    this->queue_end_();
    return false;
  }
  this->queue_pos_ = 0;
  this->cancel_timeout(AVAILABLE_TIMEOUT);
  return this->queue_next_();
#else
  this->choice_free_();
  return this->refuse_("%s: the packages of the selected features are not installed", pkg->name);
#endif
}

bool PackageManager::features_text(const std::string &name, std::string &definition, std::string &selection) {
  definition.clear();
  selection.clear();
  if (!this->open_())
    return false;
#ifdef USE_PACKAGE_MANAGER_HTTP
  const AvailablePackage *available = this->find_available_(name.c_str());
  if (available != nullptr && available->features != nullptr)
    definition = available->features;
#endif
  storage::RamBuffer data;
  size_t size = 0;
  if (definition.empty() && this->text_read_(name.c_str(), FEATURES_KEY, data, &size))
    definition.assign(reinterpret_cast<const char *>(data.get()), size);
  storage::RamBuffer chosen;
  if (this->text_read_(name.c_str(), SELECTION_KEY, chosen, &size))
    selection.assign(reinterpret_cast<const char *>(chosen.get()), size);
  return !definition.empty();
}

#ifdef USE_JSON
void PackageManager::dump_files(const std::string &name, JsonObject root) {
  root["name"] = name;
  JsonArray list = root["files"].to<JsonArray>();
  const Package *pkg = this->find_(name.c_str());
  root["installed"] = pkg != nullptr;
  if (pkg == nullptr)
    return;
  storage::RamBuffer data;
  size_t size = 0;
  if (!this->files_read_(*pkg, FILES_KEY, data, &size))
    return;
  const char *text = reinterpret_cast<const char *>(data.get());
  for (size_t pos = 0, end = 0; pos < size; pos = next_line(text, size, pos, &end)) {
    next_line(text, size, pos, &end);
    if (end > pos)
      list.add(std::string(text + pos, end - pos));
  }
}

void PackageManager::dump_options(const std::string &name, JsonObject root) {
  root["name"] = name;
  JsonArray list = root["options"].to<JsonArray>();
  const Package *pkg = this->find_(name.c_str());
  root["installed"] = pkg != nullptr;
  if (pkg == nullptr)
    return;
  storage::RamBuffer data;
  size_t size = 0;
  if (!this->files_read_(*pkg, OPTIONS_KEY, data, &size))
    return;
  const char *text = reinterpret_cast<const char *>(data.get());
  int index = 0;
  for (size_t pos = 0, end = 0; pos < size; pos = next_line(text, size, pos, &end), index++) {
    next_line(text, size, pos, &end);
    const char *fields[5];
    size_t lens[5];
    if (split_tabs(text + pos, end - pos, fields, lens, 5) != 5)
      continue;
    JsonObject option = list.add<JsonObject>();
    option["path"] = std::string(fields[0], lens[0]);
    option["type"] = std::string(fields[1], lens[1]);
    option["value"] = std::string(fields[2], lens[2]);
    option["editable"] = lens[4] == 1 && fields[4][0] == '1';
    JsonArray allowed = option["allowed"].to<JsonArray>();
    size_t start = 0;
    for (size_t i = 0; i <= lens[3]; i++) {
      if (i == lens[3] || fields[3][i] == ',') {
        if (i > start)
          allowed.add(std::string(fields[3] + start, i - start));
        start = i + 1;
      }
    }
    char key[SETTING_KEY_MAX + 1];
    snprintf(key, sizeof(key), "o%d", index);
    char set[SETTING_VALUE_MAX + 1];
    if (this->setting_get(*pkg, key, set, sizeof(set)) > 0)
      option["set"] = set;
  }
}
#endif

int PackageManager::setting_get(const Package &pkg, const char *key, char *out, size_t len) {
  if (key == nullptr || key[0] == '\0' || std::strlen(key) > SETTING_KEY_MAX || out == nullptr || len == 0)
    return -1;
  char ns[NVS_NS_NAME_MAX_SIZE];
  settings_namespace(pkg, ns, sizeof(ns));
  nvs_handle_t handle = 0;
  if (settings_open(ns, false, &handle) != ESP_OK)
    return -1;
  size_t size = len;
  esp_err_t err = nvs_get_str(handle, key, out, &size);
  nvs_close(handle);
  return err == ESP_OK ? static_cast<int>(size > 0 ? size - 1 : 0) : -1;
}

int PackageManager::setting_set(const Package &pkg, const char *key, const char *value) {
  if (key == nullptr || key[0] == '\0' || std::strlen(key) > SETTING_KEY_MAX || std::strchr(key, '=') != nullptr ||
      value == nullptr || std::strlen(value) > SETTING_VALUE_MAX || std::strchr(value, '\n') != nullptr)
    return -1;
  char ns[NVS_NS_NAME_MAX_SIZE];
  settings_namespace(pkg, ns, sizeof(ns));
  struct Pending {
    storage::KvItem item;
    char key[SETTING_KEY_MAX + 1];
    char value[SETTING_VALUE_MAX + 1];
  };
  RAMAllocator<Pending> allocator(RAMAllocator<Pending>::ALLOC_EXTERNAL);
  Pending *pending = allocator.allocate(1);
  if (pending != nullptr) {
    std::strcpy(pending->key, key);
    std::strcpy(pending->value, value);
    pending->item = storage::KvItem{pending->key, pending->value};
    if (this->kv_batch_(ns, &pending->item, 1, [this, pending](StorageError) {
          RAMAllocator<Pending>(RAMAllocator<Pending>::ALLOC_EXTERNAL).deallocate(pending, 1);
          this->changed_();
        }))
      return 0;
    allocator.deallocate(pending, 1);
  }
  nvs_handle_t handle = 0;
  if (settings_open(ns, true, &handle) != ESP_OK)
    return -1;
  esp_err_t err = nvs_set_str(handle, key, value);
  if (err == ESP_OK)
    err = nvs_commit(handle);
  nvs_close(handle);
  return err == ESP_OK ? 0 : -1;
}

}

#endif
