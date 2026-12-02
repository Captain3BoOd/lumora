// Tests for the KTX 2.0 container reader (core/ktx2). Pure CPU, software evidence only.
// Corpus files are built byte by byte by the helper below. The expected metadata and digests are
// frozen constants, generated once with the parked independent Python reference (ktx2_ref.py, kept
// out of this tree), which shares no code with the C++ reader. The valid corpus is built so that
// libktx, which parses the container inside the reader, accepts every case; the last test case
// documents where libktx is stricter than the contract and which status each narrowing gets.
#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "ktx2.h"

using namespace lumora::ktx2;

namespace {

constexpr std::uint8_t kIdent[12] = {0xab, 'K', 'T', 'X', ' ', '2', '0', 0xbb, 0x0d, 0x0a, 0x1a, 0x0a};

std::uint64_t align_up(std::uint64_t n, std::uint64_t a) { return (n + a - 1) / a * a; }
std::uint64_t lcm_u64(std::uint64_t a, std::uint64_t b) {
  std::uint64_t x = a, y = b;
  while (y != 0) {
    std::uint64_t t = x % y;
    x = y;
    y = t;
  }
  return a / x * b;
}

void put32(std::vector<std::uint8_t>& v, std::size_t off, std::uint32_t x) {
  for (int i = 0; i < 4; ++i) v[off + i] = static_cast<std::uint8_t>(x >> (8 * i));
}
void put64(std::vector<std::uint8_t>& v, std::size_t off, std::uint64_t x) {
  for (int i = 0; i < 8; ++i) v[off + i] = static_cast<std::uint8_t>(x >> (8 * i));
}
std::uint32_t get32(const std::vector<std::uint8_t>& v, std::size_t off) {
  std::uint32_t x = 0;
  for (int i = 3; i >= 0; --i) x = (x << 8) | v[off + i];
  return x;
}
std::uint64_t get64(const std::vector<std::uint8_t>& v, std::size_t off) {
  std::uint64_t x = 0;
  for (int i = 7; i >= 0; --i) x = (x << 8) | v[off + i];
  return x;
}

struct Kv {
  std::string key;
  std::vector<std::uint8_t> value;
};

struct CaseDef {
  const char* name;
  std::uint32_t scheme, w, h, d, layers, faces, levels;
  std::uint32_t vk, ts, ver, cm, cp, tf, fl;
  std::uint32_t bw, bh, bd, bpb, samples;
  std::vector<Kv> kv;
  std::uint32_t sgd;
};

// Mirrors CASES in the parked reference builder, in the same order.
const CaseDef kCases[] = {
    {"min2d", 0, 4, 4, 0, 0, 1, 1, 37, 1, 2, 2, 1, 1, 0, 1, 1, 1, 4, 4, {}, 0},
    {"mipchain", 0, 16, 16, 0, 0, 1, 5, 37, 1, 2, 2, 1, 1, 0, 1, 1, 1, 4, 4,
     {{"KTXorientation", {0x53, 0x3d, 0x72}}}, 0},
    {"oned", 0, 32, 0, 0, 0, 1, 2, 30, 2, 2, 2, 1, 1, 0, 1, 1, 1, 8, 4, {}, 0},
    {"threed", 0, 8, 8, 8, 0, 1, 2, 37, 1, 2, 2, 1, 1, 0, 1, 1, 1, 4, 4, {}, 0},
    {"array", 0, 8, 8, 0, 4, 1, 2, 37, 1, 2, 2, 1, 1, 0, 1, 1, 1, 4, 4, {}, 0},
    {"cube", 0, 16, 16, 0, 0, 6, 2, 37, 1, 2, 2, 1, 1, 0, 1, 1, 1, 4, 4, {}, 0},
    {"cubearray", 0, 16, 16, 0, 2, 6, 1, 37, 1, 2, 2, 1, 1, 0, 1, 1, 1, 4, 4, {}, 0},
    {"bc", 0, 12, 12, 0, 0, 1, 2, 131, 1, 2, 163, 1, 1, 0, 4, 4, 1, 8, 2, {}, 0},
    {"basis", 1, 64, 64, 0, 0, 6, 1, 0, 1, 2, 163, 1, 2, 0, 4, 4, 1, 8, 1, {}, 16},
    {"zstd", 2, 16, 16, 0, 0, 1, 3, 37, 1, 2, 2, 1, 1, 0, 1, 1, 1, 4, 4,
     {{"KTXwriter", {0x6b, 0x74, 0x78, 0x32, 0x5f, 0x72, 0x65, 0x66, 0x20, 0x73, 0x65, 0x6c, 0x66,
                      0x2d, 0x74, 0x65, 0x73, 0x74}}},
     0},
    {"zlib3d", 3, 8, 8, 8, 0, 1, 2, 37, 1, 2, 2, 1, 1, 0, 1, 1, 1, 4, 4, {}, 0},
    {"kvspread", 0, 8, 8, 0, 0, 1, 1, 37, 1, 2, 2, 1, 1, 0, 1, 1, 1, 4, 4,
     {{"a", {}}, {"KTXorientation", {0x53, 0x3d, 0x72}},
      {"odd", {0x01, 0x02, 0x03}}},
     0},
    {"levelcount0", 0, 4, 4, 0, 0, 1, 0, 37, 1, 2, 2, 1, 1, 0, 1, 1, 1, 4, 4, {}, 0},
};

std::uint64_t image_size(const CaseDef& c, std::uint32_t i) {
  const std::uint64_t lw = std::max(1u, c.w >> i), lh = std::max(1u, (c.h ? c.h : 1) >> i),
                      ld = std::max(1u, (c.d ? c.d : 1) >> i);
  return ((lw + c.bw - 1) / c.bw) * ((lh + c.bh - 1) / c.bh) * ((ld + c.bd - 1) / c.bd) * c.bpb;
}

std::uint64_t level_length(const CaseDef& c, std::uint32_t i) {
  if (c.scheme == 0) return image_size(c, i) * (c.layers ? c.layers : 1) * c.faces;
  return image_size(c, i) / 2 + 7;
}

std::uint64_t uncompressed_length(const CaseDef& c, std::uint32_t i) {
  if (c.scheme == 0) return level_length(c, i);
  if (c.scheme == 1) return 0;
  return (level_length(c, i) * 3 + 11) * (c.layers ? c.layers : 1) * c.faces;
}

// Byte-identical to builder A in the parked reference. kvd_gap inserts that many bytes of padding
// between the descriptor and the key/value data (the valid corpus uses 0).
std::vector<std::uint8_t> build(const CaseDef& c, std::uint32_t kvd_gap = 0) {
  const std::uint32_t n = c.levels == 0 ? 1 : c.levels;
  std::vector<std::uint8_t> dfd;
  const std::uint32_t block = 24 + 16 * c.samples;
  dfd.resize(4 + block);
  put32(dfd, 0, 4 + block);
  put32(dfd, 4, 0);
  put32(dfd, 8, (block << 16) | c.ver);
  dfd[12] = static_cast<std::uint8_t>(c.cm);
  dfd[13] = static_cast<std::uint8_t>(c.cp);
  dfd[14] = static_cast<std::uint8_t>(c.tf);
  dfd[15] = static_cast<std::uint8_t>(c.fl);
  dfd[16] = static_cast<std::uint8_t>(c.bw - 1);
  dfd[17] = static_cast<std::uint8_t>(c.bh - 1);
  dfd[18] = static_cast<std::uint8_t>(c.bd - 1);
  dfd[20] = static_cast<std::uint8_t>(c.bpb);
  if (c.samples == 4 && c.bpb % 4 == 0) {
    // libktx interprets the samples of an uncompressed model, so they must be a sane channel
    // layout: bpb/4 channels of equal width, red, green, blue, alpha order.
    const std::uint32_t bits = c.bpb * 8 / 4;
    for (std::uint32_t s = 0; s < 4; ++s) {
      const std::size_t at = 28 + 16 * s;
      dfd[at] = static_cast<std::uint8_t>((s * bits) & 0xff);
      dfd[at + 1] = static_cast<std::uint8_t>((s * bits) >> 8);
      dfd[at + 2] = static_cast<std::uint8_t>(bits - 1);
      dfd[at + 3] = static_cast<std::uint8_t>(s < 3 ? s : 15);
      // sample positions, lower and upper stay zero
    }
  } else {
    for (std::uint32_t i = 0; i < 16 * c.samples; ++i) dfd[28 + i] = 0xaa;
  }
  std::vector<std::uint8_t> kvd;
  for (const Kv& kv : c.kv) {
    std::vector<std::uint8_t> body(kv.key.begin(), kv.key.end());
    body.push_back(0);
    body.insert(body.end(), kv.value.begin(), kv.value.end());
    const std::size_t at = kvd.size();
    kvd.resize(align_up(at + 4 + body.size(), 4), 0);
    put32(kvd, at, static_cast<std::uint32_t>(body.size()));
    std::memcpy(kvd.data() + at + 4, body.data(), body.size());
  }
  std::vector<std::uint8_t> sgd(c.sgd);
  for (std::uint32_t i = 0; i < c.sgd; ++i) sgd[i] = static_cast<std::uint8_t>((i * 17 + 5) & 0xff);
  const std::uint64_t level_align = c.scheme == 0 ? lcm_u64(c.bpb, 4) : 1;
  std::uint64_t off = align_up(80 + 24ull * n, 4);
  const std::uint64_t dfd_off = off;
  off = align_up(off + dfd.size(), 4);
  if (!kvd.empty() && kvd_gap != 0) off = align_up(off + kvd_gap, 4);
  const std::uint64_t kvd_off = kvd.empty() ? 0 : off;
  if (!kvd.empty()) off = align_up(off + kvd.size(), 4);
  std::uint64_t sgd_off = 0;
  if (!sgd.empty()) {
    off = align_up(off, 8);
    sgd_off = off;
    off += sgd.size();
  }
  std::vector<std::uint64_t> ent_off(n), ent_len(n), ent_ulen(n);
  for (std::uint32_t i = n; i-- > 0;) {
    off = align_up(off, level_align);
    ent_off[i] = off;
    ent_len[i] = level_length(c, i);
    ent_ulen[i] = uncompressed_length(c, i);
    off += ent_len[i];
  }
  std::vector<std::uint8_t> out(off, 0);
  std::memcpy(out.data(), kIdent, 12);
  put32(out, 12, c.vk);
  put32(out, 16, c.ts);
  put32(out, 20, c.w);
  put32(out, 24, c.h);
  put32(out, 28, c.d);
  put32(out, 32, c.layers);
  put32(out, 36, c.faces);
  put32(out, 40, c.levels);
  put32(out, 44, c.scheme);
  put32(out, 48, static_cast<std::uint32_t>(dfd_off));
  put32(out, 52, static_cast<std::uint32_t>(dfd.size()));
  put32(out, 56, static_cast<std::uint32_t>(kvd_off));
  put32(out, 60, static_cast<std::uint32_t>(kvd.size()));
  put64(out, 64, sgd_off);
  put64(out, 72, sgd.size());
  for (std::uint32_t i = 0; i < n; ++i) {
    put64(out, 80 + 24ull * i, ent_off[i]);
    put64(out, 80 + 24ull * i + 8, ent_len[i]);
    put64(out, 80 + 24ull * i + 16, ent_ulen[i]);
  }
  std::memcpy(out.data() + dfd_off, dfd.data(), dfd.size());
  if (!kvd.empty()) std::memcpy(out.data() + kvd_off, kvd.data(), kvd.size());
  if (!sgd.empty()) std::memcpy(out.data() + sgd_off, sgd.data(), sgd.size());
  for (std::uint32_t i = 0; i < n; ++i) {
    for (std::uint64_t j = 0; j < ent_len[i]; ++j) {
      out[ent_off[i] + j] = static_cast<std::uint8_t>((i * 31 + j) & 0xff);
    }
  }
  return out;
}

struct GoldenLevel {
  std::uint32_t w, h, d;
  std::uint64_t off, len, ulen;
};
struct GoldenKv {
  const char* key;
  std::vector<std::uint8_t> value;
};
struct GoldenCase {
  const char* name;
  Scheme scheme;
  std::uint32_t vk, ts, pw, ph, pd, layers, faces;
  Descriptor desc;
  std::vector<GoldenLevel> levels;
  std::vector<GoldenKv> kv;
  std::uint64_t sgd_off, sgd_len;
  std::uint32_t file_size;
  std::uint64_t digest;
};

// Generated by tools/ktx2_ref.py --emit-goldens. Do not edit by hand.
static const GoldenCase kGoldens[] = {
  {"min2d", Scheme::None, 37, 1, 4, 4, 1, 1, 1,
   {2, 2, 1, 1, 0, 1, 1, 1, 4, 4},
   {{4, 4, 1, 196, 64, 64}},
   {},
   0, 0, 260, 0xf5d078f2d81b6975ull},
  {"mipchain", Scheme::None, 37, 1, 16, 16, 1, 1, 1,
   {2, 2, 1, 1, 0, 1, 1, 1, 4, 4},
   {{16, 16, 1, 656, 1024, 1024}, {8, 8, 1, 400, 256, 256}, {4, 4, 1, 336, 64, 64}, {2, 2, 1, 320, 16, 16}, {1, 1, 1, 316, 4, 4}},
   {{"KTXorientation", {0x53, 0x3d, 0x72}}},
   0, 0, 1680, 0xe3c07ba84dd9714cull},
  {"oned", Scheme::None, 30, 2, 32, 1, 1, 1, 1,
   {2, 2, 1, 1, 0, 1, 1, 1, 8, 4},
   {{32, 1, 1, 352, 256, 256}, {16, 1, 1, 224, 128, 128}},
   {},
   0, 0, 608, 0xa699fde3aa3e1e71ull},
  {"threed", Scheme::None, 37, 1, 8, 8, 8, 1, 1,
   {2, 2, 1, 1, 0, 1, 1, 1, 4, 4},
   {{8, 8, 8, 476, 2048, 2048}, {4, 4, 4, 220, 256, 256}},
   {},
   0, 0, 2524, 0xd8e65e276632ba91ull},
  {"array", Scheme::None, 37, 1, 8, 8, 1, 4, 1,
   {2, 2, 1, 1, 0, 1, 1, 1, 4, 4},
   {{8, 8, 1, 476, 1024, 1024}, {4, 4, 1, 220, 256, 256}},
   {},
   0, 0, 1500, 0xf8948df2bff7270dull},
  {"cube", Scheme::None, 37, 1, 16, 16, 1, 1, 6,
   {2, 2, 1, 1, 0, 1, 1, 1, 4, 4},
   {{16, 16, 1, 1756, 6144, 6144}, {8, 8, 1, 220, 1536, 1536}},
   {},
   0, 0, 7900, 0x9a0454fea923f4d2ull},
  {"cubearray", Scheme::None, 37, 1, 16, 16, 1, 2, 6,
   {2, 2, 1, 1, 0, 1, 1, 1, 4, 4},
   {{16, 16, 1, 196, 12288, 12288}},
   {},
   0, 0, 12484, 0x38e42630a2544361ull},
  {"bc", Scheme::None, 131, 1, 12, 12, 1, 1, 1,
   {2, 163, 1, 1, 0, 4, 4, 1, 8, 2},
   {{12, 12, 1, 224, 72, 72}, {6, 6, 1, 192, 32, 32}},
   {},
   0, 0, 296, 0x189308ae89cc4eeeull},
  {"basis", Scheme::BasisLz, 0, 1, 64, 64, 1, 1, 6,
   {2, 163, 1, 2, 0, 4, 4, 1, 8, 1},
   {{64, 64, 1, 168, 1031, 0}},
   {},
   152, 16, 1199, 0xdd15aae2c5211e82ull},
  {"zstd", Scheme::Zstandard, 37, 1, 16, 16, 1, 1, 1,
   {2, 2, 1, 1, 0, 1, 1, 1, 4, 4},
   {{16, 16, 1, 450, 519, 1568}, {8, 8, 1, 315, 135, 416}, {4, 4, 1, 276, 39, 128}},
   {{"KTXwriter", {0x6b, 0x74, 0x78, 0x32, 0x5f, 0x72, 0x65, 0x66, 0x20, 0x73, 0x65, 0x6c, 0x66, 0x2d, 0x74, 0x65, 0x73, 0x74}}},
   0, 0, 969, 0xf2d46a5183573c67ull},
  {"zlib3d", Scheme::Zlib, 37, 1, 8, 8, 8, 1, 1,
   {2, 2, 1, 1, 0, 1, 1, 1, 4, 4},
   {{8, 8, 8, 355, 1031, 3104}, {4, 4, 4, 220, 135, 416}},
   {},
   0, 0, 1386, 0x9e2d3f17cd027402ull},
  {"kvspread", Scheme::None, 37, 1, 8, 8, 1, 1, 1,
   {2, 2, 1, 1, 0, 1, 1, 1, 4, 4},
   {{8, 8, 1, 240, 256, 256}},
   {{"a", {}}, {"KTXorientation", {0x53, 0x3d, 0x72}}, {"odd", {0x01, 0x02, 0x03}}},
   0, 0, 496, 0x14162d07635c85a5ull},
  {"levelcount0", Scheme::None, 37, 1, 4, 4, 1, 1, 1,
   {2, 2, 1, 1, 0, 1, 1, 1, 4, 4},
   {{4, 4, 1, 196, 64, 64}},
   {},
   0, 0, 260, 0xf5d078f2d81b6975ull},
};

const CaseDef* case_def(const char* name) {
  for (const CaseDef& c : kCases) {
    if (std::string(c.name) == name) return &c;
  }
  return nullptr;
}

const GoldenCase* golden(const char* name) {
  for (const GoldenCase& g : kGoldens) {
    if (std::string(g.name) == name) return &g;
  }
  return nullptr;
}

// Parses and, on a failure status, checks the failure atomicity rule: an empty container, no views.
ParseResult parse_expect(const std::vector<std::uint8_t>& bytes, Status want) {
  ParseResult r = parse(bytes.data(), bytes.size());
  REQUIRE(r.status == want);
  if (want != Status::Ok) {
    const Container& c = r.container;
    CHECK(c.bytes == nullptr);
    CHECK(c.size == 0);
    CHECK(c.vk_format == 0);
    CHECK(c.levels.empty());
    CHECK(c.key_values.empty());
    CHECK(c.sgd_length == 0);
    CHECK(c.level_bytes(0).empty());
    std::span<const std::uint8_t> view{reinterpret_cast<const std::uint8_t*>(0x1), 1};
    CHECK(c.image_bytes(0, 0, 0, view) == Status::BadLevelIndex);
    CHECK(view.empty());
  }
  return r;
}

}  // namespace

