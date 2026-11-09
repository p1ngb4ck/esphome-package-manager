#include "package_store.h"

#if defined(USE_ESP_IDF) && defined(USE_PACKAGE_MANAGER)

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <new>

#include <esp_cache.h>
#include <esp_mmu_map.h>
#include <esp_rom_crc.h>

#include "esphome/components/storage/storage_worker.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

namespace esphome::package_manager {

static const char *const TAG = "package_manager.store";
static const uint32_t CODE_VADDR = 0x43000000;
static constexpr uint32_t INDEX_HEADER = 12;

static RAMAllocator<uint8_t> blob_allocator() { return RAMAllocator<uint8_t>(RAMAllocator<uint8_t>::ALLOC_EXTERNAL); }

uint32_t StoreIndex::length_for(uint32_t sector_count, uint32_t entry_count) {
  return INDEX_HEADER + (sector_count * 2 + 3) / 4 * 4 + entry_count * sizeof(StoreEntry);
}

bool StoreIndex::head_ok(const StoreHead &head) {
  return head.magic == STORE_MAGIC && head.length >= INDEX_HEADER &&
         head.head_crc == esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&head), offsetof(StoreHead, head_crc));
}

void StoreIndex::seal(StoreHead &head) {
  head.head_crc = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&head), offsetof(StoreHead, head_crc));
}

void StoreIndex::bind_(uint32_t entry_count) {
  this->erases = reinterpret_cast<uint16_t *>(this->data + INDEX_HEADER);
  this->entries.items =
      reinterpret_cast<StoreEntry *>(this->data + INDEX_HEADER + (this->sectors * 2 + 3) / 4 * 4);
  this->entries.count = entry_count;
}

bool StoreIndex::init(uint32_t sector_count) {
  const uint32_t len = length_for(sector_count, 0);
  uint8_t *blob = blob_allocator().allocate(len);
  if (blob == nullptr)
    return false;
  std::memset(blob, 0, len);
  this->release();
  this->data = blob;
  this->length = len;
  this->sectors = sector_count;
  this->next = 0;
  this->offset = 0;
  this->stored = 0;
  this->bind_(0);
  return true;
}

bool StoreIndex::adopt(uint8_t *blob, uint32_t blob_length) {
  uint32_t head[3];
  if (blob_length < INDEX_HEADER)
    return false;
  std::memcpy(head, blob, INDEX_HEADER);
  if (length_for(head[2], head[1]) != blob_length)
    return false;
  this->release();
  this->data = blob;
  this->length = blob_length;
  this->next = head[0];
  this->sectors = head[2];
  this->bind_(head[1]);
  return true;
}

int StoreIndex::add() {
  for (uint32_t i = 0; i < this->entries.count; i++) {
    if (!this->entries[i].used)
      return static_cast<int>(i);
  }
  const uint32_t count = this->entries.count + 1;
  const uint32_t len = length_for(this->sectors, count);
  uint8_t *blob = blob_allocator().allocate(len);
  if (blob == nullptr)
    return -1;
  std::memcpy(blob, this->data, this->length);
  std::memset(blob + this->length, 0, len - this->length);
  blob_allocator().deallocate(this->data, this->length);
  this->data = blob;
  this->length = len;
  this->bind_(count);
  return static_cast<int>(count - 1);
}

void StoreIndex::release() {
  if (this->data != nullptr)
    blob_allocator().deallocate(this->data, this->length);
  this->data = nullptr;
  this->length = 0;
  this->erases = nullptr;
  this->entries = StoreEntries{};
}

void StoreIndex::serialize() {
  const uint32_t head[3] = {this->next, this->entries.count, this->sectors};
  std::memcpy(this->data, head, INDEX_HEADER);
}

uint32_t StoreIndex::crc() const { return esp_rom_crc32_le(0, this->data, this->length); }

bool StoreIndex::occupies(uint32_t first, uint32_t count, uint32_t skip_offset) const {
  for (const auto &entry : this->entries) {
    if (!entry.used || entry.offset == skip_offset)
      continue;
    const uint32_t start = entry.offset / STORE_SECTOR;
    const uint32_t end = start + (entry.size + STORE_SECTOR - 1) / STORE_SECTOR;
    if (first < end && start < first + count)
      return true;
  }
  if (this->stored != 0) {
    const uint32_t start = this->offset / STORE_SECTOR;
    const uint32_t end = start + (this->stored + STORE_SECTOR - 1) / STORE_SECTOR;
    if (first < end && start < first + count)
      return true;
  }
  return false;
}

