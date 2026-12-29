// Rack Registry - what a request identity promises.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "test_framework.hpp"
#include "test_support.hpp"

namespace {

using namespace rackregistry;  // NOLINT(google-build-using-namespace)

using Receipt = Result<MutationReceipt>;
using Bytes = std::vector<std::uint8_t>;

RackId rack_id(std::string_view body) { return RackId::parse("rack:" + std::string(body)).value(); }
RackMemberId member_id(std::string_view body) {
  return RackMemberId::parse("rm:" + std::string(body)).value();
}
AssetId asset_id(std::string_view text) { return AssetId::parse(text).value(); }
TraitSet traits(std::string_view text) { return TraitSet::parse(text).value(); }
RequestId request_id(std::string_view text) { return RequestId::parse(text).value(); }
MountSpan mount(std::string_view text) { return MountSpan::parse(text).value(); }

MutationIdentity named(std::string_view request) {
  MutationIdentity identity;
  identity.provenance = rrtest::provenance_for("replay", 1);
  identity.request_id = request_id(request);
  return identity;
}

RegisterRackRequest registration(std::string_view body) {
  RegisterRackRequest request;
  request.structure.id = rack_id(body);
  request.structure.unit_count = 10;
  request.structure.profile.id = CompatibilityProfileId::parse("cp:a").value();
  request.structure.profile.provides = traits("t1,t2");
  request.identity.provenance = rrtest::provenance_for("replay", 1);
  return request;
}

Bytes image_of(const RackRegistry& registry) { return registry.snapshot().to_bytes(); }

RackGeneration generation_of(const RackRegistry& registry, const RackId& id) {
  return registry.rack(id).value().generation();
}

MembershipPrecondition now(const RackRegistry& registry, const RackId& id) {
  const RackView view = registry.rack(id).value();
  return MembershipPrecondition{view.generation(), view.membership_generation()};
}

InsertMemberRequest insertion(const RackRegistry& registry, const RackId& id,
                              std::string_view member, std::string_view asset,
                              std::string_view span) {
  InsertMemberRequest request;
  request.rack_id = id;
  request.precondition = now(registry, id);
  request.member_id = member_id(member);
  request.asset_id = asset_id(asset);
  request.mount = mount(span);
  request.identity.provenance = rrtest::provenance_for("replay", 2);
  return request;
}

TransitionLifecycleRequest transition(const RackRegistry& registry, const RackId& id,
                                      LifecycleState target) {
  TransitionLifecycleRequest request;
  request.rack_id = id;
  const RackView view = registry.rack(id).value();
  request.precondition.expected_generation = view.generation();
  request.precondition.expected_state = view.lifecycle();
  request.target = target;
  request.identity.provenance = rrtest::provenance_for("replay", 3);
  return request;
}

SetRackStructureRequest restructuring(const RackRegistry& registry, const RackId& id) {
  const RackView view = registry.rack(id).value();
  SetRackStructureRequest request;
  request.rack_id = id;
  request.precondition.expected_generation = view.generation();
  request.unit_count = view.unit_count();
  request.profile = view.profile();
  request.power_domains = view.power_domains();
  request.cooling_domains = view.cooling_domains();
  request.label = view.label();
  request.identity.provenance = rrtest::provenance_for("replay", 4);
  return request;
}

// The same counters and the same digest: the receipt of the first time.
void check_same_receipt(const Receipt& again, const MutationReceipt& first) {
  RR_REQUIRE_OK(again);
  RR_CHECK(again.value().replayed);
  RR_CHECK(again.value().operation == first.operation);
  RR_CHECK_EQ(again.value().rack_id, first.rack_id);
  RR_CHECK(again.value().member_id == first.member_id);
  RR_CHECK_EQ(again.value().generation, first.generation);
  RR_CHECK_EQ(again.value().revision, first.revision);
  RR_CHECK_EQ(again.value().membership_generation, first.membership_generation);
}

// Header of a state image without a producer: 125 bytes; the payload length at
// 52, the payload digest at 60, the header digest in the last 32 of them.
void reseal(Bytes& image) {
  constexpr std::size_t header = 125;
  const auto payload = sha256(image.data() + header, image.size() - header - 8);
  std::copy(payload.begin(), payload.end(), image.begin() + 60);
  const auto digest = sha256(image.data(), header - Sha256::kDigestBytes);
  std::copy(digest.begin(), digest.end(), image.begin() + (header - Sha256::kDigestBytes));
}

}  // namespace