TEST_CASE("valid corpus matches the independent python goldens", "[ktx2]") {
  for (const GoldenCase& g : kGoldens) {
    const CaseDef* def = case_def(g.name);
    INFO("case: " << g.name);
    REQUIRE(def != nullptr);
    const std::vector<std::uint8_t> bytes = build(*def);
    REQUIRE(bytes.size() == g.file_size);
    ParseResult r = parse_expect(bytes, Status::Ok);
    const Container& c = r.container;
    CHECK(c.bytes == bytes.data());
    CHECK(c.size == bytes.size());
    CHECK(c.vk_format == g.vk);
    CHECK(c.type_size == g.ts);
    CHECK(c.pixel_width == g.pw);
    CHECK(c.pixel_height == g.ph);
    CHECK(c.pixel_depth == g.pd);
    CHECK(c.layer_count == g.layers);
    CHECK(c.face_count == g.faces);
    CHECK(c.scheme == g.scheme);
    CHECK(c.descriptor.version == g.desc.version);
    CHECK(c.descriptor.color_model == g.desc.color_model);
    CHECK(c.descriptor.color_primaries == g.desc.color_primaries);
    CHECK(c.descriptor.transfer_function == g.desc.transfer_function);
    CHECK(c.descriptor.flags == g.desc.flags);
    CHECK(c.descriptor.block_width == g.desc.block_width);
    CHECK(c.descriptor.block_height == g.desc.block_height);
    CHECK(c.descriptor.block_depth == g.desc.block_depth);
    CHECK(c.descriptor.bytes_per_block == g.desc.bytes_per_block);
    CHECK(c.descriptor.sample_count == g.desc.sample_count);
    REQUIRE(c.levels.size() == g.levels.size());
    for (std::size_t i = 0; i < g.levels.size(); ++i) {
      CHECK(c.levels[i].width == g.levels[i].w);
      CHECK(c.levels[i].height == g.levels[i].h);
      CHECK(c.levels[i].depth == g.levels[i].d);
      CHECK(c.levels[i].offset == g.levels[i].off);
      CHECK(c.levels[i].length == g.levels[i].len);
      CHECK(c.levels[i].uncompressed_length == g.levels[i].ulen);
      if (i != 0) CHECK(c.levels[i].offset < c.levels[i - 1].offset);  // base level last in the file
    }
    REQUIRE(c.key_values.size() == g.kv.size());
    for (std::size_t i = 0; i < g.kv.size(); ++i) {
      CHECK(c.key_values[i].key == g.kv[i].key);
      CHECK(c.key_values[i].value == g.kv[i].value);
    }
    CHECK(c.sgd_offset == g.sgd_off);
    CHECK(c.sgd_length == g.sgd_len);
    CHECK(digest_container(c) == g.digest);
    CHECK(std::string(status_text(r.status)) == "ok");
  }
}

