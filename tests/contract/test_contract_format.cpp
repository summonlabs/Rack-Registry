// Rack Registry - the state file format as a contract: order of the reading
// steps, one canonical form, and every state a registry holds read back.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "test_framework.hpp"
#include "test_support.hpp"

namespace {

using namespace rackregistry;  // NOLINT(google-build-using-namespace)
using Bytes = std::vector<std::uint8_t>;

#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
constexpr bool kThorough = false;
#else
constexpr bool kThorough = true;
#endif

constexpr std::size_t kProducerVersion = 40;
constexpr std::size_t kPayloadLength = 52;
constexpr std::size_t kPayloadDigest = 60;
constexpr std::size_t kProducerFlag = 92;
constexpr std::size_t kTrailerBytes = 8;

// Two racks as version 1.0.0 writes them: every kind of mount, traits, domains,
// label, provenance with and without reference and note, idempotency records,
// a full evidence ring and a producer. Epoch 3, sequence 41.
constexpr std::string_view kReleasedImage =
    "5241434b5245475301000000040302010200000001000000030000000000000029000000000000000100000000"
    "000000000000006707000000000000f948189741cca3f9e87d82ba58dd9743db768205e627da60052e8d2e65ea"
    "92cc010a0000006b6570742f312e302e3070a389789867eb3684a3f28a4c5b9b9311672a4d136f35f472632b58"
    "f6a7f72c01000000020000000c0000007261636b3a6b6570742d30310900000000000000020000000000000006"
    "0000000000000001050000000700000063703a6b657074020000000d000000706f7765722e61632e323038760d"
    "000000706f7765722e61632e32333076020000000c0000007064752d612f666565642d310c0000007064752d62"
    "2f666565642d32020000000d000000637261632d312f6c6f6f702d610d000000637261632d322f6c6f6f702d62"
    "090000004b657074207261636b0200000004000000726d3a610700000061737365743a61000300000005000000"
    "000000000000000000070000000000000002000000000000000100000000000000010000000d000000706f7765"
    "722e61632e3230387601000000060000006c697175696402000000020700000072656c65617365000200000000"
    "000000d00700000000000006000000737465702032010700000072656c6561736501080000006368616e67652f"
    "370700000000000000581b00000000000006000000737465702037000000000000000004000000726d3a620700"
    "000061737365743a6401050000000700000007000000736d633a70737502000000000300000000000000080000"
    "00000000000200000000000000000000000000000002000000030700000072656c656173650108000000636861"
    "6e67652f330300000000000000b80b00000000000000000000020700000072656c656173650008000000000000"
    "00401f00000000000006000000737465702038000000000000000009000000010700000072656c656173650108"
    "0000006368616e67652f310100000000000000e80300000000000006000000737465702031020700000072656c"
    "65617365000200000000000000d00700000000000006000000737465702032030700000072656c656173650108"
    "0000006368616e67652f330300000000000000b80b00000000000000000000040700000072656c656173650004"
    "00000000000000a00f00000000000006000000737465702034050700000072656c656173650108000000636861"
    "6e67652f350500000000000000881300000000000006000000737465702035000700000072656c656173650006"
    "00000000000000701700000000000000000000010700000072656c6561736501080000006368616e67652f3707"
    "00000000000000581b00000000000006000000737465702037020700000072656c656173650008000000000000"
    "00401f00000000000006000000737465702038030700000072656c6561736501080000006368616e67652f3909"
    "000000000000002823000000000000000000000000000000000000080000000200000000000000010000000000"
    "000001000000000000000001000000c8052d97beee97c40928dbffeb3dfcc6ab3e93ceec664b0ad06f8e95239a"
    "8913030000000000000001000000000000000200000000000000000200000084a5411e51335abe343e9bd081d2"
    "e92268117d21841ca84eeabf804e6fd7413e040000000000000001000000000000000300000000000000000300"
    "0000942125a0d318b4ee37f564969591e256e85288d639e87994c29f0e82f6f924430500000000000000010000"
    "000000000003000000000000000103000000fa7b8dabe55d56685abc2f2f87fbaff7784023aaa5a096da366cc1"
    "8dcae7cc17060000000000000002000000000000000300000000000000010300000038d4cc1b2814116921b244"
    "17489736346824514cd20191563cf3f20a65ac2b54070000000000000002000000000000000400000000000000"
    "0103000000245f9d2ff40749ca1c17c9010e5958c42af0cd542aa596b62cfe28c8ec3088b70800000000000000"
    "0200000000000000050000000000000001030000000a5f67c1f8901a738fa9b49407bd718c94d219d2a3410e4f"
    "f5c839d6314fcdbc0900000000000000020000000000000006000000000000000102000000085ffac8564017af"
    "e0c38320c8a5cc87e00861d9d1bbbb2ff4b8adbd34fd5eb303000000050000007265712d3167ab27716b67ed2a"
    "689f922188cbd616c6342346bc337e37f28f33ef0390ce5d000000000001000000000000000100000000000000"
    "0000000000000000050000007265712d3272ce047cb33e85d282831d1c76b98727a7507fcc6dfd3952263af50a"
    "b7ba6d670304000000726d3a61020000000000000001000000000000000100000000000000050000007265712d"
    "399bb7ca3b39a8114b490ca9b3b8796eb36c007ad17217f8abe772fa48faa508700404000000726d3a63090000"
    "00000000000200000000000000060000000000000000000000000000000c0000007261636b3a6b6570742d3032"
    "010000000000000001000000000000000000000000000000002a0000000700000063703a6b6570740000000000"
    "00000000000000000000000000000001000000040700000072656c65617365000a000000000000001027000000"
    "000000070000007374657020313000000000000000000100000001000000000000000100000000000000000000"
    "00000000000000000000be648e1997b672348c8461c546b04b564ccaf958b49bd8ace348e3fb9fc16656000000"
    "0000000000000000005241434b5247454e";

Bytes from_hex(std::string_view hex) {
  const auto nibble = [](char c) {
    return static_cast<unsigned>(c <= '9' ? c - '0' : c - 'a' + 10);
  };
  Bytes bytes;
  for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
    bytes.push_back(static_cast<std::uint8_t>(nibble(hex[i]) * 16u + nibble(hex[i + 1])));
  }
  return bytes;
}

