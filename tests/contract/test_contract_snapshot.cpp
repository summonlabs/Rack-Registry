// Rack Registry - contract of snapshots, their validation, the lifecycle
// tables, provenance and the error contract.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <algorithm>
#include <array>
#include <functional>
#include <iterator>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "random_racks.hpp"
#include "test_framework.hpp"
#include "test_support.hpp"

namespace {

using namespace rackregistry;  // NOLINT(google-build-using-namespace)
using rrwalk::read_back;
using rrwalk::Walk;

constexpr LifecycleState kStates[] = {LifecycleState::Defined,     LifecycleState::Commissioned,
                                      LifecycleState::Active,      LifecycleState::Maintenance,
                                      LifecycleState::Retired,     LifecycleState::Removed};

// README section 5, the diagram, one row per source state.
constexpr bool kDiagram[6][6] = {
    {false, true, false, false, true, false},  {false, false, true, false, true, false},
    {false, false, false, true, true, false},  {false, false, true, false, true, false},
    {false, false, false, false, false, true}, {false, false, false, false, false, false},
};

std::size_t row(LifecycleState state) { return static_cast<std::size_t>(state); }

// ---------------------------------------------------------------------------
// An independent reading of README sections 3 to 6
// ---------------------------------------------------------------------------

bool state_after(LifecycleState state, std::uint64_t transitions) {
  std::set<std::size_t> reached = {0};
  for (std::uint64_t i = 0; i < transitions; ++i) {
    std::set<std::size_t> next;
    for (const std::size_t from : reached) {
      for (std::size_t to = 0; to < 6; ++to) {
        if (kDiagram[from][to]) {
          next.insert(to);
        }
      }
    }
    reached = next;
  }
  return reached.count(row(state)) == 1;
}

bool counters_add_up(const GenerationEvidence& evidence) {
  const std::uint64_t used = evidence.revision.value() + evidence.membership_generation.value();
  return evidence.revision.value() >= 1 && used <= evidence.generation.value() &&
         evidence.member_count <= evidence.membership_generation.value() &&
         state_after(evidence.lifecycle, evidence.generation.value() - used);
}

bool occupancy_is_legal(const RackRecord& record) {
  const std::uint32_t end = record.structure.unit_count * 2 + 1;
  for (const auto& [key, member] : record.members) {
    if (member.mount.is_zero_u()) {
      continue;
    }
    if (member.mount.span().begin() < 1 || member.mount.span().end() > end) {
      return false;
    }
    std::uint32_t here = 0;
    for (const auto& [other_key, other] : record.members) {
      if (other.mount.is_zero_u()) {
        continue;
      }
      const bool apart = other.mount.span().end() <= member.mount.span().begin() ||
                         member.mount.span().end() <= other.mount.span().begin();
      if (apart) {
        continue;
      }
      const bool together = other.mount.is_shared() && member.mount.is_shared() &&
                            other.mount.span() == member.mount.span() &&
                            other.mount.shared_class() == member.mount.shared_class() &&
                            other.mount.share_capacity() == member.mount.share_capacity();
      if (!together && !(key == other_key)) {
        return false;
      }
      ++here;
    }
    if (member.mount.is_shared() && here > member.mount.share_capacity()) {
      return false;
    }
  }
  return true;
}

bool members_are_legal(const RackRecord& record) {
  std::set<std::string> assets;
  std::set<std::uint64_t> created;
  const auto& provides = record.structure.profile.provides;
  for (const auto& [key, member] : record.members) {
    if (!(key == member.member_id) || !assets.insert(member.asset_id.text()).second ||
        static_cast<int>(member.state) > 1) {
      return false;
    }
    for (const Trait& trait : member.requirements.required.traits()) {
      if (!provides.contains(trait)) {
        return false;
      }
    }
    for (const Trait& trait : member.requirements.forbids.traits()) {
      if (provides.contains(trait)) {
        return false;
      }
    }
    const std::uint64_t born = member.created_at_membership_generation.value();
    const std::uint64_t trail = member.provenance.size() + member.provenance_dropped;
    if (born == 0 || born > record.membership_generation.value() || !created.insert(born).second ||
        member.mount_generation.value() <= born || member.asset_generation.value() <= born ||
        member.mount_generation > record.generation || member.asset_generation > record.generation ||
        member.provenance.empty() || trail > record.membership_generation.value() - born + 1 ||
        (member.provenance_dropped > 0 && member.provenance.size() != 16)) {
      return false;
    }
  }
  return true;
}

bool history_is_legal(const RackRecord& record) {
  const auto& ring = record.generation_evidence;
  const std::uint64_t generation = record.generation.value();
  if (generation == 0 || ring.size() != std::min<std::uint64_t>(generation, 8)) {
    return false;
  }
  for (std::size_t i = 0; i < ring.size(); ++i) {
    if (ring[i].generation.value() != generation - ring.size() + 1 + i || !counters_add_up(ring[i])) {
      return false;
    }
    if (i == 0) {
      continue;
    }
    const GenerationEvidence& a = ring[i - 1];
    const GenerationEvidence& b = ring[i];
    const bool rest = b.member_count == a.member_count;
    const bool structural = b.revision.value() == a.revision.value() + 1 &&
                            b.membership_generation == a.membership_generation &&
                            b.lifecycle == a.lifecycle && rest && row(a.lifecycle) < 4;
    const bool membership = b.membership_generation.value() == a.membership_generation.value() + 1 &&
                            b.revision == a.revision && b.lifecycle == a.lifecycle &&
                            b.member_count + 1 >= a.member_count &&
                            a.member_count + 1 >= b.member_count && row(a.lifecycle) < 4;
    const bool transition = b.revision == a.revision &&
                            b.membership_generation == a.membership_generation && rest &&
                            kDiagram[row(a.lifecycle)][row(b.lifecycle)];
    if (!structural && !membership && !transition) {
      return false;
    }
  }
  GenerationEvidence now;
  now.generation = record.generation;
  now.revision = record.revision;
  now.membership_generation = record.membership_generation;
  now.lifecycle = record.lifecycle;
  now.member_count = static_cast<std::uint32_t>(record.members.size());
  now.state_digest = RackView(record).state_digest();
  if (!(ring.back() == now) || record.provenance.size() + record.provenance_dropped != generation ||
      (record.provenance_dropped > 0 && record.provenance.size() != 256)) {
    return false;
  }
  std::set<std::string> requests;
  std::uint64_t last = 0;
  for (const IdempotencyRecord& receipt : record.idempotency) {
    if (!requests.insert(receipt.request_id.text()).second || receipt.generation.value() <= last ||
        receipt.generation > record.generation || receipt.revision > record.revision ||
        receipt.revision.value() == 0 ||
        receipt.membership_generation > record.membership_generation ||
        receipt.revision.value() + receipt.membership_generation.value() >
            receipt.generation.value()) {
      return false;
    }
    last = receipt.generation.value();
  }
  return record.idempotency.size() + record.idempotency_dropped <= generation &&
         (record.idempotency_dropped == 0 || record.idempotency.size() == 64);
}

template <typename Reference>
bool ascending(const std::vector<Reference>& values) {
  for (std::size_t i = 1; i < values.size(); ++i) {
    if (!(values[i - 1].text() < values[i].text())) {
      return false;
    }
  }
  return true;
}

bool possible(const RackRecord& record) {
  return record.structure.unit_count >= 1 && record.structure.unit_count <= 1024 &&
         ascending(record.structure.power_domains) && ascending(record.structure.cooling_domains) &&
         row(record.lifecycle) < 6 && members_are_legal(record) && occupancy_is_legal(record) &&
         history_is_legal(record);
}

// ---------------------------------------------------------------------------
// One fault
// ---------------------------------------------------------------------------

template <typename Counter>
void nudge(Counter& counter, rrtest::Random& random) {
  const std::uint64_t by = 1u + random.below(3);
  const std::uint64_t value = counter.value();
  const auto moved = Counter::create(random.below(2) == 0 || value < by ? value + by : value - by);
  if (moved.has_value()) {
    counter = moved.value();
  }
}

template <typename Values>
void take_one(Values& values, rrtest::Random& random) {
  if (!values.empty()) {
    values.erase(values.begin() + random.below(static_cast<std::uint32_t>(values.size())));
  }
}

template <typename Values>
void repeat_one(Values& values, rrtest::Random& random) {
  if (!values.empty()) {
    const auto copy = values[random.below(static_cast<std::uint32_t>(values.size()))];
    values.insert(values.begin() + random.below(static_cast<std::uint32_t>(values.size() + 1)), copy);
  }
}

MemberRecord* some_member(RackRecord& record, rrtest::Random& random) {
  if (record.members.empty()) {
    return nullptr;
  }
  auto found = record.members.begin();
  std::advance(found, random.below(static_cast<std::uint32_t>(record.members.size())));
  return &found->second;
}

void damage(RackRecord& record, rrtest::Random& random) {
  MemberRecord* member = some_member(record, random);
  auto& ring = record.generation_evidence;
  GenerationEvidence* evidence =
      ring.empty() ? nullptr : &ring[random.below(static_cast<std::uint32_t>(ring.size()))];
  IdempotencyRecord* receipt =
      record.idempotency.empty()
          ? nullptr
          : &record.idempotency[random.below(static_cast<std::uint32_t>(record.idempotency.size()))];
  switch (random.below(30)) {
    case 0: nudge(record.generation, random); break;
    case 1: nudge(record.revision, random); break;
    case 2: nudge(record.membership_generation, random); break;
    case 3: record.lifecycle = kStates[random.below(6)]; break;
    case 4: record.structure.unit_count = random.below(5); break;
    case 5: record.structure.profile.provides = rrwalk::some_traits(random, 2); break;
    case 6: repeat_one(record.structure.power_domains, random); break;
    case 7: ++record.provenance_dropped; break;
    case 8: take_one(record.provenance, random); break;
    case 9: repeat_one(record.provenance, random); break;
    case 10: take_one(ring, random); break;
    case 11: repeat_one(ring, random); break;
    case 12: ring.clear(); break;
    case 13: ++record.idempotency_dropped; break;
    case 14: repeat_one(record.idempotency, random); break;
    case 15: std::reverse(record.idempotency.begin(), record.idempotency.end()); break;
    case 16: if (evidence != nullptr) { nudge(evidence->generation, random); } break;
    case 17: if (evidence != nullptr) { nudge(evidence->revision, random); } break;
    case 18: if (evidence != nullptr) { nudge(evidence->membership_generation, random); } break;
    case 19: if (evidence != nullptr) { evidence->lifecycle = kStates[random.below(6)]; } break;
    case 20: if (evidence != nullptr) { evidence->member_count += 1u + random.below(2); } break;
    case 21: if (receipt != nullptr) { nudge(receipt->generation, random); } break;
    case 22: if (receipt != nullptr) { nudge(receipt->revision, random); } break;
    case 23: if (receipt != nullptr) { nudge(receipt->membership_generation, random); } break;
    case 24: if (member != nullptr) { member->mount = rrwalk::some_mount(random, 4); } break;
    case 25: if (member != nullptr) { member->asset_id = rrwalk::asset_id(random.below(12)); } break;
    case 26: if (member != nullptr) { nudge(member->mount_generation, random); } break;
    case 27: if (member != nullptr) { nudge(member->created_at_membership_generation, random); } break;
    case 28: if (member != nullptr) { member->provenance_dropped += 1; } break;
    default:
      if (member != nullptr) {
        const RackMemberId gone = member->member_id;
        record.members.erase(gone);
      }
      break;
  }
}

// Makes the newest evidence entry agree with the record again, so that a fault
// has to be found by what it breaks and not by the digest alone.
void reseal(RackRecord& record) {
  if (!record.generation_evidence.empty()) {
    GenerationEvidence& newest = record.generation_evidence.back();
    newest.member_count = static_cast<std::uint32_t>(record.members.size());
    newest.state_digest = RackView(record).state_digest();
  }
}

// A rack with three members, a receipt for every mutation and a full history.
RackRecord sound_record() {
  for (std::uint64_t seed = 11;; ++seed) {
    Walk candidate(seed, 1, 6);
    candidate.grow(rrwalk::rack_id(0), 12);
    const RackRecord record = candidate.registry().rack(rrwalk::rack_id(0)).value().record();
    if (record.members.size() >= 2 && record.idempotency.size() >= 3) {
      return record;
    }
  }
}

void check_refused(const RackRecord& record, const char* what) {
  const auto result = read_back({record});
  if (result.has_value()) {
    RR_CHECK_EQ(std::string("accepted: ") + what, std::string("refused"));
    return;
  }
  RR_CHECK_EQ(result.error().code, ErrorCode::SnapshotInvalid);
  RR_CHECK_EQ(result.error().detail.subject, record.structure.id.text());
}

}  // namespace

