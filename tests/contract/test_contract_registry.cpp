// Rack Registry - what the mutations and queries of the registry promise.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "test_framework.hpp"
#include "test_support.hpp"

namespace {

using namespace rackregistry;  // NOLINT(google-build-using-namespace)

using Receipt = Result<MutationReceipt>;
using Bytes = std::vector<std::uint8_t>;

constexpr std::uint64_t kLastCount = std::numeric_limits<std::uint64_t>::max();

RackId rack_id(std::string_view body) { return RackId::parse("rack:" + std::string(body)).value(); }
RackMemberId member_id(std::string_view body) {
  return RackMemberId::parse("rm:" + std::string(body)).value();
}
AssetId asset_id(std::string_view text) { return AssetId::parse(text).value(); }
TraitSet traits(std::string_view text) { return TraitSet::parse(text).value(); }
MountSpan mount(std::string_view text) { return MountSpan::parse(text).value(); }
PowerDomainReference power(std::string_view text) {
  return PowerDomainReference::parse(text).value();
}
CoolingDomainReference cooling(std::string_view text) {
  return CoolingDomainReference::parse(text).value();
}
ProvenanceRecord by(std::uint64_t sequence) { return rrtest::provenance_for("contract", sequence); }

Bytes image_of(const RackRegistry& registry) { return registry.snapshot().to_bytes(); }

RegisterRackRequest registration(std::string_view body, std::uint32_t units = 10) {
  RegisterRackRequest request;
  request.structure.id = rack_id(body);
  request.structure.unit_count = units;
  request.structure.profile.id = CompatibilityProfileId::parse("cp:a").value();
  request.structure.profile.provides = traits("t1,t2");
  request.identity.provenance = by(1);
  return request;
}

template <typename Registry>
MembershipPrecondition now(const Registry& registry, const RackId& id) {
  const RackView view = registry.rack(id).value();
  return MembershipPrecondition{view.generation(), view.membership_generation()};
}

template <typename Registry>
InsertMemberRequest insertion(const Registry& registry, const RackId& id, std::string_view member,
                              std::string_view asset, std::string_view span) {
  InsertMemberRequest request;
  request.rack_id = id;
  request.precondition = now(registry, id);
  request.member_id = member_id(member);
  request.asset_id = asset_id(asset);
  request.mount = mount(span);
  request.identity.provenance = by(2);
  return request;
}

template <typename Registry>
RemoveMemberRequest removal(const Registry& registry, const RackId& id, std::string_view member) {
  RemoveMemberRequest request;
  request.rack_id = id;
  request.precondition = now(registry, id);
  request.member_id = member_id(member);
  request.identity.provenance = by(3);
  return request;
}

template <typename Registry>
MoveMemberRequest movement(const Registry& registry, const RackId& id, std::string_view member,
                           std::string_view span) {
  MoveMemberRequest request;
  request.rack_id = id;
  request.precondition = now(registry, id);
  request.member_id = member_id(member);
  request.target_mount = mount(span);
  request.identity.provenance = by(4);
  return request;
}

template <typename Registry>
ReplaceMemberRequest replacement(const Registry& registry, const RackId& id,
                                 std::string_view member, std::string_view asset) {
  ReplaceMemberRequest request;
  request.rack_id = id;
  request.precondition = now(registry, id);
  request.member_id = member_id(member);
  request.replacement_asset = asset_id(asset);
  request.identity.provenance = by(5);
  return request;
}

template <typename Registry>
SetRackStructureRequest restructuring(const Registry& registry, const RackId& id) {
  const RackView view = registry.rack(id).value();
  SetRackStructureRequest request;
  request.rack_id = id;
  request.precondition.expected_generation = view.generation();
  request.unit_count = view.unit_count();
  request.profile = view.profile();
  request.power_domains = view.power_domains();
  request.cooling_domains = view.cooling_domains();
  request.label = view.label();
  request.identity.provenance = by(6);
  return request;
}

template <typename Registry>
TransitionLifecycleRequest transition(const Registry& registry, const RackId& id,
                                      LifecycleState target) {
  const RackView view = registry.rack(id).value();
  TransitionLifecycleRequest request;
  request.rack_id = id;
  request.precondition.expected_generation = view.generation();
  request.precondition.expected_state = view.lifecycle();
  request.target = target;
  request.identity.provenance = by(7);
  return request;
}

const std::vector<LifecycleState>& path_to(LifecycleState state) {
  static const std::map<LifecycleState, std::vector<LifecycleState>> paths = {
      {LifecycleState::Defined, {}},
      {LifecycleState::Commissioned, {LifecycleState::Commissioned}},
      {LifecycleState::Active, {LifecycleState::Commissioned, LifecycleState::Active}},
      {LifecycleState::Maintenance,
       {LifecycleState::Commissioned, LifecycleState::Active, LifecycleState::Maintenance}},
      {LifecycleState::Retired, {LifecycleState::Retired}},
      {LifecycleState::Removed, {LifecycleState::Retired, LifecycleState::Removed}}};
  return paths.at(state);
}

constexpr LifecycleState kStates[] = {LifecycleState::Defined,     LifecycleState::Commissioned,
                                      LifecycleState::Active,      LifecycleState::Maintenance,
                                      LifecycleState::Retired,     LifecycleState::Removed};

// A rack in `state` with two members, m1 at [1,3) and m2 outside the slots.
bool prepare(RackRegistry& registry, const RackId& id, LifecycleState state) {
  bool ok = registry.register_rack(registration("a")).has_value() &&
            registry.insert_member(insertion(registry, id, "m1", "x1", "full:[1,3)")).has_value() &&
            registry.insert_member(insertion(registry, id, "m2", "x2", "zero-u")).has_value();
  for (const LifecycleState step : path_to(state)) {
    ok = ok && registry.transition_lifecycle(transition(registry, id, step)).has_value();
  }
  return ok;
}

// ---------------------------------------------------------------------------
// A state image written field by field, to begin at counters nobody can reach
// by mutating. The older generation evidence may carry any digest; the newest
// one must be the digest of the state.
// ---------------------------------------------------------------------------

struct ImageWriter {
  Bytes bytes{};

  void u8(std::uint8_t value) { bytes.push_back(value); }
  void u32(std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
      bytes.push_back(static_cast<std::uint8_t>(value >> shift));
    }
  }
  void u64(std::uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8) {
      bytes.push_back(static_cast<std::uint8_t>(value >> shift));
    }
  }
  void text(const std::string& value) {
    u32(static_cast<std::uint32_t>(value.size()));
    bytes.insert(bytes.end(), value.begin(), value.end());
  }
  void digest(const StateDigest& value) {
    bytes.insert(bytes.end(), value.bytes().begin(), value.bytes().end());
  }
  void set(const TraitSet& value) {
    u32(static_cast<std::uint32_t>(value.size()));
    for (const Trait& trait : value.traits()) {
      text(trait.text());
    }
  }
  void trail(const std::vector<ProvenanceRecord>& records, std::uint64_t dropped) {
    u32(static_cast<std::uint32_t>(records.size()));
    for (const ProvenanceRecord& record : records) {
      u8(static_cast<std::uint8_t>(record.source));
      text(record.actor.text());
      u8(record.source_reference.has_value() ? 1 : 0);
      if (record.source_reference.has_value()) {
        text(record.source_reference->text());
      }
      u64(record.source_sequence);
      u64(record.observed_at_unix_ns);
      text(record.note.text());
    }
    u64(dropped);
  }
  template <typename Reference>
  void references(const std::vector<Reference>& values) {
    u32(static_cast<std::uint32_t>(values.size()));
    for (const Reference& value : values) {
      text(value.text());
    }
  }
  void rack(const RackRecord& record) {
    text(record.structure.id.text());
    u64(record.generation.value());
    u64(record.revision.value());
    u64(record.membership_generation.value());
    u8(static_cast<std::uint8_t>(record.lifecycle));
    u32(record.structure.unit_count);
    text(record.structure.profile.id.text());
    set(record.structure.profile.provides);
    references(record.structure.power_domains);
    references(record.structure.cooling_domains);
    text(record.structure.label.text());
    u32(static_cast<std::uint32_t>(record.members.size()));
    for (const auto& [id, member] : record.members) {
      text(id.text());
      text(member.asset_id.text());
      u8(static_cast<std::uint8_t>(member.mount.kind()));
      u32(member.mount.span().begin());
      u32(member.mount.span().end());
      text(member.mount.shared_class().text());
      u32(member.mount.share_capacity());
      u8(static_cast<std::uint8_t>(member.state));
      u64(member.mount_generation.value());
      u64(member.asset_generation.value());
      u64(member.created_at_membership_generation.value());
      set(member.requirements.required);
      set(member.requirements.forbids);
      trail(member.provenance, member.provenance_dropped);
    }
    trail(record.provenance, record.provenance_dropped);
    u32(static_cast<std::uint32_t>(record.generation_evidence.size()));
    for (const GenerationEvidence& evidence : record.generation_evidence) {
      u64(evidence.generation.value());
      u64(evidence.revision.value());
      u64(evidence.membership_generation.value());
      u8(static_cast<std::uint8_t>(evidence.lifecycle));
      u32(evidence.member_count);
      digest(evidence.state_digest);
    }
    u32(static_cast<std::uint32_t>(record.idempotency.size()));
    for (const IdempotencyRecord& entry : record.idempotency) {
      text(entry.request_id.text());
      digest(entry.content_digest);
      u8(entry.operation);
      text(entry.member_id.text());
      u64(entry.generation.value());
      u64(entry.revision.value());
      u64(entry.membership_generation.value());
    }
    u64(record.idempotency_dropped);
  }
};

