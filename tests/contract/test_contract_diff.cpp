// Rack Registry - contract of generation and snapshot diffs.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "random_racks.hpp"
#include "test_framework.hpp"
#include "test_support.hpp"

namespace {

using namespace rackregistry;  // NOLINT(google-build-using-namespace)
using rrwalk::Walk;

MountSpan unit(std::uint32_t number) {
  return MountSpan::full_units(RackUnitRange::inclusive(number, number).value()).value();
}

struct Rack {
  RackRegistry registry{};
  RackId id = RackId::parse("rack:one").value();

  Rack() {
    RegisterRackRequest request;
    request.structure.id = id;
    request.structure.unit_count = 6;
    request.structure.profile.id = CompatibilityProfileId::parse("cp:one").value();
    request.identity.provenance = rrtest::provenance_for("diff", 1);
    RR_CHECK(registry.register_rack(request).has_value());
  }

  RackRecord record() const { return registry.rack(id).value().record(); }
  MembershipPrecondition now() const {
    const RackRecord current = record();
    MembershipPrecondition precondition;
    precondition.expected_generation = current.generation;
    precondition.expected_membership_generation = current.membership_generation;
    return precondition;
  }
  void insert(std::uint32_t number, std::uint32_t at, const MemberRequirements& needs = {}) {
    InsertMemberRequest request;
    request.rack_id = id;
    request.precondition = now();
    request.member_id = rrwalk::member_id(number);
    request.asset_id = rrwalk::asset_id(number);
    request.mount = unit(at);
    request.requirements = needs;
    request.identity.provenance = rrtest::provenance_for("diff", 2);
    RR_CHECK(registry.insert_member(request).has_value());
  }
  void remove(std::uint32_t number) {
    RemoveMemberRequest request;
    request.rack_id = id;
    request.precondition = now();
    request.member_id = rrwalk::member_id(number);
    request.identity.provenance = rrtest::provenance_for("diff", 3);
    RR_CHECK(registry.remove_member(request).has_value());
  }
  void move(std::uint32_t number, std::uint32_t at) {
    MoveMemberRequest request;
    request.rack_id = id;
    request.precondition = now();
    request.member_id = rrwalk::member_id(number);
    request.target_mount = unit(at);
    request.identity.provenance = rrtest::provenance_for("diff", 4);
    RR_CHECK(registry.move_member(request).has_value());
  }
};

// The composition a diff speaks about, and the meaning of a diff applied to it.
struct Composition {
  std::uint32_t units = 0;
  LifecycleState lifecycle = LifecycleState::Defined;
  std::string profile{};
  std::string label{};
  std::set<std::string> traits{};
  std::set<std::string> power{};
  std::set<std::string> cooling{};
  std::vector<std::uint64_t> counters{};
  std::map<std::string, std::vector<std::string>> members{};