TEST_CASE("level_bytes returns exact payload views", "[ktx2]") {
  for (const GoldenCase& g : kGoldens) {
    INFO("case: " << g.name);
    const std::vector<std::uint8_t> bytes = build(*case_def(g.name));
    ParseResult r = parse_expect(bytes, Status::Ok);
    for (std::uint32_t i = 0; i < r.container.levels.size(); ++i) {
      const std::span<const std::uint8_t> view = r.container.level_bytes(i);
      REQUIRE(view.size() == g.levels[i].len);
      CHECK(view.data() == bytes.data() + g.levels[i].off);
      for (std::size_t j = 0; j < view.size(); ++j) {
        CHECK(view[j] == static_cast<std::uint8_t>((i * 31 + j) & 0xff));
      }
    }
    CHECK(r.container.level_bytes(static_cast<std::uint32_t>(r.container.levels.size())).empty());
    CHECK(r.container.level_bytes(0xffffffffu).empty());
  }
}

TEST_CASE("image_bytes slices uncompressed levels layer-major face-minor", "[ktx2]") {
  for (const GoldenCase& g : kGoldens) {
    const CaseDef* def = case_def(g.name);
    INFO("case: " << g.name);
    const std::vector<std::uint8_t> bytes = build(*def);
    ParseResult r = parse_expect(bytes, Status::Ok);
    const Container& c = r.container;
    for (std::uint32_t level = 0; level < c.levels.size(); ++level) {
      for (std::uint32_t layer : {0u, c.layer_count - 1, c.layer_count}) {
        for (std::uint32_t face : {0u, c.face_count - 1, c.face_count}) {
          std::span<const std::uint8_t> view;
          const Status s = c.image_bytes(level, layer, face, view);
          if (layer >= c.layer_count || face >= c.face_count) {
            CHECK(s == Status::BadLevelIndex);  // range first, even when supercompressed
            CHECK(view.empty());
            continue;
          }
          if (c.scheme != Scheme::None) {
            CHECK(s == Status::Unsupported);
            CHECK(view.empty());
            continue;
          }
          REQUIRE(s == Status::Ok);
          const Level& l = c.levels[level];
          const std::uint64_t bx = (l.width + def->bw - 1) / def->bw;
          const std::uint64_t by = (l.height + def->bh - 1) / def->bh;
          const std::uint64_t bz = (l.depth + def->bd - 1) / def->bd;
          const std::uint64_t image = bx * by * bz * def->bpb;
          const std::uint64_t index = static_cast<std::uint64_t>(layer) * def->faces + face;
          CHECK(view.size() == image);
          CHECK(view.data() == bytes.data() + l.offset + index * image);
          for (std::size_t j = 0; j < view.size(); ++j) {
            CHECK(view[j] == static_cast<std::uint8_t>((level * 31 + index * image + j) & 0xff));
          }
        }
      }
    }
    std::span<const std::uint8_t> view;
    CHECK(c.image_bytes(static_cast<std::uint32_t>(c.levels.size()), 0, 0, view) ==
          Status::BadLevelIndex);
  }
}