Bytes image_with(const RackRecord& record) {
  ImageWriter payload;
  payload.u32(kSnapshotLayoutVersion);
  payload.u32(1);
  payload.rack(record);
  ImageWriter image;
  for (const char letter : std::string_view("RACKREGS")) {
    image.u8(static_cast<std::uint8_t>(letter));
  }
  image.u32(kStateFormatVersion);
  image.u32(0x01020304u);
  image.u32(kMountSlotsPerRackUnit);
  image.u32(1);
  image.u64(1);
  image.u64(0);
  image.u32(kVersionMajor);
  image.u32(kVersionMinor);
  image.u32(kVersionPatch);
  image.u64(payload.bytes.size());
  image.digest(StateDigest::of(payload.bytes));
  image.u8(0);
  image.digest(StateDigest::of(image.bytes));
  image.bytes.insert(image.bytes.end(), payload.bytes.begin(), payload.bytes.end());
  for (const char letter : std::string_view("RACKRGEN")) {
    image.u8(static_cast<std::uint8_t>(letter));
  }
  return image.bytes;
}

void refresh_evidence(RackRecord& record) {
  GenerationEvidence& last = record.generation_evidence.back();
  last.generation = record.generation;
  last.revision = record.revision;
  last.membership_generation = record.membership_generation;
  last.lifecycle = record.lifecycle;
  last.member_count = static_cast<std::uint32_t>(record.members.size());
  last.state_digest = RackView(record).state_digest();
}

Status restore_from(RackRegistry& registry, const RackRecord& record) {
  const Bytes image = image_with(record);
  const auto decoded = RackSnapshot::from_bytes(image.data(), image.size());
  if (!decoded) {
    return decoded.error();
  }
  return registry.restore(decoded.value());
}

}  // namespace

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

RR_TEST(maintenance_lets_domain_associations_change_and_nothing_else_of_the_structure) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE(prepare(registry, id, LifecycleState::Maintenance));
  const RackView before = registry.rack(id).value();

  SetRackStructureRequest request = restructuring(registry, id);
  request.power_domains = {power("pdu-1"), power("pdu-2")};
  const Receipt powered = registry.set_rack_structure(request);
  RR_REQUIRE_OK(powered);
  RR_CHECK_EQ(powered.value().generation.value(), before.generation().value() + 1);
  RR_CHECK_EQ(powered.value().revision.value(), before.revision().value() + 1);
  RR_CHECK_EQ(powered.value().membership_generation, before.membership_generation());
  request = restructuring(registry, id);
  request.cooling_domains = {cooling("crac-1")};
  RR_REQUIRE_OK(registry.set_rack_structure(request));
  request = restructuring(registry, id);
  request.power_domains.clear();
  RR_REQUIRE_OK(registry.set_rack_structure(request));
  const RackView after = registry.rack(id).value();
  RR_CHECK(after.power_domains().empty());
  RR_CHECK_EQ(after.cooling_domains().size(), std::size_t{1});
  RR_CHECK(after.lifecycle() == LifecycleState::Maintenance);

  // A domain change does not carry another change with it.
  const Bytes image = image_of(registry);
  const auto refused = [&](const std::function<void(SetRackStructureRequest&)>& change) {
    SetRackStructureRequest other = restructuring(registry, id);
    other.power_domains = {power("pdu-9")};
    change(other);
    RR_REQUIRE_CODE(registry.set_rack_structure(other), ErrorCode::LifecycleMutationForbidden);
    other.power_domains.clear();
    RR_REQUIRE_CODE(registry.set_rack_structure(other), ErrorCode::LifecycleMutationForbidden);
  };
  refused([](SetRackStructureRequest& other) { other.unit_count += 1; });
  refused([](SetRackStructureRequest& other) { other.profile.provides = traits("t1,t2,t3"); });
  refused([](SetRackStructureRequest& other) {
    other.profile.id = CompatibilityProfileId::parse("cp:b").value();
  });
  refused([](SetRackStructureRequest& other) {
    other.label = DisplayLabel::parse("another name").value();
  });
  RR_CHECK(image_of(registry) == image);

  // The lists are validated as in every other state.
  request = restructuring(registry, id);
  request.power_domains = {power("pdu-1"), power("pdu-1")};
  RR_REQUIRE_CODE(registry.set_rack_structure(request), ErrorCode::DuplicateDomainReference);
}

RR_TEST(every_cell_of_the_capability_table_holds) {
  const RackId id = rack_id("a");
  for (const LifecycleState state : kStates) {
    const bool frozen = state == LifecycleState::Retired || state == LifecycleState::Removed;
    const bool structure = !frozen && state != LifecycleState::Maintenance;
    const std::vector<std::pair<bool, std::function<Receipt(RackRegistry&)>>> cells = {
        {!frozen,
         [&](RackRegistry& r) {
           return r.insert_member(insertion(r, id, "m3", "x3", "full:[5,7)"));
         }},
        {!frozen, [&](RackRegistry& r) { return r.remove_member(removal(r, id, "m1")); }},
        {!frozen,
         [&](RackRegistry& r) { return r.move_member(movement(r, id, "m1", "full:[5,7)")); }},
        {!frozen,
         [&](RackRegistry& r) { return r.replace_member(replacement(r, id, "m1", "x3")); }},
        {structure,
         [&](RackRegistry& r) {
           SetRackStructureRequest request = restructuring(r, id);
           request.unit_count = 11;
           return r.set_rack_structure(request);
         }},
        {!frozen, [&](RackRegistry& r) {
           SetRackStructureRequest request = restructuring(r, id);
           request.power_domains = {power("pdu-1")};
           request.cooling_domains = {cooling("crac-1")};
           return r.set_rack_structure(request);
         }}};
    for (const auto& [allowed, mutate] : cells) {
      RackRegistry registry;
      RR_REQUIRE(prepare(registry, id, state));
      const RackView before = registry.rack(id).value();
      const Bytes image = image_of(registry);
      const Receipt answer = mutate(registry);
      if (allowed) {
        RR_REQUIRE_OK(answer);
        RR_CHECK_EQ(answer.value().generation.value(), before.generation().value() + 1);
      } else {
        RR_REQUIRE_CODE(answer, ErrorCode::LifecycleMutationForbidden);
        RR_CHECK(image_of(registry) == image);
      }
      RR_CHECK(registry.rack(id).value().lifecycle() == state);
    }
  }
}