// ---------------------------------------------------------------------------
// Snapshots and their validation
// ---------------------------------------------------------------------------

RR_TEST(a_sound_record_written_by_hand_is_accepted) {
  const RackRecord record = sound_record();
  RR_CHECK(possible(record));
  const auto result = read_back({record});
  RR_REQUIRE_OK(result);
  RR_CHECK(result.value().racks()[0] == record);
}

RR_TEST(newest_evidence_that_does_not_describe_the_rack_is_refused) {
  RackRecord record = sound_record();
  record.generation_evidence.back().member_count += 1;
  check_refused(record, "member count");
  record = sound_record();
  record.generation_evidence.back().revision = record.revision.next();
  check_refused(record, "revision");
  record = sound_record();
  record.generation_evidence.back().membership_generation = record.membership_generation.next();
  check_refused(record, "membership generation");
  record = sound_record();
  record.generation_evidence.back().lifecycle = LifecycleState::Removed;
  check_refused(record, "lifecycle");
}

RR_TEST(an_evidence_ring_that_is_missing_or_has_a_gap_is_refused) {
  RackRecord record = sound_record();
  record.generation_evidence.clear();
  check_refused(record, "no evidence at all");
  record = sound_record();
  record.generation_evidence.erase(record.generation_evidence.begin() + 3);
  check_refused(record, "a gap");
  record = sound_record();
  record.generation_evidence.erase(record.generation_evidence.begin());
  check_refused(record, "a shortened ring");
}

