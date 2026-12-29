// Rack Registry - contract between several processes over one state file.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.
//
// Every writer of these cases is a process of its own. No case has a time
// limit: whatever is waited for is a state, and the wait ends as well when the
// process that should bring it about has ended.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "test_framework.hpp"
#include "test_support.hpp"

namespace {

using namespace rackregistry;  // NOLINT(google-build-using-namespace)

void pause(int milliseconds) {
  std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

std::string text_of(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream out;
  out << stream.rdbuf();
  return out.str();
}

void write_text(const std::filesystem::path& path, const std::string& text) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << text;
}

StoreOptions reading(const std::filesystem::path& state) {
  StoreOptions options;
  options.path = state;
  options.read_only = true;
  return options;
}

RegisterRackRequest rack_named(const std::string& body) {
  RegisterRackRequest request;
  request.structure.id = RackId::parse("rack:" + body).value();
  request.structure.unit_count = 8;
  request.structure.profile.id = CompatibilityProfileId::parse("cp:x").value();
  request.identity.provenance = rrtest::provenance_for("process-contract", 1);
  return request;
}

bool prepared(const std::filesystem::path& state) {
  auto store = RackStore::open(rrtest::store_options_for(state, "wr:setup"));
  return store && store.value()->register_rack(rack_named("mp")) && store.value()->close();
}

// One running child with the files its output goes to.
struct Running {
  rrtest::ChildProcess process{};
  std::filesystem::path out{};
  std::filesystem::path err{};
  std::filesystem::path marker{};
};

Running start(const rrtest::TempDir& folder, const std::string& name, const char* program,
              const std::vector<std::string>& arguments) {
  Running child;
  child.out = folder.file(name + ".out");
  child.err = folder.file(name + ".err");
  child.process = rrtest::ChildProcess::spawn(program, arguments, child.out, child.err);
  return child;
}

bool still_running(const rrtest::ChildProcess& process) {
  // The helper of the released tests cannot ask; there the state is open until
  // the process was waited for.
  const auto ask = [](const auto& child) {
    if constexpr (requires { child.running(); }) {
      return child.running();
    } else {
      return true;
    }
  };
  return ask(process);
}

}  // namespace

// ---------------------------------------------------------------------------
// Writers
// ---------------------------------------------------------------------------

// A writer that read the state before it had the authority would publish an old
// image and take back what another process published in between.
RR_TEST(what_one_writer_published_no_other_writer_takes_back) {
  rrtest::TempDir folder("many-writers");
  const std::filesystem::path state = folder.file("state.rrstate");
#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
  constexpr std::size_t kRacks = 24;
#else
  constexpr std::size_t kRacks = 60;
#endif
  constexpr std::size_t kAtOnce = 8;
  std::vector<std::string> accepted;
  std::size_t attempts = 0;
  std::vector<std::string> open;
  for (std::size_t i = 0; i < kRacks; ++i) {
    open.push_back("rack:r" + std::to_string(i));
  }
  std::string surprise;
  while (!open.empty() && attempts < 40 * kRacks) {
    const std::size_t count = std::min(kAtOnce, open.size());
    std::vector<Running> round;
    for (std::size_t i = 0; i < count; ++i) {
      round.push_back(start(folder, "w" + std::to_string(i), RR_TOOL_PATH,
                            {"register", open[i], "--units", "4", "--profile", "cp:x", "--writer",
                             "wr:w" + std::to_string(i), "--state", state.string()}));
      RR_REQUIRE(round.back().process.started());
    }
    std::vector<std::string> again;
    for (std::size_t i = 0; i < count; ++i) {
      const int code = round[i].process.wait();
      ++attempts;
      if (code == 0) {
        accepted.push_back(open[i]);
      } else {
        // The only reason to be refused is the authority of another writer.
        const std::string reason = text_of(round[i].err);
        const bool expected =
            code == 2 && (reason.find("writer_lock_held(") != std::string::npos ||
                          reason.find("stale_writer_fenced(") != std::string::npos);
        if (!expected && surprise.empty()) {
          surprise = "exit code " + std::to_string(code) + ": " + reason;
        }
        again.push_back(open[i]);
      }
    }
    open.erase(open.begin(), open.begin() + static_cast<std::ptrdiff_t>(count));
    open.insert(open.end(), again.begin(), again.end());
  }
  std::cout << "  " << attempts << " attempts for " << kRacks << " racks\n";
  RR_CHECK_EQ(surprise, std::string());
  RR_CHECK(open.empty());

  const auto store = RackStore::open(reading(state));
  RR_REQUIRE_OK(store);
  std::size_t lost = 0;
  for (const std::string& rack : accepted) {
    lost += store.value()->contains_rack(RackId::parse(rack).value()) ? 0u : 1u;
  }
  RR_CHECK_EQ(lost, std::size_t{0});
  RR_CHECK_EQ(store.value()->rack_count(), kRacks);
  // One publication for every accepted command.
  RR_CHECK_EQ(store.value()->sequence().value(), static_cast<std::uint64_t>(kRacks));
}