RR_TEST(every_pair_of_states_follows_the_transition_table) {
  using enum LifecycleState;
  const std::set<std::pair<LifecycleState, LifecycleState>> legal = {
      {Defined, Commissioned}, {Defined, Retired},      {Commissioned, Active},
      {Commissioned, Retired}, {Active, Maintenance},   {Active, Retired},
      {Maintenance, Active},   {Maintenance, Retired},  {Retired, Removed}};
  const RackId id = rack_id("a");
  for (const LifecycleState from : kStates) {
    for (const LifecycleState to : kStates) {
      RackRegistry registry;
      RR_REQUIRE(prepare(registry, id, from));
      const RackView before = registry.rack(id).value();
      const Bytes image = image_of(registry);
      for (const LifecycleState expected : kStates) {
        if (expected == from) {
          continue;
        }
        TransitionLifecycleRequest stale = transition(registry, id, to);
        stale.precondition.expected_state = expected;
        RR_REQUIRE_CODE(registry.transition_lifecycle(stale), ErrorCode::StaleLifecycleState);
      }
      RR_CHECK(image_of(registry) == image);
      const Receipt answer = registry.transition_lifecycle(transition(registry, id, to));
      if (legal.count({from, to}) != 0) {
        RR_REQUIRE_OK(answer);
        RR_CHECK_EQ(answer.value().generation.value(), before.generation().value() + 1);
        RR_CHECK_EQ(answer.value().revision, before.revision());
        RR_CHECK_EQ(answer.value().membership_generation, before.membership_generation());
        RR_CHECK(registry.rack(id).value().lifecycle() == to);
      } else {
        RR_REQUIRE_CODE(answer, ErrorCode::LifecycleTransitionNotAllowed);
        RR_CHECK(image_of(registry) == image);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Refusals
// ---------------------------------------------------------------------------

RR_TEST(a_refused_mutation_leaves_every_byte_and_one_line_in_the_journal) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE(prepare(registry, id, LifecycleState::Active));
  InsertMemberRequest held = insertion(registry, id, "m3", "x3", "shared:[5,7)/smc:b/1");
  held.requirements.required = traits("t1");
  held.identity.request_id = RequestId::parse("known").value();
  RR_REQUIRE_OK(registry.insert_member(held));
  registry.clear_rejections();

  struct Refusal {
    ErrorCode code;
    std::string operation;
    std::function<Receipt(RackRegistry&)> mutate;
  };
  std::vector<Refusal> refusals;
  const auto insert = [&](ErrorCode code, std::function<void(InsertMemberRequest&)> change) {
    refusals.push_back({code, "insert_member", [&, change](RackRegistry& r) {
                          InsertMemberRequest request = insertion(r, id, "n", "y", "full:[9,11)");
                          change(request);
                          return r.insert_member(request);
                        }});
  };
  const auto move = [&](ErrorCode code, std::function<void(MoveMemberRequest&)> change) {
    refusals.push_back({code, "move_member", [&, change](RackRegistry& r) {
                          MoveMemberRequest request = movement(r, id, "m1", "full:[9,11)");
                          change(request);
                          return r.move_member(request);
                        }});
  };
  const auto replace = [&](ErrorCode code, std::function<void(ReplaceMemberRequest&)> change) {
    refusals.push_back({code, "replace_member", [&, change](RackRegistry& r) {
                          ReplaceMemberRequest request = replacement(r, id, "m1", "y");
                          change(request);
                          return r.replace_member(request);
                        }});
  };
  const auto structure = [&](ErrorCode code, std::function<void(SetRackStructureRequest&)> change) {
    refusals.push_back({code, "set_rack_structure", [&, change](RackRegistry& r) {
                          SetRackStructureRequest request = restructuring(r, id);
                          change(request);
                          return r.set_rack_structure(request);
                        }});
  };
  insert(ErrorCode::UnknownRackId, [](auto& q) { q.rack_id = rack_id("none"); });
  insert(ErrorCode::StaleRackGeneration,
         [](auto& q) { q.precondition.expected_generation = RackGeneration::initial(); });
  insert(ErrorCode::StaleMembershipGeneration, [](auto& q) {
    q.precondition.expected_membership_generation = MembershipGeneration::initial();
  });
  insert(ErrorCode::DuplicateMemberId, [](auto& q) { q.member_id = member_id("m1"); });
  insert(ErrorCode::DuplicateAssetPlacement, [](auto& q) { q.asset_id = asset_id("x2"); });
  insert(ErrorCode::EmptyValue, [](auto& q) { q.member_id = RackMemberId{}; });
  insert(ErrorCode::EmptyValue, [](auto& q) { q.asset_id = AssetId{}; });
  insert(ErrorCode::MountOutOfBounds, [](auto& q) { q.mount = mount("full:[20,22)"); });
  insert(ErrorCode::OccupancyOverlap, [](auto& q) { q.mount = mount("full:[2,4)"); });
  insert(ErrorCode::OccupancyOverlap, [](auto& q) { q.mount = mount("shared:[5,8)/smc:b/1"); });
  insert(ErrorCode::OccupancyOverlap, [](auto& q) { q.mount = mount("shared:[5,7)/smc:c/1"); });
  insert(ErrorCode::SharedMountCapacityExceeded,
         [](auto& q) { q.mount = mount("shared:[5,7)/smc:b/1"); });
  insert(ErrorCode::SharedMountClassMismatch,
         [](auto& q) { q.mount = mount("shared:[5,7)/smc:b/2"); });
  insert(ErrorCode::CompatibilityUnsatisfied, [](auto& q) { q.requirements.required = traits("t3"); });
  insert(ErrorCode::CompatibilityUnsatisfied, [](auto& q) { q.requirements.forbids = traits("t2"); });
  insert(ErrorCode::RequestIdConflict,
         [](auto& q) { q.identity.request_id = RequestId::parse("known").value(); });
  move(ErrorCode::UnknownMemberId, [](auto& q) { q.member_id = member_id("none"); });
  move(ErrorCode::MountOutOfBounds, [](auto& q) { q.target_mount = mount("full:[20,22)"); });
  move(ErrorCode::OccupancyOverlap, [](auto& q) { q.target_mount = mount("full:[6,7)"); });
  move(ErrorCode::StaleRackGeneration,
       [](auto& q) { q.precondition.expected_generation = RackGeneration::initial(); });
  replace(ErrorCode::UnknownMemberId, [](auto& q) { q.member_id = member_id("none"); });
  replace(ErrorCode::DuplicateAssetPlacement, [](auto& q) { q.replacement_asset = asset_id("x1"); });
  replace(ErrorCode::DuplicateAssetPlacement, [](auto& q) { q.replacement_asset = asset_id("x2"); });
  replace(ErrorCode::EmptyValue, [](auto& q) { q.replacement_asset = AssetId{}; });
  replace(ErrorCode::CompatibilityUnsatisfied,
          [](auto& q) { q.requirements.required = traits("t3"); });
  structure(ErrorCode::RackExtentWouldEvictMembers, [](auto& q) { q.unit_count = 2; });
  structure(ErrorCode::CompatibilityUnsatisfied, [](auto& q) { q.profile.provides = traits("t2"); });
  structure(ErrorCode::InvalidRange, [](auto& q) { q.unit_count = kMaxRackUnits + 1; });
  structure(ErrorCode::EmptyValue, [](auto& q) { q.profile.id = CompatibilityProfileId{}; });
  structure(ErrorCode::StaleRackGeneration,
            [](auto& q) { q.precondition.expected_generation = RackGeneration::initial(); });
  refusals.push_back({ErrorCode::UnknownMemberId, "remove_member", [&](RackRegistry& r) {
                        return r.remove_member(removal(r, id, "none"));
                      }});
  refusals.push_back({ErrorCode::DuplicateRackId, "register_rack", [&](RackRegistry& r) {
                        return r.register_rack(registration("a"));
                      }});
  refusals.push_back({ErrorCode::InvalidRange, "register_rack", [&](RackRegistry& r) {
                        return r.register_rack(registration("b", 0));
                      }});

  const Bytes image = image_of(registry);
  RegistryStats stats = registry.stats();
  std::uint64_t sequence = stats.total_rejections;
  std::size_t lines = 0;
  for (const Refusal& refusal : refusals) {
    const Receipt answer = refusal.mutate(registry);
    RR_REQUIRE_CODE(answer, refusal.code);
    RR_CHECK(image_of(registry) == image);
    const std::vector<RejectionRecord> journal = registry.rejections();
    RR_REQUIRE(journal.size() == ++lines);
    const RejectionRecord& line = journal.back();
    RR_CHECK_EQ(line.sequence, ++sequence);
    RR_CHECK_EQ(line.code, refusal.code);
    RR_CHECK_EQ(line.operation, refusal.operation);
    RR_CHECK_EQ(line.subject, answer.error().detail.subject);
    RR_CHECK_EQ(line.message, answer.error().message);
    RR_CHECK_EQ(line.expected, answer.error().detail.expected);
    RR_CHECK_EQ(line.actual, answer.error().detail.actual);
    RR_CHECK(!line.subject.empty());
    RR_CHECK(!line.message.empty());
  }
  RR_CHECK_EQ(registry.stats().total_rejections, sequence);
  RR_CHECK_EQ(registry.stats().rejection_records, lines);
  RR_CHECK_EQ(registry.stats().retained_generation_records, stats.retained_generation_records);
}

RR_TEST(a_membership_state_outside_its_domain_never_reaches_a_snapshot) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE(prepare(registry, id, LifecycleState::Defined));
  const Bytes before = image_of(registry);
  InsertMemberRequest insert = insertion(registry, id, "n", "y", "full:[9,11)");
  insert.state = static_cast<MembershipState>(2);
  RR_REQUIRE_CODE(registry.insert_member(insert), ErrorCode::InvalidEnumValue);
  insert.state = static_cast<MembershipState>(255);
  RR_REQUIRE_CODE(registry.insert_member(insert), ErrorCode::InvalidEnumValue);
  ReplaceMemberRequest replace = replacement(registry, id, "m1", "y");
  replace.target_state = static_cast<MembershipState>(2);
  RR_REQUIRE_CODE(registry.replace_member(replace), ErrorCode::InvalidEnumValue);
  RR_CHECK(image_of(registry) == before);
  const std::vector<RejectionRecord> journal = registry.rejections();
  RR_CHECK_EQ(journal.back().subject, std::string("rack:a"));
  RR_REQUIRE_OK(RackSnapshot::from_bytes(before.data(), before.size()));
}

RR_TEST(a_mutation_without_an_actor_is_refused_by_name) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE(prepare(registry, id, LifecycleState::Defined));
  const auto check_line = [&](const Receipt& answer, const std::string& operation,
                              const std::string& subject) {
    RR_REQUIRE_CODE(answer, ErrorCode::EmptyValue);
    RR_CHECK_EQ(answer.error().detail.operation, operation);
    RR_CHECK_EQ(answer.error().detail.subject, subject);
    const std::vector<RejectionRecord> journal = registry.rejections();
    RR_REQUIRE(!journal.empty());
    RR_CHECK_EQ(journal.back().operation, operation);
    RR_CHECK_EQ(journal.back().subject, subject);
  };
  InsertMemberRequest insert = insertion(registry, id, "n", "y", "zero-u");
  insert.identity.provenance.actor = ActorId{};
  check_line(registry.insert_member(insert), "insert_member", "rack:a");
  RemoveMemberRequest remove = removal(registry, id, "m1");
  remove.identity.provenance.actor = ActorId{};
  check_line(registry.remove_member(remove), "remove_member", "rack:a");
  RegisterRackRequest other = registration("b");
  other.identity.provenance.actor = ActorId{};
  check_line(registry.register_rack(other), "register_rack", "rack:b");
}

RR_TEST(a_rejection_carries_the_bound_and_the_missing_traits) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RegisterRackRequest wide = registration("b");
  for (std::size_t index = 0; index <= kMaxDomainReferencesPerRack; ++index) {
    wide.structure.power_domains.push_back(power("pdu-" + std::to_string(1000 + index)));
  }
  const Receipt too_many = registry.register_rack(wide);
  RR_REQUIRE_CODE(too_many, ErrorCode::LimitExceeded);
  RR_CHECK_EQ(too_many.error().detail.subject, std::string("rack:b"));
  RR_CHECK_EQ(too_many.error().detail.expected, std::uint64_t{kMaxDomainReferencesPerRack});
  RR_CHECK_EQ(too_many.error().detail.actual, std::uint64_t{kMaxDomainReferencesPerRack} + 1);
  const std::vector<RejectionRecord> journal = registry.rejections();
  RR_CHECK_EQ(journal.back().actual, std::uint64_t{kMaxDomainReferencesPerRack} + 1);
  wide.structure.power_domains.pop_back();
  RR_REQUIRE_OK(registry.register_rack(wide));

  RR_REQUIRE_OK(registry.register_rack(registration("a")));
  InsertMemberRequest insert = insertion(registry, id, "m", "x", "zero-u");
  insert.requirements.required = traits("t1,t2");
  insert.requirements.forbids = traits("t8,t9");
  RR_REQUIRE_OK(registry.insert_member(insert));
  SetRackStructureRequest request = restructuring(registry, id);
  request.profile.provides = traits("t2,t8");
  const Receipt stranded = registry.set_rack_structure(request);
  RR_REQUIRE_CODE(stranded, ErrorCode::CompatibilityUnsatisfied);
  RR_CHECK_EQ(stranded.error().detail.related, std::string("rm:m"));
  const std::vector<std::string> expected = {"missing:t1", "forbidden:t8"};
  RR_CHECK(stranded.error().detail.items == expected);
}

