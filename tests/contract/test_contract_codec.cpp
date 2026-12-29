// Rack Registry - the record codec, the state digest and the agreement of a
// stored history, looked at from inside the library.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "internal.hpp"
#include "test_framework.hpp"
#include "test_support.hpp"

namespace {

using namespace rackregistry;  // NOLINT(google-build-using-namespace)
using Bytes = std::vector<std::uint8_t>;

constexpr std::uint64_t kHighest = std::numeric_limits<std::uint64_t>::max();

// A complete image around hand-made records; every digest is right.
Bytes image_of(const std::vector<RackRecord>& racks) {
  internal::ByteWriter payload;
  payload.u32(kSnapshotLayoutVersion);
  payload.u32(static_cast<std::uint32_t>(racks.size()));
  for (const RackRecord& record : racks) {
    internal::write_rack_record(payload, record);
  }
  internal::ByteWriter image;
  image.raw(internal::kFileMagic.data(), internal::kFileMagic.size());
  image.u32(kStateFormatVersion);
  image.u32(internal::kStateEndianTag);
  image.u32(kMountSlotsPerRackUnit);
  image.u32(internal::kPayloadKindSnapshot);
  image.u64(1);
  image.u64(1);
  image.u32(kVersionMajor);
  image.u32(kVersionMinor);
  image.u32(kVersionPatch);
  image.u64(payload.size());
  image.digest(StateDigest::of(payload.buffer()));
  image.u8(0);
  image.digest(StateDigest::of(image.buffer()));
  image.raw(payload.buffer().data(), payload.size());
  image.raw(internal::kTrailerMagic.data(), internal::kTrailerMagic.size());
  return std::move(image).take();
}

Result<RackSnapshot> read(const RackRecord& record) {
  const Bytes image = image_of({record});
  return RackSnapshot::from_bytes(image.data(), image.size());
}

void renew_digest(RackRecord& record) {
  if (!record.generation_evidence.empty()) {
    record.generation_evidence.back().state_digest = internal::rack_record_digest(record);
  }
}

// Reads the record after one change. The newest evidence digest is renewed, so
// only the change itself can be refused.
Result<RackSnapshot> read_changed(const RackRecord& record,
                                  const std::function<void(RackRecord&)>& change) {
  RackRecord changed = record;
  change(changed);
  renew_digest(changed);
  return read(changed);
}

Trait trait(std::string_view text) { return Trait::parse(text).value(); }

// A rack with two members after three structural mutations and otherwise only
// membership mutations, with the history a registry keeps for it. The oldest
// retained generation holds both members from generation 13 on.
RackRecord reachable(std::uint64_t generation) {
  RackRecord record;
  record.structure.id = RackId::parse("rack:codec").value();
  record.structure.unit_count = 4;
  record.structure.profile.id = CompatibilityProfileId::parse("cp:codec").value();
  record.structure.profile.provides = TraitSet::create({trait("ac"), trait("dc")}).value();
  record.structure.power_domains = {PowerDomainReference::parse("p1").value(),
                                    PowerDomainReference::parse("p2").value()};
  record.structure.cooling_domains = {CoolingDomainReference::parse("c1").value(),
                                      CoolingDomainReference::parse("c2").value()};
  record.structure.label = DisplayLabel::parse("codec").value();
  record.lifecycle = LifecycleState::Defined;
  record.generation = RackGeneration::create(generation).value();
  record.revision = RackRevision::create(4).value();
  record.membership_generation = MembershipGeneration::create(generation - 4).value();

  const ProvenanceRecord provenance = rrtest::provenance_for("codec", 1);
  for (const char* name : {"rm:a", "rm:b"}) {
    MemberRecord member;
    member.member_id = RackMemberId::parse(name).value();
    member.asset_id = AssetId::parse(std::string("asset-") + name).value();
    member.mount_generation = record.generation;
    member.asset_generation = record.generation;
    member.created_at_membership_generation =
        MembershipGeneration::create(record.members.size() + 1).value();
    member.provenance = {provenance};
    record.members.emplace(member.member_id, member);
  }

  const std::uint64_t trail = std::min<std::uint64_t>(generation, kMaxProvenanceRecordsPerRack);
  record.provenance.assign(static_cast<std::size_t>(trail), provenance);
  record.provenance_dropped = generation - trail;
  const std::uint64_t ring = std::min<std::uint64_t>(generation, kMaxRetainedGenerationsPerRack);
  for (std::uint64_t back = ring; back-- > 0;) {
    GenerationEvidence evidence;
    evidence.generation = RackGeneration::create(generation - back).value();
    evidence.revision = record.revision;
    evidence.membership_generation =
        MembershipGeneration::create(generation - 4 - back).value();
    evidence.lifecycle = record.lifecycle;
    evidence.member_count = 2;
    record.generation_evidence.push_back(evidence);
  }
  for (std::uint64_t back = 2; back-- > 0;) {
    IdempotencyRecord entry;
    entry.request_id = RequestId::parse("req-" + std::to_string(back)).value();
    entry.operation = static_cast<std::uint8_t>(OperationKind::MoveMember);
    entry.member_id = RackMemberId::parse("rm:a").value();
    entry.generation = RackGeneration::create(generation - back).value();
    entry.revision = record.revision;
    entry.membership_generation = MembershipGeneration::create(generation - 4 - back).value();
    record.idempotency.push_back(entry);
  }
  renew_digest(record);
  return record;
}

Bytes record_bytes(const RackRecord& record) {
  internal::ByteWriter writer;
  internal::write_rack_record(writer, record);
  return std::move(writer).take();
}

template <typename Span>
Result<Span> stored_shared(SlotRange span, SharedMountClass shared_class, std::uint32_t capacity) {
  if constexpr (requires { Span::shared_as_stored(span, shared_class, capacity); }) {
    return Span::shared_as_stored(span, std::move(shared_class), capacity);
  } else {
    return Span::shared(span, std::move(shared_class), capacity);
  }
}

}  // namespace