// ---------------------------------------------------------------------------
// The identity itself
// ---------------------------------------------------------------------------

RR_TEST(an_empty_request_identity_is_refused_and_never_stored) {
  const RackId id = rack_id("a");
  const auto fresh = [&](RackRegistry& registry) {
    const Receipt registered = registry.register_rack(registration("a"));
    const Receipt placed = registry.insert_member(insertion(registry, id, "m", "x", "full:[1,3)"));
    return registered.has_value() && placed.has_value();
  };
  const auto unnamed = [](MutationIdentity& identity) { identity.request_id = RequestId{}; };

  const std::vector<std::pair<std::string, std::function<Receipt(RackRegistry&)>>> mutations = {
      {"register_rack",
       [&](RackRegistry& registry) {
         RegisterRackRequest request = registration("b");
         unnamed(request.identity);
         return registry.register_rack(request);
       }},
      {"set_rack_structure",
       [&](RackRegistry& registry) {
         SetRackStructureRequest request = restructuring(registry, id);
         request.unit_count = 11;
         unnamed(request.identity);
         return registry.set_rack_structure(request);
       }},
      {"transition_lifecycle",
       [&](RackRegistry& registry) {
         TransitionLifecycleRequest request =
             transition(registry, id, LifecycleState::Commissioned);
         unnamed(request.identity);
         return registry.transition_lifecycle(request);
       }},
      {"insert_member",
       [&](RackRegistry& registry) {
         InsertMemberRequest request = insertion(registry, id, "n", "y", "full:[5,7)");
         unnamed(request.identity);
         return registry.insert_member(request);
       }},
      {"remove_member",
       [&](RackRegistry& registry) {
         RemoveMemberRequest request;
         request.rack_id = id;
         request.precondition = now(registry, id);
         request.member_id = member_id("m");
         request.identity.provenance = rrtest::provenance_for("replay", 5);
         unnamed(request.identity);
         return registry.remove_member(request);
       }},
      {"move_member",
       [&](RackRegistry& registry) {
         MoveMemberRequest request;
         request.rack_id = id;
         request.precondition = now(registry, id);
         request.member_id = member_id("m");
         request.target_mount = mount("full:[5,7)");
         request.identity.provenance = rrtest::provenance_for("replay", 5);
         unnamed(request.identity);
         return registry.move_member(request);
       }},
      {"replace_member", [&](RackRegistry& registry) {
         ReplaceMemberRequest request;
         request.rack_id = id;
         request.precondition = now(registry, id);
         request.member_id = member_id("m");
         request.replacement_asset = asset_id("z");
         request.identity.provenance = rrtest::provenance_for("replay", 5);
         unnamed(request.identity);
         return registry.replace_member(request);
       }}};
  for (const auto& [operation, mutate] : mutations) {
    RackRegistry registry;
    RR_REQUIRE(fresh(registry));
    const Bytes before = image_of(registry);
    const Receipt answer = mutate(registry);
    RR_REQUIRE_CODE(answer, ErrorCode::EmptyValue);
    RR_CHECK(image_of(registry) == before);
    const std::vector<RejectionRecord> journal = registry.rejections();
    RR_REQUIRE(!journal.empty());
    RR_CHECK_EQ(journal.back().operation, operation);
    RR_CHECK(!journal.back().subject.empty());
    // Whatever the registry holds can be read back.
    const RackSnapshot held = registry.snapshot();
    RR_REQUIRE_OK(held.validate());
    const Bytes image = held.to_bytes();
    RR_REQUIRE_OK(RackSnapshot::from_bytes(image.data(), image.size()));
  }
}

// ---------------------------------------------------------------------------
// The answer to a retry
// ---------------------------------------------------------------------------

