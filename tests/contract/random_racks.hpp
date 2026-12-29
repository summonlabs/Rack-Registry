// Rack Registry - random mutation walks and hand-made state images for the
// contract suites snapshot and diff.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "rack_registry/rack_registry.hpp"
#include "test_support.hpp"

namespace rrwalk {

using namespace rackregistry;  // NOLINT(google-build-using-namespace)

#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
inline constexpr int kScale = 1;
#else
inline constexpr int kScale = 6;
#endif

inline RackId rack_id(std::uint32_t number) {
  return RackId::parse("rack:w" + std::to_string(number)).value();
}
inline RackMemberId member_id(std::uint32_t number) {
  return RackMemberId::parse("rm:m" + std::to_string(number)).value();
}
inline AssetId asset_id(std::uint32_t number) {
  return AssetId::parse("asset:s" + std::to_string(number)).value();
}

inline TraitSet some_traits(rrtest::Random& random, std::uint32_t odds) {
  std::vector<Trait> chosen;
  for (const char* name : {"t.a", "t.b", "t.c", "t.d"}) {
    if (random.below(odds) == 0) {
      chosen.push_back(Trait::parse(name).value());
    }
  }
  return TraitSet::create(chosen).value();
}

template <typename Reference>
std::vector<Reference> some_references(rrtest::Random& random) {
  std::vector<Reference> chosen;
  for (const char* name : {"feed-1", "feed-2", "feed-3"}) {
    if (random.below(2) == 0) {
      chosen.push_back(Reference::parse(name).value());
    }
  }
  return chosen;
}

inline MountSpan some_mount(rrtest::Random& random, std::uint32_t units) {
  const std::uint32_t slots = units * kMountSlotsPerRackUnit;
  const std::uint32_t kind = random.below(8);
  if (kind == 0) {
    return MountSpan::zero_u();
  }
  if (kind < 4) {
    const std::uint32_t begin = 1u + 2u * random.below(units);
    return MountSpan::shared(SlotRange::create(begin, begin + 2u).value(),
                             SharedMountClass::parse(random.below(4) == 0 ? "smc:y" : "smc:x").value(),
                             random.below(5) == 0 ? 2u : 3u)
        .value();
  }
  const std::uint32_t begin = 1u + random.below(slots);
  return MountSpan::full(SlotRange::create(begin, begin + 1u + random.below(3)).value()).value();
}

// Drives one registry with random mutations whose preconditions are current.
// Most are accepted; a refused one must change nothing and is simply passed
// over.
class Walk {
 public:
  Walk(std::uint64_t seed, std::uint32_t racks, std::uint32_t units)
      : random_(seed), racks_(racks), units_(units) {}

  [[nodiscard]] RackRegistry& registry() noexcept { return registry_; }

  bool step() { return step_on(rack_id(random_.below(racks_))); }

