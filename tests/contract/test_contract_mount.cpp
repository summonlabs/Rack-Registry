// Rack Registry - the coordinate and occupancy rules as an exact algebra.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <cstdint>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "test_framework.hpp"
#include "test_support.hpp"

namespace {

using namespace rackregistry;  // NOLINT(google-build-using-namespace)

#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
constexpr std::uint32_t kRacks = 6;
#else
constexpr std::uint32_t kRacks = 40;
#endif

SlotRange slots(std::uint64_t begin, std::uint64_t end) {
  return SlotRange::create(begin, end).value();
}

SharedMountClass shared_class(const std::string& name) {
  return SharedMountClass::parse("smc:" + name).value();
}

// Bit s stands for slot s: the independent statement of what a range covers.
std::uint32_t bits(const SlotRange& range) {
  std::uint32_t result = 0;
  for (std::uint32_t slot = range.begin(); slot < range.end(); ++slot) {
    result |= 1u << slot;
  }
  return result;
}

}  // namespace

RR_TEST(a_half_outside_its_domain_names_no_slot) {
  for (const std::uint32_t unit : {1u, 2u, kMaxRackUnits - 1u, kMaxRackUnits}) {
    const RackUnitIndex index = RackUnitIndex::create(unit).value();
    const auto lower = SlotRange::half_unit(index, HalfSlot::Lower);
    const auto upper = SlotRange::half_unit(index, HalfSlot::Upper);
    RR_REQUIRE_OK(lower);
    RR_REQUIRE_OK(upper);
    RR_CHECK_EQ(lower.value(), slots(2ull * unit - 1u, 2ull * unit));
    RR_CHECK_EQ(upper.value(), slots(2ull * unit, 2ull * unit + 1u));
    for (std::uint32_t value = 2; value < 256; ++value) {
      RR_REQUIRE_CODE(SlotRange::half_unit(index, static_cast<HalfSlot>(value)),
                      ErrorCode::InvalidEnumValue);
    }
  }
}

RR_TEST(every_mount_span_comes_back_from_its_text) {
  std::vector<MountSpan> spans = {MountSpan::zero_u()};
  for (const SlotRange& range : {slots(1, 2), slots(2, 5), slots(1, kMaxMountSlotExclusive),
                                 slots(kMaxMountSlotExclusive - 1u, kMaxMountSlotExclusive)}) {
    spans.push_back(MountSpan::full(range).value());
    for (const std::uint32_t capacity : {1u, 2u, 1023u, 1024u}) {
      const auto shared = MountSpan::shared(range, shared_class("bay"), capacity);
      RR_REQUIRE_OK(shared);
      spans.push_back(shared.value());
    }
    // What the text form refuses, the factory refuses as well.
    for (const std::uint32_t capacity : {0u, 1025u, 4097u, 0x80000000u, 0xFFFFFFFFu}) {
      RR_REQUIRE_CODE(MountSpan::parse("shared:" + range.to_text() + "/smc:bay/" +
                                       std::to_string(capacity)),
                      ErrorCode::InvalidMountSpan);
      RR_REQUIRE_CODE(MountSpan::shared(range, shared_class("bay"), capacity),
                      ErrorCode::InvalidMountSpan);
    }
  }
  RR_REQUIRE_CODE(MountSpan::shared_units(RackUnitRange::inclusive(1, 2).value(),
                                          shared_class("bay"), 1025),
                  ErrorCode::InvalidMountSpan);
  for (const MountSpan& span : spans) {
    const auto again = MountSpan::parse(span.to_text());
    RR_REQUIRE_OK(again);
    RR_CHECK(again.value().equals(span));
    RR_CHECK_EQ(again.value().to_text(), span.to_text());
  }
}