Bytes released_image() { return from_hex(kReleasedImage); }

std::uint32_t read_u32(const Bytes& bytes, std::size_t at) {
  return static_cast<std::uint32_t>(bytes[at]) | static_cast<std::uint32_t>(bytes[at + 1]) << 8 |
         static_cast<std::uint32_t>(bytes[at + 2]) << 16 |
         static_cast<std::uint32_t>(bytes[at + 3]) << 24;
}

void write_u64(Bytes& bytes, std::size_t at, std::uint64_t value) {
  for (unsigned i = 0; i < 8; ++i) {
    bytes[at + i] = static_cast<std::uint8_t>(value >> (i * 8));
  }
}

// Bytes of the header in front of its digest, or 0 when the image has no room
// for it.
std::size_t digested_header(const Bytes& image) {
  std::size_t length = kProducerFlag + 1;
  if (image.size() > length + 4 && image[kProducerFlag] == 1) {
    length += 4 + static_cast<std::size_t>(read_u32(image, kProducerFlag + 1));
  }
  return length + Sha256::kDigestBytes + kTrailerBytes <= image.size() ? length : 0;
}

std::size_t payload_begin(const Bytes& image) {
  return digested_header(image) + Sha256::kDigestBytes;
}

void put_digest(Bytes& image, std::size_t at, const std::uint8_t* data, std::size_t size) {
  const auto digest = sha256(data, size);
  std::copy(digest.begin(), digest.end(), image.begin() + static_cast<std::ptrdiff_t>(at));
}