RR_TEST(the_journal_keeps_the_newest_rejections_in_order) {
  RackRegistry registry;
  const std::uint64_t total = kMaxRejectionJournalEntries + 7;
  for (std::uint64_t index = 0; index < total; ++index) {
    InsertMemberRequest request;
    request.rack_id = rack_id("none-" + std::to_string(index));
    request.identity.provenance = by(1);
    RR_REQUIRE_CODE(registry.insert_member(request), ErrorCode::UnknownRackId);
    RR_CHECK_EQ(registry.stats().rejection_records,
                static_cast<std::size_t>(std::min<std::uint64_t>(index + 1,
                                                                 kMaxRejectionJournalEntries)));
  }
  const std::vector<RejectionRecord> journal = registry.rejections();
  RR_REQUIRE(journal.size() == kMaxRejectionJournalEntries);
  for (std::size_t index = 0; index < journal.size(); ++index) {
    RR_CHECK_EQ(journal[index].sequence, index + 8);
    RR_CHECK_EQ(journal[index].subject, "rack:none-" + std::to_string(index + 7));
  }
  registry.clear_rejections();
  RR_CHECK(registry.rejections().empty());
  RR_CHECK_EQ(registry.stats().total_rejections, total);
}

// ---------------------------------------------------------------------------
// Counters
// ---------------------------------------------------------------------------

RR_TEST(a_generation_at_the_end_of_its_range_is_reported_and_never_wraps) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE(prepare(registry, id, LifecycleState::Active));
  // As many mutations as the longest trail holds, so that a large count of
  // evicted records belongs to a full trail.
  for (std::size_t index = 0; index < kMaxProvenanceRecordsPerRack; ++index) {
    const LifecycleState target = registry.rack(id).value().lifecycle() == LifecycleState::Active
                                      ? LifecycleState::Maintenance
                                      : LifecycleState::Active;
    RR_REQUIRE_OK(registry.transition_lifecycle(transition(registry, id, target)));
  }
  RackRecord record = registry.rack(id).value().record();
  const std::uint64_t shift = kLastCount - 1 - record.generation.value();
  record.generation = RackGeneration::create(kLastCount - 1).value();
  record.provenance_dropped += shift;
  // The transitions between two states come in pairs; an odd one is a revision.
  const std::uint64_t odd = shift % 2;
  record.revision = RackRevision::create(record.revision.value() + odd).value();
  for (GenerationEvidence& evidence : record.generation_evidence) {
    evidence.generation = RackGeneration::create(evidence.generation.value() + shift).value();
    evidence.revision = RackRevision::create(evidence.revision.value() + odd).value();
  }
  refresh_evidence(record);
  RackRegistry late;
  RR_REQUIRE_OK(restore_from(late, record));

  const Receipt last = late.move_member(movement(late, id, "m1", "full:[3,5)"));
  RR_REQUIRE_OK(last);
  RR_CHECK_EQ(last.value().generation.value(), kLastCount);
  const Bytes image = image_of(late);
  RR_REQUIRE_CODE(late.insert_member(insertion(late, id, "n", "y", "zero-u")),
                  ErrorCode::LimitExceeded);
  RR_REQUIRE_CODE(late.remove_member(removal(late, id, "m1")), ErrorCode::LimitExceeded);
  RR_REQUIRE_CODE(late.move_member(movement(late, id, "m1", "full:[1,3)")),
                  ErrorCode::LimitExceeded);
  RR_REQUIRE_CODE(late.replace_member(replacement(late, id, "m1", "y")), ErrorCode::LimitExceeded);
  RR_REQUIRE_CODE(late.transition_lifecycle(transition(late, id, LifecycleState::Retired)),
                  ErrorCode::LimitExceeded);
  SetRackStructureRequest structure = restructuring(late, id);
  structure.power_domains = {power("pdu-1")};
  RR_REQUIRE_CODE(late.set_rack_structure(structure), ErrorCode::LimitExceeded);
  RR_CHECK(image_of(late) == image);
  RR_REQUIRE_OK(RackSnapshot::from_bytes(image.data(), image.size()));
}

RR_TEST(an_accepted_change_of_the_structure_always_moves_the_revision) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE(prepare(registry, id, LifecycleState::Defined));
  RackRecord record = registry.rack(id).value().record();
  record.revision = RackRevision::create(kLastCount).value();
  refresh_evidence(record);
  RackRegistry late;
  if (!restore_from(late, record)) {
    return;  // a reader that refuses a revision above the generation is as good
  }
  SetRackStructureRequest request = restructuring(late, id);
  request.unit_count = 12;
  const Receipt answer = late.set_rack_structure(request);
  RR_REQUIRE_CODE(answer, ErrorCode::LimitExceeded);
  RR_CHECK_EQ(late.rack(id).value().unit_count(), 10u);
}

RR_TEST(a_move_onto_the_same_span_does_not_change_the_generation_of_the_span) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE(prepare(registry, id, LifecycleState::Active));
  const MemberRecord before = registry.member(id, member_id("m1")).value().value();
  const Receipt same = registry.move_member(movement(registry, id, "m1", "full:[1,3)"));
  RR_REQUIRE_OK(same);
  const MemberRecord after = registry.member(id, member_id("m1")).value().value();
  RR_CHECK_EQ(after.mount_generation, before.mount_generation);
  RR_CHECK_EQ(after.provenance.size(), before.provenance.size() + 1);
  const Receipt other = registry.move_member(movement(registry, id, "m1", "full:[2,4)"));
  RR_REQUIRE_OK(other);
  const MemberRecord moved = registry.member(id, member_id("m1")).value().value();
  RR_CHECK_EQ(moved.mount_generation, other.value().generation);
}

// ---------------------------------------------------------------------------
// Bounds
// ---------------------------------------------------------------------------

RR_TEST(a_rack_holds_exactly_the_documented_number_of_members) {
  RackRegistry source;
  const RackId id = rack_id("a");
  RR_REQUIRE_OK(source.register_rack(registration("a")));
  for (std::size_t index = 0; index < kMaxProvenanceRecordsPerRack; ++index) {
    const std::string name = std::to_string(10000 + index);
    RR_REQUIRE_OK(source.insert_member(insertion(source, id, name, name, "zero-u")));
  }
  // The same history, continued up to one member below the bound.
  RackRecord record = source.rack(id).value().record();
  const MemberRecord model = record.members.begin()->second;
  for (std::uint64_t index = record.members.size(); index + 1 < kMaxMembersPerRack; ++index) {
    MemberRecord member = model;
    member.member_id = member_id(std::to_string(10000 + index));
    member.asset_id = asset_id(std::to_string(10000 + index));
    member.mount_generation = RackGeneration::create(index + 2).value();
    member.asset_generation = member.mount_generation;
    member.created_at_membership_generation = MembershipGeneration::create(index + 1).value();
    record.members.emplace(member.member_id, member);
  }
  const std::uint64_t shift = record.members.size() - record.membership_generation.value();
  record.membership_generation = MembershipGeneration::create(record.members.size()).value();
  record.generation = RackGeneration::create(record.members.size() + 1).value();
  record.provenance_dropped += shift;
  for (GenerationEvidence& evidence : record.generation_evidence) {
    evidence.generation = RackGeneration::create(evidence.generation.value() + shift).value();
    evidence.membership_generation =
        MembershipGeneration::create(evidence.membership_generation.value() + shift).value();
    evidence.member_count += static_cast<std::uint32_t>(shift);
  }
  refresh_evidence(record);
  RackRegistry registry;
  RR_REQUIRE_OK(restore_from(registry, record));
  RR_CHECK_EQ(registry.stats().member_count, kMaxMembersPerRack - 1);

  RR_REQUIRE_OK(registry.insert_member(insertion(registry, id, "last", "last", "zero-u")));
  const Receipt over = registry.insert_member(insertion(registry, id, "over", "over", "zero-u"));
  RR_REQUIRE_CODE(over, ErrorCode::LimitExceeded);
  RR_CHECK_EQ(over.error().detail.expected, std::uint64_t{kMaxMembersPerRack});
  const Bytes image = image_of(registry);
  RR_REQUIRE_OK(RackSnapshot::from_bytes(image.data(), image.size()));
  // A place that becomes free can be used again.
  RR_REQUIRE_OK(registry.remove_member(removal(registry, id, "last")));
  RR_REQUIRE_OK(registry.insert_member(insertion(registry, id, "over", "over", "zero-u")));
  RR_CHECK_EQ(registry.stats().member_count, kMaxMembersPerRack);
}

RR_TEST(a_registry_holds_exactly_the_documented_number_of_racks) {
  RackRegistry registry;
  for (std::size_t index = 0; index < kMaxRacks; ++index) {
    RR_REQUIRE_OK(registry.register_rack(registration(std::to_string(index))));
  }
  RR_REQUIRE_CODE(registry.register_rack(registration("over")), ErrorCode::LimitExceeded);
  RR_REQUIRE_CODE(registry.register_rack(registration("7")), ErrorCode::DuplicateRackId);
  RR_CHECK_EQ(registry.rack_count(), kMaxRacks);
  const Bytes image = image_of(registry);
  const auto decoded = RackSnapshot::from_bytes(image.data(), image.size());
  RR_REQUIRE_OK(decoded);
  RR_CHECK_EQ(decoded.value().rack_count(), kMaxRacks);
}

