// Rack Registry - text domains, identities, traits and compatibility.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "test_framework.hpp"
#include "test_support.hpp"

namespace {

using namespace rackregistry;  // NOLINT(google-build-using-namespace)

constexpr std::uint32_t kIllFormed = 0xFFFFFFFFu;

// RFC 3629 stated by value: decode by the lead byte, then compare with the
// shortest form. Returns the code points, or one kIllFormed.
std::vector<std::uint32_t> code_points(const std::string& text) {
  std::vector<std::uint32_t> result;
  for (std::size_t i = 0; i < text.size();) {
    const std::uint32_t lead = static_cast<unsigned char>(text[i]);
    const std::size_t length = lead < 0x80 ? 1u : (lead >> 5) == 6 ? 2u : (lead >> 4) == 14 ? 3u
                               : (lead >> 3) == 30 ? 4u : 0u;
    if (length == 0 || i + length > text.size()) {
      return {kIllFormed};
    }
    std::uint32_t value = length == 1 ? lead : lead & (0x7Fu >> length);
    for (std::size_t k = 1; k < length; ++k) {
      const std::uint32_t next = static_cast<unsigned char>(text[i + k]);
      if ((next & 0xC0u) != 0x80u) {
        return {kIllFormed};
      }
      value = (value << 6) | (next & 0x3Fu);
    }
    const std::size_t shortest = value < 0x80 ? 1u : value < 0x800 ? 2u : value < 0x10000 ? 3u : 4u;
    if (shortest != length || value > 0x10FFFFu || (value >= 0xD800u && value <= 0xDFFFu)) {
      return {kIllFormed};
    }
    result.push_back(value);
    i += length;
  }
  return result;
}

// Both functions, and the free texts built on them, against code_points().
bool text_rules_hold(const std::string& text) {
  const std::vector<std::uint32_t> points = code_points(text);
  const bool valid = points.empty() || points.front() != kIllFormed;
  const bool control = std::any_of(points.begin(), points.end(), [](std::uint32_t point) {
    return point < 0x20 || (point >= 0x7F && point <= 0x9F);
  });
  return is_valid_utf8(text) == valid && has_no_control_characters(text) == (valid && !control);
}

std::string bytes(std::initializer_list<std::uint32_t> values) {
  std::string text;
  for (const std::uint32_t value : values) {
    text.push_back(static_cast<char>(static_cast<unsigned char>(value)));
  }
  return text;
}

bool alphanumeric(std::uint32_t c, bool upper) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (upper && c >= 'A' && c <= 'Z');
}

// One identity family: prefix, longest body, the characters after the first.
template <typename Identity>
void check_grammar(const std::string& prefix, std::size_t longest, const std::string& marks,
                   bool upper) {
  RR_REQUIRE_CODE(Identity::parse(""), ErrorCode::EmptyValue);
  RR_REQUIRE_CODE(Identity::parse(prefix), ErrorCode::EmptyValue);
  for (std::uint32_t value = 0; value < 256; ++value) {
    const std::string c = bytes({value});
    const bool first = alphanumeric(value, upper);
    const bool rest = first || (value != 0 && marks.find(c) != std::string::npos);
    const auto alone = Identity::parse(prefix + c);
    const auto last = Identity::parse(prefix + "a" + c);
    const auto middle = Identity::parse(prefix + "a" + c + "z");
    RR_CHECK_EQ(alone.has_value(), first);
    RR_CHECK_EQ(last.has_value(), rest);
    RR_CHECK_EQ(middle.has_value(), rest);
    if (middle.has_value()) {
      RR_CHECK_EQ(middle.value().text(), prefix + "a" + c + "z");
    }
  }
  const auto full = Identity::parse(prefix + std::string(longest, 'z'));
  RR_REQUIRE_OK(full);
  RR_CHECK_EQ(full.value().text(), prefix + std::string(longest, 'z'));
  RR_REQUIRE_CODE(Identity::parse(prefix + std::string(longest + 1, 'z')),
                  ErrorCode::IdentityTooLong);
  if (!prefix.empty()) {
    RR_CHECK(!Identity::parse("a").has_value());
    RR_CHECK(!Identity::parse(" " + prefix + "a").has_value());
    RR_CHECK(!Identity::parse(prefix.substr(0, prefix.size() - 1)).has_value());
  }
  // One order and one equality, by unsigned bytes of the text.
  std::vector<Identity> values = {Identity{}};
  for (const char* body : {"0", "a", "a.", "a0", "aa", "b", "ab"}) {
    values.push_back(Identity::parse(prefix + body).value());
  }
  for (const Identity& a : values) {
    for (const Identity& b : values) {
      RR_CHECK_EQ(a == b, a.text() == b.text());
      RR_CHECK_EQ(a != b, !(a == b));
      RR_CHECK_EQ(a < b, byte_less(a.text(), b.text()));
      RR_CHECK_EQ(a <= b, !(b < a));
      RR_CHECK_EQ(a > b, b < a);
      RR_CHECK_EQ(a >= b, !(a < b));
    }
  }
}

