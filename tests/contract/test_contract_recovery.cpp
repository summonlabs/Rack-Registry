// Rack Registry - the recovery table of README section 6.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <algorithm>
#include <optional>

#include "store_cases.hpp"

using namespace storecase;

namespace {

enum class Fate { Intact, Missing, Cut, Flipped, Empty, Garbage };

// Damages a file and says whether it still verifies.
void apply(const fs::path& file, Fate fate, rrtest::Random& random) {
  std::string bytes = bytes_of(file);
  switch (fate) {
    case Fate::Intact:
      return;
    case Fate::Missing:
      fs::remove(file);
      return;
    case Fate::Cut:
      bytes.resize(random.below(static_cast<std::uint32_t>(bytes.size())));
      break;
    case Fate::Flipped: {
      // Not the version field: a lone damaged one has its own case.
      const std::size_t position = 12 + random.below(static_cast<std::uint32_t>(bytes.size() - 12));
      bytes[position] = static_cast<char>(bytes[position] ^ (1 << random.below(8)));
      break;
    }
    case Fate::Empty:
      bytes.clear();
      break;
    case Fate::Garbage:
      bytes = "this is not a state file";
      break;
  }
  put(file, bytes);
}

}  // namespace

RR_TEST(every_combination_of_damage_follows_the_recovery_table) {
  rrtest::Random random(20261229);
  Folder origin("table_origin");
  RR_REQUIRE(fill(origin.state(), {"one", "two", "three"}));
  const Fate fates[] = {Fate::Intact, Fate::Missing, Fate::Cut, Fate::Flipped, Fate::Empty, Fate::Garbage};
  for (int round = 0; round < 2; ++round) {
    for (const Fate current : fates) {
      for (const Fate previous : fates) {
        Folder folder("table");
        for (const std::string_view suffix : {"", ".prev", ".lock"}) {
          fs::copy_file(beside(origin.state(), suffix), beside(folder.state(), suffix));
        }
        apply(folder.state(), current, random);
        apply(beside(folder.state(), ".prev"), previous, random);
        const std::string damaged = bytes_of(folder.state());
        const auto store = RackStore::open(options_for(folder.state()));
        if (current == Fate::Intact) {
          RR_REQUIRE_OK(store);
          RR_CHECK(store.value()->recovery().action == RecoveryAction::LoadedCurrent);
          RR_CHECK_EQ(store.value()->rack_count(), std::size_t{3});
        } else if (previous == Fate::Intact) {
          RR_REQUIRE_OK(store);
          RR_CHECK(store.value()->recovery().action == RecoveryAction::LoadedPrevious);
          RR_CHECK_EQ(store.value()->rack_count(), std::size_t{2});
          RR_CHECK_EQ(store.value()->recovery().current_rejection.has_value(), current != Fate::Missing);
          RR_CHECK_EQ(bytes_of(folder.state()), damaged);
        } else if (current == Fate::Missing && previous == Fate::Missing) {
          RR_REQUIRE_OK(store);
          RR_CHECK(store.value()->recovery().action == RecoveryAction::FreshStore);
          RR_CHECK_EQ(store.value()->rack_count(), std::size_t{0});
        } else {
          RR_CHECK(!store.has_value());
          RR_CHECK_EQ(bytes_of(folder.state()), damaged);
        }
        if (store) {
          // Authority goes on from the epoch of the lock, whatever was loaded.
          RR_CHECK_EQ(store.value()->epoch().value(), std::uint64_t{2});
          const std::uint64_t sequence = store.value()->sequence().value();
          RR_REQUIRE_OK(store.value()->register_rack(rack_request("next")));
          RR_CHECK_EQ(store.value()->sequence().value(), sequence + 1);
          const std::size_t racks = store.value()->rack_count();
          RR_REQUIRE_OK(store.value()->close());
          const auto again = RackStore::open(options_for(folder.state()));
          RR_REQUIRE_OK(again);
          RR_CHECK(again.value()->recovery().action == RecoveryAction::LoadedCurrent);
          RR_CHECK_EQ(again.value()->rack_count(), racks);
        }
      }
    }
  }
}

RR_TEST(a_failed_open_leaves_everything_as_it_was) {
  Folder folder("refused");
  RR_REQUIRE(fill(folder.state(), {"one", "two"}));
  put(folder.state(), "damaged");
  put(beside(folder.state(), ".prev"), "damaged as well");
  const std::string lock = bytes_of(beside(folder.state(), ".lock"));
  for (const bool read_only : {true, false}) {
    auto options = options_for(folder.state());
    options.read_only = read_only;
    RR_CHECK(!RackStore::open(options).has_value());
    RR_CHECK_EQ(bytes_of(folder.state()), std::string("damaged"));
    RR_CHECK_EQ(bytes_of(beside(folder.state(), ".prev")), std::string("damaged as well"));
    RR_CHECK_EQ(bytes_of(beside(folder.state(), ".lock")), lock);
  }
}

RR_TEST(every_recovery_action_has_a_name) {
  RR_CHECK_EQ(recovery_action_name(RecoveryAction::FreshStore), std::string_view("fresh_store"));
  RR_CHECK_EQ(recovery_action_name(RecoveryAction::LoadedCurrent), std::string_view("loaded_current"));
  RR_CHECK_EQ(recovery_action_name(RecoveryAction::LoadedPrevious), std::string_view("loaded_previous"));
  RR_CHECK_EQ(recovery_action_name(RecoveryAction::NoStateAccepted), std::string_view("no_state_accepted"));
}
