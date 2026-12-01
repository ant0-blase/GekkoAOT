// SPDX-License-Identifier: GPL-3.0-or-later
// Self-unpacking DOL expansion (tools/packed_dol.hpp) on a synthetic image.
#include "../../tools/packed_dol.hpp"
#include <cstdio>
#include <cstdlib>

namespace {
using Bytes = std::vector<std::uint8_t>;
void Put(Bytes& b, std::size_t off, std::uint32_t v) {
  b[off] = std::uint8_t(v >> 24); b[off + 1] = std::uint8_t(v >> 16);
  b[off + 2] = std::uint8_t(v >> 8); b[off + 3] = std::uint8_t(v);
}
std::uint32_t Get(const Bytes& b, std::size_t off) {
  return (std::uint32_t(b[off]) << 24) | (std::uint32_t(b[off + 1]) << 16) |
         (std::uint32_t(b[off + 2]) << 8) | b[off + 3];
}
int failures = 0;
void Check(bool ok, const char* what) {
  if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; }
}

// One text section at 0x80003100 (0x1000 bytes):
//   0x80003100 entry: bl 0x80003200
//   0x80003200 stub:  lis r3,0x8000; ori r3,r3,0x3300; lwz r6,0(r3); blr
//   0x80003300 head:  0x80003800
//   0x80003800 block: next=0, size, stream
Bytes MakeDol(const Bytes& stream) {
  constexpr std::uint32_t base = 0x80003100u, size = 0x1000u, offset = 0x100u;
  Bytes dol(offset + size, 0);
  Put(dol, 0x00, offset); Put(dol, 0x48, base); Put(dol, 0x90, size);
  Put(dol, 0xe0, base);
  auto at = [&](std::uint32_t address) { return offset + (address - base); };
  Put(dol, at(0x80003100u), 0x48000101u);  // bl +0x100
  Put(dol, at(0x80003200u), 0x3c608000u);  // lis r3,0x8000
  Put(dol, at(0x80003204u), 0x60633300u);  // ori r3,r3,0x3300
  Put(dol, at(0x80003208u), 0x80c30000u);  // lwz r6,0(r3)
  Put(dol, at(0x8000320cu), 0x4e800020u);  // blr
  Put(dol, at(0x80003300u), 0x80003800u);
  Put(dol, at(0x80003800u), 0u);
  Put(dol, at(0x80003804u), std::uint32_t(stream.size()));
  for (std::size_t i = 0; i < stream.size(); ++i) dol[at(0x80003808u) + i] = stream[i];
  return dol;
}
} // namespace

int main() {
  // Flags 0x0f: four literals "ABCD", then three copies of 3+3 = 6 bytes
  // from distance 4, then one literal 'Z'... laid out LSB first.
  // items: L L L L C(dist 4,len 6) L('Z') C(dist 1,len 3) L('!')
  // flags bits: 1 1 1 1 0 1 0 1 = 0xaf
  const Bytes stream = {0xaf, 'A', 'B', 'C', 'D', 0x03, 0x03, 'Z', 0x00, 0x00, '!'};
  const auto result = GekkoAOT::Build::PackedDol::Unpack(MakeDol(stream));
  Check(result.has_value(), "packed image detected");
  if (result) {
    const Bytes& dol = result->dol;
    Check(result->blocks == 1, "one block");
    Check(result->head_pointer == 0x80003300u, "head pointer");
    Check(Get(dol, 0x48) == 0x80003100u && Get(dol, 0x90) == 0x1000u, "text section kept");
    const std::size_t text = Get(dol, 0x00);
    const char* expected = "ABCDABCDABZZZZ!";
    bool same = true;
    for (std::size_t i = 0; expected[i]; ++i) same &= dol[text + 0x700 + i] == std::uint8_t(expected[i]);
    Check(same, "expanded bytes");
    Check(result->expanded_bytes == 15u, "expanded size");
    Check(Get(dol, text + 0x200) == 0u, "head pointer cleared in overlay");
    Check(Get(dol, text) == 0x48000101u, "entry kept");
  }

  // A stream that does not end on its declared size is not a packed DOL.
  Bytes broken = stream;
  broken.push_back(0x00);  // flags: a copy follows
  broken.push_back(0x05);  // but only one of its two bytes
  Check(!GekkoAOT::Build::PackedDol::Unpack(MakeDol(broken)).has_value(), "truncated copy rejected");

  // An ordinary entry (no bl) is never treated as packed.
  Bytes plain = MakeDol(stream);
  Put(plain, 0x100, 0x60000000u);
  Check(!GekkoAOT::Build::PackedDol::Unpack(plain).has_value(), "plain DOL ignored");

  if (failures) return 1;
  std::puts("packed DOL: ok");
  return 0;
}