RR_TEST(every_changed_byte_of_a_record_is_refused_or_written_again_as_it_was_read) {
  const Bytes bytes = record_bytes(reachable(20));
  std::size_t accepted = 0;
  std::size_t wrong = 0;
  for (std::size_t at = 0; at < bytes.size(); ++at) {
    for (unsigned bit = 0; bit < 8; ++bit) {
      Bytes changed = bytes;
      changed[at] = static_cast<std::uint8_t>(changed[at] ^ (1u << bit));
      internal::ByteReader reader(changed.data(), changed.size());
      RackRecord record;
      RackError error;
      if (internal::read_rack_record(reader, record, error) && reader.at_end()) {
        ++accepted;
        wrong += record_bytes(record) == changed ? 0u : 1u;
      }
    }
  }
  RR_CHECK_EQ(wrong, std::size_t{0});
  RR_CHECK(accepted > 1000);
}

RR_TEST(every_prefix_of_a_record_is_refused) {
  const Bytes bytes = record_bytes(reachable(20));
  for (std::size_t length = 0; length < bytes.size(); ++length) {
    const Bytes cut(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(length));
    internal::ByteReader reader(cut.data(), cut.size());
    RackRecord record;
    RackError error;
    RR_REQUIRE(!internal::read_rack_record(reader, record, error));
    RR_REQUIRE(error.code == ErrorCode::TruncatedState);
  }
}