TEST_CASE("status_text is exact fixed text", "[ktx2]") {
  CHECK(std::string(status_text(Status::Ok)) == "ok");
  CHECK(std::string(status_text(Status::TooSmall)) == "too small");
  CHECK(std::string(status_text(Status::BadMagic)) == "bad magic");
  CHECK(std::string(status_text(Status::BadHeader)) == "bad header");
  CHECK(std::string(status_text(Status::BadIndex)) == "bad index");
  CHECK(std::string(status_text(Status::BadLevelIndex)) == "bad level index");
  CHECK(std::string(status_text(Status::BadDfd)) == "bad dfd");
  CHECK(std::string(status_text(Status::BadKvd)) == "bad kvd");
  CHECK(std::string(status_text(Status::LimitExceeded)) == "limit exceeded");
  CHECK(std::string(status_text(Status::Unsupported)) == "unsupported");
}

TEST_CASE("too small", "[ktx2]") {
  parse_expect({}, Status::TooSmall);
  const std::vector<std::uint8_t> bytes = build(*case_def("min2d"));
  for (std::size_t n : {1u, 11u, 12u, 79u}) {
    parse_expect(std::vector<std::uint8_t>(bytes.begin(), bytes.begin() + n), Status::TooSmall);
  }
  const std::vector<std::uint8_t> mip = build(*case_def("mipchain"));  // 5 levels: index ends at 200
  parse_expect(std::vector<std::uint8_t>(mip.begin(), mip.begin() + 199), Status::TooSmall);
}