  bool step_on(const RackId& id) {
    MutationIdentity identity;
    identity.provenance = rrtest::provenance_for("walk", ++count_);
    if (random_.below(2) == 0) {
      identity.request_id = RequestId::parse("req-" + std::to_string(count_)).value();
    }
    const auto view = registry_.rack(id);
    if (!view.has_value()) {
      RegisterRackRequest request;
      request.structure.id = id;
      request.structure.unit_count = units_;
      request.structure.profile.id = CompatibilityProfileId::parse("cp:one").value();
      request.structure.profile.provides = some_traits(random_, 2);
      request.structure.power_domains = some_references<PowerDomainReference>(random_);
      request.structure.cooling_domains = some_references<CoolingDomainReference>(random_);
      request.identity = identity;
      return registry_.register_rack(request).has_value();
    }
    const RackRecord& record = view.value().record();
    const std::uint32_t choice = random_.below(100);
    if (choice < 10 || is_immutable(record.lifecycle)) {
      const std::vector<LifecycleState> targets = allowed_transitions(record.lifecycle);
      if (targets.empty()) {
        return false;
      }
      TransitionLifecycleRequest request;
      request.rack_id = id;
      request.precondition.expected_generation = record.generation;
      request.precondition.expected_state = record.lifecycle;
      request.target = targets[random_.below(static_cast<std::uint32_t>(targets.size()))];
      if (request.target == LifecycleState::Retired && random_.below(8) != 0) {
        return false;
      }
      request.identity = identity;
      return registry_.transition_lifecycle(request).has_value();
    }
    if (choice < 22) {
      SetRackStructureRequest request;
      request.rack_id = id;
      request.precondition.expected_generation = record.generation;
      request.unit_count = random_.below(3) == 0 ? units_ + random_.below(3) : record.structure.unit_count;
      request.profile = record.structure.profile;
      if (random_.below(3) == 0) {
        request.profile.provides = some_traits(random_, 2);
      }
      if (random_.below(4) == 0) {
        request.profile.id = CompatibilityProfileId::parse("cp:two").value();
      }
      request.power_domains = some_references<PowerDomainReference>(random_);
      request.cooling_domains = record.structure.cooling_domains;
      request.label = random_.below(2) == 0
                          ? record.structure.label
                          : DisplayLabel::parse("L" + std::to_string(random_.below(3))).value();
      request.identity = identity;
      return registry_.set_rack_structure(request).has_value();
    }
    MembershipPrecondition precondition;
    precondition.expected_generation = record.generation;
    precondition.expected_membership_generation = record.membership_generation;
    MemberRequirements needs;
    needs.required = some_traits(random_, 6);
    needs.forbids = some_traits(random_, 8);
    const auto state =
        random_.below(3) == 0 ? MembershipState::Reserved : MembershipState::Installed;
    const RackMemberId member = member_id(random_.below(8));
    if (choice < 50) {
      InsertMemberRequest request;
      request.rack_id = id;
      request.precondition = precondition;
      request.member_id = member;
      request.asset_id = asset_id(random_.below(12));
      request.mount = some_mount(random_, record.structure.unit_count);
      request.state = state;
      request.requirements = needs;
      request.identity = identity;
      return registry_.insert_member(request).has_value();
    }
    if (choice < 70) {
      MoveMemberRequest request;
      request.rack_id = id;
      request.precondition = precondition;
      request.member_id = member;
      request.target_mount = some_mount(random_, record.structure.unit_count);
      request.identity = identity;
      return registry_.move_member(request).has_value();
    }
    if (choice < 88) {
      ReplaceMemberRequest request;
      request.rack_id = id;
      request.precondition = precondition;
      request.member_id = member;
      request.replacement_asset = asset_id(random_.below(12));
      request.target_state = state;
      request.requirements = needs;
      request.identity = identity;
      return registry_.replace_member(request).has_value();
    }
    RemoveMemberRequest request;
    request.rack_id = id;
    request.precondition = precondition;
    request.member_id = member;
    request.identity = identity;
    return registry_.remove_member(request).has_value();
  }

  // Runs until `accepted` mutations of one rack were applied.
  void grow(const RackId& id, int accepted) {
    while (accepted > 0) {
      const auto view = registry_.rack(id);
      if (view.has_value() && view.value().lifecycle() == LifecycleState::Removed) {
        return;
      }
      accepted -= step_on(id) ? 1 : 0;
    }
  }

  void walk(int steps) {
    for (int i = 0; i < steps; ++i) {
      (void)step();
    }
  }