RR_TEST(a_killed_holder_is_followed_by_exactly_one_of_many) {
  rrtest::TempDir folder("adoption");
  const std::filesystem::path state = folder.file("state.rrstate");
  RR_REQUIRE(prepared(state));
#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
  constexpr int kRounds = 2;
#else
  constexpr int kRounds = 4;
#endif
  constexpr std::size_t kContenders = 8;
  std::uint64_t last_epoch = 0;
  for (int turn = 0; turn < kRounds; ++turn) {
    const std::string prefix = "t" + std::to_string(turn) + "-";
    const std::filesystem::path stay = folder.file(prefix + "stay");
    write_text(stay, "stay");
    Running dead = start(folder, prefix + "dead", RR_FENCE_CHILD_PATH,
                         {"hold", state.string(), "wr:dead", folder.file(prefix + "dead").string(),
                          stay.string()});
    RR_REQUIRE(dead.process.started());
    std::string dead_epoch;
    while ((dead_epoch = text_of(folder.file(prefix + "dead"))).empty() &&
           still_running(dead.process)) {
      pause(2);
    }
    RR_REQUIRE(!dead_epoch.empty());
    dead.process.terminate();
    (void)dead.process.wait();
    const auto lock = RackStore::query_writer_lock(state);
    RR_REQUIRE_OK(lock);
    RR_CHECK(lock.value().state == WriterLockState::Invalid);

    std::vector<Running> contenders;
    for (std::size_t i = 0; i < kContenders; ++i) {
      const std::string name = prefix + std::to_string(i);
      const std::filesystem::path marker = folder.file(name + ".marker");
      contenders.push_back(start(folder, name, RR_FENCE_CHILD_PATH,
                                 {"hold", state.string(), "wr:c" + std::to_string(i),
                                  marker.string(), stay.string()}));
      contenders.back().marker = marker;
      RR_REQUIRE(contenders.back().process.started());
    }
    // Everyone has either the authority or an answer.
    std::size_t holders = 0;
    std::size_t refused = 0;
    while (holders + refused < kContenders) {
      holders = 0;
      refused = 0;
      for (const Running& child : contenders) {
        if (!text_of(child.marker).empty()) {
          ++holders;
        } else if (!text_of(child.err).empty()) {
          ++refused;
        }
      }
      pause(2);
    }
    RR_CHECK_EQ(holders, std::size_t{1});
    std::error_code error;
    while (std::filesystem::exists(stay, error)) {
      std::filesystem::remove(stay, error);
      pause(1);
    }
    std::uint64_t epoch = 0;
    for (Running& child : contenders) {
      const int code = child.process.wait();
      const std::string marker = text_of(child.marker);
      RR_CHECK_EQ(code, marker.empty() ? 2 : 0);
      if (!marker.empty()) {
        epoch = std::stoull(marker);
      }
    }
    RR_CHECK(epoch > std::stoull(dead_epoch));
    RR_CHECK(std::stoull(dead_epoch) > last_epoch);
    last_epoch = epoch;
  }
}