StoreIndex *new_index() {
  StoreIndex *index = RAMAllocator<StoreIndex>(RAMAllocator<StoreIndex>::ALLOC_EXTERNAL).allocate(1);
  return index != nullptr ? new (index) StoreIndex() : nullptr;
}

void delete_index(StoreIndex *index) {
  if (index == nullptr)
    return;
  index->release();
  index->~StoreIndex();
  RAMAllocator<StoreIndex>(RAMAllocator<StoreIndex>::ALLOC_EXTERNAL).deallocate(index, 1);
}

bool PackageStore::load_(const StoreHead &head) {
  if (head.offset < FIRST_REGION_SECTOR * STORE_SECTOR || head.offset % STORE_SECTOR != 0 ||
      head.offset + head.length > this->partition_->size)
    return false;
  uint8_t *blob = blob_allocator().allocate(head.length);
  if (blob == nullptr)
    return false;
  if (esp_partition_read(this->partition_, head.offset, blob, head.length) != ESP_OK ||
      esp_rom_crc32_le(0, blob, head.length) != head.crc || !this->index_->adopt(blob, head.length) ||
      this->index_->sectors != this->sectors_) {
    if (this->index_->data != blob)
      blob_allocator().deallocate(blob, head.length);
    return false;
  }
  this->index_->offset = head.offset;
  this->index_->stored = head.length;
  return true;
}

bool PackageStore::open() {
  if (this->partition_ != nullptr)
    return true;
  const esp_partition_t *partition =
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "packages");
  if (partition == nullptr) {
    ESP_LOGE(TAG, "no 'packages' partition");
    return false;
  }
  if (partition->address % 0x10000 != 0) {
    ESP_LOGE(TAG, "'packages' partition not 64 KB aligned");
    return false;
  }
  StoreIndex *index = new_index();
  if (index == nullptr) {
    ESP_LOGE(TAG, "no PSRAM for the package index");
    return false;
  }
  this->partition_ = partition;
  this->raw_.set_partition(partition);
  this->index_ = index;
  this->sectors_ = partition->size / STORE_SECTOR;
  StoreHead heads[2]{};
  for (uint8_t copy = 0; copy < 2; copy++) {
    if (esp_partition_read(partition, copy * STORE_SECTOR, &heads[copy], sizeof(StoreHead)) != ESP_OK ||
        !StoreIndex::head_ok(heads[copy]))
      heads[copy].magic = 0;
  }
  const uint8_t newer = heads[1].magic != 0 && (heads[0].magic == 0 || heads[1].sequence > heads[0].sequence) ? 1 : 0;
  bool loaded = false;
  for (uint8_t i = 0; i < 2 && !loaded; i++) {
    const uint8_t copy = i == 0 ? newer : newer ^ 1;
    if (heads[copy].magic != 0 && this->load_(heads[copy])) {
      loaded = true;
      this->copy_ = copy;
      this->sequence_ = heads[copy].sequence;
    }
  }
  if (!loaded) {
    if (!index->init(this->sectors_)) {
      ESP_LOGE(TAG, "no PSRAM for the package index");
      delete_index(index);
      this->partition_ = nullptr;
      this->index_ = nullptr;
      return false;
    }
    index->next = FIRST_REGION_SECTOR * STORE_SECTOR;
    this->copy_ = 1;
    this->sequence_ = 0;
  }
  void *code = nullptr;
  esp_err_t err = esp_mmu_map_virt(CODE_VADDR, partition->address, partition->size, MMU_TARGET_FLASH0,
                                   static_cast<mmu_mem_caps_t>(MMU_MEM_CAP_EXEC | MMU_MEM_CAP_READ |
                                                               MMU_MEM_CAP_32BIT),
                                   0,
                                   &code);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "mapping the 'packages' partition failed: %s", esp_err_to_name(err));
    delete_index(index);
    this->partition_ = nullptr;
    this->index_ = nullptr;
    return false;
  }
  this->code_ = static_cast<const uint8_t *>(code);
  return true;
}