RR_TEST(a_replay_names_the_digest_of_the_generation_it_names) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RegisterRackRequest first = registration("a");
  first.identity = named("register");
  const Receipt registered = registry.register_rack(first);
  RR_REQUIRE_OK(registered);
  InsertMemberRequest second = insertion(registry, id, "m", "x", "full:[1,3)");
  second.identity = named("insert");
  const Receipt inserted = registry.insert_member(second);
  RR_REQUIRE_OK(inserted);
  for (int step = 0; step < 4; ++step) {
    const Receipt more = registry.insert_member(
        insertion(registry, id, "o" + std::to_string(step), "o" + std::to_string(step), "zero-u"));
    RR_REQUIRE_OK(more);
    const Receipt again = registry.insert_member(second);
    check_same_receipt(again, inserted.value());
    RR_CHECK_EQ(again.value().state_digest, inserted.value().state_digest);
    const Receipt registered_again = registry.register_rack(first);
    check_same_receipt(registered_again, registered.value());
    RR_CHECK_EQ(registered_again.value().state_digest, registered.value().state_digest);
  }
}

RR_TEST(a_retry_is_answered_in_every_later_state_and_changes_nothing) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RegisterRackRequest first = registration("a");
  first.identity = named("r-register");
  const Receipt registered = registry.register_rack(first);
  RR_REQUIRE_OK(registered);

  InsertMemberRequest insert = insertion(registry, id, "m", "x", "full:[1,3)");
  insert.identity = named("r-insert");
  const Receipt inserted = registry.insert_member(insert);
  RR_REQUIRE_OK(inserted);

  MoveMemberRequest move;
  move.rack_id = id;
  move.precondition = now(registry, id);
  move.member_id = member_id("m");
  move.target_mount = mount("shared:[5,7)/smc:bay/2");
  move.identity = named("r-move");
  const Receipt moved = registry.move_member(move);
  RR_REQUIRE_OK(moved);

  ReplaceMemberRequest replace;
  replace.rack_id = id;
  replace.precondition = now(registry, id);
  replace.member_id = member_id("m");
  replace.replacement_asset = asset_id("y");
  replace.identity = named("r-replace");
  const Receipt replaced = registry.replace_member(replace);
  RR_REQUIRE_OK(replaced);

  SetRackStructureRequest structure = restructuring(registry, id);
  structure.unit_count = 12;
  structure.identity = named("r-structure");
  const Receipt restructured = registry.set_rack_structure(structure);
  RR_REQUIRE_OK(restructured);

  RemoveMemberRequest remove;
  remove.rack_id = id;
  remove.precondition = now(registry, id);
  remove.member_id = member_id("m");
  remove.identity = named("r-remove");
  const Receipt removed = registry.remove_member(remove);
  RR_REQUIRE_OK(removed);

  TransitionLifecycleRequest retire = transition(registry, id, LifecycleState::Retired);
  retire.identity = named("r-retire");
  const Receipt retired = registry.transition_lifecycle(retire);
  RR_REQUIRE_OK(retired);

  const auto retry_all = [&](RackRegistry& target) {
    const Bytes before = image_of(target);
    const RegistryStats stats = target.stats();
    check_same_receipt(target.register_rack(first), registered.value());
    check_same_receipt(target.insert_member(insert), inserted.value());
    check_same_receipt(target.move_member(move), moved.value());
    check_same_receipt(target.replace_member(replace), replaced.value());
    check_same_receipt(target.set_rack_structure(structure), restructured.value());
    check_same_receipt(target.remove_member(remove), removed.value());
    check_same_receipt(target.transition_lifecycle(retire), retired.value());
    RR_CHECK(image_of(target) == before);
    RR_CHECK_EQ(target.stats().total_rejections, stats.total_rejections);
    RR_CHECK_EQ(target.stats().retained_generation_records, stats.retained_generation_records);
  };
  retry_all(registry);

  // The preconditions are no part of the intent: refreshed or absurd, the same
  // request is the same request.
  insert.precondition = now(registry, id);
  move.precondition.expected_membership_generation = MembershipGeneration::create(999).value();
  retire.precondition.expected_state = LifecycleState::Maintenance;
  structure.precondition.expected_generation = generation_of(registry, id);
  retry_all(registry);

  // The table is part of the state: bytes and a new registry change nothing.
  const Bytes image = image_of(registry);
  const auto decoded = RackSnapshot::from_bytes(image.data(), image.size());
  RR_REQUIRE_OK(decoded);
  RackRegistry other;
  RR_REQUIRE_OK(other.restore(decoded.value()));
  retry_all(other);

  RR_REQUIRE_OK(registry.transition_lifecycle(transition(registry, id, LifecycleState::Removed)));
  retry_all(registry);
}