void seal_header(Bytes& image) {
  const std::size_t length = digested_header(image);
  if (length != 0) {
    put_digest(image, length, image.data(), length);
  }
}

// Repairs payload length, payload digest and header digest, so that only the
// content itself can be the reason for a refusal.
void seal(Bytes& image) {
  if (digested_header(image) == 0) {
    return;
  }
  const std::size_t begin = payload_begin(image);
  const std::size_t length = image.size() - begin - kTrailerBytes;
  write_u64(image, kPayloadLength, length);
  put_digest(image, kPayloadDigest, image.data() + begin, length);
  seal_header(image);
}

Result<RackSnapshot> read(const Bytes& image) {
  return RackSnapshot::from_bytes(image.data(), image.size());
}

// The one property every change of an image must keep. Counts what was
// accepted, so that a case can tell that it reached the accepted side at all.
bool refused_or_reproduced(const Bytes& image, std::size_t& accepted) {
  const auto decoded = read(image);
  if (!decoded) {
    return true;
  }
  ++accepted;
  return decoded.value().to_bytes() == image;
}

std::size_t find_text(const Bytes& bytes, std::string_view text, std::size_t from = 0) {
  const auto found = std::search(bytes.begin() + static_cast<std::ptrdiff_t>(from), bytes.end(),
                                 text.begin(), text.end(), [](std::uint8_t a, char b) {
                                   return a == static_cast<std::uint8_t>(b);
                                 });
  return static_cast<std::size_t>(found - bytes.begin());
}

void swap_bytes(Bytes& bytes, std::size_t left, std::size_t right, std::size_t count) {
  for (std::size_t i = 0; i < count; ++i) {
    std::swap(bytes[left + i], bytes[right + i]);
  }
}

// Exchanges two texts of one length where they first appear, and seals.
Bytes with_swapped_texts(Bytes image, std::string_view left, std::string_view right) {
  const std::size_t first = find_text(image, left);
  const std::size_t second = find_text(image, right);
  swap_bytes(image, first, second, left.size());
  seal(image);
  return image;
}

ProvenanceRecord step(std::uint64_t n) {
  ProvenanceRecord provenance;
  provenance.source = static_cast<ProvenanceSource>(n % kProvenanceSourceCount);
  provenance.actor = ActorId::parse("release").value();
  if (n % 2 == 1) {
    provenance.source_reference = SourceReference::parse("change/" + std::to_string(n)).value();
  }
  provenance.source_sequence = n;
  provenance.observed_at_unix_ns = 1000 * n;
  if (n % 3 != 0) {
    provenance.note = Note::parse("step " + std::to_string(n)).value();
  }
  return provenance;
}

MutationIdentity identity(std::uint64_t n, std::string_view request = {}) {
  MutationIdentity result;
  result.provenance = step(n);
  if (!request.empty()) {
    result.request_id = RequestId::parse(request).value();
  }
  return result;
}

template <typename Request>
Request to_rack(const RackRegistry& registry, std::string_view rack) {
  Request request;
  request.rack_id = RackId::parse(rack).value();
  const RackView view = registry.rack(request.rack_id).value();
  request.precondition.expected_generation = view.generation();
  if constexpr (requires { request.precondition.expected_membership_generation; }) {
    request.precondition.expected_membership_generation = view.membership_generation();
  }
  if constexpr (requires { request.precondition.expected_state; }) {
    request.precondition.expected_state = view.lifecycle();
  }
  return request;
}

SetRackStructureRequest same_structure(const RackRegistry& registry, std::string_view rack) {
  auto request = to_rack<SetRackStructureRequest>(registry, rack);
  const RackStructure structure = registry.rack(request.rack_id).value().structure();
  request.unit_count = structure.unit_count;
  request.profile = structure.profile;
  request.power_domains = structure.power_domains;
  request.cooling_domains = structure.cooling_domains;
  request.label = structure.label;
  return request;
}