StoreEntry *PackageStore::find(const char *name) {
  for (auto &entry : this->index_->entries) {
    if (entry.used && std::strncmp(entry.name, name, sizeof(entry.name)) == 0)
      return &entry;
  }
  return nullptr;
}

StoreEntry *PackageStore::free_entry() {
  for (auto &entry : this->index_->entries) {
    if (!entry.used)
      return &entry;
  }
  return nullptr;
}

bool PackageStore::region_free_(uint32_t first, uint32_t count, uint32_t skip_offset) const {
  if (first < FIRST_REGION_SECTOR || first + count > this->sectors_)
    return false;
  if (this->pending_count_ != 0 && first < this->pending_first_ + this->pending_count_ &&
      this->pending_first_ < first + count)
    return false;
  if (this->writing_count_ != 0 && first < this->writing_first_ + this->writing_count_ &&
      this->writing_first_ < first + count)
    return false;
  return !this->index_->occupies(first, count, skip_offset);
}

bool PackageStore::find_(uint32_t count, uint32_t &found) const {
  if (count == 0 || this->sectors_ <= FIRST_REGION_SECTOR || count > this->sectors_ - FIRST_REGION_SECTOR)
    return false;
  const uint32_t span = this->sectors_ - FIRST_REGION_SECTOR;
  uint32_t start = this->index_->next / STORE_SECTOR;
  if (start < FIRST_REGION_SECTOR || start >= this->sectors_)
    start = FIRST_REGION_SECTOR;
  for (uint32_t step = 0; step < span; step++) {
    const uint32_t first = FIRST_REGION_SECTOR + (start - FIRST_REGION_SECTOR + step) % span;
    if (this->region_free_(first, count, UINT32_MAX)) {
      found = first;
      return true;
    }
  }
  return false;
}

void PackageStore::format(Done &&done) {
  const esp_partition_t *partition =
      this->partition_ != nullptr ? this->partition_
                                  : esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "packages");
  auto *worker = storage::global_storage_worker;
  if (partition == nullptr || worker == nullptr || this->busy_ || this->write_queued_ || this->commit_queued_) {
    if (done)
      done(false);
    return;
  }
  this->raw_.set_partition(partition);
  this->busy_ = true;
  this->done_ = std::move(done);
  const storage::StorageError e =
      worker->async_raw_erase(&this->raw_, 0, partition->size, [this](storage::StorageError err) {
        bool ok = err == storage::StorageError::STORAGE_ERROR_OK;
        if (ok && this->index_ != nullptr) {
          ok = this->index_->init(this->sectors_);
          if (ok) {
            this->index_->next = FIRST_REGION_SECTOR * STORE_SECTOR;
            this->copy_ = 1;
            this->sequence_ = 0;
            this->erased_offset_ = UINT32_MAX;
          }
        }
        this->finish_(ok);
      });
  if (e != storage::StorageError::STORAGE_ERROR_OK)
    this->finish_(false);
}

bool PackageStore::allocate(uint32_t size, uint32_t &offset) {
  const uint32_t count = (size + STORE_SECTOR - 1) / STORE_SECTOR;
  uint32_t first = 0;
  if (!this->find_(count, first))
    return false;
  offset = first * STORE_SECTOR;
  this->index_->next = offset + count * STORE_SECTOR;
  this->erased_offset_ = UINT32_MAX;
  this->pending_first_ = first;
  this->pending_count_ = count;
  return true;
}

void PackageStore::finish_(bool ok) {
  this->busy_ = false;
  Done done = std::move(this->done_);
  this->done_ = nullptr;
  if (done)
    done(ok);
  if (this->busy_)
    return;
  if (this->write_queued_) {
    this->write_queued_ = false;
    PendingWrite queued = std::move(this->pending_write_);
    this->pending_write_ = PendingWrite{};
    this->write_now_(queued.offset, queued.position, queued.data, queued.len, std::move(queued.done));
    return;
  }
  if (this->commit_queued_) {
    this->commit_queued_ = false;
    Done queued = std::move(this->commit_done_);
    this->commit_done_ = nullptr;
    Done failed = queued;
    if (!this->commit_now_(std::move(queued)) && failed)
      failed(false);
  }
}