// ---------------------------------------------------------------------------
// What counts as the same request
// ---------------------------------------------------------------------------

RR_TEST(two_different_intents_never_answer_for_each_other) {
  // Every request below uses one identity on one rack. The first of each list
  // is applied, every other one differs in one point and must be a conflict.
  const RackId id = rack_id("a");
  const std::string shared_name = "same";
  std::vector<std::function<Receipt(RackRegistry&)>> kinds;

  const auto check_all = [&](const std::vector<std::function<Receipt(RackRegistry&)>>& requests) {
    for (std::size_t applied = 0; applied < requests.size(); ++applied) {
      RackRegistry registry;
      RR_REQUIRE_OK(registry.register_rack(registration("a")));
      RR_REQUIRE_OK(registry.insert_member(insertion(registry, id, "held", "held", "zero-u")));
      RR_REQUIRE_OK(registry.insert_member(insertion(registry, id, "held2", "held2", "zero-u")));
      RR_REQUIRE_OK(requests[applied](registry));
      const Bytes before = image_of(registry);
      for (std::size_t other = 0; other < requests.size(); ++other) {
        const Receipt answer = requests[other](registry);
        if (other == applied) {
          RR_REQUIRE_OK(answer);
          RR_CHECK(answer.value().replayed);
        } else {
          RR_REQUIRE_CODE(answer, ErrorCode::RequestIdConflict);
        }
      }
      RR_CHECK(image_of(registry) == before);
    }
  };

  std::vector<std::function<Receipt(RackRegistry&)>> inserts;
  const auto add_insert = [&](std::string member, std::string asset, std::string span,
                              MembershipState state, std::string required, std::string forbids) {
    inserts.emplace_back([=](RackRegistry& registry) {
      InsertMemberRequest request = insertion(registry, id, member, asset, span);
      request.state = state;
      request.requirements.required = traits(required);
      request.requirements.forbids = traits(forbids);
      request.identity = named(shared_name);
      return registry.insert_member(request);
    });
  };
  constexpr MembershipState kInstalled = MembershipState::Installed;
  add_insert("m", "x", "full:[1,3)", kInstalled, "", "");
  add_insert("mx", "x", "full:[1,3)", kInstalled, "", "");
  add_insert("m", "xx", "full:[1,3)", kInstalled, "", "");
  add_insert("m", "x", "full:[1,4)", kInstalled, "", "");
  add_insert("m", "x", "full:[2,3)", kInstalled, "", "");
  add_insert("m", "x", "zero-u", kInstalled, "", "");
  add_insert("m", "x", "shared:[1,3)/smc:b/2", kInstalled, "", "");
  add_insert("m", "x", "shared:[1,3)/smc:b/3", kInstalled, "", "");
  add_insert("m", "x", "shared:[1,3)/smc:c/2", kInstalled, "", "");
  add_insert("m", "x", "full:[1,3)", MembershipState::Reserved, "", "");
  add_insert("m", "x", "full:[1,3)", kInstalled, "t1", "");
  add_insert("m", "x", "full:[1,3)", kInstalled, "t1,t2", "");
  add_insert("m", "x", "full:[1,3)", kInstalled, "", "t3");
  add_insert("m", "x", "full:[1,3)", kInstalled, "t1", "t3");
  add_insert("m", "x", "full:[1,3)", kInstalled, "", "t3,t4");
  check_all(inserts);

  std::vector<std::function<Receipt(RackRegistry&)>> replacements;
  const auto add_replacement = [&](std::string member, std::string asset, MembershipState state,
                                   std::string required, std::string forbids) {
    replacements.emplace_back([=](RackRegistry& registry) {
      ReplaceMemberRequest request;
      request.rack_id = id;
      request.precondition = now(registry, id);
      request.member_id = member_id(member);
      request.replacement_asset = asset_id(asset);
      request.target_state = state;
      request.requirements.required = traits(required);
      request.requirements.forbids = traits(forbids);
      request.identity = named(shared_name);
      return registry.replace_member(request);
    });
  };
  add_replacement("held", "x", kInstalled, "", "");
  add_replacement("held2", "x", kInstalled, "", "");
  add_replacement("held", "2x", kInstalled, "", "");
  add_replacement("held", "x", MembershipState::Reserved, "", "");
  add_replacement("held", "x", kInstalled, "t1", "");
  add_replacement("held", "x", kInstalled, "", "t3");
  check_all(replacements);

  std::vector<std::function<Receipt(RackRegistry&)>> structures;
  const auto add_structure = [&](std::uint32_t units, std::string profile, std::string provides,
                                 std::vector<std::string> power, std::vector<std::string> cooling,
                                 std::string label) {
    structures.emplace_back([=](RackRegistry& registry) {
      SetRackStructureRequest request;
      request.rack_id = id;
      request.precondition.expected_generation = generation_of(registry, id);
      request.unit_count = units;
      request.profile.id = CompatibilityProfileId::parse(profile).value();
      request.profile.provides = traits(provides);
      for (const std::string& name : power) {
        request.power_domains.push_back(PowerDomainReference::parse(name).value());
      }
      for (const std::string& name : cooling) {
        request.cooling_domains.push_back(CoolingDomainReference::parse(name).value());
      }
      if (!label.empty()) {
        request.label = DisplayLabel::parse(label).value();
      }
      request.identity = named(shared_name);
      return registry.set_rack_structure(request);
    });
  };
  add_structure(10, "cp:a", "t1", {}, {}, "");
  add_structure(11, "cp:a", "t1", {}, {}, "");
  add_structure(10, "cp:ab", "t1", {}, {}, "");
  add_structure(10, "cp:a", "", {}, {}, "");
  add_structure(10, "cp:a", "t1,t2", {}, {}, "");
  add_structure(10, "cp:a", "t1", {"d"}, {}, "");
  add_structure(10, "cp:a", "t1", {}, {"d"}, "");
  add_structure(10, "cp:a", "t1", {"d", "e"}, {}, "");
  add_structure(10, "cp:a", "t1", {"d"}, {"e"}, "");
  add_structure(10, "cp:a", "t1", {}, {}, "d");
  check_all(structures);

  // One request of each kind, as alike as they can be made.
  kinds.push_back(inserts.front());
  kinds.push_back(replacements.front());
  kinds.push_back(structures.front());
  kinds.emplace_back([&](RackRegistry& registry) {
    TransitionLifecycleRequest request = transition(registry, id, LifecycleState::Commissioned);
    request.identity = named(shared_name);
    return registry.transition_lifecycle(request);
  });
  kinds.emplace_back([&](RackRegistry& registry) {
    TransitionLifecycleRequest request = transition(registry, id, LifecycleState::Retired);
    request.identity = named(shared_name);
    return registry.transition_lifecycle(request);
  });
  for (const char* member : {"held", "held2"}) {
    kinds.emplace_back([&, member](RackRegistry& registry) {
      RemoveMemberRequest request;
      request.rack_id = id;
      request.precondition = now(registry, id);
      request.member_id = member_id(member);
      request.identity = named(shared_name);
      return registry.remove_member(request);
    });
    for (const char* target : {"zero-u", "full:[1,3)"}) {
      kinds.emplace_back([&, member, target](RackRegistry& registry) {
        MoveMemberRequest request;
        request.rack_id = id;
        request.precondition = now(registry, id);
        request.member_id = member_id(member);
        request.target_mount = mount(target);
        request.identity = named(shared_name);
        return registry.move_member(request);
      });
    }
  }
  check_all(kinds);
}