 private:
  RackRegistry registry_{};
  rrtest::Random random_;
  std::uint32_t racks_;
  std::uint32_t units_;
  std::uint64_t count_ = 0;
};

// Writes a state image from records that need not be valid, by the layout the
// serialization suite pins, with every digest of the file correct.
class ImageWriter {
 public:
  static std::vector<std::uint8_t> image(const std::vector<RackRecord>& racks) {
    ImageWriter payload;
    payload.u32(kSnapshotLayoutVersion);
    payload.count(racks.size());
    for (const RackRecord& record : racks) {
      payload.rack(record);
    }
    ImageWriter file;
    file.characters("RACKREGS");
    file.u32(kStateFormatVersion);
    file.u32(0x01020304u);
    file.u32(kMountSlotsPerRackUnit);
    file.u32(1u);
    file.u64(1);
    file.u64(1);
    file.u32(kVersionMajor);
    file.u32(kVersionMinor);
    file.u32(kVersionPatch);
    file.u64(payload.bytes_.size());
    file.digest(StateDigest::of(payload.bytes_));
    file.u8(0);
    file.digest(StateDigest::of(file.bytes_));
    file.bytes_.insert(file.bytes_.end(), payload.bytes_.begin(), payload.bytes_.end());
    file.characters("RACKRGEN");
    return file.bytes_;
  }

 private:
  void u8(std::uint32_t value) { bytes_.push_back(static_cast<std::uint8_t>(value)); }
  void u32(std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
      bytes_.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
    }
  }
  void u64(std::uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) {
      bytes_.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
    }
  }
  void count(std::size_t value) { u32(static_cast<std::uint32_t>(value)); }
  void characters(std::string_view value) { bytes_.insert(bytes_.end(), value.begin(), value.end()); }
  void text(std::string_view value) {
    count(value.size());
    characters(value);
  }
  void digest(const StateDigest& value) {
    const auto& raw = value.bytes();
    bytes_.insert(bytes_.end(), raw.begin(), raw.end());
  }
  template <typename Values>
  void texts(const Values& values) {
    count(values.size());
    for (const auto& value : values) {
      text(value.text());
    }
  }
  void trail(const std::vector<ProvenanceRecord>& records, std::uint64_t dropped) {
    count(records.size());
    for (const ProvenanceRecord& record : records) {
      u8(static_cast<std::uint8_t>(record.source));
      text(record.actor.text());
      u8(record.source_reference.has_value() ? 1u : 0u);
      if (record.source_reference.has_value()) {
        text(record.source_reference->text());
      }
      u64(record.source_sequence);
      u64(record.observed_at_unix_ns);
      text(record.note.text());
    }
    u64(dropped);
  }
  void rack(const RackRecord& record) {
    text(record.structure.id.text());
    u64(record.generation.value());
    u64(record.revision.value());
    u64(record.membership_generation.value());
    u8(static_cast<std::uint8_t>(record.lifecycle));
    u32(record.structure.unit_count);
    text(record.structure.profile.id.text());
    texts(record.structure.profile.provides.traits());
    texts(record.structure.power_domains);
    texts(record.structure.cooling_domains);
    text(record.structure.label.text());
    count(record.members.size());
    for (const auto& [key, member] : record.members) {
      (void)key;
      text(member.member_id.text());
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
      texts(member.requirements.required.traits());
      texts(member.requirements.forbids.traits());
      trail(member.provenance, member.provenance_dropped);
    }
    trail(record.provenance, record.provenance_dropped);
    count(record.generation_evidence.size());
    for (const GenerationEvidence& evidence : record.generation_evidence) {
      u64(evidence.generation.value());
      u64(evidence.revision.value());
      u64(evidence.membership_generation.value());
      u8(static_cast<std::uint8_t>(evidence.lifecycle));
      u32(evidence.member_count);
      digest(evidence.state_digest);
    }
    count(record.idempotency.size());
    for (const IdempotencyRecord& receipt : record.idempotency) {
      text(receipt.request_id.text());
      digest(receipt.content_digest);
      u8(receipt.operation);
      text(receipt.member_id.text());
      u64(receipt.generation.value());
      u64(receipt.revision.value());
      u64(receipt.membership_generation.value());
    }
    u64(record.idempotency_dropped);
  }

  std::vector<std::uint8_t> bytes_{};
};

inline Result<RackSnapshot> read_back(const std::vector<RackRecord>& racks) {
  const std::vector<std::uint8_t> bytes = ImageWriter::image(racks);
  return RackSnapshot::from_bytes(bytes.data(), bytes.size());
}

}  // namespace rrwalk