InsertMemberRequest insertion(const RackRegistry& registry, std::string_view rack,
                              std::string_view name, std::string_view mount) {
  auto request = to_rack<InsertMemberRequest>(registry, rack);
  request.member_id = RackMemberId::parse("rm:" + std::string(name)).value();
  request.asset_id = AssetId::parse("asset:" + std::string(name)).value();
  request.mount = MountSpan::parse(mount).value();
  return request;
}

RegisterRackRequest registration(std::string_view rack, std::uint32_t units) {
  RegisterRackRequest request;
  request.structure.id = RackId::parse(rack).value();
  request.structure.unit_count = units;
  request.structure.profile.id = CompatibilityProfileId::parse("cp:kept").value();
  return request;
}

// The mutations behind kReleasedImage.
bool build_released_state(RackRegistry& registry) {
  constexpr std::string_view kRack = "rack:kept-01";
  auto first = registration(kRack, 4);
  first.structure.profile.provides = TraitSet::parse("power.ac.208v,power.ac.230v").value();
  first.structure.power_domains = {PowerDomainReference::parse("pdu-a/feed-1").value(),
                                   PowerDomainReference::parse("pdu-b/feed-2").value()};
  first.structure.cooling_domains = {CoolingDomainReference::parse("crac-1/loop-a").value(),
                                     CoolingDomainReference::parse("crac-2/loop-b").value()};
  first.structure.label = DisplayLabel::parse("Kept rack").value();
  first.identity = identity(1, "req-1");
  bool ok = registry.register_rack(first).has_value();

  auto a = insertion(registry, kRack, "a", "full:[1,3)");
  a.requirements.required = TraitSet::parse("power.ac.208v").value();
  a.requirements.forbids = TraitSet::parse("liquid").value();
  a.identity = identity(2, "req-2");
  ok = registry.insert_member(a).has_value() && ok;
  auto b = insertion(registry, kRack, "b", "shared:[5,7)/smc:psu/2");
  b.state = MembershipState::Reserved;
  b.identity = identity(3);
  ok = registry.insert_member(b).has_value() && ok;
  auto c = insertion(registry, kRack, "c", "zero-u");
  c.identity = identity(4);
  ok = registry.insert_member(c).has_value() && ok;

  auto commission = to_rack<TransitionLifecycleRequest>(registry, kRack);
  commission.target = LifecycleState::Commissioned;
  commission.identity = identity(5);
  ok = registry.transition_lifecycle(commission).has_value() && ok;
  auto grow = same_structure(registry, kRack);
  grow.unit_count = 5;
  grow.identity = identity(6);
  ok = registry.set_rack_structure(grow).has_value() && ok;
  auto move = to_rack<MoveMemberRequest>(registry, kRack);
  move.member_id = a.member_id;
  move.target_mount = MountSpan::parse("full:[3,5)").value();
  move.identity = identity(7);
  ok = registry.move_member(move).has_value() && ok;
  auto replace = to_rack<ReplaceMemberRequest>(registry, kRack);
  replace.member_id = b.member_id;
  replace.replacement_asset = AssetId::parse("asset:d").value();
  replace.identity = identity(8);
  ok = registry.replace_member(replace).has_value() && ok;
  auto remove = to_rack<RemoveMemberRequest>(registry, kRack);
  remove.member_id = c.member_id;
  remove.identity = identity(9, "req-9");
  ok = registry.remove_member(remove).has_value() && ok;

  auto second = registration("rack:kept-02", 42);
  second.identity = identity(10);
  return registry.register_rack(second).has_value() && ok;
}

}  // namespace