RR_TEST(a_registration_with_other_content_is_a_conflict_and_not_a_duplicate) {
  RackRegistry registry;
  RegisterRackRequest first = registration("a");
  first.identity = named("same");
  RR_REQUIRE_OK(registry.register_rack(first));
  RR_REQUIRE_OK(registry.transition_lifecycle(
      transition(registry, rack_id("a"), LifecycleState::Commissioned)));
  const Bytes before = image_of(registry);

  RegisterRackRequest other = first;
  other.structure.unit_count = 11;
  RR_REQUIRE_CODE(registry.register_rack(other), ErrorCode::RequestIdConflict);
  other = first;
  other.structure.label = DisplayLabel::parse("name").value();
  RR_REQUIRE_CODE(registry.register_rack(other), ErrorCode::RequestIdConflict);
  other = first;
  other.identity = named("other");
  RR_REQUIRE_CODE(registry.register_rack(other), ErrorCode::DuplicateRackId);
  other.identity.request_id = std::nullopt;
  RR_REQUIRE_CODE(registry.register_rack(other), ErrorCode::DuplicateRackId);
  RR_CHECK(image_of(registry) == before);

  // The table belongs to the rack: another rack may use the same identity.
  RegisterRackRequest second = registration("b");
  second.identity = named("same");
  const Receipt registered = registry.register_rack(second);
  RR_REQUIRE_OK(registered);
  RR_CHECK(!registered.value().replayed);
}