RR_TEST(counters_that_no_sequence_of_mutations_leads_to_are_refused) {
  RackRecord record = sound_record();
  record.revision = RackRevision::create(record.generation.value() + 5).value();
  record.generation_evidence.back().revision = record.revision;
  reseal(record);
  check_refused(record, "more revisions than generations");

  Walk walk(3, 1, 4);
  RR_REQUIRE(walk.step());
  record = walk.registry().rack(rrwalk::rack_id(0)).value().record();
  record.lifecycle = LifecycleState::Active;
  record.generation_evidence.back().lifecycle = LifecycleState::Active;
  reseal(record);
  check_refused(record, "active in the first generation");
}

RR_TEST(receipts_from_the_future_or_for_one_request_twice_are_refused) {
  RackRecord record = sound_record();
  record.idempotency.back().generation = RackGeneration::create(record.generation.value() + 1).value();
  check_refused(record, "a receipt from the future");
  record = sound_record();
  record.idempotency.back().request_id = record.idempotency.front().request_id;
  check_refused(record, "one request identity twice");
  record = sound_record();
  std::reverse(record.idempotency.begin(), record.idempotency.end());
  check_refused(record, "receipts in descending order");
}

RR_TEST(eviction_counts_that_do_not_add_up_are_refused) {
  RackRecord record = sound_record();
  record.provenance_dropped = 7;
  check_refused(record, "rack trail");
  record = sound_record();
  record.provenance.clear();
  check_refused(record, "no rack trail");
  record = sound_record();
  record.idempotency_dropped = 1;
  check_refused(record, "receipts");
  record = sound_record();
  record.members.begin()->second.provenance_dropped = 1;
  check_refused(record, "member trail");
  record = sound_record();
  record.members.begin()->second.provenance.clear();
  check_refused(record, "member without provenance");
}