TEST_CASE("bad magic", "[ktx2]") {
  const std::vector<std::uint8_t> bytes = build(*case_def("min2d"));
  for (std::size_t i = 0; i < 12; ++i) {
    std::vector<std::uint8_t> m = bytes;
    m[i] ^= 0x01;
    parse_expect(m, Status::BadMagic);
  }
  std::vector<std::uint8_t> garbage(200, 0xff);  // sane level count, bad identifier
  put32(garbage, 40, 1);
  parse_expect(garbage, Status::BadMagic);
}

TEST_CASE("check order: the first failure decides the status", "[ktx2]") {
  const std::vector<std::uint8_t> bytes = build(*case_def("min2d"));
  {
    std::vector<std::uint8_t> m = bytes;  // bad magic and bad header: magic wins
    m[0] ^= 1;
    put32(m, 20, 0);
    parse_expect(m, Status::BadMagic);
  }
  {
    std::vector<std::uint8_t> m(bytes.begin(), bytes.begin() + 79);  // too small beats bad magic
    m[0] ^= 1;
    parse_expect(m, Status::TooSmall);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // limits beat header fields
    put32(m, 20, 0);
    Limits lim;
    lim.max_file_bytes = m.size() - 1;
    ParseResult r = parse(m.data(), m.size(), lim);
    CHECK(r.status == Status::LimitExceeded);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // unsupported scheme beats section placement
    put32(m, 44, 4);
    put32(m, 48, get32(m, 48) + 2);
    parse_expect(m, Status::Unsupported);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // bad index beats bad dfd
    m[124] = 0;  // descriptor bytes_per_block 0
    put32(m, 48, get32(m, 48) + 2);
    parse_expect(m, Status::BadIndex);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // bad dfd beats bad level index
    m[124] = 0;
    put64(m, 88, 0);
    parse_expect(m, Status::BadDfd);
  }
}

TEST_CASE("bad header fields", "[ktx2]") {
  const std::vector<std::uint8_t> bytes = build(*case_def("min2d"));
  {
    std::vector<std::uint8_t> m = bytes;
    put32(m, 20, 0);  // zero width
    parse_expect(m, Status::BadHeader);
  }
  for (std::uint32_t faces : {0u, 2u, 5u, 7u}) {
    std::vector<std::uint8_t> m = bytes;
    put32(m, 36, faces);
    parse_expect(m, Status::BadHeader);
  }
  {
    std::vector<std::uint8_t> m = build(*case_def("cube"));
    put32(m, 24, 8);  // cubemap with unequal sides
    parse_expect(m, Status::BadHeader);
  }
  {
    std::vector<std::uint8_t> m = build(*case_def("cube"));
    put32(m, 28, 2);  // cubemap with a depth
    parse_expect(m, Status::BadHeader);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // level count above the mip pyramid (4x4 allows 3)
    put32(m, 40, 4);
    parse_expect(m, Status::BadHeader);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // exactly the pyramid is fine (needs valid extra entries)
    put32(m, 40, 0);  // levelCount 0 reads as 1: covered by the levelcount0 corpus case
    parse_expect(m, Status::Ok);
  }
}