RR_TEST(a_conflicting_request_is_named_in_the_rejection) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE_OK(registry.register_rack(registration("a")));
  InsertMemberRequest insert = insertion(registry, id, "m", "x", "full:[1,3)");
  insert.identity = named("the-request");
  RR_REQUIRE_OK(registry.insert_member(insert));

  const auto check_named = [&](const Receipt& answer) {
    RR_REQUIRE_CODE(answer, ErrorCode::RequestIdConflict);
    RR_CHECK_EQ(answer.error().detail.subject, std::string("rack:a"));
    RR_CHECK_EQ(answer.error().detail.related, std::string("the-request"));
  };
  insert.mount = mount("full:[5,7)");
  check_named(registry.insert_member(insert));
  RemoveMemberRequest remove;
  remove.rack_id = id;
  remove.precondition = now(registry, id);
  remove.member_id = member_id("m");
  remove.identity = named("the-request");
  check_named(registry.remove_member(remove));
  TransitionLifecycleRequest retire = transition(registry, id, LifecycleState::Retired);
  retire.identity = named("the-request");
  check_named(registry.transition_lifecycle(retire));
  SetRackStructureRequest structure = restructuring(registry, id);
  structure.identity = named("the-request");
  check_named(registry.set_rack_structure(structure));
}

RR_TEST(a_refused_request_is_not_remembered) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE_OK(registry.register_rack(registration("a")));
  InsertMemberRequest request = insertion(registry, id, "m", "x", "full:[40,42)");
  request.identity = named("try");
  RR_REQUIRE_CODE(registry.insert_member(request), ErrorCode::MountOutOfBounds);
  RR_CHECK_EQ(registry.stats().idempotency_records, std::size_t{0});
  // The caller corrects the request and may keep its name.
  request.mount = mount("full:[4,6)");
  const Receipt accepted = registry.insert_member(request);
  RR_REQUIRE_OK(accepted);
  RR_CHECK(!accepted.value().replayed);
  RR_CHECK_EQ(registry.stats().idempotency_records, std::size_t{1});
}

// ---------------------------------------------------------------------------
// The bound of the table
// ---------------------------------------------------------------------------