RR_TEST(members_older_than_the_membership_are_refused) {
  RackRecord record = sound_record();
  record.members.begin()->second.created_at_membership_generation = MembershipGeneration::initial();
  reseal(record);
  check_refused(record, "created before the first membership mutation");
  record = sound_record();
  record.members.begin()->second.created_at_membership_generation =
      record.members.rbegin()->second.created_at_membership_generation;
  reseal(record);
  check_refused(record, "two members of one mutation");
}

RR_TEST(validation_agrees_with_an_independent_reading_over_random_faults) {
  int refused = 0;
  int accepted = 0;
  for (std::uint64_t seed = 1; seed <= 60u * static_cast<unsigned>(rrwalk::kScale); ++seed) {
    rrtest::Random random(seed * 7919);
    Walk walk(seed, 3, 4);
    walk.walk(20 + static_cast<int>(random.below(60)));
    const RackSnapshot snapshot = walk.registry().snapshot();
    for (int round = 0; round < 12; ++round) {
      std::vector<RackRecord> racks = snapshot.racks();
      const std::size_t victim = random.below(static_cast<std::uint32_t>(racks.size()));
      damage(racks[victim], random);
      if (random.below(3) != 0) {
        reseal(racks[victim]);
      }
      const bool expected = possible(racks[victim]);
      const auto result = read_back(racks);
      if (result.has_value() != expected) {
        RR_CHECK_EQ("seed " + std::to_string(seed) + " round " + std::to_string(round) + ": " +
                        (result.has_value() ? std::string("accepted")
                                            : describe(result.error())),
                    std::string(expected ? "accepted" : "refused"));
        return;
      }
      (expected ? accepted : refused) += 1;
      if (!expected && result.error().code == ErrorCode::SnapshotInvalid) {
        const std::string& subject = result.error().detail.subject;
        bool named = subject == racks[victim].structure.id.text();
        for (const auto& [key, member] : racks[victim].members) {
          (void)key;
          named = named || subject == member.member_id.text();
        }
        if (!named) {
          RR_CHECK_EQ(describe(result.error()), racks[victim].structure.id.text());
          return;
        }
      }
    }
  }
  RR_CHECK(refused > 100);
  RR_CHECK(accepted > 20);
}