RR_TEST(trails_evidence_and_retained_generations_stop_at_their_bounds) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE_OK(registry.register_rack(registration("a")));
  RR_REQUIRE_OK(registry.insert_member(insertion(registry, id, "m", "x", "full:[1,3)")));
  const std::size_t moves = kMaxProvenanceRecordsPerRack + 3;
  for (std::size_t index = 0; index < moves; ++index) {
    MoveMemberRequest request =
        movement(registry, id, "m", index % 2 == 0 ? "full:[3,5)" : "full:[1,3)");
    request.identity.provenance = by(100 + index);
    RR_REQUIRE_OK(registry.move_member(request));
    const RackView view = registry.rack(id).value();
    const std::size_t written = index + 3;
    const std::size_t kept = std::min(written, kMaxProvenanceRecordsPerRack);
    RR_CHECK_EQ(view.provenance().size(), kept);
    RR_CHECK_EQ(view.provenance_dropped(), std::uint64_t{written - kept});
    RR_CHECK_EQ(view.provenance().back().source_sequence, std::uint64_t{100 + index});
    const MemberRecord member = view.member(member_id("m")).value();
    const std::size_t of_member = std::min(index + 2, kMaxProvenanceRecordsPerMember);
    RR_CHECK_EQ(member.provenance.size(), of_member);
    RR_CHECK_EQ(member.provenance_dropped, std::uint64_t{index + 2 - of_member});
    RR_CHECK_EQ(member.provenance.back().source_sequence, std::uint64_t{100 + index});
    RR_CHECK_EQ(view.generation_evidence().size(),
                std::min(written, kMaxRetainedGenerationsPerRack));
    RR_CHECK_EQ(view.generation_evidence().back().state_digest, view.state_digest());
    const std::size_t earlier = written - 1;
    RR_CHECK_EQ(registry.stats().retained_generation_records,
                std::min(earlier, kMaxRetainedGenerationsPerRack));
  }
  // The ring holds the eight generations before the current one, no more.
  const std::uint64_t current = registry.rack(id).value().generation().value();
  for (std::uint64_t back = 0; back <= kMaxRetainedGenerationsPerRack; ++back) {
    const auto diff =
        registry.diff_generations(id, RackGeneration::create(current - back).value());
    RR_REQUIRE_OK(diff);
    RR_CHECK_EQ(diff.value().from_generation.value(), current - back);
    std::size_t moved = 0;
    for (const auto& change : diff.value().member_changes) {
      moved += has_flag(change.flags, MemberChangeFlag::Moved) ? 1u : 0u;
    }
    RR_CHECK_EQ(moved, std::size_t{back % 2});
  }
  const RackGeneration gone =
      RackGeneration::create(current - kMaxRetainedGenerationsPerRack - 1).value();
  RR_REQUIRE_CODE(registry.diff_generations(id, gone), ErrorCode::GenerationNotRetained);
  RR_REQUIRE_CODE(registry.diff_generations(id, RackGeneration::create(current + 1).value()),
                  ErrorCode::GenerationNotRetained);
  RR_REQUIRE_CODE(registry.diff_generations(id, RackGeneration::create(current).value(), gone),
                  ErrorCode::GenerationNotRetained);
}

// ---------------------------------------------------------------------------
// Snapshots and rollbacks
// ---------------------------------------------------------------------------

RR_TEST(an_empty_producer_is_no_producer) {
  RackRegistry registry;
  RR_REQUIRE_OK(registry.register_rack(registration("a")));
  const RackSnapshot named = registry.snapshot(SourceReference{});
  const Bytes image = named.to_bytes();
  const auto decoded = RackSnapshot::from_bytes(image.data(), image.size());
  RR_REQUIRE_OK(decoded);
  RR_CHECK_EQ(decoded.value().state_digest(), registry.state_digest());
  RR_CHECK(image == image_of(registry));
}

RR_TEST(a_failed_publication_takes_nothing_from_the_retained_generations) {
  const rrtest::TempDir directory("contract-retained");
  auto fail = std::make_shared<bool>(false);
  StoreOptions options = rrtest::store_options_for(directory.file("racks.state"), "wr:contract");
  options.fault_hook = [fail](WriteStage stage) {
    if (*fail && stage == WriteStage::AfterTempWritten) {
      throw std::runtime_error("no space left");
    }
  };
  const auto opened = RackStore::open(options);
  RR_REQUIRE(opened.has_value());
  RackStore& store = *opened.value();
  const RackId id = rack_id("a");
  RR_REQUIRE_OK(store.register_rack(registration("a")));
  RR_REQUIRE_OK(store.register_rack(registration("b")));
  RR_REQUIRE_OK(store.insert_member(insertion(store, rack_id("b"), "m", "x", "zero-u")));

  const auto check_all = [&](const std::string& operation) {
    const std::uint64_t current = store.rack(id).value().generation().value();
    const std::uint64_t oldest =
        current > kMaxRetainedGenerationsPerRack ? current - kMaxRetainedGenerationsPerRack : 1;
    const std::size_t retained = store.stats().retained_generation_records;
    const Bytes before = store.snapshot().to_bytes();
    *fail = true;
    const Receipt refused =
        operation == "insert"
            ? store.insert_member(insertion(store, id, "lost", "lost", "zero-u"))
            : store.register_rack(registration("c"));
    *fail = false;
    RR_CHECK(!refused.has_value());
    RR_CHECK(store.snapshot().to_bytes() == before);
    RR_CHECK_EQ(store.stats().retained_generation_records, retained);
    for (std::uint64_t generation = oldest; generation <= current; ++generation) {
      const auto diff = store.diff_generations(id, RackGeneration::create(generation).value());
      RR_REQUIRE_OK(diff);
      RR_CHECK_EQ(diff.value().member_changes.size(), std::size_t{current - generation});
    }
    RR_REQUIRE_OK(store.diff_generations(rack_id("b"), RackGeneration::initial()));
  };
  // Below the bound of the ring, exactly at it, and beyond it.
  for (std::size_t index = 0; index < kMaxRetainedGenerationsPerRack + 2; ++index) {
    const std::string name = std::to_string(index);
    RR_REQUIRE_OK(store.insert_member(insertion(store, id, name, name, "zero-u")));
    check_all("insert");
    check_all("register");
    check_all("insert");
  }
}

RR_TEST(restoring_another_past_forgets_the_retained_generations) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE(prepare(registry, id, LifecycleState::Defined));
  // The same rack identity at the same generation, but another history.
  RackRegistry other;
  RR_REQUIRE(prepare(other, id, LifecycleState::Commissioned));
  RR_REQUIRE_OK(registry.move_member(movement(registry, id, "m1", "full:[3,5)")));
  RR_REQUIRE_OK(registry.move_member(movement(registry, id, "m1", "full:[5,7)")));
  RR_REQUIRE_OK(registry.register_rack(registration("only-here")));
  RR_REQUIRE_OK(registry.restore(other.snapshot()));
  RR_CHECK(image_of(registry) == image_of(other));
  RR_CHECK(!registry.contains_rack(rack_id("only-here")));
  RR_CHECK_EQ(registry.stats().retained_generation_records, std::size_t{0});
  RR_REQUIRE_CODE(registry.diff_generations(id, RackGeneration::initial()),
                  ErrorCode::GenerationNotRetained);
}

RR_TEST(what_a_query_returned_does_not_change_afterwards) {
  RackRegistry registry;
  const RackId id = rack_id("a");
  RR_REQUIRE(prepare(registry, id, LifecycleState::Active));
  const RackView view = registry.rack(id).value();
  const StateDigest digest = view.state_digest();
  const std::vector<MemberRecord> members =
      registry.members(id, MemberOrder::MountOrder).value();
  const std::vector<OccupancyRecord> occupancy = registry.occupancy(id).value();
  const RackSnapshot snapshot = registry.snapshot();
  const Bytes image = snapshot.to_bytes();
  RR_REQUIRE_OK(registry.move_member(movement(registry, id, "m1", "full:[7,9)")));
  RR_REQUIRE_OK(registry.remove_member(removal(registry, id, "m2")));
  RR_REQUIRE_OK(registry.register_rack(registration("b")));
  RR_CHECK_EQ(view.state_digest(), digest);
  RR_CHECK_EQ(view.member_count(), std::size_t{2});
  RR_REQUIRE(members.size() == 2 && occupancy.size() == 2);
  RR_CHECK_EQ(members[0].mount.to_text(), std::string("full:[1,3)"));
  RR_CHECK_EQ(occupancy[0].mount.to_text(), std::string("full:[1,3)"));
  RR_CHECK(snapshot.to_bytes() == image);
}

// ---------------------------------------------------------------------------
// Many threads
// ---------------------------------------------------------------------------

