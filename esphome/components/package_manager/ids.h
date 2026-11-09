#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "esphome/core/defines.h"
#include "esphome/core/entity_base.h"

namespace esphome {
namespace package_manager {

struct IdEntry {
  const char *name;
  void *addr;
  uint32_t type;
};

void set_core_ids(const IdEntry *entries, size_t count);
bool register_ids(const void *owner, const IdEntry *entries, size_t count);
void unregister_ids(const void *owner);
void *query(const char *name, uint32_t type);
bool entity_key_free(const EntityBase *entity);

class Handler {
 public:
  using Fn = bool (*)(std::string, int);
  Handler(const char *name, Fn fn) : name_(name), fn_(fn) {}
  const char *get_name() const { return this->name_; }
  bool run(const std::string &text, int number) { return this->fn_(text, number); }

 protected:
  const char *name_;
  Fn fn_;
};

void register_handler(Handler *handler);
void unregister_handler(Handler *handler);
bool call(const char *name, const std::string &text = std::string(), int number = 0);

}
}

extern "C" void *package_manager_query_id(const char *name, uint32_t type);