RR_TEST(every_snapshot_the_registry_produces_is_accepted_and_reads_back) {
  Walk walk(5, 3, 5);
  walk.grow(rrwalk::rack_id(1), 300);
  for (int i = 0; i < 40 * rrwalk::kScale; ++i) {
    walk.walk(5);
    const RackSnapshot snapshot = walk.registry().snapshot(SourceReference::parse("walk/1").value());
    RR_REQUIRE_OK(snapshot.validate());
    for (const RackRecord& record : snapshot.racks()) {
      RR_REQUIRE(possible(record));
    }
    const std::vector<std::uint8_t> bytes = snapshot.to_bytes();
    const auto decoded = RackSnapshot::from_bytes(bytes.data(), bytes.size());
    RR_REQUIRE_OK(decoded);
    RR_CHECK(decoded.value().racks() == snapshot.racks());
    RR_CHECK_EQ(decoded.value().state_digest(), snapshot.state_digest());
    RackRegistry other;
    RR_REQUIRE_OK(other.restore(decoded.value()));
    RR_CHECK(other.snapshot().racks() == snapshot.racks());
  }
}

RR_TEST(a_snapshot_is_a_value_that_later_mutations_do_not_reach) {
  Walk walk(9, 2, 4);
  walk.walk(20);
  const RackSnapshot snapshot = walk.registry().snapshot();
  const RackSnapshot copy = snapshot;
  const std::vector<std::uint8_t> bytes = snapshot.to_bytes();
  walk.walk(60);
  RR_CHECK(snapshot.to_bytes() == bytes);
  RR_CHECK(copy.racks() == snapshot.racks());
  RR_CHECK_NE(walk.registry().state_digest(), snapshot.state_digest());
  const RackSnapshot placed =
      snapshot.with_store_position(StoreEpoch::create(4).value(), StoreSequence::create(9).value());
  RR_CHECK(placed.racks() == snapshot.racks());
  RR_CHECK_EQ(snapshot.store_sequence().value(), 0u);
  RR_CHECK(snapshot.find(RackId::parse("rack:nobody").value()) == nullptr);
}