RR_TEST(interval_relations_are_those_of_the_slots_they_cover) {
  std::vector<SlotRange> ranges;
  for (std::uint32_t begin = 1; begin <= 9; ++begin) {
    for (std::uint32_t end = begin + 1; end <= 10; ++end) {
      ranges.push_back(slots(begin, end));
    }
  }
  for (const SlotRange& left : ranges) {
    RR_CHECK_EQ(SlotRange::parse(left.to_text()).value(), left);
    // U owns 2U-1 and 2U, so the touched units are those of the end slots.
    const RackUnitRange units = left.touched_units();
    RR_CHECK_EQ(units.first(), (left.begin() + 1u) / 2u);
    RR_CHECK_EQ(units.inclusive_last(), (left.inclusive_last() + 1u) / 2u);
    RR_CHECK_EQ(RackUnitRange::parse(units.to_text()).value(), units);
    RR_CHECK((bits(SlotRange::whole_units(units).value()) & bits(left)) == bits(left));
    for (const SlotRange& right : ranges) {
      const std::uint32_t a = bits(left);
      const std::uint32_t b = bits(right);
      RR_CHECK_EQ(left.overlaps(right), (a & b) != 0u);
      RR_CHECK_EQ(left.contains(right), (a & b) == b);
      RR_CHECK_EQ(left.is_identical_to(right), a == b);
      RR_CHECK_EQ(left == right, a == b);
      RR_CHECK_EQ(left < right || right < left, a != b);
      std::uint32_t rest = 0;
      std::uint32_t previous_end = 0;
      const std::vector<SlotRange> parts = left.subtract(right);
      for (const SlotRange& part : parts) {
        RR_CHECK(part.is_valid());
        RR_CHECK(part.begin() > previous_end || previous_end == 0);
        previous_end = part.end();
        rest |= bits(part);
      }
      RR_CHECK_EQ(rest, a & ~b);
    }
  }
}

RR_TEST(ranges_end_exactly_at_the_last_unit_and_never_wrap) {
  constexpr std::uint64_t kHuge = 0xFFFFFFFFFFFFFFFFull;
  constexpr std::uint64_t kWrap = 0x100000000ull;
  RR_CHECK_EQ(RackUnitRange::inclusive(kMaxRackUnits, kMaxRackUnits).value().to_text(),
              std::string("U1024"));
  RR_CHECK_EQ(SlotRange::whole_units(RackUnitRange::inclusive(1024, 1024).value()).value(),
              slots(2047, 2049));
  for (const auto& [first, last] : std::vector<std::pair<std::uint64_t, std::uint64_t>>{
           {0, 0}, {0, 1}, {1, 1025}, {1025, 1025}, {2, 1}, {1, kHuge}, {kHuge, kHuge},
           {kWrap + 1u, kWrap + 1u}, {1, kWrap + 1u}, {kHuge, 0}}) {
    RR_REQUIRE_CODE(RackUnitRange::inclusive(first, last), ErrorCode::InvalidRange);
  }
  for (const auto& [first, last] : std::vector<std::pair<std::uint64_t, std::uint64_t>>{
           {0, 1}, {1, 1}, {3, 2}, {1, 2050}, {2049, 2050}, {1, kHuge}, {kHuge, kHuge},
           {kWrap + 1u, kWrap + 3u}, {1, kWrap + 3u}, {kHuge, 0}}) {
    RR_REQUIRE_CODE(SlotRange::create(first, last), ErrorCode::InvalidRange);
    RR_REQUIRE_CODE(SlotRange::inclusive(first, last == kHuge ? last : last - 1u),
                    ErrorCode::InvalidRange);
  }
  for (const std::uint64_t value : {std::uint64_t{0}, kWrap, kWrap + 1u, kHuge}) {
    RR_REQUIRE_CODE(RackUnitIndex::create(value), ErrorCode::InvalidRange);
    RR_REQUIRE_CODE(MountSlotIndex::create(value), ErrorCode::InvalidRange);
    RR_REQUIRE_CODE(validate_unit_count(value), ErrorCode::InvalidRange);
  }
  for (const char* text : {"U0", "U1025", "U4294967297", "U18446744073709551617", " U1", "U1 ",
                           "U+1", "U-1", "U1.5", "UU1", "U1-", "U1--U2", "U2-U1", "0x1", ""}) {
    RR_CHECK(!RackUnitRange::parse(text).has_value());
    RR_CHECK(!RackUnitIndex::parse(text).has_value());
  }
  RR_CHECK(!RackUnitRange::parse(std::string("U1\0", 3)).has_value());
  for (const char* text : {"[1,3) ", " [1,3)", "[1, 3)", "[+1,3)", "[1,3))", "[[1,3)", "[1,)",
                           "[,3)", "(1,3)", "[1,4294967299)", "[4294967297,4294967299)",
                           "[1,18446744073709551619)", "[3,1)", "[2,2)"}) {
    RR_CHECK(!SlotRange::parse(text).has_value());
    RR_CHECK(!MountSpan::parse(std::string("full:") + text).has_value());
  }
  RR_CHECK(!SlotRange::parse(std::string("[1,3\0)", 6)).has_value());
}