// The same between threads that begin in the same instant: several find the
// record of the dead holder before one of them has replaced it.
RR_TEST(of_many_that_find_a_dead_holder_at_once_one_gets_the_authority) {
  rrtest::TempDir folder("at-once");
  const std::filesystem::path state = folder.file("state.rrstate");
  RR_REQUIRE(prepared(state));
  const std::filesystem::path stay = folder.file("stay");
  const std::filesystem::path marker = folder.file("marker");
  write_text(stay, "stay");
  Running dead = start(folder, "dead", RR_FENCE_CHILD_PATH,
                       {"hold", state.string(), "wr:dead", marker.string(), stay.string()});
  RR_REQUIRE(dead.process.started());
  while (text_of(marker).empty() && still_running(dead.process)) {
    pause(2);
  }
  dead.process.terminate();
  (void)dead.process.wait();
  const std::filesystem::path lock_file = folder.file("state.rrstate.lock");
  const std::string abandoned = text_of(lock_file);
  RR_REQUIRE(!abandoned.empty());

#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
  constexpr int kRounds = 10;
#else
  constexpr int kRounds = 30;
#endif
  constexpr int kContenders = 8;
  int with_one = 0;
  for (int turn = 0; turn < kRounds; ++turn) {
    write_text(lock_file, abandoned);
    std::atomic<int> ready{0};
    std::atomic<int> answered{0};
    std::atomic<int> holders{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < kContenders; ++i) {
      threads.emplace_back([&, i] {
        ready.fetch_add(1);
        while (ready.load() < kContenders) {
          std::this_thread::yield();
        }
        const auto store =
            RackStore::open(rrtest::store_options_for(state, "wr:c" + std::to_string(i)));
        if (store) {
          holders.fetch_add(1);
        }
        // Whoever has the authority keeps it until everybody has an answer.
        answered.fetch_add(1);
        while (answered.load() < kContenders) {
          pause(1);
        }
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
    with_one += holders.load() == 1 ? 1 : 0;
  }
  RR_CHECK_EQ(with_one, kRounds);
}

RR_TEST(a_process_number_used_again_is_not_the_holder) {
  rrtest::TempDir folder("reused");
  const std::filesystem::path state = folder.file("state.rrstate");
  RR_REQUIRE(prepared(state));
  const std::filesystem::path lock_file = folder.file("state.rrstate.lock");
  std::string live;
  {
    auto store = RackStore::open(rrtest::store_options_for(state, "wr:first"));
    RR_REQUIRE_OK(store);
    live = text_of(lock_file);
    RR_REQUIRE_OK(store.value()->close());
  }
  // The record of a live holder: this process. With the start time of another
  // one it names a process that is gone.
  const std::size_t start_line = live.find("\nstart ");
  const std::size_t digest_line = live.find("\nsha256 ");
  RR_REQUIRE(start_line != std::string::npos && digest_line != std::string::npos);
  const std::size_t start_end = live.find('\n', start_line + 1);
  const auto sealed = [&](const std::string& marker) {
    std::string body = live.substr(0, start_line) + "\nstart " + marker +
                       live.substr(start_end, digest_line + 1 - start_end);
    const auto digest =
        sha256(reinterpret_cast<const std::uint8_t*>(body.data()), body.size());
    return body + "sha256 " + to_hex(digest.data(), digest.size()) + "\n";
  };
  const std::string marker = live.substr(start_line + 7, start_end - start_line - 7);
  RR_REQUIRE(sealed(marker) == live);

  write_text(lock_file, live);
  RR_CHECK_EQ(rrtest::run_process(RR_FENCE_CHILD_PATH, {"try-open", state.string(), "wr:next"})
                  .exit_code,
              3);
  write_text(lock_file, sealed("12345"));
  RR_CHECK_EQ(rrtest::run_process(RR_FENCE_CHILD_PATH, {"try-open", state.string(), "wr:next"})
                  .exit_code,
              0);
}

RR_TEST(a_writer_killed_at_any_moment_leaves_one_whole_generation) {
  rrtest::TempDir folder("killed");
  const std::filesystem::path state = folder.file("state.rrstate");
  RR_REQUIRE(prepared(state));
#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
  constexpr int kRounds = 12;
#else
  constexpr int kRounds = 40;
#endif
  // One writer left in peace shows how long the way is; the others are killed
  // at evenly spread points of it and a little beyond.
  const auto begin = std::chrono::steady_clock::now();
  RR_REQUIRE(rrtest::run_process(RR_TOOL_PATH, {"register", "rack:whole", "--units", "4",
                                                "--profile", "cp:x", "--state", state.string()})
                 .exit_code == 0);
  const auto whole = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - begin);
  std::uint64_t sequence = 2;
  int published = 0;
  for (int turn = 0; turn < kRounds; ++turn) {
    const std::string body = "k" + std::to_string(turn);
    Running child = start(folder, body, RR_TOOL_PATH,
                          {"register", "rack:" + body, "--units", "4", "--profile", "cp:x",
                           "--state", state.string()});
    RR_REQUIRE(child.process.started());
    std::this_thread::sleep_for(whole * (3 * turn) / (2 * kRounds));
    child.process.terminate();
    (void)child.process.wait();

    const auto info = RackStore::inspect(state);
    RR_REQUIRE_OK(info);
    const auto store = RackStore::open(reading(state));
    RR_REQUIRE_OK(store);
    RR_CHECK(store.value()->recovery().action == RecoveryAction::LoadedCurrent);
    const std::uint64_t now = store.value()->sequence().value();
    const bool there = store.value()->contains_rack(RackId::parse("rack:" + body).value());
    RR_CHECK_EQ(now, sequence + (there ? 1u : 0u));
    RR_CHECK_EQ(store.value()->rack_count(), static_cast<std::size_t>(now));
    sequence = now;
    published += there ? 1 : 0;
  }
  std::cout << "  " << published << " of " << kRounds << " writers had published\n";

  // The next writer goes on from there and takes away what they left.
  auto next = RackStore::open(rrtest::store_options_for(state, "wr:next"));
  RR_REQUIRE_OK(next);
  RR_REQUIRE_OK(next.value()->register_rack(rack_named("after")));
  RR_REQUIRE_OK(next.value()->close());
  for (const auto& entry : std::filesystem::directory_iterator(folder.path())) {
    RR_CHECK(entry.path().filename().string().find(".tmp-") == std::string::npos);
  }
}

RR_TEST(readers_beside_a_publishing_writer_are_never_refused) {
  rrtest::TempDir folder("readers");
  const std::filesystem::path state = folder.file("state.rrstate");
  auto writer = RackStore::open(rrtest::store_options_for(state, "wr:writer"));
  RR_REQUIRE_OK(writer);
  RR_REQUIRE_OK(writer.value()->register_rack(rack_named("mp")));

  std::atomic<bool> done{false};
  std::atomic<int> reads{0};
  std::atomic<int> failed{0};
  std::string reasons[3];
  std::vector<std::thread> readers;
  for (int kind = 0; kind < 3; ++kind) {
    readers.emplace_back([&, kind] {
      while (!done.load()) {
        std::string reason;
        if (kind == 0) {
          const auto store = RackStore::open(reading(state));
          if (!store) {
            reason = describe(store.error());
          } else if (store.value()->recovery().action != RecoveryAction::LoadedCurrent) {
            reason = store.value()->recovery().to_text();
          }
        } else if (kind == 1) {
          const auto info = RackStore::inspect(state);
          reason = info ? std::string() : describe(info.error());
        } else {
          const auto lock = RackStore::query_writer_lock(state);
          if (!lock) {
            reason = describe(lock.error());
          } else if (lock.value().state != WriterLockState::HeldByAnotherProcess) {
            reason = lock.value().to_text();
          }
        }
        reads.fetch_add(1);
        if (!reason.empty() && reasons[kind].empty()) {
          reasons[kind] = reason;
          failed.fetch_add(1);
        }
        pause(1);
      }
    });
  }
#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
  constexpr int kPublications = 60;
#else
  constexpr int kPublications = 200;
#endif
  bool published = true;
  for (int i = 0; i < kPublications && published; ++i) {
    // Every tenth time the authority changes hands as well.
    if (i % 10 == 9) {
      published = writer.value()->close().has_value();
      writer = RackStore::open(rrtest::store_options_for(state, "wr:writer"));
      published = published && writer.has_value();
    }
    published =
        published && writer.value()->register_rack(rack_named("n" + std::to_string(i))).has_value();
    pause(1);
  }
  done.store(true);
  for (std::thread& reader : readers) {
    reader.join();
  }
  RR_CHECK(published);
  // Between two holders the lock is free for a moment, and only that is no
  // failure of a reader.
  if (reasons[2].find("unlocked writer=wr:writer") == 0) {
    reasons[2].clear();
    failed.fetch_sub(1);
  }
  RR_CHECK_EQ(failed.load(), 0);
  for (const std::string& reason : reasons) {
    if (!reason.empty()) {
      std::cout << "  " << reason << "\n";
    }
  }
  std::cout << "  " << reads.load() << " reads\n";
}

// ---------------------------------------------------------------------------
// The helpers of the process suites: an answer they give for the wrong reason
// would let a broken store pass.
// ---------------------------------------------------------------------------

RR_TEST(the_fence_child_names_the_reason_it_was_stopped_for) {
  rrtest::TempDir folder("fence-child");
  const std::filesystem::path state = folder.file("state.rrstate");
  write_text(state, "this is no state file");
  // Nobody holds the authority, so the answer is not "held".
  const rrtest::ProcessResult damaged =
      rrtest::run_process(RR_FENCE_CHILD_PATH, {"try-open", state.string(), "wr:a"});
  RR_CHECK_EQ(damaged.exit_code, 2);
  std::filesystem::remove(state);
  RR_REQUIRE(prepared(state));

  // A plan against a generation that is not the current one is stale. The
  // writer behind it was fenced by nobody.
  const std::filesystem::path go = folder.file("go");
  write_text(go, "go");
  const rrtest::ProcessResult stale = rrtest::run_process(
      RR_FENCE_CHILD_PATH, {"wait-mutate", state.string(), "wr:a", go.string(), "rack:mp", "rm:x",
                            "7", "0", folder.file("marker").string()});
  RR_CHECK_EQ(stale.exit_code, 2);
}

RR_TEST(arguments_reach_a_child_process_unchanged) {
  rrtest::TempDir folder("arguments");
  const std::filesystem::path state = folder.file("state.rrstate");
  const std::string label = "a \"quoted\" word \\\" and a last \\";
  RR_CHECK_EQ(rrtest::run_process(RR_TOOL_PATH,
                                  {"register", "rack:a", "--units", "4", "--profile", "cp:x",
                                   "--label", label, "--state", state.string()})
                  .exit_code,
              0);
  const auto store = RackStore::open(reading(state));
  RR_REQUIRE_OK(store);
  const auto view = store.value()->rack(RackId::parse("rack:a").value());
  RR_REQUIRE_OK(view);
  RR_CHECK_EQ(view.value().label().text(), label);
}