RR_TEST(records_differ_as_soon_as_one_field_does) {
  const RackRecord record = sound_record();
  RR_CHECK(record == sound_record());
  const std::vector<std::function<void(RackRecord&)>> changes = {
      [](RackRecord& r) { r.structure.unit_count += 1; },
      [](RackRecord& r) { r.structure.label = DisplayLabel::parse("other").value(); },
      [](RackRecord& r) { r.structure.power_domains.push_back(PowerDomainReference::parse("z").value()); },
      [](RackRecord& r) { r.structure.cooling_domains.push_back(CoolingDomainReference::parse("z").value()); },
      [](RackRecord& r) { r.lifecycle = LifecycleState::Removed; },
      [](RackRecord& r) { r.generation = r.generation.next(); },
      [](RackRecord& r) { r.revision = r.revision.next(); },
      [](RackRecord& r) { r.membership_generation = r.membership_generation.next(); },
      [](RackRecord& r) { r.members.erase(r.members.begin()); },
      [](RackRecord& r) { r.members.begin()->second.provenance_dropped += 1; },
      [](RackRecord& r) { r.members.begin()->second.asset_generation = r.generation.next(); },
      [](RackRecord& r) { r.provenance.front().source_sequence += 1; },
      [](RackRecord& r) { r.provenance_dropped += 1; },
      [](RackRecord& r) { r.generation_evidence.front().member_count += 1; },
      [](RackRecord& r) { r.idempotency.front().operation = 6; r.idempotency.front().revision = r.revision.next(); },
      [](RackRecord& r) { r.idempotency_dropped += 1; },
  };
  for (const auto& change : changes) {
    RackRecord other = record;
    change(other);
    RR_CHECK(other != record);
    RR_CHECK(!rack_records_equal(record, other));
  }
}

// ---------------------------------------------------------------------------
// Lifecycle tables
// ---------------------------------------------------------------------------

RR_TEST(the_lifecycle_tables_are_those_of_the_documentation) {
  constexpr bool kCapability[6][3] = {{true, true, true},    {true, true, true},
                                      {true, true, true},    {true, false, true},
                                      {false, false, false}, {false, false, false}};
  std::set<std::string> names;
  for (const LifecycleState from : kStates) {
    std::vector<LifecycleState> successors;
    for (const LifecycleState to : kStates) {
      RR_CHECK_EQ(transition_allowed(from, to), kDiagram[row(from)][row(to)]);
      if (kDiagram[row(from)][row(to)]) {
        successors.push_back(to);
      }
    }
    RR_CHECK(allowed_transitions(from) == successors);
    RR_CHECK_EQ(permits_membership_mutation(from), kCapability[row(from)][0]);
    RR_CHECK_EQ(permits_structural_mutation(from), kCapability[row(from)][1]);
    RR_CHECK_EQ(permits_domain_mutation(from), kCapability[row(from)][2]);
    RR_CHECK_EQ(is_immutable(from), row(from) >= 4);
    RR_CHECK_EQ(is_in_service(from), row(from) >= 1 && row(from) <= 3);
    const std::string name(lifecycle_state_name(from));
    RR_CHECK(names.insert(name).second);
    const auto back = parse_lifecycle_state(name);
    RR_REQUIRE_OK(back);
    RR_CHECK_EQ(back.value(), from);
  }
  for (unsigned value = 0; value < 256; ++value) {
    const auto state = static_cast<LifecycleState>(value);
    RR_CHECK_EQ(lifecycle_state_from_value(static_cast<std::uint8_t>(value)).has_value(), value < 6);
    if (value >= 6) {
      RR_CHECK(allowed_transitions(state).empty());
      RR_CHECK(!permits_membership_mutation(state) && !permits_structural_mutation(state) &&
               !permits_domain_mutation(state) && !is_in_service(state));
      for (const LifecycleState known : kStates) {
        RR_CHECK(!transition_allowed(state, known) && !transition_allowed(known, state));
      }
    }
  }
  RR_REQUIRE_CODE(parse_lifecycle_state("unknown"), ErrorCode::InvalidEnumValue);
  RR_REQUIRE_CODE(parse_lifecycle_state("Active"), ErrorCode::InvalidEnumValue);
}