RR_TEST(conflicts_follow_the_occupation_rules_for_every_pair) {
  std::vector<MountSpan> spans = {MountSpan::zero_u()};
  for (std::uint32_t begin = 1; begin <= 4; ++begin) {
    for (std::uint32_t end = begin + 1; end <= 5; ++end) {
      spans.push_back(MountSpan::full(slots(begin, end)).value());
      for (const auto& [name, capacity] : std::vector<std::pair<std::string, std::uint32_t>>{
               {"a", 1u}, {"a", 2u}, {"b", 2u}}) {
        spans.push_back(
            MountSpan::shared(slots(begin, end), shared_class(name), capacity).value());
      }
    }
  }
  for (const MountSpan& left : spans) {
    for (const MountSpan& right : spans) {
      const bool same_place = left.is_shared() && right.is_shared() &&
                              left.shared_class() == right.shared_class() &&
                              bits(left.span()) == bits(right.span());
      const bool meet = !left.is_zero_u() && !right.is_zero_u() &&
                        (bits(left.span()) & bits(right.span())) != 0u;
      RR_CHECK_EQ(left.co_occupies(right), same_place);
      RR_CHECK_EQ(left.conflicts_with(right), meet && !same_place);
      RR_CHECK_EQ(left.conflicts_with(right), right.conflicts_with(left));
      RR_CHECK_EQ(left.equals(right), left.to_text() == right.to_text());
    }
  }
}