RR_TEST(an_image_of_the_released_version_stays_readable_and_is_what_a_registry_writes) {
  const Bytes image = released_image();
  const auto decoded = read(image);
  RR_REQUIRE_OK(decoded);
  RR_CHECK(decoded.value().to_bytes() == image);
  RR_CHECK_EQ(decoded.value().store_epoch().value(), 3u);
  RR_CHECK_EQ(decoded.value().store_sequence().value(), 41u);

  RackRegistry registry;
  RR_REQUIRE(build_released_state(registry));
  const RackSnapshot snapshot =
      registry.snapshot(SourceReference::parse("kept/1.0.0").value())
          .with_store_position(StoreEpoch::create(3).value(), StoreSequence::create(41).value());
  RR_CHECK(snapshot.to_bytes() == image);
  RR_CHECK_EQ(snapshot.state_digest(), decoded.value().state_digest());

  RackRegistry restored;
  RR_REQUIRE_OK(restored.restore(decoded.value()));
  RR_CHECK_EQ(restored.state_digest(), registry.state_digest());
}

RR_TEST(every_changed_byte_is_refused_or_written_again_as_it_was_read) {
  const Bytes image = released_image();
  std::size_t accepted = 0;
  std::size_t wrong = 0;
  std::size_t first_wrong = 0;
  const std::vector<std::uint8_t> masks =
      kThorough ? std::vector<std::uint8_t>{1, 2, 4, 8, 16, 32, 64, 128}
                : std::vector<std::uint8_t>{1, 2, 128};
  for (std::size_t at = 0; at < image.size(); ++at) {
    for (const std::uint8_t mask : masks) {
      Bytes changed = image;
      changed[at] = static_cast<std::uint8_t>(changed[at] ^ mask);
      seal(changed);
      if (!refused_or_reproduced(changed, accepted) && ++wrong == 1) {
        first_wrong = at;
      }
    }
  }
  RR_CHECK_EQ(wrong, std::size_t{0});
  RR_CHECK_EQ(first_wrong, std::size_t{0});
  RR_CHECK(accepted > 100);
}

RR_TEST(an_image_of_another_library_version_is_written_again_byte_for_byte) {
  Bytes image = released_image();
  image[kProducerVersion] = 1;
  image[kProducerVersion + 4] = 7;
  image[kProducerVersion + 8] = 3;
  seal(image);
  const auto decoded = read(image);
  RR_REQUIRE_OK(decoded);
  RR_CHECK(decoded.value().to_bytes() == image);
  // A new snapshot is a product of this build.
  RackRegistry registry;
  RR_REQUIRE_OK(registry.restore(decoded.value()));
  const Bytes fresh = registry.snapshot().to_bytes();
  RR_CHECK_EQ(read_u32(fresh, kProducerVersion), kVersionMajor);
  RR_CHECK_EQ(read_u32(fresh, kProducerVersion + 4), kVersionMinor);
  RR_CHECK_EQ(read_u32(fresh, kProducerVersion + 8), kVersionPatch);
}

RR_TEST(every_cut_insertion_and_removal_is_refused) {
  const Bytes image = released_image();
  const std::size_t begin = payload_begin(image);
  const std::size_t end = image.size() - kTrailerBytes;
  std::size_t accepted = 0;
  for (std::size_t length = 0; length < image.size(); ++length) {
    // The exact size lets AddressSanitizer see a read past the end.
    const Bytes cut(image.begin(), image.begin() + static_cast<std::ptrdiff_t>(length));
    accepted += read(cut) ? 1u : 0u;
  }
  for (std::size_t at = begin; at < end; at += kThorough ? 1 : 5) {
    Bytes cut(image.begin(), image.begin() + static_cast<std::ptrdiff_t>(at));
    cut.insert(cut.end(), image.end() - kTrailerBytes, image.end());
    seal(cut);
    accepted += read(cut) ? 1u : 0u;
    Bytes shorter = image;
    shorter.erase(shorter.begin() + static_cast<std::ptrdiff_t>(at));
    seal(shorter);
    accepted += read(shorter) ? 1u : 0u;
    Bytes longer = image;
    longer.insert(longer.begin() + static_cast<std::ptrdiff_t>(at), std::uint8_t{0});
    seal(longer);
    accepted += read(longer) ? 1u : 0u;
  }
  RR_CHECK_EQ(accepted, std::size_t{0});
}