TEST_CASE("limits at the boundary and one past", "[ktx2]") {
  const std::vector<std::uint8_t> min2d = build(*case_def("min2d"));
  const std::vector<std::uint8_t> mip = build(*case_def("mipchain"));
  const std::vector<std::uint8_t> arr = build(*case_def("array"));
  const std::vector<std::uint8_t> kvs = build(*case_def("kvspread"));
  Limits lim;
  lim.max_file_bytes = min2d.size();
  CHECK(parse(min2d.data(), min2d.size(), lim).status == Status::Ok);
  lim.max_file_bytes = min2d.size() - 1;
  CHECK(parse(min2d.data(), min2d.size(), lim).status == Status::LimitExceeded);
  lim = Limits{};
  lim.max_levels = 5;
  CHECK(parse(mip.data(), mip.size(), lim).status == Status::Ok);
  lim.max_levels = 4;
  CHECK(parse(mip.data(), mip.size(), lim).status == Status::LimitExceeded);
  lim = Limits{};
  lim.max_layers = 4;
  CHECK(parse(arr.data(), arr.size(), lim).status == Status::Ok);
  lim.max_layers = 3;
  CHECK(parse(arr.data(), arr.size(), lim).status == Status::LimitExceeded);
  lim = Limits{};
  const std::uint32_t dfd_len = get32(min2d, 52);
  lim.max_dfd_bytes = dfd_len;  // exactly the descriptor size
  CHECK(parse(min2d.data(), min2d.size(), lim).status == Status::Ok);
  lim.max_dfd_bytes = dfd_len - 1;  // one byte less
  CHECK(parse(min2d.data(), min2d.size(), lim).status == Status::LimitExceeded);
  lim = Limits{};
  const std::uint64_t kvd_len = get32(kvs, 60);
  lim.max_kvd_bytes = kvd_len;
  CHECK(parse(kvs.data(), kvs.size(), lim).status == Status::Ok);
  lim.max_kvd_bytes = kvd_len - 1;
  CHECK(parse(kvs.data(), kvs.size(), lim).status == Status::LimitExceeded);
  lim = Limits{};
  lim.max_kvd_entries = 3;
  CHECK(parse(kvs.data(), kvs.size(), lim).status == Status::Ok);
  lim.max_kvd_entries = 2;
  CHECK(parse(kvs.data(), kvs.size(), lim).status == Status::LimitExceeded);
  lim = Limits{};
  lim.max_key_bytes = 14;  // "KTXorientation"
  CHECK(parse(kvs.data(), kvs.size(), lim).status == Status::Ok);
  lim.max_key_bytes = 13;
  CHECK(parse(kvs.data(), kvs.size(), lim).status == Status::LimitExceeded);
}

TEST_CASE("unsupported: outside the subset, never a guess", "[ktx2]") {
  const std::vector<std::uint8_t> bytes = build(*case_def("min2d"));
  for (std::uint32_t scheme : {4u, 100u, 0xffff0001u}) {
    std::vector<std::uint8_t> m = bytes;
    put32(m, 44, scheme);
    parse_expect(m, Status::Unsupported);
  }
  for (std::uint32_t scheme : {0u, 2u, 3u}) {  // global data for a scheme that has none
    std::vector<std::uint8_t> m = bytes;
    put32(m, 44, scheme);
    put64(m, 72, 16);
    parse_expect(m, Status::Unsupported);
  }
  const std::uint32_t dfd_off = get32(bytes, 48);
  {
    std::vector<std::uint8_t> m = bytes;  // vendor id other than 0
    put32(m, dfd_off + 4, 1);
    parse_expect(m, Status::Unsupported);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // descriptor type other than 0
    put32(m, dfd_off + 4, 1u << 16);
    parse_expect(m, Status::Unsupported);
  }
}

TEST_CASE("bad index: alignment, zero-length offsets, bounds, overlap", "[ktx2]") {
  const std::vector<std::uint8_t> bytes = build(*case_def("min2d"));
  const std::vector<std::uint8_t> mip = build(*case_def("mipchain"));
  {
    std::vector<std::uint8_t> m = bytes;
    put32(m, 48, get32(m, 48) + 2);  // descriptor offset misaligned
    parse_expect(m, Status::BadIndex);
  }
  {
    std::vector<std::uint8_t> m = mip;
    put32(m, 56, get32(m, 56) + 2);  // key/value offset misaligned
    parse_expect(m, Status::BadIndex);
  }
  {
    std::vector<std::uint8_t> m = build(*case_def("basis"));
    put64(m, 64, 156);  // global data offset not 8-byte aligned
    parse_expect(m, Status::BadIndex);
  }
  {
    std::vector<std::uint8_t> m = mip;
    put32(m, 60, 0);  // zero length with a non-zero offset
    parse_expect(m, Status::BadIndex);
  }
  {
    std::vector<std::uint8_t> m = bytes;
    put32(m, 48, static_cast<std::uint32_t>(m.size()));  // section outside the buffer
    parse_expect(m, Status::BadIndex);
  }
  {
    std::vector<std::uint8_t> m = bytes;
    put32(m, 52, static_cast<std::uint32_t>(m.size()));  // section runs past the buffer
    parse_expect(m, Status::BadIndex);
  }
  {
    std::vector<std::uint8_t> m = mip;
    put32(m, 56, get32(m, 48));  // key/value overlaps the descriptor
    parse_expect(m, Status::BadIndex);
  }
  {
    std::vector<std::uint8_t> m = bytes;
    put32(m, 48, 40);  // section overlaps the header
    parse_expect(m, Status::BadIndex);
  }
  {
    std::vector<std::uint8_t> m = bytes;
    put32(m, 48, 84);  // section overlaps the level index
    parse_expect(m, Status::BadIndex);
  }
}

TEST_CASE("bad dfd", "[ktx2]") {
  const std::vector<std::uint8_t> bytes = build(*case_def("min2d"));
  const std::uint32_t dfd_off = get32(bytes, 48);
  {
    std::vector<std::uint8_t> m = bytes;  // the descriptor is required: no absent form
    put32(m, 48, 0);
    put32(m, 52, 0);
    parse_expect(m, Status::BadDfd);
  }
  {
    std::vector<std::uint8_t> m = bytes;
    put32(m, 52, 2);  // truncated before the total size
    parse_expect(m, Status::BadDfd);
  }
  for (std::uint32_t total : {24u, 32u}) {  // total size unequal to dfdByteLength
    std::vector<std::uint8_t> m = bytes;
    put32(m, dfd_off, total);
    parse_expect(m, Status::BadDfd);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // block size outside the section
    put32(m, dfd_off + 8, 4096u << 16 | 2);
    parse_expect(m, Status::BadDfd);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // block size too small for the fixed fields
    put32(m, dfd_off + 8, 16u << 16 | 2);
    parse_expect(m, Status::BadDfd);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // no bytes per block
    m[dfd_off + 20] = 0;
    parse_expect(m, Status::BadDfd);
  }
}