// Random racks: which insertions are accepted and why not, the free ranges
// and the shared places, against one bitmap and one list of placements.
RR_TEST(free_and_shared_spans_are_exactly_what_the_members_leave) {
  constexpr std::uint64_t kSeed = 0x218D0001ull;
  std::cout << "  seed " << kSeed << "\n";
  rrtest::Random random(kSeed);
  for (std::uint32_t round = 0; round < kRacks; ++round) {
    const std::uint32_t units = 1 + random.below(12);
    const std::uint32_t last = units * kMountSlotsPerRackUnit;
    RackRegistry registry;
    RegisterRackRequest rack;
    rack.structure.id = RackId::parse("rack:free").value();
    rack.structure.unit_count = units;
    rack.structure.profile.id = CompatibilityProfileId::parse("cp:free").value();
    rack.identity.provenance = rrtest::provenance_for("free", 1);
    auto receipt = registry.register_rack(rack);
    RR_REQUIRE_OK(receipt);

    std::vector<MountSpan> placed;
    for (std::uint32_t step = 0; step < 40; ++step) {
      const std::uint32_t begin = 1 + random.below(last + 1);
      const std::uint32_t end = begin + 1 + random.below(3);
      const std::uint32_t shape = random.below(8);
      MountSpan mount;
      if (shape >= 1 && shape <= 3) {
        mount = MountSpan::full(slots(begin, end)).value();
      } else if (shape > 3) {
        // Few places, so that several members meet on one of them.
        const std::uint32_t place = 1 + 2 * random.below(units < 3 ? units : 3);
        mount = MountSpan::shared(slots(place, place + 2),
                                  shared_class(random.below(4) == 0 ? "b" : "a"),
                                  random.below(5) == 0 ? 2u : 3u)
                    .value();
      }

      std::optional<ErrorCode> expected;
      if (!mount.is_zero_u()) {
        std::uint32_t together = 0;
        for (const MountSpan& other : placed) {
          if (other.co_occupies(mount)) {
            ++together;
            if (other.share_capacity() != mount.share_capacity()) {
              expected = ErrorCode::SharedMountClassMismatch;
            }
          } else if (!other.is_zero_u() && (bits(other.span()) & bits(mount.span())) != 0u) {
            expected = ErrorCode::OccupancyOverlap;
          }
        }
        if (!expected.has_value() && mount.is_shared() && together >= mount.share_capacity()) {
          expected = ErrorCode::SharedMountCapacityExceeded;
        }
        if (mount.span().inclusive_last() > last) {
          expected = ErrorCode::MountOutOfBounds;
        }
      }

      InsertMemberRequest insert;
      insert.rack_id = rack.structure.id;
      insert.precondition.expected_generation = receipt.value().generation;
      insert.precondition.expected_membership_generation = receipt.value().membership_generation;
      insert.member_id = RackMemberId::parse("rm:m" + std::to_string(step)).value();
      insert.asset_id = AssetId::parse("asset:m" + std::to_string(step)).value();
      insert.mount = mount;
      insert.state = random.below(2) == 0 ? MembershipState::Reserved : MembershipState::Installed;
      insert.identity.provenance = rack.identity.provenance;
      const auto inserted = registry.insert_member(insert);
      RR_REQUIRE(inserted.has_value() == !expected.has_value());
      if (inserted.has_value()) {
        placed.push_back(mount);
        receipt = inserted;
      } else {
        RR_CHECK_EQ(inserted.error().code, *expected);
      }

      std::uint32_t used = 0;
      std::map<std::tuple<std::uint32_t, std::uint32_t, std::string>,
               std::pair<std::uint32_t, std::uint32_t>>
          shared;
      for (const MountSpan& other : placed) {
        if (!other.is_zero_u()) {
          used |= bits(other.span());
        }
        if (other.is_shared()) {
          auto& entry = shared[{other.span().begin(), other.span().end(),
                                other.shared_class().text()}];
          entry.first = other.share_capacity();
          ++entry.second;
        }
      }
      std::vector<SlotRange> expected_free;
      for (std::uint32_t slot = 1; slot <= last;) {
        if ((used & (1u << slot)) != 0u) {
          ++slot;
          continue;
        }
        const std::uint32_t first = slot;
        while (slot <= last && (used & (1u << slot)) == 0u) {
          ++slot;
        }
        expected_free.push_back(slots(first, slot));
      }

      const auto free = registry.free_spans(rack.structure.id);
      RR_REQUIRE_OK(free);
      RR_REQUIRE(free.value().size() == expected_free.size());
      for (std::size_t i = 0; i < expected_free.size(); ++i) {
        RR_CHECK_EQ(free.value()[i].span, expected_free[i]);
        RR_REQUIRE(free.value()[i].units.has_value());
        RR_CHECK_EQ(*free.value()[i].units, expected_free[i].touched_units());
      }
      const auto available = registry.shared_availability(rack.structure.id);
      RR_REQUIRE_OK(available);
      RR_REQUIRE(available.value().size() == shared.size());
      std::size_t position = 0;
      for (const auto& [place, count] : shared) {
        const SharedSpanAvailability& entry = available.value()[position++];
        RR_CHECK_EQ(entry.span, slots(std::get<0>(place), std::get<1>(place)));
        RR_CHECK_EQ(entry.shared_class.text(), std::get<2>(place));
        RR_CHECK_EQ(entry.capacity, count.first);
        RR_CHECK_EQ(entry.occupied, count.second);
        RR_CHECK_EQ(entry.remaining(), count.first - count.second);
      }
    }
    const auto image = registry.snapshot().to_bytes();
    const auto decoded = RackSnapshot::from_bytes(image.data(), image.size());
    RR_REQUIRE_OK(decoded);
    RR_CHECK(decoded.value().to_bytes() == image);
  }
}