TraitSet traits_of(std::uint32_t mask) {
  static const char* const names[] = {"zeta", "a.b", "a", "a-b"};
  std::vector<Trait> traits;
  for (std::uint32_t i = 0; i < 4; ++i) {
    if ((mask & (1u << i)) != 0u) {
      traits.push_back(Trait::parse(names[i]).value());
    }
  }
  return TraitSet::create(std::move(traits)).value();
}

}  // namespace

RR_TEST(text_that_is_not_utf8_is_never_called_free_of_control_characters) {
  // Overlong forms, surrogates and values above U+10FFFF named one by one.
  for (const std::string& text :
       {bytes({0xE0, 0x82, 0xA0}), bytes({0xE0, 0x9F, 0xBF}), bytes({0xED, 0xA0, 0x80}),
        bytes({0xED, 0xBF, 0xBF}), bytes({0xF0, 0x82, 0x82, 0xAC}), bytes({0xF0, 0x8F, 0xBF, 0xBF}),
        bytes({0xF4, 0x90, 0x80, 0x80}), "ok" + bytes({0xED, 0xA0, 0x80}) + "ok"}) {
    RR_CHECK(!is_valid_utf8(text));
    RR_CHECK(!has_no_control_characters(text));
  }
}

RR_TEST(the_utf8_functions_agree_with_the_definition_for_every_lead_and_second_byte) {
  const std::vector<std::uint32_t> later = {0x00, 0x41, 0x7F, 0x80, 0x9F, 0xA0, 0xBF, 0xC0, 0xFF};
  std::size_t wrong = 0;
  RR_CHECK(text_rules_hold(""));
  for (std::uint32_t lead = 0; lead < 256; ++lead) {
    wrong += text_rules_hold(bytes({lead})) ? 0u : 1u;
    for (std::uint32_t second = 0; second < 256; ++second) {
      wrong += text_rules_hold(bytes({lead, second})) ? 0u : 1u;
      for (const std::uint32_t third : later) {
        wrong += text_rules_hold(bytes({lead, second, third})) ? 0u : 1u;
        if (lead < 0xE0) {
          continue;
        }
        for (const std::uint32_t fourth : {0x41u, 0x7Fu, 0x80u, 0xBFu, 0xC0u}) {
          wrong += text_rules_hold(bytes({lead, second, third, fourth})) ? 0u : 1u;
        }
      }
    }
  }
  RR_CHECK_EQ(wrong, std::size_t{0});
}

RR_TEST(every_identity_family_keeps_its_grammar_and_returns_its_text) {
  check_grammar<RackId>("rack:", 96, "._:-", true);
  check_grammar<RackMemberId>("rm:", 96, "._:-", true);
  check_grammar<CompatibilityProfileId>("cp:", 96, "._:-", true);
  check_grammar<SharedMountClass>("smc:", 96, "._:-", true);
  check_grammar<WriterId>("wr:", 64, "._:-", true);
  check_grammar<RequestId>("", kMaxRequestIdBytes, "._:-", true);
  check_grammar<AssetId>("", kMaxOpaqueReferenceBytes, "._:-/@+", true);
  check_grammar<PowerDomainReference>("", kMaxOpaqueReferenceBytes, "._:-/@+", true);
  check_grammar<CoolingDomainReference>("", kMaxOpaqueReferenceBytes, "._:-/@+", true);
  check_grammar<ActorId>("", kMaxActorBytes, "._:-/@+", true);
  check_grammar<SourceReference>("", kMaxSourceReferenceBytes, "._:-/@+", true);
  check_grammar<Trait>("", kMaxTraitBytes, "._-", false);

  static_assert(!std::is_convertible_v<std::string, RackId>);
  static_assert(!std::is_convertible_v<RackId, RackMemberId>);
  static_assert(!std::is_constructible_v<PowerDomainReference, CoolingDomainReference>);
  static_assert(!std::is_convertible_v<RackGeneration, std::uint64_t>);
  static_assert(!std::is_constructible_v<RackGeneration, RackRevision>);
}