TEST_CASE("bad kvd: framing of key/value entries", "[ktx2]") {
  const std::vector<std::uint8_t> bytes = build(*case_def("kvspread"));
  const std::uint32_t kvd_off = get32(bytes, 56);
  {
    std::vector<std::uint8_t> m = bytes;
    put32(m, kvd_off, 0);  // length below 2
    parse_expect(m, Status::BadKvd);
  }
  {
    std::vector<std::uint8_t> m = bytes;
    put32(m, kvd_off, 1);
    parse_expect(m, Status::BadKvd);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // empty key
    put32(m, kvd_off, 4);
    m[kvd_off + 4] = 0;
    m[kvd_off + 5] = 'x';
    m[kvd_off + 6] = 'x';
    m[kvd_off + 7] = 'x';
    parse_expect(m, Status::BadKvd);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // key not terminated inside the entry
    put32(m, kvd_off, 4);
    m[kvd_off + 4] = 'k';
    m[kvd_off + 5] = 'k';
    m[kvd_off + 6] = 'k';
    m[kvd_off + 7] = 'k';
    parse_expect(m, Status::BadKvd);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // entry runs past the section
    put32(m, kvd_off, 0x100);
    parse_expect(m, Status::BadKvd);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // section does not end on an entry boundary
    put32(m, 60, get32(m, 60) + 2);
    parse_expect(m, Status::BadKvd);
  }
  {  // a non-multiple-of-4 length is valid when padding follows: the "odd" entry is 7 + 1 padding
    ParseResult r = parse_expect(bytes, Status::Ok);
    REQUIRE(r.container.key_values.size() == 3);
    CHECK(r.container.key_values[2].key == "odd");
    CHECK(r.container.key_values[2].value == std::vector<std::uint8_t>({1, 2, 3}));
  }
}

TEST_CASE("bad level index", "[ktx2]") {
  const std::vector<std::uint8_t> bytes = build(*case_def("min2d"));
  const std::vector<std::uint8_t> mip = build(*case_def("mipchain"));
  {
    std::vector<std::uint8_t> m = bytes;  // offset misaligned for lcm(bytes_per_block, 4)
    put64(m, 80, 135);
    parse_expect(m, Status::BadLevelIndex);
  }
  {
    std::vector<std::uint8_t> m = build(*case_def("bc"));  // 8-byte blocks: stricter alignment
    put64(m, 80, 228);
    parse_expect(m, Status::BadLevelIndex);
  }
  {
    std::vector<std::uint8_t> m = bytes;
    put64(m, 88, 0);  // empty level
    parse_expect(m, Status::BadLevelIndex);
  }
  {
    std::vector<std::uint8_t> m = bytes;
    put64(m, 80, m.size());  // range outside the buffer
    parse_expect(m, Status::BadLevelIndex);
  }
  {
    std::vector<std::uint8_t> m = mip;  // ascending offsets: swap entries 0 and 1
    std::uint8_t tmp[24];
    std::memcpy(tmp, m.data() + 80, 24);
    std::memcpy(m.data() + 80, m.data() + 104, 24);
    std::memcpy(m.data() + 104, tmp, 24);
    parse_expect(m, Status::BadLevelIndex);
  }
  {
    std::vector<std::uint8_t> m = mip;  // overlapping ranges
    put64(m, 104, get64(m, 80) - 128);  // level 1 (256 bytes) now ends past level 0's offset
    parse_expect(m, Status::BadLevelIndex);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // byteLength unequal to uncompressedByteLength (no scheme)
    put64(m, 96, 68);
    parse_expect(m, Status::BadLevelIndex);
  }
  for (std::uint64_t len : {60ull, 68ull}) {  // length unequal to the computed image bytes
    std::vector<std::uint8_t> m = bytes;
    put64(m, 88, len);
    put64(m, 96, len);
    parse_expect(m, Status::BadLevelIndex);
  }
  {
    std::vector<std::uint8_t> m = build(*case_def("basis"));  // BasisLZ must have 0 uncompressed
    put64(m, 96, 16);
    parse_expect(m, Status::BadLevelIndex);
  }
  {  // uncompressed length not a multiple of faces * layers, on a supercompressed cubemap so the
     // divisibility rule is the one that fires
    CaseDef def = *case_def("zstd");
    def.faces = 6;
    std::vector<std::uint8_t> m = build(def);
    put64(m, 96, get64(m, 96) + 1);
    parse_expect(m, Status::BadLevelIndex);
  }
}

TEST_CASE("digest: payload-invariant, metadata-sensitive, deterministic", "[ktx2]") {
  const std::vector<std::uint8_t> bytes = build(*case_def("min2d"));
  const GoldenCase* g = golden("min2d");
  {
    std::vector<std::uint8_t> m = bytes;  // payload bytes are not part of the digest
    const std::uint64_t payload = get64(m, 80);
    m[payload] ^= 0xff;  // inside the level payload
    m[payload + 7] ^= 0xff;
    ParseResult r = parse_expect(m, Status::Ok);
    CHECK(digest_container(r.container) == g->digest);
  }
  {
    std::vector<std::uint8_t> m = bytes;  // any metadata field changes the digest
    put32(m, 16, 9);  // type_size is recorded as it stands, so the file stays valid
    ParseResult r = parse_expect(m, Status::Ok);
    CHECK(digest_container(r.container) != g->digest);
  }
  {
    ParseResult a = parse_expect(bytes, Status::Ok);
    ParseResult b = parse_expect(bytes, Status::Ok);
    CHECK(digest_container(a.container) == digest_container(b.container));
  }
}

TEST_CASE("deterministic random-byte sweep", "[ktx2]") {
  std::uint64_t state = 0x9e3779b97f4a7c15ull;
  const auto next = [&state] {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
  };
  std::vector<std::vector<std::uint8_t>> corpus;
  for (const CaseDef& c : kCases) corpus.push_back(build(c));
  for (int iter = 0; iter < 512; ++iter) {
    std::vector<std::uint8_t> m;
    switch (next() % 3) {
      case 0:  // pure random bytes
        m.resize(next() % 257);
        for (std::uint8_t& b : m) b = static_cast<std::uint8_t>(next());
        break;
      case 1: {  // a valid file with 1 to 8 byte flips
        m = corpus[next() % corpus.size()];
        const int flips = 1 + next() % 8;
        for (int f = 0; f < flips; ++f) m[next() % m.size()] ^= static_cast<std::uint8_t>(next());
        break;
      }
      default: {  // a truncated valid file
        m = corpus[next() % corpus.size()];
        m.resize(next() % (m.size() + 1));
        break;
      }
    }
    const ParseResult a = parse(m.data(), m.size());
    const ParseResult b = parse(m.data(), m.size());
    CHECK(static_cast<std::uint8_t>(a.status) <= static_cast<std::uint8_t>(Status::Unsupported));
    CHECK(a.status == b.status);
    CHECK(digest_container(a.container) == digest_container(b.container));
    if (a.ok()) {  // every exposed view stays inside the caller's buffer
      for (const Level& l : a.container.levels) {
        CHECK(l.offset + l.length <= m.size());
        CHECK(l.length >= 1);
      }
      CHECK(a.container.sgd_offset + a.container.sgd_length <= m.size());
    }
  }
}