RR_TEST(every_mutation_of_many_threads_is_counted_once) {
  constexpr int kThreads = 6;
  constexpr int kAttempts = 250;
  RackRegistry registry;
  const std::vector<RackId> racks = {rack_id("a"), rack_id("b")};
  RR_REQUIRE_OK(registry.register_rack(registration("a")));
  RR_REQUIRE_OK(registry.register_rack(registration("b")));
  std::atomic<std::uint64_t> accepted[2] = {};
  std::atomic<std::uint64_t> members[2] = {};
  std::atomic<std::uint64_t> structures[2] = {};
  std::atomic<std::uint64_t> refused{0};
  std::atomic<std::uint64_t> torn{0};
  std::atomic<bool> stop{false};
  std::vector<std::thread> threads;
  for (int index = 0; index < kThreads; ++index) {
    threads.emplace_back([&, index]() {
      rrtest::Random random(static_cast<std::uint64_t>(index) + 77);
      const std::string own = "t" + std::to_string(index);
      for (int attempt = 0; attempt < kAttempts; ++attempt) {
        const std::size_t pick = random.below(2);
        const RackId& id = racks[pick];
        const std::uint32_t kind = random.below(4);
        bool ok = false;
        if (kind == 0) {
          SetRackStructureRequest request = restructuring(registry, id);
          request.unit_count = 10 + random.below(5);
          ok = registry.set_rack_structure(request).has_value();
          structures[pick] += ok ? 1u : 0u;
        } else if (registry.member(id, member_id(own)).value().has_value()) {
          ok = kind == 1
                   ? registry.remove_member(removal(registry, id, own)).has_value()
                   : registry.move_member(movement(registry, id, own, "zero-u")).has_value();
          members[pick] += ok ? 1u : 0u;
        } else {
          const std::uint32_t unit = static_cast<std::uint32_t>(index) + 1;
          InsertMemberRequest request = insertion(registry, id, own, own, "zero-u");
          request.mount =
              MountSpan::full_units(RackUnitRange::inclusive(unit, unit).value()).value();
          ok = registry.insert_member(request).has_value();
          members[pick] += ok ? 1u : 0u;
        }
        accepted[pick] += ok ? 1u : 0u;
        refused += ok ? 0u : 1u;
      }
    });
  }
  std::vector<std::thread> readers;
  for (int index = 0; index < 2; ++index) {
    readers.emplace_back([&]() {
      std::uint64_t last = 0;
      do {
        const RackView view = registry.rack(racks[0]).value();
        const GenerationEvidence evidence = view.generation_evidence().back();
        if (evidence.generation != view.generation() || evidence.state_digest != view.state_digest() ||
            view.generation().value() !=
                view.revision().value() + view.membership_generation().value() ||
            view.generation().value() < last) {
          ++torn;
        }
        last = view.generation().value();
        if (!registry.snapshot().validate()) {
          ++torn;
        }
      } while (!stop.load());
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  stop.store(true);
  for (std::thread& reader : readers) {
    reader.join();
  }
  RR_CHECK_EQ(torn.load(), 0u);
  for (std::size_t pick = 0; pick < 2; ++pick) {
    const RackView view = registry.rack(racks[pick]).value();
    RR_CHECK_EQ(view.generation().value(), accepted[pick].load() + 1);
    RR_CHECK_EQ(view.revision().value(), structures[pick].load() + 1);
    RR_CHECK_EQ(view.membership_generation().value(), members[pick].load());
    RR_CHECK_EQ(view.provenance().size() + view.provenance_dropped(), accepted[pick].load() + 1);
  }
  RR_CHECK_EQ(registry.stats().total_rejections, refused.load());
}

// ---------------------------------------------------------------------------
// An independent plain model over long random sequences
// ---------------------------------------------------------------------------

namespace {

struct PlainMember {
  std::string asset{};
  std::string mount = "zero-u";
  int kind = 2;  // 0 full, 1 shared, 2 zero-u
  std::uint32_t begin = 0;
  std::uint32_t end = 0;
  std::string shared{};
  std::uint32_t capacity = 0;
  int state = 0;
  std::set<std::string> required{};
  std::set<std::string> forbids{};
  std::uint64_t mounted_at = 0;
  std::uint64_t asset_at = 0;
  std::uint64_t created_at = 0;
  std::deque<std::uint64_t> trail{};
  std::uint64_t dropped = 0;
};

struct PlainRequest {
  std::string name{};
  std::string content{};
  std::uint64_t generation = 0;
  std::uint64_t revision = 0;
  std::uint64_t membership = 0;
};

struct PlainRack {
  std::uint32_t units = 0;
  std::string profile{};
  std::set<std::string> provides{};
  std::set<std::string> power{};
  std::set<std::string> cooling{};
  std::string label{};
  int life = 0;
  std::uint64_t generation = 1;
  std::uint64_t revision = 1;
  std::uint64_t membership = 0;
  std::map<std::string, PlainMember> members{};
  std::deque<std::uint64_t> trail{};
  std::uint64_t dropped = 0;
  std::deque<PlainRequest> requests{};
  std::uint64_t requests_dropped = 0;
  std::deque<std::uint64_t> retained{};
};

std::string joined(const std::set<std::string>& values) {
  std::string text;
  for (const std::string& value : values) {
    text += (text.empty() ? "" : ",") + value;
  }
  return text;
}

void remember(std::deque<std::uint64_t>& trail, std::uint64_t& dropped, std::uint64_t value,
              std::size_t bound) {
  trail.push_back(value);
  if (trail.size() > bound) {
    trail.pop_front();
    ++dropped;
  }
}

// The occupation rules of README section 4, one slot at a time.
std::set<ErrorCode> occupation(const PlainRack& rack, const PlainMember& wanted,
                               const std::string& ignored) {
  std::set<ErrorCode> reasons;
  if (wanted.kind == 2) {
    return reasons;
  }
  for (std::uint32_t slot = wanted.begin; slot < wanted.end; ++slot) {
    if (slot < 1 || slot > rack.units * 2) {
      reasons.insert(ErrorCode::MountOutOfBounds);
    }
  }
  std::uint32_t together = 0;
  for (const auto& [name, other] : rack.members) {
    if (name == ignored || other.kind == 2) {
      continue;
    }
    bool touch = false;
    for (std::uint32_t slot = wanted.begin; slot < wanted.end; ++slot) {
      touch = touch || (slot >= other.begin && slot < other.end);
    }
    if (!touch) {
      continue;
    }
    if (wanted.kind == 1 && other.kind == 1 && wanted.shared == other.shared &&
        wanted.begin == other.begin && wanted.end == other.end) {
      ++together;
      if (other.capacity != wanted.capacity) {
        reasons.insert(ErrorCode::SharedMountClassMismatch);
      }
    } else {
      reasons.insert(ErrorCode::OccupancyOverlap);
    }
  }
  if (wanted.kind == 1 && together > 0 && together + 1 > wanted.capacity) {
    reasons.insert(ErrorCode::SharedMountCapacityExceeded);
  }
  return reasons;
}

bool fits(const std::set<std::string>& provides, const PlainMember& member) {
  return std::all_of(member.required.begin(), member.required.end(),
                     [&](const std::string& t) { return provides.count(t) != 0; }) &&
         std::none_of(member.forbids.begin(), member.forbids.end(),
                      [&](const std::string& t) { return provides.count(t) != 0; });
}

std::set<std::string> some_of(rrtest::Random& random, const std::vector<std::string>& names,
                              std::uint32_t one_in) {
  std::set<std::string> chosen;
  for (const std::string& name : names) {
    if (random.below(one_in) == 0) {
      chosen.insert(name);
    }
  }
  return chosen;
}

struct Pair {
  RackRegistry registry{};
  std::map<std::string, PlainRack> racks{};
  std::uint64_t rejections = 0;
};

// Everything the queries say about one rack against the model.
void compare_rack(const Pair& pair, const std::string& name) {
  const auto found = pair.registry.rack(RackId::parse(name).value());
  RR_REQUIRE_OK(found);
  const RackView& view = found.value();
  const PlainRack& rack = pair.racks.at(name);
  RR_CHECK_EQ(view.generation().value(), rack.generation);
  RR_CHECK_EQ(view.revision().value(), rack.revision);
  RR_CHECK_EQ(view.membership_generation().value(), rack.membership);
  RR_CHECK_EQ(static_cast<int>(view.lifecycle()), rack.life);
  RR_CHECK_EQ(view.unit_count(), rack.units);
  RR_CHECK_EQ(view.profile().id.text(), rack.profile);
  RR_CHECK_EQ(view.profile().provides.to_text(), joined(rack.provides));
  RR_CHECK_EQ(view.label().text(), rack.label);
  RR_CHECK_EQ(view.power_domains().size(), rack.power.size());
  RR_CHECK_EQ(view.cooling_domains().size(), rack.cooling.size());
  RR_CHECK(std::equal(rack.power.begin(), rack.power.end(), view.power_domains().begin(),
                      view.power_domains().end(),
                      [](const std::string& a, const auto& b) { return a == b.text(); }));
  RR_CHECK(std::equal(rack.cooling.begin(), rack.cooling.end(), view.cooling_domains().begin(),
                      view.cooling_domains().end(),
                      [](const std::string& a, const auto& b) { return a == b.text(); }));
  const auto same_trail = [](const std::vector<ProvenanceRecord>& records,
                             const std::deque<std::uint64_t>& expected) {
    return std::equal(records.begin(), records.end(), expected.begin(), expected.end(),
                      [](const ProvenanceRecord& record, std::uint64_t sequence) {
                        return record.source_sequence == sequence;
                      });
  };
  RR_CHECK(same_trail(view.provenance(), rack.trail));
  RR_CHECK_EQ(view.provenance_dropped(), rack.dropped);
  RR_CHECK_EQ(view.idempotency_dropped(), rack.requests_dropped);
  RR_CHECK_EQ(view.record().idempotency.size(), rack.requests.size());
  RR_REQUIRE(!view.generation_evidence().empty());
  RR_CHECK_EQ(view.generation_evidence().back().generation.value(), rack.generation);
  RR_CHECK_EQ(view.generation_evidence().back().state_digest, view.state_digest());

  RR_REQUIRE(view.member_count() == rack.members.size());
  auto expected = rack.members.begin();
  const std::vector<MemberRecord> members = view.members(MemberOrder::IdentityOrder);
  for (const MemberRecord& member : members) {
    const PlainMember& plain = expected->second;
    RR_CHECK_EQ(member.member_id.text(), expected->first);
    RR_CHECK_EQ(member.asset_id.text(), plain.asset);
    RR_CHECK_EQ(member.mount.to_text(), plain.mount);
    RR_CHECK_EQ(static_cast<int>(member.state), plain.state);
    RR_CHECK_EQ(member.requirements.required.to_text(), joined(plain.required));
    RR_CHECK_EQ(member.requirements.forbids.to_text(), joined(plain.forbids));
    RR_CHECK_EQ(member.mount_generation.value(), plain.mounted_at);
    RR_CHECK_EQ(member.asset_generation.value(), plain.asset_at);
    RR_CHECK_EQ(member.created_at_membership_generation.value(), plain.created_at);
    RR_CHECK(same_trail(member.provenance, plain.trail));
    RR_CHECK_EQ(member.provenance_dropped, plain.dropped);
    ++expected;
  }

  // Mount order, free ranges and shared places, slot by slot.
  std::vector<bool> used(rack.units * 2 + 2, false);
  std::map<std::string, std::pair<std::uint32_t, std::uint32_t>> places;
  for (const auto& [id, plain] : rack.members) {
    for (std::uint32_t slot = plain.begin; slot < plain.end; ++slot) {
      used[slot] = true;
    }
    if (plain.kind == 1) {
      auto& place = places[plain.mount.substr(7, plain.mount.rfind('/') - 7)];
      place.first += 1;
      place.second = plain.capacity;
    }
  }
  const std::vector<FreeSpan> free = view.free_spans();
  std::uint32_t before = 0;
  for (const FreeSpan& gap : free) {
    RR_CHECK(gap.span.begin() > before);
    before = gap.span.end();
    for (std::uint32_t slot = gap.span.begin(); slot < gap.span.end(); ++slot) {
      RR_CHECK(slot <= rack.units * 2 && !used[slot]);
      used[slot] = true;
    }
  }
  RR_CHECK(std::all_of(used.begin() + 1, used.end() - 1, [](bool value) { return value; }));
  const std::vector<SharedSpanAvailability> shared = view.shared_availability();
  RR_CHECK_EQ(shared.size(), places.size());
  for (const SharedSpanAvailability& place : shared) {
    const auto known = places.find(place.span.to_text() + "/" + place.shared_class.text());
    RR_REQUIRE(known != places.end());
    RR_CHECK_EQ(place.occupied, known->second.first);
    RR_CHECK_EQ(place.capacity, known->second.second);
  }
  const std::vector<OccupancyRecord> occupancy = view.occupancy();
  RR_CHECK_EQ(occupancy.size(), rack.members.size());
  const auto key = [](const OccupancyRecord& record) {
    return std::make_tuple(record.mount.is_zero_u(), record.mount.span().begin(),
                           record.mount.span().end(), record.member_id.text());
  };
  for (std::size_t index = 1; index < occupancy.size(); ++index) {
    RR_CHECK(key(occupancy[index - 1]) < key(occupancy[index]));
  }
  for (std::uint64_t back = 0; back < 11 && back < rack.generation; ++back) {
    const std::uint64_t generation = rack.generation - back;
    const bool kept = back == 0 || std::count(rack.retained.begin(), rack.retained.end(),
                                              generation) != 0;
    const auto diff =
        pair.registry.diff_generations(view.id(), RackGeneration::create(generation).value());
    RR_CHECK_EQ(diff.has_value(), kept);
    if (!kept && !diff.has_value()) {
      RR_CHECK_EQ(diff.error().code, ErrorCode::GenerationNotRetained);
    }
  }
}

void run_model(std::uint64_t seed, int steps) {
  std::cout << "  model seed " << seed << " steps " << steps << "\n";
  rrtest::Random random(seed);
  Pair pair;
  std::map<std::string, PlainRack> saved_racks;
  Bytes saved_image = image_of(pair.registry);
  Bytes image = saved_image;
  // What was sent under each request identity that was accepted.
  std::map<std::pair<std::string, std::string>, std::pair<std::string, std::function<Receipt()>>>
      sent;
  int accepted = 0;
  int replayed = 0;
  std::uint64_t names = 0;
  const std::vector<std::string> trait_names = {"t1", "t2", "t3"};
  const std::vector<std::string> domain_names = {"d1", "d2", "d3"};

  for (int step = 0; step < steps; ++step) {
    const std::string name = "rack:" + std::to_string(random.below(3));
    const std::uint64_t sequence = static_cast<std::uint64_t>(step) + 10;
    MutationIdentity identity;
    identity.provenance = by(sequence);
    std::string request_name;
    if (random.below(3) != 0) {
      request_name = random.below(4) == 0 && names > 0
                         ? "q" + std::to_string(names - 1 - random.below(static_cast<std::uint32_t>(
                                                                std::min<std::uint64_t>(names, 90))))
                         : "q" + std::to_string(names++);
      identity.request_id = RequestId::parse(request_name).value();
    }
    const auto entry = pair.racks.find(name);
    const bool known = entry != pair.racks.end();
    PlainRack next = known ? entry->second : PlainRack{};
    MembershipPrecondition precondition;
    precondition.expected_generation =
        RackGeneration::create(random.below(12) == 0 ? next.generation + 1 : next.generation)
            .value();
    precondition.expected_membership_generation =
        MembershipGeneration::create(random.below(12) == 0 ? next.membership + 1 : next.membership)
            .value();
    const bool stale = precondition.expected_generation.value() != next.generation;
    const bool stale_membership =
        precondition.expected_membership_generation.value() != next.membership;

    const RackId id = RackId::parse(name).value();
    const std::string member = "rm:" + std::to_string(random.below(9));
    const std::string asset = "x" + std::to_string(random.below(9));
    PlainMember wanted;
    wanted.kind = static_cast<int>(random.below(5)) / 2;
    if (wanted.kind != 2) {
      wanted.begin = 1 + random.below(18);
      wanted.end = wanted.begin + 1 + random.below(4);
      wanted.mount = std::string(wanted.kind == 0 ? "full" : "shared") + ":[" +
                     std::to_string(wanted.begin) + "," + std::to_string(wanted.end) + ")";
    }
    if (wanted.kind == 1) {
      wanted.begin = 1 + 2 * random.below(3);
      wanted.end = wanted.begin + 2;
      wanted.shared = random.below(4) == 0 ? "smc:q" : "smc:p";
      wanted.capacity = random.below(5) == 0 ? 3 : 2;
      wanted.mount = "shared:[" + std::to_string(wanted.begin) + "," + std::to_string(wanted.end) +
                     ")/" + wanted.shared + "/" + std::to_string(wanted.capacity);
    }
    wanted.asset = asset;
    wanted.state = static_cast<int>(random.below(2));
    wanted.required = some_of(random, trait_names, 5);
    wanted.forbids = some_of(random, trait_names, 9);
    MemberRequirements requirements;
    requirements.required = traits(joined(wanted.required));
    requirements.forbids = traits(joined(wanted.forbids));

    // The model decides first: one certain reason, or the reasons that apply.
    std::set<ErrorCode> reasons;
    std::string content;
    const PlainRequest* repeated = nullptr;
    const auto preconditions = [&](bool membership_too) {
      if (!known) {
        reasons.insert(ErrorCode::UnknownRackId);
        return;
      }
      for (const PlainRequest& request : entry->second.requests) {
        if (!request_name.empty() && request.name == request_name) {
          if (request.content == content) {
            repeated = &request;
          } else {
            reasons.insert(ErrorCode::RequestIdConflict);
          }
          return;
        }
      }
      if (stale) {
        reasons.insert(ErrorCode::StaleRackGeneration);
      } else if (membership_too && stale_membership) {
        reasons.insert(ErrorCode::StaleMembershipGeneration);
      }
    };
    const auto decided = [&]() { return repeated != nullptr || !reasons.empty(); };

    std::function<Receipt()> send;
    const std::uint32_t kind = known ? random.below(20) : 0;
    bool membership_change = false;
    bool structure_change = false;
    if (kind == 0) {
      RegisterRackRequest request;
      request.structure.id = id;
      const std::uint32_t units = random.below(20) == 0 ? 0 : 8 + random.below(3);
      const std::set<std::string> provides = some_of(random, trait_names, 2);
      request.structure.unit_count = units;
      request.structure.profile.id = CompatibilityProfileId::parse("cp:a").value();
      request.structure.profile.provides = traits(joined(provides));
      request.identity = identity;
      content = "register|" + std::to_string(units) + "|" + joined(provides);
      if (known) {
        preconditions(false);
        reasons.erase(ErrorCode::StaleRackGeneration);
        if (!decided()) {
          reasons.insert(ErrorCode::DuplicateRackId);
        }
      } else if (units == 0) {
        reasons.insert(ErrorCode::InvalidRange);
      }
      if (!decided()) {
        next = PlainRack{};
        next.units = units;
        next.profile = "cp:a";
        next.provides = provides;
        next.generation = 0;
        next.revision = 0;
        structure_change = true;
      }
      send = [&pair, request]() { return pair.registry.register_rack(request); };
    } else if (kind < 4) {
      SetRackStructureRequest request;
      request.rack_id = id;
      request.precondition.expected_generation = precondition.expected_generation;
      const bool domains_only = random.below(2) == 0;
      if (!domains_only) {
        next.units = 6 + random.below(5);
        next.provides = some_of(random, trait_names, 2);
        next.profile = random.below(2) == 0 ? "cp:a" : "cp:b";
        next.label = random.below(2) == 0 ? "" : "name";
      }
      next.power = some_of(random, domain_names, 2);
      next.cooling = some_of(random, domain_names, 2);
      request.unit_count = next.units;
      request.profile.id = CompatibilityProfileId::parse(next.profile).value();
      request.profile.provides = traits(joined(next.provides));
      if (!next.label.empty()) {
        request.label = DisplayLabel::parse(next.label).value();
      }
      for (const std::string& domain : next.power) {
        request.power_domains.push_back(power(domain));
      }
      for (const std::string& domain : next.cooling) {
        request.cooling_domains.push_back(cooling(domain));
      }
      request.identity = identity;
      content = "structure|" + std::to_string(next.units) + "|" + next.profile + "|" +
                joined(next.provides) + "|" + joined(next.power) + "|" + joined(next.cooling) +
                "|" + next.label;
      preconditions(false);
      if (!decided()) {
        const PlainRack& old = entry->second;
        const bool same_body = old.units == next.units && old.profile == next.profile &&
                               old.provides == next.provides && old.label == next.label;
        const bool same_domains = old.power == next.power && old.cooling == next.cooling;
        if (old.life >= 4 || (old.life == 3 && (!same_body || same_domains))) {
          reasons.insert(ErrorCode::LifecycleMutationForbidden);
        }
      }
      if (!decided()) {
        for (const auto& [other, plain] : next.members) {
          if (plain.kind != 2 && plain.end > next.units * 2 + 1) {
            reasons.insert(ErrorCode::RackExtentWouldEvictMembers);
          }
          if (!fits(next.provides, plain)) {
            reasons.insert(ErrorCode::CompatibilityUnsatisfied);
          }
        }
        structure_change = true;
      }
      send = [&pair, request]() { return pair.registry.set_rack_structure(request); };
    } else if (kind < 7) {
      TransitionLifecycleRequest request;
      request.rack_id = id;
      request.precondition.expected_generation = precondition.expected_generation;
      const int expected_state =
          random.below(12) == 0 ? static_cast<int>(random.below(6)) : next.life;
      // The frozen states are rare, otherwise nothing happens any more.
      const int target = random.below(150) == 0 ? 4 + static_cast<int>(random.below(2))
                                               : static_cast<int>(random.below(4));
      request.precondition.expected_state = static_cast<LifecycleState>(expected_state);
      request.target = static_cast<LifecycleState>(target);
      request.identity = identity;
      content = "transition|" + std::to_string(target);
      preconditions(false);
      if (!decided()) {
        const std::string step_name = std::to_string(next.life) + std::to_string(target);
        if (expected_state != next.life) {
          reasons.insert(ErrorCode::StaleLifecycleState);
        } else if (std::string("01 04 12 14 23 24 32 34 45").find(step_name) ==
                   std::string::npos) {
          reasons.insert(ErrorCode::LifecycleTransitionNotAllowed);
        }
        next.life = target;
      }
      send = [&pair, request]() { return pair.registry.transition_lifecycle(request); };
    } else {
      membership_change = true;
      const auto frozen = [&]() {
        if (!decided() && next.life >= 4) {
          reasons.insert(ErrorCode::LifecycleMutationForbidden);
        }
        return decided();
      };
      const bool here = next.members.count(member) != 0;
      std::string holder;
      for (const auto& [other, plain] : next.members) {
        if (plain.asset == asset) {
          holder = other;
        }
      }
      if (kind < 12) {
        InsertMemberRequest request;
        request.rack_id = id;
        request.precondition = precondition;
        request.member_id = RackMemberId::parse(member).value();
        request.asset_id = asset_id(asset);
        request.mount = mount(wanted.mount);
        request.state = static_cast<MembershipState>(wanted.state);
        request.requirements = requirements;
        request.identity = identity;
        content = "insert|" + member + "|" + asset + "|" + wanted.mount + "|" +
                  std::to_string(wanted.state) + "|" + joined(wanted.required) + "|" +
                  joined(wanted.forbids);
        preconditions(true);
        if (!frozen()) {
          reasons = occupation(next, wanted, "");
          if (here) {
            reasons.insert(ErrorCode::DuplicateMemberId);
          }
          if (!holder.empty()) {
            reasons.insert(ErrorCode::DuplicateAssetPlacement);
          }
          if (!fits(next.provides, wanted)) {
            reasons.insert(ErrorCode::CompatibilityUnsatisfied);
          }
          wanted.mounted_at = next.generation + 1;
          wanted.asset_at = next.generation + 1;
          wanted.created_at = next.membership + 1;
          remember(wanted.trail, wanted.dropped, sequence, kMaxProvenanceRecordsPerMember);
          next.members[member] = wanted;
        }
        send = [&pair, request]() { return pair.registry.insert_member(request); };
      } else if (kind < 14) {
        RemoveMemberRequest request;
        request.rack_id = id;
        request.precondition = precondition;
        request.member_id = RackMemberId::parse(member).value();
        request.identity = identity;
        content = "remove|" + member;
        preconditions(true);
        if (!frozen()) {
          if (!here) {
            reasons.insert(ErrorCode::UnknownMemberId);
          }
          next.members.erase(member);
        }
        send = [&pair, request]() { return pair.registry.remove_member(request); };
      } else if (kind < 17) {
        MoveMemberRequest request;
        request.rack_id = id;
        request.precondition = precondition;
        request.member_id = RackMemberId::parse(member).value();
        request.target_mount = mount(wanted.mount);
        request.identity = identity;
        content = "move|" + member + "|" + wanted.mount;
        preconditions(true);
        if (!frozen()) {
          reasons = here ? occupation(next, wanted, member)
                         : std::set<ErrorCode>{ErrorCode::UnknownMemberId};
          if (here) {
            PlainMember& moved = next.members[member];
            if (moved.mount != wanted.mount) {
              moved.mounted_at = next.generation + 1;
            }
            moved.mount = wanted.mount;
            moved.kind = wanted.kind;
            moved.begin = wanted.begin;
            moved.end = wanted.end;
            moved.shared = wanted.shared;
            moved.capacity = wanted.capacity;
            remember(moved.trail, moved.dropped, sequence, kMaxProvenanceRecordsPerMember);
          }
        }
        send = [&pair, request]() { return pair.registry.move_member(request); };
      } else {
        ReplaceMemberRequest request;
        request.rack_id = id;
        request.precondition = precondition;
        request.member_id = RackMemberId::parse(member).value();
        request.replacement_asset = asset_id(asset);
        request.target_state = static_cast<MembershipState>(wanted.state);
        request.requirements = requirements;
        request.identity = identity;
        content = "replace|" + member + "|" + asset + "|" + std::to_string(wanted.state) + "|" +
                  joined(wanted.required) + "|" + joined(wanted.forbids);
        preconditions(true);
        if (!frozen()) {
          if (!here) {
            reasons.insert(ErrorCode::UnknownMemberId);
          } else {
            if (!holder.empty()) {
              reasons.insert(ErrorCode::DuplicateAssetPlacement);
            }
            if (!fits(next.provides, wanted)) {
              reasons.insert(ErrorCode::CompatibilityUnsatisfied);
            }
            PlainMember& replaced = next.members[member];
            replaced.asset = asset;
            replaced.asset_at = next.generation + 1;
            replaced.state = wanted.state;
            replaced.required = wanted.required;
            replaced.forbids = wanted.forbids;
            remember(replaced.trail, replaced.dropped, sequence, kMaxProvenanceRecordsPerMember);
          }
        }
        send = [&pair, request]() { return pair.registry.replace_member(request); };
      }
    }

    if (known && !entry->second.requests.empty() && random.below(8) == 0) {
      // Instead of the new request an old one again, exactly as it was sent.
      const PlainRequest& old = entry->second.requests[random.below(
          static_cast<std::uint32_t>(entry->second.requests.size()))];
      const auto original = sent.find({name, old.name});
      if (original != sent.end() && original->second.first == old.content) {
        repeated = &old;
        content = old.content;
        send = original->second.second;
      }
    }
    const Receipt answer = send();
    const Bytes after = image_of(pair.registry);
    if (repeated != nullptr) {
      ++replayed;
      RR_REQUIRE_OK(answer);
      RR_CHECK(answer.value().replayed);
      RR_CHECK_EQ(answer.value().generation.value(), repeated->generation);
      RR_CHECK_EQ(answer.value().revision.value(), repeated->revision);
      RR_CHECK_EQ(answer.value().membership_generation.value(), repeated->membership);
      RR_CHECK(after == image);
    } else if (!reasons.empty()) {
      if (answer.has_value() || reasons.count(answer.error().code) == 0) {
        std::string allowed;
        for (const ErrorCode code : reasons) {
          allowed += " " + std::string(code_name(code));
        }
        rrtest::report_failure(__FILE__, __LINE__,
                               "seed " + std::to_string(seed) + " step " + std::to_string(step) +
                                   ": " + content + " gave " + rrtest::debug_text(answer) +
                                   ", the model allows" + allowed);
        return;
      }
      ++pair.rejections;
      RR_CHECK(after == image);
    } else {
      ++accepted;
      if (!answer.has_value()) {
        rrtest::report_failure(__FILE__, __LINE__,
                               "seed " + std::to_string(seed) + " step " + std::to_string(step) +
                                   ": the model accepts " + content + ", the registry says " +
                                   rrtest::debug_text(answer));
        return;
      }
      if (next.generation > 0) {
        next.retained.push_back(next.generation);
        if (next.retained.size() > kMaxRetainedGenerationsPerRack) {
          next.retained.pop_front();
        }
      }
      next.generation += 1;
      next.revision += structure_change ? 1 : 0;
      next.membership += membership_change ? 1 : 0;
      remember(next.trail, next.dropped, sequence, kMaxProvenanceRecordsPerRack);
      if (!request_name.empty()) {
        sent[{name, request_name}] = {content, send};
        next.requests.push_back(
            {request_name, content, next.generation, next.revision, next.membership});
        if (next.requests.size() > kMaxIdempotencyRecordsPerRack) {
          next.requests.pop_front();
          ++next.requests_dropped;
        }
      }
      RR_CHECK(!answer.value().replayed);
      RR_CHECK_EQ(answer.value().rack_id, id);
      RR_CHECK_EQ(answer.value().generation.value(), next.generation);
      RR_CHECK_EQ(answer.value().revision.value(), next.revision);
      RR_CHECK_EQ(answer.value().membership_generation.value(), next.membership);
      RR_CHECK_EQ(answer.value().member_id.has_value(), membership_change);
      RR_CHECK_EQ(answer.value().state_digest,
                  pair.registry.rack(id).value().state_digest());
      pair.racks[name] = next;
    }
    RR_CHECK_EQ(pair.registry.stats().total_rejections, pair.rejections);
    if (pair.racks.count(name) != 0) {
      compare_rack(pair, name);
    }
    image = after;

    if (step % 97 == 96) {
      // Through bytes into a registry that knows nothing: only the retained
      // generations are gone. Now and then an older state returns the same way.
      const bool older = random.below(3) == 0;
      const Bytes& source = older ? saved_image : image;
      const auto decoded = RackSnapshot::from_bytes(source.data(), source.size());
      RR_REQUIRE_OK(decoded);
      RackRegistry fresh;
      RR_REQUIRE_OK(fresh.restore(decoded.value()));
      RR_CHECK(image_of(fresh) == source);
      if (older) {
        pair.racks = saved_racks;
      }
      for (auto& [other, plain] : pair.racks) {
        plain.retained.clear();
      }
      image = image_of(fresh);
      pair.registry = std::move(fresh);
      pair.rejections = 0;
      saved_racks = pair.racks;
      saved_image = image;
      for (const auto& [other, plain] : pair.racks) {
        compare_rack(pair, other);
      }
    }
  }
  std::cout << "  accepted " << accepted << " replayed " << replayed << "\n";
  RR_CHECK(accepted > steps / 10);
  RR_CHECK(replayed > steps / 20);
}

}  // namespace

RR_TEST(every_mutation_agrees_with_an_independent_plain_model) {
#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
  constexpr int kSteps = 500;
#else
  constexpr int kSteps = 8000;
#endif
  for (const std::uint64_t seed : {0x218C01ull, 0x218C02ull, 0x218C03ull}) {
    run_model(seed, kSteps);
  }
}