void PackageStore::write(uint32_t offset, uint32_t position, const uint8_t *data, size_t len, Done &&done) {
  if (this->busy_ || this->write_queued_) {
    if (this->write_queued_) {
      if (done)
        done(false);
      return;
    }
    this->pending_write_ = PendingWrite{offset, position, data, len, std::move(done)};
    this->write_queued_ = true;
    return;
  }
  this->write_now_(offset, position, data, len, std::move(done));
}

void PackageStore::write_now_(uint32_t offset, uint32_t position, const uint8_t *data, size_t len, Done &&done) {
  auto *worker = storage::global_storage_worker;
  if (worker == nullptr) {
    if (done)
      done(false);
    return;
  }
  if (this->erased_offset_ != offset) {
    this->erased_offset_ = offset;
    this->erased_through_ = offset / STORE_SECTOR;
  }
  const uint32_t absolute = offset + position;
  const uint32_t erase_first = this->erased_through_;
  uint32_t erase_end = erase_first;
  while (erase_end * STORE_SECTOR < absolute + len)
    erase_end++;
  for (uint32_t sector = erase_first; sector < erase_end; sector++) {
    if (sector < this->index_->sectors && this->index_->erases[sector] != UINT16_MAX)
      this->index_->erases[sector]++;
  }
  this->erased_through_ = erase_end;
  this->busy_ = true;
  this->done_ = std::move(done);
  auto program = [this, absolute, data, len]() {
    const storage::StorageError w = storage::global_storage_worker->async_raw_write_buffer(
        &this->raw_, absolute, data, len, false,
        [this](storage::StorageError e) { this->finish_(e == storage::StorageError::STORAGE_ERROR_OK); });
    if (w != storage::StorageError::STORAGE_ERROR_OK)
      this->finish_(false);
  };
  if (erase_end == erase_first) {
    program();
    return;
  }
  const storage::StorageError e = worker->async_raw_erase(
      &this->raw_, static_cast<uint64_t>(erase_first) * STORE_SECTOR,
      static_cast<uint64_t>(erase_end - erase_first) * STORE_SECTOR, [this, program](storage::StorageError err) {
        if (err != storage::StorageError::STORAGE_ERROR_OK) {
          this->finish_(false);
          return;
        }
        program();
      });
  if (e != storage::StorageError::STORAGE_ERROR_OK)
    this->finish_(false);
}

void PackageStore::commit(Done &&done) {
  if (this->busy_ || this->write_queued_) {
    Done before = std::move(this->commit_done_);
    this->commit_done_ = [before, done](bool ok) {
      if (before)
        before(ok);
      if (done)
        done(ok);
    };
    this->commit_queued_ = true;
    return;
  }
  Done failed = done;
  if (!this->commit_now_(std::move(done)) && failed)
    failed(false);
}

bool PackageStore::commit_now_(Done &&done) {
  if (storage::global_storage_worker == nullptr)
    return false;
  StoreIndex &index = *this->index_;
  const uint32_t length = index.length;
  const uint32_t count = (length + STORE_SECTOR - 1) / STORE_SECTOR;
  uint32_t first = 0;
  if (!this->find_(count, first))
    return false;
  uint8_t *snapshot = blob_allocator().allocate(length);
  if (snapshot == nullptr)
    return false;
  for (uint32_t sector = first; sector < first + count; sector++) {
    if (sector < index.sectors && index.erases[sector] != UINT16_MAX)
      index.erases[sector]++;
  }
  const uint8_t target = this->copy_ ^ 1;
  if (target < index.sectors && index.erases[target] != UINT16_MAX)
    index.erases[target]++;
  index.serialize();
  std::memcpy(snapshot, index.data, length);
  this->head_ = StoreHead{STORE_MAGIC, this->sequence_ + 1, first * STORE_SECTOR, length,
                          esp_rom_crc32_le(0, snapshot, length), 0};
  StoreIndex::seal(this->head_);
  this->writing_first_ = first;
  this->writing_count_ = count;
  this->busy_ = true;
  this->done_ = std::move(done);
  const storage::StorageError w = storage::global_storage_worker->async_raw_write_buffer(
      &this->raw_, static_cast<uint64_t>(first) * STORE_SECTOR, snapshot, length, true,
      [this, snapshot, length, target](storage::StorageError e) {
        blob_allocator().deallocate(snapshot, length);
        if (e != storage::StorageError::STORAGE_ERROR_OK) {
          this->writing_count_ = 0;
          this->finish_(false);
          return;
        }
        const storage::StorageError h = storage::global_storage_worker->async_raw_write_buffer(
            &this->raw_, static_cast<uint64_t>(target) * STORE_SECTOR, reinterpret_cast<const uint8_t *>(&this->head_),
            sizeof(StoreHead), true, [this, target](storage::StorageError e2) {
              this->writing_count_ = 0;
              if (e2 == storage::StorageError::STORAGE_ERROR_OK) {
                this->sequence_ = this->head_.sequence;
                this->copy_ = target;
                this->index_->offset = this->head_.offset;
                this->index_->stored = this->head_.length;
              }
              this->finish_(e2 == storage::StorageError::STORAGE_ERROR_OK);
            });
        if (h != storage::StorageError::STORAGE_ERROR_OK) {
          this->writing_count_ = 0;
          this->finish_(false);
        }
      });
  if (w != storage::StorageError::STORAGE_ERROR_OK) {
    blob_allocator().deallocate(snapshot, length);
    this->writing_count_ = 0;
    this->busy_ = false;
    this->done_ = nullptr;
    return false;
  }
  return true;
}

