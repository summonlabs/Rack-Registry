// Rack Registry - what the store, file and recovery cases share.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "rack_registry/rack_registry.hpp"
#include "test_framework.hpp"
#include "test_support.hpp"

namespace storecase {

using namespace rackregistry;
namespace fs = std::filesystem;

// A scratch folder of this process alone.
class Folder {
 public:
  explicit Folder(std::string_view label) {
    static std::uint64_t counter = 0;
#if defined(_WIN32)
    const auto process = static_cast<unsigned long>(::_getpid());
#else
    const auto process = static_cast<unsigned long>(::getpid());
#endif
    path_ = fs::temp_directory_path() / ("rr_contract_" + std::string(label) + "_" +
                                         std::to_string(process) + "_" + std::to_string(counter++));
    std::error_code error;
    fs::remove_all(path_, error);
    fs::create_directories(path_, error);
  }
  ~Folder() {
    std::error_code error;
    fs::remove_all(path_, error);
  }
  Folder(const Folder&) = delete;
  Folder& operator=(const Folder&) = delete;

  [[nodiscard]] const fs::path& path() const noexcept { return path_; }
  [[nodiscard]] fs::path state() const { return path_ / "state.rr"; }

 private:
  fs::path path_{};
};

inline fs::path beside(fs::path state, std::string_view suffix) {
  state += std::string(suffix);
  return state;
}

inline std::string bytes_of(const fs::path& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

inline void put(const fs::path& path, std::string_view bytes) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

inline StoreOptions options_for(const fs::path& state, std::string_view writer = "wr:contract") {
  StoreOptions options;
  options.path = state;
  options.writer_id = WriterId::parse(writer).value();
  return options;
}

inline RegisterRackRequest rack_request(const std::string& name) {
  RegisterRackRequest request;
  request.structure.id = RackId::parse("rack:" + name).value();
  request.structure.unit_count = 42;
  request.structure.profile.id = CompatibilityProfileId::parse("cp:general").value();
  request.identity.provenance.actor = ActorId::parse("contract").value();
  return request;
}

// Opens the store, registers one rack per name, one generation each, closes it.
inline bool fill(const fs::path& state, const std::vector<std::string>& names) {
  auto store = RackStore::open(options_for(state));
  if (!store) {
    rrtest::report_failure(__FILE__, __LINE__, describe(store.error()));
    return false;
  }
  for (const std::string& name : names) {
    const auto registered = store.value()->register_rack(rack_request(name));
    if (!registered) {
      rrtest::report_failure(__FILE__, __LINE__, describe(registered.error()));
      return false;
    }
  }
  return store.value()->close().has_value();
}

}  // namespace storecase
