// Rack Registry - what README sections 3, 6 and 7 and persistence.hpp promise
// about a store.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

#include "store_cases.hpp"

using namespace storecase;

namespace {

#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
constexpr int kEffort = 2;
#else
constexpr int kEffort = 1;
#endif

std::map<std::string, std::string> files_of(const fs::path& directory) {
  std::map<std::string, std::string> files;
  for (const fs::directory_entry& entry : fs::directory_iterator(directory)) {
    files[entry.path().filename().string()] = bytes_of(entry.path());
  }
  return files;
}

}  // namespace

RR_TEST(writers_one_after_the_other_never_lose_a_generation) {
  // Each round opens, publishes and closes, so a writer often opens while
  // another one is about to publish and to let go.
  Folder folder("handover");
  std::mutex mutex;
  std::set<std::string> published;
  std::string failure;
  const auto work = [&](int worker) {
    for (int round = 0; round < 8 * kEffort; ++round) {
      const std::string name = "w" + std::to_string(worker) + "-" + std::to_string(round);
      for (;;) {
        auto store = RackStore::open(options_for(folder.state(), "wr:w" + std::to_string(worker)));
        if (!store) {
          if (store.error().code == ErrorCode::WriterLockHeld) {
            std::this_thread::yield();
            continue;
          }
          const std::lock_guard lock(mutex);
          failure = describe(store.error());
          return;
        }
        const auto registered = store.value()->register_rack(rack_request(name));
        const std::lock_guard lock(mutex);
        if (registered) {
          published.insert(name);
        } else {
          failure = describe(registered.error());
        }
        break;
      }
    }
  };
  std::vector<std::thread> workers;
  for (int worker = 0; worker < 4; ++worker) {
    workers.emplace_back(work, worker);
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  RR_CHECK_EQ(failure, std::string());
  auto options = options_for(folder.state());
  options.read_only = true;
  const auto store = RackStore::open(options);
  RR_REQUIRE_OK(store);
  RR_CHECK_EQ(published.size(), static_cast<std::size_t>(4 * 8 * kEffort));
  RR_CHECK_EQ(store.value()->rack_count(), published.size());
  RR_CHECK_EQ(store.value()->sequence().value(), static_cast<std::uint64_t>(published.size()));
  for (const std::string& name : published) {
    RR_CHECK(store.value()->contains_rack(RackId::parse("rack:" + name).value()));
  }
}

RR_TEST(exactly_one_contender_takes_an_abandoned_lock) {
  for (int round = 0; round < 12 * kEffort; ++round) {
    Folder folder("contenders");
    RR_REQUIRE(fill(folder.state(), {"first"}));
    RR_REQUIRE_OK(RackStore::force_takeover(folder.state(), WriterId::parse("wr:operator").value(), 1));
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::mutex mutex;
    std::vector<std::unique_ptr<RackStore>> winners;
    std::vector<ErrorCode> refusals;
    std::vector<std::thread> contenders;
    for (int index = 0; index < 6; ++index) {
      contenders.emplace_back([&, index] {
        const auto options = options_for(folder.state(), "wr:c" + std::to_string(index));
        ++ready;
        while (!go.load()) {
          std::this_thread::yield();
        }
        auto store = RackStore::open(options);
        const std::lock_guard lock(mutex);
        if (store) {
          winners.push_back(std::move(store).value());
        } else {
          refusals.push_back(store.error().code);
        }
      });
    }
    while (ready.load() < 6) {
      std::this_thread::yield();
    }
    go = true;
    for (std::thread& contender : contenders) {
      contender.join();
    }
    RR_CHECK_EQ(winners.size(), std::size_t{1});
    for (const ErrorCode code : refusals) {
      RR_CHECK_EQ(code, ErrorCode::WriterLockHeld);
    }
    for (const auto& winner : winners) {
      RR_REQUIRE_OK(winner->register_rack(rack_request("second")));
    }
  }
}

RR_TEST(a_reader_beside_a_writer_always_finds_the_current_generation) {
  for (const bool retain : {true, false}) {
    Folder folder("beside");
    RR_REQUIRE(fill(folder.state(), {"r0"}));
    std::atomic<bool> done{false};
    std::atomic<std::uint64_t> known{1};
    std::string failure;
    std::thread reader([&] {
      auto options = options_for(folder.state());
      options.read_only = true;
      std::uint64_t last = 0;
      while (!done.load() && failure.empty()) {
        const std::uint64_t before = known.load();
        const auto store = RackStore::open(options);
        if (!store) {
          failure = describe(store.error());
        } else if (store.value()->recovery().action != RecoveryAction::LoadedCurrent ||
                   store.value()->sequence().value() < before ||
                   store.value()->sequence().value() < last ||
                   store.value()->rack_count() != store.value()->sequence().value()) {
          failure = "after generation " + std::to_string(before) + ": " +
                    store.value()->recovery().to_text();
        } else {
          last = store.value()->sequence().value();
        }
        const auto info = RackStore::inspect(folder.state());
        if (!info && failure.empty()) {
          failure = describe(info.error());
        }
      }
    });
    {
      auto options = options_for(folder.state());
      options.retain_previous = retain;
      auto store = RackStore::open(options);
      if (store) {
        for (int index = 1; index <= 40 * kEffort; ++index) {
          const auto registered = store.value()->register_rack(rack_request("r" + std::to_string(index)));
          if (!registered) {
            rrtest::report_failure(__FILE__, __LINE__, describe(registered.error()));
            break;
          }
          known = store.value()->sequence().value();
        }
      } else {
        rrtest::report_failure(__FILE__, __LINE__, describe(store.error()));
      }
    }
    done = true;
    reader.join();
    RR_CHECK_EQ(failure, std::string());
  }
}

#if defined(_WIN32)
RR_TEST(a_state_that_cannot_be_read_now_is_never_replaced_by_an_older_one) {
  Folder folder("held");
  RR_REQUIRE(fill(folder.state(), {"one", "two"}));
  const auto before = files_of(folder.path());
  HANDLE holder = CreateFileW(folder.state().c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
  RR_REQUIRE(holder != INVALID_HANDLE_VALUE);
  auto options = options_for(folder.state());
  options.read_only = true;
  // Held for good: an error. Held for a moment: the current generation.
  const auto refused = RackStore::open(options);
  RR_CHECK(!refused.has_value() && refused.error().code == ErrorCode::IoFailure);
  std::thread release([holder] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CloseHandle(holder);
  });
  const auto writer = RackStore::open(options_for(folder.state()));
  release.join();
  RR_REQUIRE_OK(writer);
  RR_CHECK_EQ(writer.value()->recovery().action == RecoveryAction::LoadedCurrent, true);
  RR_CHECK_EQ(writer.value()->rack_count(), std::size_t{2});
  RR_CHECK_EQ(bytes_of(folder.state()), before.at("state.rr"));
}

RR_TEST(a_lock_that_cannot_be_read_for_a_moment_is_not_taken_over) {
  Folder folder("lockheld");
  auto writer = RackStore::open(options_for(folder.state(), "wr:first"));
  RR_REQUIRE_OK(writer);
  HANDLE holder = CreateFileW(beside(folder.state(), ".lock").c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  RR_REQUIRE(holder != INVALID_HANDLE_VALUE);
  std::thread release([holder] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CloseHandle(holder);
  });
  const auto second = RackStore::open(options_for(folder.state(), "wr:second"));
  release.join();
  RR_CHECK(!second.has_value() && second.error().code == ErrorCode::WriterLockHeld);
  RR_REQUIRE_OK(writer.value()->register_rack(rack_request("mine")));
}
#endif

RR_TEST(a_state_of_a_newer_format_is_refused_and_a_damaged_version_field_is_damage) {
  Folder folder("newer");
  RR_REQUIRE(fill(folder.state(), {"one", "two"}));
  const std::string image = bytes_of(folder.state());
  std::string newer = image;
  newer[8] = 2;
  // The header ends with the digest of what precedes it.
  std::size_t end = 0;
  for (std::size_t position = 64; position + 32 < image.size() && end == 0; ++position) {
    const auto digest = StateDigest::of(reinterpret_cast<const std::uint8_t*>(image.data()), position);
    if (std::equal(digest.bytes().begin(), digest.bytes().end(),
                   reinterpret_cast<const std::uint8_t*>(image.data()) + position)) {
      end = position;
    }
  }
  RR_REQUIRE(end != 0);
  put(folder.state(), newer);
  const auto damaged = RackStore::open(options_for(folder.state()));
  RR_REQUIRE_OK(damaged);
  RR_CHECK_EQ(damaged.value()->recovery().action == RecoveryAction::LoadedPrevious, true);
  RR_REQUIRE_OK(damaged.value()->close());

  const auto digest = StateDigest::of(reinterpret_cast<const std::uint8_t*>(newer.data()), end);
  std::copy(digest.bytes().begin(), digest.bytes().end(), reinterpret_cast<std::uint8_t*>(newer.data()) + end);
  put(folder.state(), newer);
  for (const bool read_only : {true, false}) {
    auto options = options_for(folder.state());
    options.read_only = read_only;
    const auto refused = RackStore::open(options);
    RR_CHECK(!refused.has_value() && refused.error().code == ErrorCode::UnsupportedFormatVersion);
  }
  RR_CHECK_EQ(bytes_of(folder.state()), newer);
}

RR_TEST(a_rejected_state_file_is_kept_when_the_next_generation_is_published) {
  Folder folder("rejected");
  RR_REQUIRE(fill(folder.state(), {"one", "two"}));
  for (const std::string suffix : {"", "-1"}) {
    std::string damaged = bytes_of(folder.state());
    damaged[damaged.size() / 2] = static_cast<char>(damaged[damaged.size() / 2] ^ 1);
    put(folder.state(), damaged);
    RR_REQUIRE(fill(folder.state(), {"again" + suffix}));
    RR_CHECK_EQ(bytes_of(beside(folder.state(), ".rejected" + suffix)), damaged);
    RR_REQUIRE_OK(RackStore::inspect(folder.state()));
  }
}

RR_TEST(an_open_that_fails_after_the_lock_gives_the_lock_back) {
  Folder folder("giveback");
  auto options = options_for(folder.state());
  options.fault_hook = [](WriteStage stage) {
    if (stage == WriteStage::AfterLockAcquired) {
      throw std::runtime_error("injected");
    }
  };
  bool threw = false;
  try {
    const auto failed = RackStore::open(options);
    RR_CHECK(!failed.has_value());
  } catch (...) {
    threw = true;
  }
  RR_CHECK(!threw);
  const auto store = RackStore::open(options_for(folder.state()));
  RR_REQUIRE_OK(store);
  RR_CHECK_EQ(store.value()->epoch().value(), std::uint64_t{2});
}

RR_TEST(a_recognised_retry_publishes_nothing) {
  Folder folder("replay");
  auto store = RackStore::open(options_for(folder.state()));
  RR_REQUIRE_OK(store);
  RR_REQUIRE_OK(store.value()->register_rack(rack_request("before")));
  RegisterRackRequest request = rack_request("again");
  request.identity.request_id = RequestId::parse("request-1").value();
  RR_REQUIRE_OK(store.value()->register_rack(request));
  const auto before = files_of(folder.path());
  const auto retried = store.value()->register_rack(request);
  RR_REQUIRE_OK(retried);
  RR_CHECK(retried.value().replayed);
  RR_CHECK_EQ(store.value()->sequence().value(), std::uint64_t{2});
  RR_CHECK(files_of(folder.path()) == before);
}

RR_TEST(a_provenance_that_could_not_be_read_back_is_refused_at_once) {
  Folder folder("provenance");
  auto store = RackStore::open(options_for(folder.state()));
  RR_REQUIRE_OK(store);
  RegisterRackRequest request = rack_request("one");
  request.identity.provenance.source_reference = SourceReference{};
  RR_REQUIRE_CODE(store.value()->register_rack(request), ErrorCode::EmptyValue);
  RackRegistry registry;
  RR_REQUIRE_CODE(registry.register_rack(request), ErrorCode::EmptyValue);
  RR_CHECK_EQ(store.value()->sequence().value(), std::uint64_t{0});
}

RR_TEST(a_reader_hands_out_the_published_state_as_it_was_written) {
  Folder folder("observed");
  auto options = options_for(folder.state());
  options.producer = SourceReference::parse("another-program").value();
  {
    auto writer = RackStore::open(options);
    RR_REQUIRE_OK(writer);
    RR_REQUIRE_OK(writer.value()->register_rack(rack_request("one")));
    RR_REQUIRE_OK(writer.value()->close());
  }
  options.producer = SourceReference::parse("the-reader").value();
  options.read_only = true;
  const auto reader = RackStore::open(options);
  RR_REQUIRE_OK(reader);
  const std::vector<std::uint8_t> image = reader.value()->snapshot().to_bytes();
  RR_CHECK(std::string(image.begin(), image.end()) == bytes_of(folder.state()));
}

RR_TEST(a_fenced_writer_leaves_every_file_of_its_successor_alone) {
  Folder folder("fenced");
  auto first = RackStore::open(options_for(folder.state(), "wr:first"));
  RR_REQUIRE_OK(first);
  RR_REQUIRE_OK(first.value()->register_rack(rack_request("one")));
  RR_REQUIRE_OK(first.value()->register_rack(rack_request("two")));
  RR_REQUIRE_OK(RackStore::force_takeover(folder.state(), WriterId::parse("wr:operator").value(), 1));
  auto second = RackStore::open(options_for(folder.state(), "wr:second"));
  RR_REQUIRE_OK(second);
  RR_REQUIRE_OK(second.value()->register_rack(rack_request("three")));
  const auto before = files_of(folder.path());
  RR_CHECK(first.value()->holds_writer_authority());
  RR_REQUIRE_CODE(first.value()->register_rack(rack_request("late")), ErrorCode::StaleWriterFenced);
  RR_CHECK(!first.value()->holds_writer_authority());
  RR_REQUIRE_OK(first.value()->close());
  RR_CHECK(files_of(folder.path()) == before);
  const auto difference = second.value()->diff_with_previous();
  RR_REQUIRE_OK(difference);
  RR_CHECK(difference.value().to_text().find("rack:three") != std::string::npos);
}

RR_TEST(a_store_works_below_a_path_of_every_script_and_beside_foreign_files) {
  Folder folder("script");
  const fs::path directory = folder.path() / fs::path(u8"\u6771\u4eac \u0417\u0430\u043b");
  fs::create_directory(directory);
  put(directory / fs::path(u8"\u30e1\u30e2.txt"), "a note");
  const fs::path state = directory / fs::path(u8"\u0441\u0442\u043e\u0439\u043a\u0438.rr");
  RR_REQUIRE(fill(state, {"one", "two"}));
  auto store = RackStore::open(options_for(state));
  RR_REQUIRE_OK(store);
  RR_CHECK_EQ(store.value()->rack_count(), std::size_t{2});
  RR_REQUIRE_CODE(RackStore::open(options_for(state, "wr:other")), ErrorCode::WriterLockHeld);
  RR_REQUIRE_CODE(RackStore::inspect(directory / fs::path(u8"\u6771.rr")), ErrorCode::IoFailure);
}

RR_TEST(an_older_reader_does_not_compare_itself_with_a_newer_generation) {
  Folder folder("oldreader");
  RR_REQUIRE(fill(folder.state(), {"one", "two"}));
  auto options = options_for(folder.state());
  options.read_only = true;
  const auto reader = RackStore::open(options);
  RR_REQUIRE_OK(reader);
  RR_REQUIRE_OK(reader.value()->diff_with_previous());
  RR_REQUIRE(fill(folder.state(), {"three", "four"}));
  RR_REQUIRE_CODE(reader.value()->diff_with_previous(), ErrorCode::NoAuthoritativeState);
}

RR_TEST(a_takeover_advances_past_every_epoch_the_files_record) {
  Folder folder("epochs");
  RR_REQUIRE(fill(folder.state(), {"one"}));
  RR_REQUIRE(fill(folder.state(), {"two"}));
  RR_REQUIRE(fill(folder.state(), {"three"}));
  fs::remove(beside(folder.state(), ".lock"));
  put(folder.state(), "damaged");
  const auto taken = RackStore::force_takeover(folder.state(), WriterId::parse("wr:operator").value(), 1);
  RR_REQUIRE_OK(taken);
  const auto retained = RackStore::inspect(beside(folder.state(), ".prev"));
  RR_REQUIRE_OK(retained);
  RR_CHECK(retained.value().epoch < taken.value().epoch);
}

RR_TEST(a_closed_store_reports_its_lock_as_free_and_leaves_no_helper_files) {
  Folder folder("closed");
  auto store = RackStore::open(options_for(folder.state()));
  RR_REQUIRE_OK(store);
  RR_REQUIRE_OK(store.value()->register_rack(rack_request("one")));
  RR_REQUIRE_OK(store.value()->register_rack(rack_request("two")));
  RR_REQUIRE_OK(store.value()->close());
  RR_CHECK(store.value()->writer_lock().state == WriterLockState::Unlocked);
  std::vector<std::string> names;
  for (const auto& entry : files_of(folder.path())) {
    names.push_back(entry.first);
  }
  RR_CHECK(names == (std::vector<std::string>{"state.rr", "state.rr.lock", "state.rr.prev"}));
}