// ---------------------------------------------------------------------------
// Provenance
// ---------------------------------------------------------------------------

RR_TEST(a_provenance_source_outside_its_enumeration_is_refused) {
  RackRegistry registry;
  RegisterRackRequest request;
  request.structure.id = rrwalk::rack_id(1);
  request.structure.unit_count = 4;
  request.structure.profile.id = CompatibilityProfileId::parse("cp:one").value();
  request.identity.provenance = rrtest::provenance_for("snapshot", 1);
  request.identity.provenance.source = static_cast<ProvenanceSource>(9);
  RR_REQUIRE_CODE(validate_provenance(request.identity.provenance), ErrorCode::InvalidEnumValue);
  RR_REQUIRE_CODE(registry.register_rack(request), ErrorCode::InvalidEnumValue);
  RR_CHECK_EQ(registry.rack_count(), std::size_t{0});
}

RR_TEST(provenance_keeps_every_field_apart) {
  std::set<std::string> names;
  for (unsigned value = 0; value < 256; ++value) {
    const auto source = provenance_source_from_value(static_cast<std::uint8_t>(value));
    RR_CHECK_EQ(source.has_value(), value < 6);
    if (source.has_value()) {
      const std::string name(provenance_source_name(source.value()));
      RR_CHECK(names.insert(name).second);
      const auto back = parse_provenance_source(name);
      RR_REQUIRE_OK(back);
      RR_CHECK(back.value() == source.value());
    }
  }
  ProvenanceRecord record;
  RR_REQUIRE_CODE(validate_provenance(record), ErrorCode::EmptyValue);
  record.actor = ActorId::parse("someone").value();
  RR_REQUIRE_OK(validate_provenance(record));
  const ProvenanceRecord plain = record;
  std::vector<ProvenanceRecord> others(5, plain);
  others[0].source = ProvenanceSource::Import;
  others[1].source_reference = SourceReference::parse("ref").value();
  others[2].source_sequence = 1;
  others[3].observed_at_unix_ns = 1;
  others[4].note = Note::parse_or_none("n").value();
  std::set<std::string> texts = {plain.to_text()};
  for (const ProvenanceRecord& other : others) {
    RR_CHECK(other != plain);
    RR_CHECK(texts.insert(other.to_text()).second);
  }
}

// ---------------------------------------------------------------------------
// Errors and results
// ---------------------------------------------------------------------------

RR_TEST(every_error_code_has_its_number_name_category_and_explanation) {
  const std::vector<std::pair<unsigned, unsigned>> ranges = {
      {100, 108}, {200, 207}, {300, 307}, {400, 401}, {500, 505},
      {600, 602}, {700, 708}, {800, 801}, {900, 904}};
  std::set<std::string> names;
  std::set<std::string> explanations;
  for (const auto& [first, last] : ranges) {
    for (unsigned value = first; value <= last; ++value) {
      const auto code = static_cast<ErrorCode>(value);
      RR_CHECK_EQ(static_cast<unsigned>(code_value(code)), value);
      RR_CHECK_EQ(static_cast<unsigned>(category_of(code)), value / 100u);
      RR_CHECK(names.insert(std::string(code_name(code))).second);
      RR_CHECK(explanations.insert(std::string(explain(code))).second);
      RR_CHECK_NE(std::string(code_name(code)), std::string("unknown_error"));
    }
    RR_CHECK_EQ(std::string(code_name(static_cast<ErrorCode>(last + 1))),
                std::string("unknown_error"));
  }
  RR_CHECK_EQ(names.size(), std::size_t{52});
  RR_CHECK_EQ(static_cast<unsigned>(category_of(ErrorCode::Ok)), 0u);
}