  bool operator==(const Composition& other) const {
    return units == other.units && lifecycle == other.lifecycle && profile == other.profile &&
           label == other.label && traits == other.traits && power == other.power &&
           cooling == other.cooling && counters == other.counters && members == other.members;
  }
};

std::string text_of(const MemberRequirements& needs) {
  return needs.required.to_text() + " / " + needs.forbids.to_text();
}

Composition composition_of(const RackRecord& record) {
  Composition result;
  result.units = record.structure.unit_count;
  result.lifecycle = record.lifecycle;
  result.profile = record.structure.profile.id.text();
  result.label = record.structure.label.text();
  for (const Trait& trait : record.structure.profile.provides.traits()) {
    result.traits.insert(trait.text());
  }
  for (const auto& reference : record.structure.power_domains) {
    result.power.insert(reference.text());
  }
  for (const auto& reference : record.structure.cooling_domains) {
    result.cooling.insert(reference.text());
  }
  result.counters = {record.generation.value(), record.revision.value(),
                     record.membership_generation.value()};
  for (const auto& [key, member] : record.members) {
    result.members[key.text()] = {member.asset_id.text(), member.mount.to_text(),
                                  std::string(membership_state_name(member.state)),
                                  text_of(member.requirements)};
  }
  return result;
}

// Takes `gone` out of and puts `came` into a set, and says whether the change
// is one: nothing leaves that was not there, nothing comes that already was.
template <typename Value>
bool apply(std::set<std::string>& values, const std::vector<Value>& gone,
           const std::vector<Value>& came) {
  bool real = std::is_sorted(gone.begin(), gone.end()) && std::is_sorted(came.begin(), came.end());
  for (const Value& value : gone) {
    real = values.erase(value.text()) == 1 && real;
  }
  for (const Value& value : came) {
    real = values.insert(value.text()).second && real;
  }
  return real;
}

bool apply(Composition& state, const RackDiff& diff) {
  const std::vector<std::uint64_t> from = {diff.from_generation.value(), diff.from_revision.value(),
                                           diff.from_membership_generation.value()};
  bool real = state.counters == from && state.units == diff.from_unit_count &&
              state.lifecycle == diff.from_lifecycle &&
              state.profile == diff.from_profile.text() && state.label == diff.from_label.text() &&
              diff.lifecycle_changed == (diff.from_lifecycle != diff.to_lifecycle) &&
              diff.extent_changed == (diff.from_unit_count != diff.to_unit_count) &&
              diff.profile_changed == (diff.from_profile != diff.to_profile) &&
              diff.label_changed == (diff.from_label != diff.to_label);
  state.counters = {diff.to_generation.value(), diff.to_revision.value(),
                    diff.to_membership_generation.value()};
  state.units = diff.to_unit_count;
  state.lifecycle = diff.to_lifecycle;
  state.profile = diff.to_profile.text();
  state.label = diff.to_label.text();
  real = apply(state.traits, diff.traits_removed, diff.traits_added) && real;
  real = apply(state.power, diff.power_domains_removed, diff.power_domains_added) && real;
  real = apply(state.cooling, diff.cooling_domains_removed, diff.cooling_domains_added) && real;
  std::string last;
  for (const MemberChange& change : diff.member_changes) {
    const std::string id = change.member_id.text();
    real = last < id && real;
    last = id;
    if (has_flag(change.flags, MemberChangeFlag::Removed)) {
      const std::vector<std::string> left = {
          change.previous_asset->text(), change.previous_mount->to_text(),
          std::string(membership_state_name(*change.previous_state)),
          text_of(*change.previous_requirements)};
      real = state.members[id] == left && real;
      state.members.erase(id);
      continue;
    }
    if (has_flag(change.flags, MemberChangeFlag::Added)) {
      real = state.members.find(id) == state.members.end() && real;
      state.members[id] = {change.current_asset->text(), change.current_mount->to_text(),
                           std::string(membership_state_name(*change.current_state)),
                           text_of(*change.current_requirements)};
      continue;
    }
    std::vector<std::string>& member = state.members.at(id);
    const auto exchange = [&](std::size_t field, MemberChangeFlag flag, const std::string& before,
                              const std::string& after) {
      if (has_flag(change.flags, flag)) {
        real = member[field] == before && before != after && real;
        member[field] = after;
      }
    };
    if (has_flag(change.flags, MemberChangeFlag::AssetReplaced)) {
      exchange(0, MemberChangeFlag::AssetReplaced, change.previous_asset->text(),
               change.current_asset->text());
    }
    if (has_flag(change.flags, MemberChangeFlag::Moved)) {
      exchange(1, MemberChangeFlag::Moved, change.previous_mount->to_text(),
               change.current_mount->to_text());
    }
    if (has_flag(change.flags, MemberChangeFlag::StateChanged)) {
      exchange(2, MemberChangeFlag::StateChanged,
               std::string(membership_state_name(*change.previous_state)),
               std::string(membership_state_name(*change.current_state)));
    }
    if (has_flag(change.flags, MemberChangeFlag::RequirementsChanged)) {
      exchange(3, MemberChangeFlag::RequirementsChanged, text_of(*change.previous_requirements),
               text_of(*change.current_requirements));
    }
  }
  return real;
}

}  // namespace