RR_TEST(free_texts_are_bounded_in_bytes_and_returned_unchanged) {
  std::string label;
  while (label.size() < kMaxLabelBytes) {
    label += bytes({0xC3, 0xA9});
  }
  const auto parsed_label = DisplayLabel::parse(label);
  RR_REQUIRE_OK(parsed_label);
  RR_CHECK_EQ(parsed_label.value().text(), label);
  RR_REQUIRE_CODE(DisplayLabel::parse(label + "x"), ErrorCode::IdentityTooLong);
  RR_REQUIRE_CODE(DisplayLabel::parse(label.substr(0, label.size() - 1)), ErrorCode::InvalidUtf8);
  const std::string note = std::string(kMaxNoteBytes - 1, ' ') + "x";
  const auto parsed_note = Note::parse(note);
  RR_REQUIRE_OK(parsed_note);
  RR_CHECK_EQ(parsed_note.value().text(), note);
  RR_REQUIRE_CODE(Note::parse(note + "x"), ErrorCode::IdentityTooLong);
  RR_REQUIRE_CODE(Note::parse(std::string("a\0b", 3)), ErrorCode::InvalidCharacter);
  RR_REQUIRE_CODE(Note::parse(bytes({0xC2, 0x9F})), ErrorCode::InvalidCharacter);
  RR_CHECK(DisplayLabel::parse_or_none("").value().empty());
}

RR_TEST(a_report_names_exactly_the_missing_and_the_forbidden_traits_in_order) {
  for (std::uint32_t offered = 0; offered < 16; ++offered) {
    CompatibilityProfile profile;
    profile.id = CompatibilityProfileId::parse("cp:p").value();
    profile.provides = traits_of(offered);
    RR_CHECK_EQ(TraitSet::parse(profile.provides.to_text()).value(), profile.provides);
    RR_CHECK(std::is_sorted(profile.provides.traits().begin(), profile.provides.traits().end()));
    for (std::uint32_t required = 0; required < 16; ++required) {
      for (std::uint32_t forbidden = 0; forbidden < 16; ++forbidden) {
        MemberRequirements requirements;
        requirements.required = traits_of(required);
        requirements.forbids = traits_of(forbidden);
        const CompatibilityReport report = evaluate_compatibility(profile, requirements);
        RR_CHECK(report.missing == traits_of(required & ~offered).traits());
        RR_CHECK(report.forbidden_present == traits_of(forbidden & offered).traits());
        RR_CHECK_EQ(report.compatible, (required & ~offered) == 0u && (forbidden & offered) == 0u);
      }
    }
  }
  for (const char* text : {",", "a,", ",a", "a,,b", "a, b", "a,a", "b,a,b", "A", "a;b"}) {
    RR_CHECK(!TraitSet::parse(text).has_value());
  }
  RR_CHECK(TraitSet::parse("").value().empty());
}

RR_TEST(names_of_enumerations_come_back_and_nothing_else_does) {
  for (std::uint32_t value = 0; value < 256; ++value) {
    const auto byte = static_cast<std::uint8_t>(value);
    const auto state = membership_state_from_value(byte);
    RR_CHECK_EQ(state.has_value(), value < kMembershipStateCount);
    const auto parsed = parse_membership_state(
        membership_state_name(static_cast<MembershipState>(byte)));
    RR_CHECK_EQ(parsed.has_value(), value < kMembershipStateCount);
    RR_CHECK_EQ(parse_mount_kind(mount_kind_name(static_cast<MountKind>(byte))).has_value(),
                value <= static_cast<std::uint32_t>(MountKind::ZeroU));
    RR_CHECK_EQ(parse_member_order(member_order_name(static_cast<MemberOrder>(byte))).has_value(),
                value <= static_cast<std::uint32_t>(MemberOrder::IdentityOrder));
  }
  for (const char* text : {"", "Installed", "installed ", "reserve", "unknown", "0"}) {
    RR_CHECK(!parse_membership_state(text).has_value());
  }
}