RR_TEST(traits_out_of_order_are_refused) {
  const Bytes image = with_swapped_texts(released_image(), "power.ac.208v", "power.ac.230v");
  RR_REQUIRE_CODE(read(image), ErrorCode::InvalidStateEncoding);
}

RR_TEST(domain_references_out_of_order_are_refused) {
  RR_CHECK(!read(with_swapped_texts(released_image(), "pdu-a/feed-1", "pdu-b/feed-2")));
  RR_CHECK(!read(with_swapped_texts(released_image(), "crac-1/loop-a", "crac-2/loop-b")));
}

RR_TEST(racks_out_of_order_are_refused) {
  RackRegistry registry;
  for (const char* name : {"rack:one", "rack:two"}) {
    auto request = registration(name, 3);
    request.identity = identity(6);
    RR_REQUIRE_OK(registry.register_rack(request));
  }
  Bytes image = registry.snapshot().to_bytes();
  const std::size_t first = find_text(image, "rack:one") - 4;
  const std::size_t second = find_text(image, "rack:two") - 4;
  RR_REQUIRE(second + (second - first) + kTrailerBytes == image.size());
  swap_bytes(image, first, second, second - first);
  seal(image);
  RR_REQUIRE_CODE(read(image), ErrorCode::InvalidStateEncoding);
  // The same rack twice keeps its own code.
  std::copy(image.begin() + static_cast<std::ptrdiff_t>(first),
            image.begin() + static_cast<std::ptrdiff_t>(second),
            image.begin() + static_cast<std::ptrdiff_t>(second));
  seal(image);
  RR_REQUIRE_CODE(read(image), ErrorCode::DuplicateRackId);
}

RR_TEST(members_out_of_order_are_refused) {
  RackRegistry registry;
  auto rack = registration("rack:one", 3);
  rack.identity = identity(6);
  RR_REQUIRE_OK(registry.register_rack(rack));
  for (const char* name : {"a", "b"}) {
    auto request = insertion(registry, "rack:one", name, "zero-u");
    request.identity = identity(6);
    RR_REQUIRE_OK(registry.insert_member(request));
  }
  Bytes image = registry.snapshot().to_bytes();
  const std::size_t first = find_text(image, "rm:a") - 4;
  const std::size_t second = find_text(image, "rm:b") - 4;
  swap_bytes(image, first, second, second - first);
  seal(image);
  RR_REQUIRE_CODE(read(image), ErrorCode::InvalidStateEncoding);
  std::copy(image.begin() + static_cast<std::ptrdiff_t>(first),
            image.begin() + static_cast<std::ptrdiff_t>(second),
            image.begin() + static_cast<std::ptrdiff_t>(second));
  seal(image);
  RR_REQUIRE_CODE(read(image), ErrorCode::DuplicateMemberId);
}

RR_TEST(the_header_digest_is_checked_before_the_producer_is_interpreted) {
  Bytes image = released_image();
  image[find_text(image, "kept/1.0.0")] = static_cast<std::uint8_t>(' ');
  RR_REQUIRE_CODE(read(image), ErrorCode::IntegrityCheckFailed);
  seal(image);
  RR_REQUIRE_CODE(read(image), ErrorCode::InvalidStateEncoding);
}