RR_TEST(the_table_keeps_the_newest_requests_and_counts_the_others) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RegisterRackRequest first = registration("a");
  first.identity = named("q0");
  RR_REQUIRE_OK(registry.register_rack(first));
  std::vector<InsertMemberRequest> requests(1);
  std::vector<MutationReceipt> receipts(1);
  const auto apply = [&]() {
    const std::string name = std::to_string(requests.size());
    InsertMemberRequest request = insertion(registry, id, name, name, "zero-u");
    request.identity = named("q" + name);
    const Receipt receipt = registry.insert_member(request);
    RR_REQUIRE_OK(receipt);
    RR_CHECK(!receipt.value().replayed);
    requests.push_back(request);
    receipts.push_back(receipt.value());
  };
  while (requests.size() < kMaxIdempotencyRecordsPerRack) {
    apply();
  }
  // Exactly full: the registration is still there.
  RR_CHECK_EQ(registry.rack(id).value().idempotency_dropped(), 0u);
  RR_CHECK_EQ(registry.stats().idempotency_records, kMaxIdempotencyRecordsPerRack);
  const Receipt still_known = registry.register_rack(first);
  RR_REQUIRE_OK(still_known);
  RR_CHECK(still_known.value().replayed);

  // One more: the registration is gone, everything else is there.
  apply();
  RR_CHECK_EQ(registry.rack(id).value().idempotency_dropped(), 1u);
  RR_CHECK_EQ(registry.stats().idempotency_records, kMaxIdempotencyRecordsPerRack);
  RR_REQUIRE_CODE(registry.register_rack(first), ErrorCode::DuplicateRackId);
  for (int more = 0; more < 5; ++more) {
    apply();
  }

  const Bytes image = image_of(registry);
  const auto decoded = RackSnapshot::from_bytes(image.data(), image.size());
  RR_REQUIRE_OK(decoded);
  RackRegistry restored;
  RR_REQUIRE_OK(restored.restore(decoded.value()));
  for (RackRegistry* target : {&registry, &restored}) {
    RR_CHECK_EQ(target->rack(id).value().idempotency_dropped(), 6u);
    for (std::size_t index = 6; index < requests.size(); ++index) {
      check_same_receipt(target->insert_member(requests[index]), receipts[index]);
    }
    for (std::size_t index = 1; index < 6; ++index) {
      // Forgotten: the preconditions decide again.
      RR_REQUIRE_CODE(target->insert_member(requests[index]), ErrorCode::StaleRackGeneration);
    }
    RR_CHECK(image_of(*target) == image);
  }
}

RR_TEST(an_eviction_count_never_starts_again_at_zero) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE_OK(registry.register_rack(registration("a")));
  int next = 0;
  const auto apply = [&](RackRegistry& target) {
    const std::string name = std::to_string(next++);
    InsertMemberRequest request = insertion(target, id, name, name, "zero-u");
    request.identity = named("q" + name);
    return target.insert_member(request);
  };
  for (std::size_t index = 0; index < kMaxIdempotencyRecordsPerRack + 1; ++index) {
    RR_REQUIRE_OK(apply(registry));
  }
  // The count is the last field of the last rack, right before the trailer.
  Bytes image = image_of(registry);
  RR_REQUIRE(image.size() > 16);
  RR_REQUIRE(image[image.size() - 16] == 1);
  std::fill(image.end() - 16, image.end() - 8, std::uint8_t{0xFF});
  reseal(image);
  const auto decoded = RackSnapshot::from_bytes(image.data(), image.size());
  if (!decoded) {
    return;  // a reader that refuses such a count keeps the promise as well
  }
  RackRegistry restored;
  RR_REQUIRE_OK(restored.restore(decoded.value()));
  RR_REQUIRE_OK(apply(restored));
  RR_CHECK_EQ(restored.rack(id).value().idempotency_dropped(),
              std::numeric_limits<std::uint64_t>::max());
}

// ---------------------------------------------------------------------------
// Retries at the same time
// ---------------------------------------------------------------------------

RR_TEST(simultaneous_retries_apply_a_request_once) {
  constexpr int kThreads = 6;
  constexpr int kRounds = 40;
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE_OK(registry.register_rack(registration("a")));
  for (int round = 0; round < kRounds; ++round) {
    InsertMemberRequest request =
        insertion(registry, id, std::to_string(round), std::to_string(round), "zero-u");
    request.identity = named("round-" + std::to_string(round));
    std::atomic<int> waiting{kThreads};
    std::atomic<int> applied{0};
    std::atomic<int> replayed{0};
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (int index = 0; index < kThreads; ++index) {
      threads.emplace_back([&]() {
        --waiting;
        while (waiting.load() > 0) {
          std::this_thread::yield();
        }
        const Receipt receipt = registry.insert_member(request);
        if (!receipt || receipt.value().generation.value() !=
                            request.precondition.expected_generation.value() + 1) {
          ++wrong;
        } else if (receipt.value().replayed) {
          ++replayed;
        } else {
          ++applied;
        }
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
    RR_CHECK_EQ(wrong.load(), 0);
    RR_CHECK_EQ(applied.load(), 1);
    RR_CHECK_EQ(replayed.load(), kThreads - 1);
  }
  RR_CHECK_EQ(registry.rack(id).value().member_count(), std::size_t{kRounds});
  RR_CHECK_EQ(registry.stats().total_rejections, 0u);
}
