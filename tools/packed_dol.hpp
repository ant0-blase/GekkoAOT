#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Self-unpacking DOLs. Some retail DOLs (007: From Russia with Love) store most
// of .text and .data LZSS-compressed. A stub called from the entry point walks
// a chain of blocks and expands each one in place before __start runs. The AOT
// compiler would otherwise translate compressed bytes, so the build expands the
// chain ahead of time and writes a DOL overlay with the final image.
//
// Block chain: a word in the stub's section holds the address of the first
// block. Each block starts with {next block address, compressed size} followed
// by the compressed bytes, and expands at its own address. LZSS stream: a flag
// byte gives 8 items, LSB first; 1 = literal byte, 0 = two bytes b0 b1 copying
// (b1 & 0x0f) + 3 bytes from distance (b0 | (b1 & 0xf0) << 4) + 1 back.
//
// Detection is structural, not a code fingerprint: the entry must call a stub
// that loads the head pointer through `lis rX,0x8000; ori rX,rX,lo; lwz rY,0(rX)`,
// and every block must decode to exactly its declared size without running
// into the next block. The overlay clears the head pointer so the guest stub
// finds an empty chain and leaves the already expanded image alone.
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace GekkoAOT::Build::PackedDol {

struct Result {
  std::vector<std::uint8_t> dol;
  std::uint32_t head_pointer = 0;
  unsigned blocks = 0;
  std::uint32_t expanded_bytes = 0;
};

namespace detail {
constexpr std::uint32_t kMem1Base = 0x80000000u;
constexpr std::uint32_t kMem1Size = 0x01800000u;

inline std::uint32_t Be32(const std::vector<std::uint8_t>& b, std::size_t off) {
  return (std::uint32_t(b[off]) << 24) | (std::uint32_t(b[off + 1]) << 16) |
         (std::uint32_t(b[off + 2]) << 8) | b[off + 3];
}
inline void Put32(std::vector<std::uint8_t>& b, std::size_t off, std::uint32_t v) {
  b[off] = std::uint8_t(v >> 24); b[off + 1] = std::uint8_t(v >> 16);
  b[off + 2] = std::uint8_t(v >> 8); b[off + 3] = std::uint8_t(v);
}

struct Section { std::uint32_t address = 0, size = 0, offset = 0; bool text = false; };
struct Range { std::uint32_t begin = 0, end = 0; bool text = false; };

// Address of the head pointer word loaded by the stub at `stub`, if the
// first instructions follow the lis/ori/lwz pattern described above.
inline std::optional<std::uint32_t> FindHeadPointer(const std::vector<std::uint8_t>& mem,
                                                    std::uint32_t stub) {
  std::array<std::optional<std::uint32_t>, 32> known{};
  for (std::uint32_t i = 0; i < 16; ++i) {
    const std::uint32_t pc = stub + i * 4u;
    if (pc < kMem1Base || pc + 4u > kMem1Base + kMem1Size) return std::nullopt;
    const std::uint32_t w = Be32(mem, pc - kMem1Base);
    const std::uint32_t op = w >> 26, rd = (w >> 21) & 31u, ra = (w >> 16) & 31u;
    const std::uint32_t imm = w & 0xffffu;
    if (op == 15u && ra == 0u) known[rd] = imm << 16;                       // lis
    else if (op == 24u && known[rd]) known[ra] = *known[rd] | imm;           // ori rA,rS
    else if (op == 32u && imm == 0u && known[ra] &&                          // lwz rD,0(rA)
             *known[ra] >= kMem1Base && *known[ra] < kMem1Base + kMem1Size)
      return known[ra];
    else if (op == 18u || op == 16u || op == 19u) return std::nullopt;       // any branch
    else if (op == 31u || op == 14u || op == 32u) known[rd].reset();
  }
  return std::nullopt;
}

// Expands one block in `mem`. Returns the end address of its output, or
// nothing if the stream does not consume exactly `size` bytes.
inline std::optional<std::uint32_t> Expand(std::vector<std::uint8_t>& mem, std::uint32_t block,
                                           std::uint32_t size, std::uint32_t limit) {
  const std::vector<std::uint8_t> src(mem.begin() + (block + 8u - kMem1Base),
                                      mem.begin() + (block + 8u - kMem1Base + size));
  std::uint32_t out = block - kMem1Base;
  const std::uint32_t out_limit = limit - kMem1Base;
  std::size_t in = 0;
  std::uint32_t flags = 0;
  while (in < src.size()) {
    flags >>= 1;
    if (!(flags & 0x100u)) flags = 0xff00u | src[in++];
    if (in >= src.size()) break;
    if (flags & 1u) {
      if (out >= out_limit) return std::nullopt;
      mem[out++] = src[in++];
      continue;
    }
    if (in + 2u > src.size()) return std::nullopt;
    const std::uint32_t b0 = src[in], b1 = src[in + 1];
    in += 2;
    const std::uint32_t distance = (b0 | ((b1 & 0xf0u) << 4)) + 1u;
    const std::uint32_t count = (b1 & 0x0fu) + 3u;
    if (distance > out) return std::nullopt;
    if (out + count > out_limit) return std::nullopt;
    for (std::uint32_t k = 0; k < count; ++k, ++out) mem[out] = mem[out - distance];
  }
  if (in != src.size()) return std::nullopt;
  return out + kMem1Base;
}
} // namespace detail

inline std::optional<Result> Unpack(const std::vector<std::uint8_t>& dol) {
  using namespace detail;
  if (dol.size() < 0x100) return std::nullopt;
  std::vector<Section> sections;
  for (unsigned i = 0; i < 18; ++i) {
    Section s;
    s.offset = Be32(dol, i * 4u);
    s.address = Be32(dol, 0x48 + i * 4u);
    s.size = Be32(dol, 0x90 + i * 4u);
    s.text = i < 7;
    if (!s.size) continue;
    if (s.address < kMem1Base || std::uint64_t(s.address) + s.size > kMem1Base + kMem1Size ||
        std::uint64_t(s.offset) + s.size > dol.size())
      return std::nullopt;
    sections.push_back(s);
  }
  const std::uint32_t entry = Be32(dol, 0xe0);
  std::vector<std::uint8_t> mem(kMem1Size, 0);
  for (const auto& s : sections)
    std::copy_n(dol.begin() + s.offset, s.size, mem.begin() + (s.address - kMem1Base));
  if (entry < kMem1Base || entry + 4u > kMem1Base + kMem1Size) return std::nullopt;

  // The entry must start with `bl stub`.
  const std::uint32_t first = Be32(mem, entry - kMem1Base);
  if ((first >> 26) != 18u || (first & 3u) != 1u) return std::nullopt;
  std::int32_t disp = std::int32_t(first & 0x03fffffcu);
  if (disp & 0x02000000) disp -= 0x04000000;
  const std::uint32_t stub = entry + std::uint32_t(disp);
  const auto head = FindHeadPointer(mem, stub);
  if (!head || *head + 4u > kMem1Base + kMem1Size) return std::nullopt;

  auto in_sections = [&](std::uint32_t begin, std::uint32_t end) {
    for (const auto& s : sections)
      if (begin >= s.address && end <= s.address + s.size) return true;
    return false;
  };
  Result result;
  result.head_pointer = *head;
  std::vector<Range> ranges;
  for (const auto& s : sections) ranges.push_back({s.address, s.address + s.size, s.text});
  std::uint32_t block = Be32(mem, *head - kMem1Base);
  while (block) {
    if (block < kMem1Base || (block & 3u) || !in_sections(block, block + 8u) || result.blocks >= 64)
      return std::nullopt;
    const std::uint32_t next = Be32(mem, block - kMem1Base);
    const std::uint32_t size = Be32(mem, block + 4u - kMem1Base);
    if (!size || !in_sections(block + 8u, block + 8u + size)) return std::nullopt;
    if (next && next < block + 8u + size) return std::nullopt;
    const std::uint32_t limit = next ? next : kMem1Base + kMem1Size;
    const auto end = Expand(mem, block, size, limit);
    if (!end || *end - block < size) return std::nullopt;
    ranges.push_back({block, *end, false});
    result.expanded_bytes += *end - block;
    ++result.blocks;
    block = next;
  }
  if (!result.blocks) return std::nullopt;

  // Merge the original sections with the expanded blocks. A merged range that
  // contains an original text section stays text.
  std::sort(ranges.begin(), ranges.end(), [](const Range& a, const Range& b) { return a.begin < b.begin; });
  std::vector<Range> merged;
  for (const auto& r : ranges) {
    if (!merged.empty() && r.begin <= merged.back().end) {
      merged.back().end = std::max(merged.back().end, r.end);
      merged.back().text = merged.back().text || r.text;
    } else {
      merged.push_back(r);
    }
  }
  const auto text_count = std::count_if(merged.begin(), merged.end(), [](const Range& r) { return r.text; });
  if (text_count > 7 || std::ptrdiff_t(merged.size()) - text_count > 11) return std::nullopt;

  // The guest stub must see an empty chain on the expanded image.
  Put32(mem, *head - kMem1Base, 0u);

  std::vector<std::uint8_t> out(0x100, 0);
  std::copy(dol.begin() + 0xd8, dol.begin() + 0xe4, out.begin() + 0xd8);  // bss, entry
  unsigned text_index = 0, data_index = 7;
  for (const auto& r : merged) {
    const unsigned index = r.text ? text_index++ : data_index++;
    const std::uint32_t offset = std::uint32_t(out.size());
    out.insert(out.end(), mem.begin() + (r.begin - kMem1Base), mem.begin() + (r.end - kMem1Base));
    while (out.size() % 32u) out.push_back(0);
    Put32(out, index * 4u, offset);
    Put32(out, 0x48 + index * 4u, r.begin);
    Put32(out, 0x90 + index * 4u, r.end - r.begin);
  }
  result.dol = std::move(out);
  return result;
}

} // namespace GekkoAOT::Build::PackedDol