RR_TEST(a_described_rejection_shows_a_counter_that_is_zero) {
  RackError error = make_error(ErrorCode::StaleMembershipGeneration, "stale");
  error.detail.actual = 3;
  RR_CHECK_EQ(describe(error),
              std::string("stale_membership_generation(301): stale [expected=0, actual=3]"));
  error.detail.expected = 3;
  error.detail.actual = 0;
  RR_CHECK_EQ(describe(error),
              std::string("stale_membership_generation(301): stale [expected=3, actual=0]"));

  // A single value is not turned into a comparison.
  RackError single = make_error(ErrorCode::InvalidRange, "single");
  single.detail.actual = 9;
  RR_CHECK_EQ(describe(single), std::string("invalid_range(105): single [actual=9]"));
}

RR_TEST(a_described_rejection_keeps_every_field) {
  RackError error;
  RR_CHECK_EQ(describe(error), std::string("ok(0)"));
  error = make_error(ErrorCode::CompatibilityUnsatisfied, "no");
  error.detail.operation = "op";
  error.detail.subject = "rack:a";
  error.detail.related = "rm:b";
  error.detail.expected = 1;
  error.detail.actual = 2;
  error.detail.items = {"x", "y"};
  RR_CHECK_EQ(describe(error),
              std::string("compatibility_unsatisfied(600): no [operation=op, subject=rack:a, "
                          "related=rm:b, expected=1, actual=2, items=x|y]"));
}

RR_TEST(the_value_of_a_failed_status_cannot_be_taken) {
  const Status good;
  const Status bad = make_error(ErrorCode::LimitExceeded, "full");
  bool thrown = false;
  try {
    good.value();
  } catch (const std::bad_variant_access&) {
    thrown = true;
  }
  RR_CHECK(!thrown);
  try {
    bad.value();
  } catch (const std::bad_variant_access&) {
    thrown = true;
  }
  RR_CHECK(thrown);
}

RR_TEST(a_result_hands_out_what_it_holds) {
  using Words = std::vector<std::string>;
  const auto make = []() { return Result<Words>(Words{"one", "two"}); };
  static_assert(std::is_same_v<decltype(make().value()), Words>);
  static_assert(!std::is_convertible_v<Result<Words>, bool>);
  Result<Words> held = make();
  const Result<Words> copy = held;
  held.value().push_back("three");
  RR_CHECK_EQ(copy.value().size(), std::size_t{2});
  RR_CHECK_EQ(held.value_or(Words{}).size(), std::size_t{3});
  const Words taken = std::move(held).value();
  RR_CHECK_EQ(taken.size(), std::size_t{3});
  std::size_t letters = 0;
  for (const std::string& word : make().value()) {
    letters += word.size();
  }
  RR_CHECK_EQ(letters, std::size_t{6});

  const Result<Words> failed = make_error(ErrorCode::EmptyValue, "nothing");
  const Words fallback = failed.value_or(Words{"rest"});
  RR_CHECK_EQ(fallback.front(), std::string("rest"));
  RR_CHECK_EQ(failed.error().code, ErrorCode::EmptyValue);
  bool thrown = false;
  try {
    (void)failed.value();
  } catch (const std::bad_variant_access&) {
    thrown = true;
  }
  RR_CHECK(thrown);
  thrown = false;
  try {
    (void)copy.error();
  } catch (const std::bad_variant_access&) {
    thrown = true;
  }
  RR_CHECK(thrown);
}