storage::StorageError PartitionRaw::get_info(storage::StorageInfo *info) {
  *info = storage::StorageInfo{};
  info->id = "packages";
  info->name = "Packages";
  info->kind = "flash";
  info->total_bytes = this->partition_ != nullptr ? this->partition_->size : 0;
  info->block_size = STORE_SECTOR;
  info->is_mounted = this->partition_ != nullptr;
  return storage::StorageError::STORAGE_ERROR_OK;
}

storage::StorageError PartitionRaw::read(uint64_t offset, uint8_t *buf, size_t len, size_t *bytes_transferred) {
  *bytes_transferred = 0;
  if (this->partition_ == nullptr || offset >= this->partition_->size)
    return storage::StorageError::STORAGE_ERROR_INVALID_ARGS;
  const size_t n = static_cast<size_t>(std::min<uint64_t>(len, this->partition_->size - offset));
  if (esp_partition_read(this->partition_, static_cast<size_t>(offset), buf, n) != ESP_OK)
    return storage::StorageError::STORAGE_ERROR_READ_ERROR;
  *bytes_transferred = n;
  return storage::StorageError::STORAGE_ERROR_OK;
}

storage::StorageError PartitionRaw::write(uint64_t offset, const uint8_t *buf, size_t len, size_t *bytes_transferred) {
  *bytes_transferred = 0;
  if (this->partition_ == nullptr || offset >= this->partition_->size || len > this->partition_->size - offset)
    return storage::StorageError::STORAGE_ERROR_INVALID_ARGS;
  if (esp_partition_write(this->partition_, static_cast<size_t>(offset), buf, len) != ESP_OK)
    return storage::StorageError::STORAGE_ERROR_WRITE_ERROR;
  *bytes_transferred = len;
  return storage::StorageError::STORAGE_ERROR_OK;
}

storage::StorageError PartitionRaw::erase(uint64_t offset, size_t len) {
  if (this->partition_ == nullptr || offset % STORE_SECTOR != 0 || len % STORE_SECTOR != 0 ||
      offset >= this->partition_->size || len > this->partition_->size - offset)
    return storage::StorageError::STORAGE_ERROR_INVALID_ARGS;
  return esp_partition_erase_range(this->partition_, static_cast<size_t>(offset), len) == ESP_OK
             ? storage::StorageError::STORAGE_ERROR_OK
             : storage::StorageError::STORAGE_ERROR_WRITE_ERROR;
}

void PartitionRaw::get_raw_geometry(storage::RawGeometry *out) const {
  *out = storage::RawGeometry{};
  out->capacity = this->partition_ != nullptr ? this->partition_->size : 0;
  out->write_page = 1;
  out->erase_sector = STORE_SECTOR;
  out->caps = storage::RAW_WRITE_NEEDS_ERASE | storage::RAW_ERASE_SECTOR;
}

void PackageStore::sync_code(uint32_t offset, uint32_t size) {
  void *start = const_cast<uint8_t *>(this->code_ + offset);
  esp_cache_msync(start, size, ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_TYPE_INST);
  esp_cache_msync(start, size, ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
}

}

#endif