RR_TEST(a_missing_or_incomplete_evidence_chain_is_refused) {
  const RackRecord good = reachable(20);
  RR_REQUIRE_OK(read(good));
  RR_REQUIRE_CODE(read_changed(good, [](RackRecord& r) { r.generation_evidence.clear(); }),
                  ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(read_changed(good,
                               [](RackRecord& r) {
                                 r.generation_evidence.erase(r.generation_evidence.begin());
                               }),
                  ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(read_changed(good,
                               [](RackRecord& r) {
                                 // A gap: the third entry is two generations older.
                                 r.generation_evidence[0].generation =
                                     RackGeneration::create(11).value();
                               }),
                  ErrorCode::SnapshotInvalid);
}

RR_TEST(evidence_with_counters_no_mutation_gives_is_refused) {
  const RackRecord good = reachable(20);
  const auto newest = [](RackRecord& r) -> GenerationEvidence& {
    return r.generation_evidence.back();
  };
  RR_REQUIRE_CODE(read_changed(good, [&](RackRecord& r) { newest(r).member_count = 7; }),
                  ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(
      read_changed(good, [&](RackRecord& r) { newest(r).lifecycle = LifecycleState::Retired; }),
      ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(read_changed(good,
                               [&](RackRecord& r) {
                                 newest(r).revision = RackRevision::create(9).value();
                               }),
                  ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(read_changed(good,
                               [&](RackRecord& r) {
                                 newest(r).membership_generation = MembershipGeneration::initial();
                               }),
                  ErrorCode::SnapshotInvalid);
  // An older entry that no mutation leads away from.
  RR_REQUIRE_CODE(read_changed(good,
                               [](RackRecord& r) {
                                 r.generation_evidence[3].lifecycle = LifecycleState::Removed;
                               }),
                  ErrorCode::SnapshotInvalid);
}

RR_TEST(revision_and_membership_never_exceed_the_accepted_mutations) {
  // Alone the evidence agrees with these counters, only the generation does not.
  const auto with = [](std::uint64_t revision, std::uint64_t membership) {
    RackRecord record = reachable(8);
    record.revision = RackRevision::create(revision).value();
    record.membership_generation = MembershipGeneration::create(membership).value();
    for (std::size_t i = 0; i < record.generation_evidence.size(); ++i) {
      GenerationEvidence& evidence = record.generation_evidence[i];
      evidence.revision = record.revision;
      evidence.membership_generation = MembershipGeneration::create(membership - (7 - i)).value();
      evidence.member_count = static_cast<std::uint32_t>(
          std::min<std::uint64_t>(2, evidence.membership_generation.value()));
    }
    record.idempotency.clear();
    renew_digest(record);
    return read(record);
  };
  RR_REQUIRE_OK(with(1, 7));
  RR_REQUIRE_CODE(with(2, 7), ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(with(1, 8), ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(with(kHighest, 7), ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(with(1, kHighest), ErrorCode::SnapshotInvalid);
}

RR_TEST(evicted_counts_agree_with_what_is_retained) {
  const RackRecord good = reachable(300);
  RR_REQUIRE_OK(read(good));
  RR_REQUIRE_CODE(read_changed(good, [](RackRecord& r) { r.provenance_dropped = kHighest; }),
                  ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(read_changed(good, [](RackRecord& r) { r.provenance_dropped = 0; }),
                  ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(read_changed(good, [](RackRecord& r) { r.provenance.pop_back(); }),
                  ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(read_changed(good, [](RackRecord& r) { r.idempotency_dropped = 1; }),
                  ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(
      read_changed(good, [](RackRecord& r) { r.members.begin()->second.provenance_dropped = 1; }),
      ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(
      read_changed(good, [](RackRecord& r) { r.members.begin()->second.provenance.clear(); }),
      ErrorCode::SnapshotInvalid);
}

RR_TEST(idempotency_records_are_unique_and_never_ahead_of_the_rack) {
  const RackRecord good = reachable(20);
  RR_REQUIRE_CODE(read_changed(good,
                               [](RackRecord& r) {
                                 r.idempotency[1].request_id = r.idempotency[0].request_id;
                               }),
                  ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(
      read_changed(good,
                   [](RackRecord& r) {
                     r.idempotency[1].generation = RackGeneration::create(kHighest).value();
                   }),
      ErrorCode::SnapshotInvalid);
  RR_REQUIRE_CODE(
      read_changed(good, [](RackRecord& r) { std::swap(r.idempotency[0], r.idempotency[1]); }),
      ErrorCode::SnapshotInvalid);
}

RR_TEST(counters_at_their_maximum_are_read_back_and_never_wrap) {
  const RackRecord last = reachable(kHighest);
  const auto decoded = read(last);
  RR_REQUIRE_OK(decoded);
  RR_REQUIRE(decoded.value().racks().size() == 1);
  RR_CHECK(decoded.value().racks()[0] == last);

  RackRegistry registry;
  RR_REQUIRE_OK(registry.restore(read(reachable(kHighest - 1)).value()));
  MoveMemberRequest move;
  move.rack_id = last.structure.id;
  move.member_id = RackMemberId::parse("rm:a").value();
  move.target_mount = MountSpan::parse("full:[1,2)").value();
  move.precondition.expected_generation = RackGeneration::create(kHighest - 1).value();
  move.precondition.expected_membership_generation =
      MembershipGeneration::create(kHighest - 5).value();
  move.identity.provenance = rrtest::provenance_for("codec", 2);
  const auto moved = registry.move_member(move);
  RR_REQUIRE_OK(moved);
  RR_CHECK_EQ(moved.value().generation.value(), kHighest);
  const Bytes image = registry.snapshot().to_bytes();
  RR_REQUIRE_OK(RackSnapshot::from_bytes(image.data(), image.size()));
  move.precondition.expected_generation = moved.value().generation;
  move.precondition.expected_membership_generation = moved.value().membership_generation;
  move.target_mount = MountSpan::parse("full:[2,3)").value();
  RR_REQUIRE_CODE(registry.move_member(move), ErrorCode::LimitExceeded);
  RR_CHECK(registry.snapshot().to_bytes() == image);
}

RR_TEST(a_rack_with_every_bound_at_its_value_is_read_back_equal) {
  RackRecord record = reachable(70'000);
  const auto name = [](std::string_view prefix, std::size_t number, std::size_t length) {
    std::string text = std::string(prefix) + "x" + std::to_string(100'000 + number);
    text.resize(length, 'z');
    return text;
  };
  const auto traits = [&name](std::string_view prefix) {
    std::vector<Trait> all;
    for (std::size_t i = 0; i < kMaxTraitsPerSet; ++i) {
      all.push_back(trait(name(prefix, i, kMaxTraitBytes)));
    }
    return TraitSet::create(std::move(all)).value();
  };
  record.structure.id = RackId::parse(name("rack:", 1, 5 + 96)).value();
  record.structure.unit_count = kMaxRackUnits;
  record.structure.profile.id = CompatibilityProfileId::parse(name("cp:", 1, 3 + 96)).value();
  record.structure.profile.provides = traits("has");
  record.structure.label = DisplayLabel::parse(std::string(kMaxLabelBytes, 'l')).value();
  record.structure.power_domains.clear();
  record.structure.cooling_domains.clear();
  for (std::size_t i = 0; i < kMaxDomainReferencesPerRack; ++i) {
    const std::string text = name("d", i, kMaxOpaqueReferenceBytes);
    record.structure.power_domains.push_back(PowerDomainReference::parse(text).value());
    record.structure.cooling_domains.push_back(CoolingDomainReference::parse(text).value());
  }
  ProvenanceRecord provenance;
  provenance.actor = ActorId::parse(std::string(kMaxActorBytes, 'a')).value();
  provenance.source_reference =
      SourceReference::parse(std::string(kMaxSourceReferenceBytes, 's')).value();
  provenance.source_sequence = kHighest;
  provenance.observed_at_unix_ns = kHighest;
  provenance.note = Note::parse(std::string(kMaxNoteBytes, 'n')).value();
  for (std::size_t i = 0; i < record.provenance.size(); ++i) {
    record.provenance[i] = provenance;
    record.provenance[i].source = static_cast<ProvenanceSource>(i % kProvenanceSourceCount);
  }

  record.members.clear();
  for (std::size_t i = 0; i < kMaxMembersPerRack; ++i) {
    MemberRecord member;
    member.member_id = RackMemberId::parse(name("rm:", i, 3 + 96)).value();
    member.asset_id = AssetId::parse(name("a", i, kMaxOpaqueReferenceBytes)).value();
    if (i < 1024) {
      member.mount = MountSpan::shared(SlotRange::create(2048, 2049).value(),
                                       SharedMountClass::parse(name("smc:", 1, 4 + 96)).value(),
                                       1024)
                         .value();
    } else if (i < 1024 + 2047) {
      const auto slot = static_cast<std::uint32_t>(i - 1023);
      member.mount = MountSpan::full(SlotRange::create(slot, slot + 1).value()).value();
    }
    member.state = i % 2 == 0 ? MembershipState::Installed : MembershipState::Reserved;
    member.mount_generation = record.generation;
    member.asset_generation = RackGeneration::create(i + 2).value();
    member.created_at_membership_generation = MembershipGeneration::create(i + 1).value();
    member.provenance = {rrtest::provenance_for("codec", i)};
    if (i % 512 == 0) {
      member.requirements.required = record.structure.profile.provides;
      member.requirements.forbids = traits("not");
      member.provenance.assign(kMaxProvenanceRecordsPerMember, provenance);
      member.provenance_dropped = 60'000;
    }
    record.members.emplace(member.member_id, member);
  }
  for (GenerationEvidence& evidence : record.generation_evidence) {
    evidence.member_count = static_cast<std::uint32_t>(kMaxMembersPerRack);
  }
  record.idempotency.clear();
  for (std::size_t i = 0; i < kMaxIdempotencyRecordsPerRack; ++i) {
    IdempotencyRecord entry;
    entry.request_id = RequestId::parse(name("r", i, kMaxRequestIdBytes)).value();
    entry.content_digest = internal::rack_record_digest(reachable(20));
    entry.operation = static_cast<std::uint8_t>(i % 7);
    if (entry.operation >= static_cast<std::uint8_t>(OperationKind::InsertMember)) {
      entry.member_id = record.members.rbegin()->first;
    }
    entry.generation = RackGeneration::create(i + 1).value();
    entry.revision = RackRevision::initial();
    record.idempotency.push_back(entry);
  }
  record.idempotency_dropped = 70'000 - kMaxIdempotencyRecordsPerRack;
  renew_digest(record);

  const auto decoded = read(record);
  RR_REQUIRE_OK(decoded);
  RR_REQUIRE(decoded.value().racks().size() == 1);
  RR_CHECK(decoded.value().racks()[0] == record);
  RR_CHECK(record_bytes(decoded.value().racks()[0]) == record_bytes(record));
}

RR_TEST(a_stored_shared_capacity_above_the_text_form_stays_readable) {
  RackRecord record = reachable(20);
  const auto mount = stored_shared<MountSpan>(SlotRange::create(1, 3).value(),
                                              SharedMountClass::parse("smc:bay").value(), 5000);
  RR_REQUIRE_OK(mount);
  record.members.begin()->second.mount = mount.value();
  renew_digest(record);
  const Bytes image = image_of({record});
  const auto decoded = RackSnapshot::from_bytes(image.data(), image.size());
  RR_REQUIRE_OK(decoded);
  RR_CHECK_EQ(decoded.value().racks()[0].members.begin()->second.mount.share_capacity(), 5000u);
  RR_CHECK(record_bytes(decoded.value().racks()[0]) == record_bytes(record));
}

RR_TEST(the_state_digest_covers_every_state_field_and_nothing_of_the_history) {
  const RackRecord good = reachable(20);
  const StateDigest digest = internal::rack_record_digest(good);
  const auto changed = [&good](const std::function<void(RackRecord&)>& change) {
    RackRecord record = good;
    change(record);
    return internal::rack_record_digest(record);
  };
  using R = RackRecord;
  const auto first = [](R& r) -> MemberRecord& { return r.members.begin()->second; };
  const std::vector<std::function<void(R&)>> state = {
      [](R& r) { r.structure.id = RackId::parse("rack:codex").value(); },
      [](R& r) { r.generation = r.generation.next(); },
      [](R& r) { r.revision = r.revision.next(); },
      [](R& r) { r.membership_generation = r.membership_generation.next(); },
      [](R& r) { r.lifecycle = LifecycleState::Active; },
      [](R& r) { r.structure.unit_count = 5; },
      [](R& r) { r.structure.profile.id = CompatibilityProfileId::parse("cp:codex").value(); },
      [](R& r) { r.structure.profile.provides = TraitSet::create({trait("acdc")}).value(); },
      [](R& r) { r.structure.power_domains = {PowerDomainReference::parse("p1p2").value()}; },
      [](R& r) { r.structure.power_domains.pop_back(); },
      [](R& r) { r.structure.cooling_domains.pop_back(); },
      [](R& r) {
        r.structure.power_domains.push_back(PowerDomainReference::parse("p3").value());
        r.structure.cooling_domains.pop_back();
      },
      [](R& r) { r.structure.label = DisplayLabel::none(); },
      [](R& r) { r.members.erase(r.members.begin()); },
      [&](R& r) { first(r).asset_id = AssetId::parse("asset-rm:c").value(); },
      [&](R& r) { first(r).mount = MountSpan::parse("full:[1,2)").value(); },
      [&](R& r) { first(r).mount = MountSpan::parse("shared:[1,2)/smc:a/1").value(); },
      [&](R& r) { first(r).mount = MountSpan::parse("shared:[1,2)/smc:a/2").value(); },
      [&](R& r) { first(r).state = MembershipState::Reserved; },
      [&](R& r) { first(r).mount_generation = RackGeneration::initial(); },
      [&](R& r) { first(r).asset_generation = RackGeneration::initial(); },
      [&](R& r) { first(r).created_at_membership_generation = MembershipGeneration::initial(); },
      [&](R& r) { first(r).requirements.required = TraitSet::create({trait("ac")}).value(); },
      [&](R& r) { first(r).requirements.forbids = TraitSet::create({trait("ac")}).value(); },
  };
  std::vector<StateDigest> digests = {digest};
  for (const auto& change : state) {
    digests.push_back(changed(change));
  }
  std::sort(digests.begin(), digests.end());
  RR_CHECK(std::adjacent_find(digests.begin(), digests.end()) == digests.end());

  RR_CHECK_EQ(changed([&](R& r) {
                r.provenance.clear();
                r.provenance_dropped = 9;
                r.generation_evidence.clear();
                r.idempotency.clear();
                r.idempotency_dropped = 9;
                first(r).provenance.clear();
                first(r).provenance_dropped = 9;
              }),
              digest);
}