RR_TEST(a_rack_whose_counters_alone_moved_is_reported_as_changed) {
  Rack rack;
  const RackSnapshot before = rack.registry.snapshot();
  const RackRecord old_record = rack.record();
  SetRackStructureRequest request;
  request.rack_id = rack.id;
  request.precondition.expected_generation = old_record.generation;
  request.unit_count = old_record.structure.unit_count;
  request.profile = old_record.structure.profile;
  request.identity.provenance = rrtest::provenance_for("diff", 5);
  RR_REQUIRE_OK(rack.registry.set_rack_structure(request));

  const RackDiff diff = diff_records(old_record, rack.record());
  RR_CHECK(!diff.empty());
  RR_CHECK(diff.to_text().find("no_changes") == std::string::npos);
  const SnapshotDiff whole = diff_snapshots(before, rack.registry.snapshot());
  RR_CHECK(!whole.identical());
  RR_REQUIRE(whole.racks_changed.size() == 1);
  RR_CHECK_EQ(whole.racks_changed[0].rack_id, rack.id);
  RR_CHECK(whole.to_text().find("rack:one generation 1 -> 2 revision 1 -> 2") != std::string::npos);
}

RR_TEST(a_member_that_left_and_came_back_is_reported) {
  Rack rack;
  rack.insert(1, 1);
  rack.insert(2, 2);
  const RackRecord before = rack.record();
  rack.remove(1);
  rack.insert(1, 1);
  RackDiff diff = diff_records(before, rack.record());
  RR_REQUIRE(diff.member_changes.size() == 1);
  RR_CHECK_EQ(diff.member_changes[0].member_id, rrwalk::member_id(1));
  RR_CHECK(diff.to_text().find("member[rm:m1 placement_renewed]") != std::string::npos);

  // Moved away and put back.
  const RackRecord middle = rack.record();
  rack.move(2, 4);
  rack.move(2, 2);
  diff = diff_records(middle, rack.record());
  RR_REQUIRE(diff.member_changes.size() == 1);
  RR_CHECK_EQ(diff.member_changes[0].member_id, rrwalk::member_id(2));

  // A plain move stays a plain move.
  const RackRecord last = rack.record();
  rack.move(2, 5);
  diff = diff_records(last, rack.record());
  RR_REQUIRE(diff.member_changes.size() == 1);
  RR_CHECK(diff.member_changes[0].flags == MemberChangeFlag::Moved);
}

RR_TEST(an_empty_diff_means_equal_state_digests) {
  // Two histories with the same counters and the same composition.
  Rack left;
  Rack right;
  left.insert(1, 1);
  left.insert(2, 2);
  right.insert(2, 2);
  right.insert(1, 1);
  RR_CHECK_NE(RackView(left.record()).state_digest(), RackView(right.record()).state_digest());
  RR_CHECK(!diff_records(left.record(), right.record()).empty());

  // Over random states of one rack, also of different registries.
  for (std::uint64_t seed = 1; seed <= 10u * static_cast<unsigned>(rrwalk::kScale); ++seed) {
    std::vector<RackRecord> states;
    for (const std::uint64_t start : {seed, seed, seed + 1000}) {
      Walk walk(start, 1, 3);
      for (int i = 0; i < 12; ++i) {
        (void)walk.step();
        states.push_back(walk.registry().rack(rrwalk::rack_id(0)).value().record());
      }
    }
    for (const RackRecord& from : states) {
      for (const RackRecord& to : states) {
        const bool same = RackView(from).state_digest() == RackView(to).state_digest();
        if (diff_records(from, to).empty() != same) {
          RR_CHECK_EQ(diff_records(from, to).to_text() + " seed " + std::to_string(seed),
                      std::string(same ? "an empty diff" : "a diff that is not empty"));
          return;
        }
      }
    }
  }
}