RR_TEST(the_reading_steps_refuse_in_their_order_each_with_its_code) {
  const Bytes good = released_image();
  const std::size_t header = digested_header(good);
  Bytes image = good;
  // Every step is broken at once; each repair uncovers the next one.
  for (const std::size_t at : {std::size_t{0}, std::size_t{8}, std::size_t{12}, std::size_t{16},
                               std::size_t{20}, kPayloadLength, kPayloadDigest}) {
    image[at] = static_cast<std::uint8_t>(image[at] ^ 0x40u);
  }
  image[image.size() - 1] = 0;
  image[header + Sha256::kDigestBytes] = 9;  // the payload layout
  const auto expect = [&image](ErrorCode code) { RR_REQUIRE_CODE(read(image), code); };
  expect(ErrorCode::CorruptState);
  image[0] = good[0];
  expect(ErrorCode::UnsupportedFormatVersion);
  image[8] = good[8];
  expect(ErrorCode::CorruptState);
  image[12] = good[12];
  expect(ErrorCode::UnsupportedCoordinateModel);
  image[16] = good[16];
  expect(ErrorCode::UnsupportedFormatVersion);
  image[20] = good[20];
  expect(ErrorCode::IntegrityCheckFailed);
  seal_header(image);
  expect(ErrorCode::TruncatedState);
  image[kPayloadLength] = good[kPayloadLength];
  seal_header(image);
  expect(ErrorCode::IntegrityCheckFailed);
  seal(image);
  expect(ErrorCode::CorruptState);
  image[image.size() - 1] = good[good.size() - 1];
  expect(ErrorCode::UnsupportedFormatVersion);
  image[header + Sha256::kDigestBytes] = good[header + Sha256::kDigestBytes];
  seal(image);
  RR_REQUIRE_OK(read(image));
}

RR_TEST(every_state_a_registry_reaches_is_read_back_equal) {
  RackRegistry registry;
  rrtest::Random random(0x218B);
  const std::vector<std::string> racks = {"rack:walk-1", "rack:walk-2"};
  std::uint64_t accepted = 0;
  std::uint64_t request = 0;
  for (const std::string& rack : racks) {
    auto first = registration(rack, 8);
    ++request;
    first.identity = identity(request, "walk-" + std::to_string(request));
    RR_REQUIRE_OK(registry.register_rack(first));
  }
  const std::vector<std::string> mounts = {"zero-u",
                                           "full:[1,3)",
                                           "full:[2,3)",
                                           "full:[3,7)",
                                           "full:[7,8)",
                                           "full:[16,17)",
                                           "shared:[9,11)/smc:bay/3",
                                           "shared:[11,12)/smc:bay/1"};
  const std::uint64_t rounds = kThorough ? 4000 : 900;
  for (std::uint64_t round = 0; round < rounds; ++round) {
    const std::string& rack = racks[random.below(4) == 0 ? 1 : 0];
    const std::string member = std::to_string(random.below(9));
    const std::string& mount = mounts[random.below(static_cast<std::uint32_t>(mounts.size()))];
    MutationIdentity who = identity(++request);
    if (random.below(3) != 0) {
      // Some identities come back after their record was evicted.
      who.request_id = RequestId::parse("walk-" + std::to_string(random.below(900))).value();
    }
    bool changed = false;
    switch (random.below(6)) {
      case 0:
      case 1: {
        auto insert = insertion(registry, rack, member, mount);
        insert.state = random.below(2) == 0 ? MembershipState::Installed : MembershipState::Reserved;
        insert.identity = who;
        changed = registry.insert_member(insert).has_value();
        break;
      }
      case 2: {
        auto move = to_rack<MoveMemberRequest>(registry, rack);
        move.member_id = RackMemberId::parse("rm:" + member).value();
        move.target_mount = MountSpan::parse(mount).value();
        move.identity = who;
        changed = registry.move_member(move).has_value();
        break;
      }
      case 3: {
        auto replace = to_rack<ReplaceMemberRequest>(registry, rack);
        replace.member_id = RackMemberId::parse("rm:" + member).value();
        replace.replacement_asset = AssetId::parse("asset:n" + std::to_string(round)).value();
        replace.identity = who;
        changed = registry.replace_member(replace).has_value();
        break;
      }
      case 4: {
        if (random.below(3) == 0) {
          auto remove = to_rack<RemoveMemberRequest>(registry, rack);
          remove.member_id = RackMemberId::parse("rm:" + member).value();
          remove.identity = who;
          changed = registry.remove_member(remove).has_value();
        } else {
          auto structure = same_structure(registry, rack);
          structure.label = DisplayLabel::parse("round " + std::to_string(round)).value();
          structure.identity = who;
          changed = registry.set_rack_structure(structure).has_value();
        }
        break;
      }
      default: {
        auto transition = to_rack<TransitionLifecycleRequest>(registry, rack);
        const LifecycleState now = transition.precondition.expected_state;
        transition.target = now == LifecycleState::Defined        ? LifecycleState::Commissioned
                            : now == LifecycleState::Active       ? LifecycleState::Maintenance
                                                                  : LifecycleState::Active;
        transition.identity = who;
        changed = registry.transition_lifecycle(transition).has_value();
        break;
      }
    }
    if (!changed) {
      continue;
    }
    ++accepted;
    const RackSnapshot snapshot = registry.snapshot();
    const Bytes image = snapshot.to_bytes();
    const auto decoded = read(image);
    RR_REQUIRE_OK(decoded);
    RR_REQUIRE(decoded.value().to_bytes() == image);
    RR_REQUIRE(decoded.value().racks() == snapshot.racks());
    const RackView view = registry.rack(RackId::parse(rack).value()).value();
    RR_REQUIRE(!view.generation_evidence().empty());
    RR_REQUIRE(view.generation_evidence().back().state_digest == view.state_digest());
    if (random.below(50) == 0) {
      RR_REQUIRE_OK(registry.restore(decoded.value()));
    }
  }
  // Far enough that provenance and idempotency records were evicted.
  const RackView walked = registry.rack(RackId::parse(racks[0]).value()).value();
  RR_CHECK(accepted > 300);
  RR_CHECK(walked.provenance_dropped() > 0);
  RR_CHECK(walked.idempotency_dropped() > 0);
}