TEST_CASE("libktx narrowings: stricter than the contract, mapped to the closest status", "[ktx2]") {
  // Each input below is a container the contract's own checks accept but libktx rejects; every status was
  // verified against the built ktx_read library (KTX-Software v4.4.2) before it was pinned. The first four
  // sections are spec rules the contract never checked; the last two are limits of the library we depend on.
  SECTION("key/value data must immediately follow the descriptor") {
    parse_expect(build(*case_def("kvspread"), 4), Status::BadKvd);
  }
  SECTION("ETC1S and UASTC models describe 4x4x1 blocks") {
    CaseDef def = *case_def("bc");
    def.bw = 2;
    def.bh = 2;
    parse_expect(build(def), Status::BadDfd);
  }
  SECTION("BasisLZ carries the ETC1S model") {
    CaseDef def = *case_def("basis");
    def.cm = 166;
    parse_expect(build(def), Status::BadDfd);
  }
  SECTION("BasisLZ requires an undefined Vulkan format") {
    CaseDef def = *case_def("basis");
    def.vk = 37;
    parse_expect(build(def), Status::BadHeader);
  }
  SECTION("no 3D array textures") {
    CaseDef def = *case_def("zlib3d");
    def.layers = 2;
    parse_expect(build(def), Status::Unsupported);
  }
  SECTION("sRGB transfer on a non-sRGB format that has an sRGB variant") {
    CaseDef def = *case_def("min2d");
    def.tf = 2;  // sRGB transfer on VK_FORMAT_R8G8B8A8_UNORM: legal per the spec, refused by libktx
    parse_expect(build(def), Status::Unsupported);
  }
}

TEST_CASE("libktx refusals of invalid files keep the status that names the defect", "[ktx2]") {
  // libktx answers these with its unsupported codes or with one generic code. The reader must not turn an invalid
  // file into Unsupported: Unsupported is for valid files outside the subset or that libktx cannot read.
  SECTION("descriptor version 0 is a bad descriptor") {
    CaseDef def = *case_def("min2d");
    def.ver = 0;
    parse_expect(build(def), Status::BadDfd);
  }
  SECTION("descriptor blocks that do not tile the section are a bad descriptor") {
    std::vector<std::uint8_t> m = build(*case_def("min2d"));
    const std::uint32_t dfd_off = get32(m, 48);
    put32(m, dfd_off + 8, 24u << 16 | 2);  // first block claims 24 of its 88 bytes
    parse_expect(m, Status::BadDfd);
  }
  SECTION("a vkFormat value that Vulkan does not define stays Unsupported") {
    // It may come from a newer Vulkan, so the file is not shown to be invalid; libktx separates it from a
    // prohibited vkFormat, which is a data error and stays a bad header.
    CaseDef def = *case_def("min2d");
    def.vk = 0x7fff0001u;
    parse_expect(build(def), Status::Unsupported);
    def.tf = 2;  // with an sRGB transfer function as well
    parse_expect(build(def), Status::Unsupported);
  }
  SECTION("an unknown vkFormat on a 3D array texture is Unsupported") {
    CaseDef def = *case_def("zlib3d");
    def.layers = 2;
    def.vk = 0x7fff0001u;
    parse_expect(build(def), Status::Unsupported);
  }
  SECTION("samples that add up to more than the block size are a bad descriptor") {
    std::vector<std::uint8_t> m = build(*case_def("min2d"));  // 4 samples of 8 bits in a 4-byte block
    const std::uint32_t dfd_off = get32(m, 48);
    m[dfd_off + 4 + 24 + 2] = 8;  // first sample: 9 bits instead of 8, total 33 of 32
    parse_expect(m, Status::BadDfd);
  }
  SECTION("samples that fill the block exactly pass") {
    parse_expect(build(*case_def("min2d")), Status::Ok);  // total 32 of 32
  }
  SECTION("samples that add up to less than the block size are not rejected by the descriptor check") {
    std::vector<std::uint8_t> m = build(*case_def("min2d"));
    const std::uint32_t dfd_off = get32(m, 48);
    m[dfd_off + 4 + 24 + 2] = 6;  // first sample: 7 bits instead of 8, total 31 of 32
    const ParseResult r = parse(m.data(), m.size(), Limits{});
    CHECK(r.status != Status::BadDfd);  // what libktx makes of it is attributed as for any libktx result
  }
  SECTION("a sample outside the block is a bad descriptor") {
    std::vector<std::uint8_t> m = build(*case_def("min2d"));
    const std::uint32_t dfd_off = get32(m, 48);
    m[dfd_off + 4 + 24 + 16 * 3] = 31;  // last sample starts at bit 31 and is 8 bits long
    parse_expect(m, Status::BadDfd);
  }
  SECTION("a descriptor with no samples is a bad descriptor") {
    // A 28-byte descriptor (4 + the 24-byte block header) with zero samples. libktx reads past it on this input.
    CaseDef def = *case_def("min2d");
    def.samples = 0;
    const std::vector<std::uint8_t> m = build(def);
    CHECK(get32(m, 52) == 28u);
    parse_expect(m, Status::BadDfd);
  }
  SECTION("sRGB transfer with no samples is a bad descriptor, not the sRGB library limit") {
    CaseDef def = *case_def("min2d");
    def.tf = 2;
    def.samples = 0;
    parse_expect(build(def), Status::BadDfd);
  }
  SECTION("the sRGB library limit still gives Unsupported for a legal sRGB-on-UNORM file") {
    CaseDef def = *case_def("min2d");
    def.tf = 2;
    parse_expect(build(def), Status::Unsupported);
  }
}