RR_TEST(changed_forbidden_traits_are_shown_in_the_text) {
  Rack rack;
  rack.insert(1, 1);
  const RackRecord before = rack.record();
  RackRecord after = before;
  after.members.at(rrwalk::member_id(1)).requirements.forbids = TraitSet::parse("coolant.leak").value();
  const RackDiff diff = diff_records(before, after);
  RR_REQUIRE(diff.member_changes.size() == 1);
  RR_CHECK(diff.member_changes[0].flags == MemberChangeFlag::RequirementsChanged);
  RR_CHECK(diff.to_text().find("coolant.leak") != std::string::npos);
  RR_CHECK_NE(diff.to_text(), diff_records(after, before).to_text());
}

RR_TEST(applying_a_diff_to_the_old_state_gives_the_new_one) {
  for (std::uint64_t seed = 1; seed <= 30u * static_cast<unsigned>(rrwalk::kScale); ++seed) {
    Walk walk(seed, 1, 4);
    std::vector<RackRecord> states;
    for (int i = 0; i < 40; ++i) {
      if (walk.step()) {
        states.push_back(walk.registry().rack(rrwalk::rack_id(0)).value().record());
      }
    }
    rrtest::Random random(seed);
    for (int i = 0; i < 60; ++i) {
      const auto size = static_cast<std::uint32_t>(states.size());
      const RackRecord& from = states[random.below(size)];
      const RackRecord& to = states[random.below(size)];
      const RackDiff diff = diff_records(from, to);
      Composition state = composition_of(from);
      const bool real = apply(state, diff);
      const RackDiff mirror = diff_records(to, from);
      if (!real || !(state == composition_of(to)) ||
          mirror.member_changes.size() != diff.member_changes.size() ||
          mirror.traits_added != diff.traits_removed ||
          mirror.power_domains_added != diff.power_domains_removed ||
          mirror.cooling_domains_removed != diff.cooling_domains_added ||
          diff.to_text() != diff_records(from, to).to_text()) {
        RR_CHECK_EQ(diff.to_text() + " seed " + std::to_string(seed), std::string("a faithful diff"));
        return;
      }
    }
  }
}

RR_TEST(racks_that_came_left_or_changed_are_named_once_in_identity_order) {
  for (std::uint64_t seed = 1; seed <= 20u * static_cast<unsigned>(rrwalk::kScale); ++seed) {
    Walk first(seed, 6, 3);
    first.walk(8);
    const RackSnapshot from = first.registry().snapshot();
    first.walk(6);
    Walk second(seed + 500, 6, 3);
    second.walk(8);
    for (const RackSnapshot& to : {first.registry().snapshot(), second.registry().snapshot()}) {
      const SnapshotDiff diff = diff_snapshots(from, to);
      std::vector<RackId> added;
      std::vector<RackId> removed;
      std::vector<RackId> changed;
      for (std::uint32_t number = 0; number < 6; ++number) {
        const RackRecord* before = from.find(rrwalk::rack_id(number));
        const RackRecord* after = to.find(rrwalk::rack_id(number));
        if (before == nullptr && after != nullptr) {
          added.push_back(rrwalk::rack_id(number));
        } else if (before != nullptr && after == nullptr) {
          removed.push_back(rrwalk::rack_id(number));
        } else if (before != nullptr &&
                   RackView(*before).state_digest() != RackView(*after).state_digest()) {
          changed.push_back(rrwalk::rack_id(number));
        }
      }
      std::vector<RackId> reported;
      for (const RackDiff& rack : diff.racks_changed) {
        reported.push_back(rack.rack_id);
      }
      RR_CHECK(diff.racks_added == added);
      RR_CHECK(diff.racks_removed == removed);
      RR_CHECK(reported == changed);
      RR_CHECK_EQ(diff.identical(), from.state_digest() == to.state_digest());
      const SnapshotDiff mirror = diff_snapshots(to, from);
      RR_CHECK(mirror.racks_added == removed);
      RR_CHECK(mirror.racks_removed == added);
    }
    RR_CHECK(diff_snapshots(from, from).identical());
  }
}