RR_TEST(a_registry_with_the_highest_number_of_racks_is_read_back_equal) {
  RackRegistry registry;
  for (std::size_t i = 0; i < kMaxRacks; ++i) {
    auto request = registration("rack:n" + std::to_string(i), 1);
    request.identity = identity(6);
    RR_REQUIRE_OK(registry.register_rack(request));
  }
  auto beyond = registration("rack:beyond", 1);
  beyond.identity = identity(6);
  RR_REQUIRE_CODE(registry.register_rack(beyond), ErrorCode::LimitExceeded);
  const Bytes image = registry.snapshot().to_bytes();
  const auto decoded = read(image);
  RR_REQUIRE_OK(decoded);
  RR_CHECK_EQ(decoded.value().rack_count(), kMaxRacks);
  RR_CHECK(decoded.value().to_bytes() == image);
}

RR_TEST(sha256_gives_the_published_digests_for_any_cutting) {
  const auto hex = [](std::string_view text) {
    Sha256 hasher;
    hasher.update(text);
    return StateDigest(hasher.finish()).to_hex();
  };
  RR_CHECK_EQ(hex(""),
              std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
  RR_CHECK_EQ(hex("abc"),
              std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
  RR_CHECK_EQ(hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
  RR_CHECK_EQ(hex(std::string(1'000'000, 'a')),
              std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
  std::string text;
  for (std::size_t length = 0; length <= 200; ++length) {
    const std::string whole = hex(text);
    for (std::size_t cut = 0; cut <= length; ++cut) {
      Sha256 hasher;
      hasher.update(std::string_view(text).substr(0, cut));
      hasher.update(std::string_view(text).substr(cut));
      if (StateDigest(hasher.finish()).to_hex() != whole) {
        RR_CHECK_EQ(cut, length + 1);
      }
    }
    text.push_back(static_cast<char>('a' + length % 26));
  }
}
