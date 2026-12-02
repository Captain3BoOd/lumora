// KTX 2.0 container reader for untrusted bytes. Contract: ktx2.h. Pure CPU: no file system, no GPU, no
// decompression, no transcoding. Evidence label: software (CPU) only.
//
// Parsing is libktx (KTX-Software 4.4.2, the read-only library target ktx_read): it reads the header, the level
// index, the data format descriptor and the key/value data, and it supplies the descriptor fields, the key/value
// entries, the format and the supercompression scheme. What stays here is our policy: the placement, alignment,
// ordering, limit and key/value framing checks the contract promises, because libktx does not make them and
// reports every structural failure as one code. The rules libktx adds beyond the contract are listed in
// docs/ktx2.md and the load-bearing ones each have a test.
//
// ktx.h is included here and nowhere else: no header of ours mentions libktx.
#include "ktx2.h"

#include <ktx.h>

#include <algorithm>
#include <cstring>
#include <new>
#include <numeric>
#include <utility>
#include <vector>

namespace lumora::ktx2 {

namespace {

constexpr std::uint8_t kIdentifier[kIdentifierSize] = {0xab, 'K', 'T', 'X', ' ', '2',
                                                       '0',  0xbb, 0x0d, 0x0a, 0x1a, 0x0a};

std::uint32_t read_u32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8u) |
         (static_cast<std::uint32_t>(p[2]) << 16u) | (static_cast<std::uint32_t>(p[3]) << 24u);
}

std::uint64_t read_u64(const std::uint8_t* p) {
  return static_cast<std::uint64_t>(read_u32(p)) | (static_cast<std::uint64_t>(read_u32(p + 4)) << 32u);
}

std::uint64_t align_up4(std::uint64_t n) { return (n + 3u) & ~std::uint64_t{3u}; }

bool ranges_overlap(std::uint64_t a_off, std::uint64_t a_len, std::uint64_t b_off, std::uint64_t b_len) {
  return a_len != 0 && b_len != 0 && a_off < b_off + b_len && b_off < a_off + a_len;
}

// The descriptor fields, read out of a KHR basic data format descriptor block. Called once on our own buffer,
// where the level index checks need bytes per block before libktx runs, and once on libktx's copy, which is the
// value that gets published.
Descriptor descriptor_from_dfd(const std::uint8_t* dfd) {
  Descriptor d;
  const std::uint32_t version_blocksize = read_u32(dfd + 8);
  d.version = version_blocksize & 0xffffu;
  d.color_model = dfd[12];
  d.color_primaries = dfd[13];
  d.transfer_function = dfd[14];
  d.flags = dfd[15];
  d.block_width = static_cast<std::uint32_t>(dfd[16]) + 1;
  d.block_height = static_cast<std::uint32_t>(dfd[17]) + 1;
  d.block_depth = static_cast<std::uint32_t>(dfd[18]) + 1;
  for (int i = 0; i < 8; ++i) d.bytes_per_block += dfd[20 + i];
  d.sample_count = ((version_blocksize >> 16u) - 24) / 16;
  return d;
}

// libktx's refusal of an sRGB transfer function on a format that is not sRGB but has an sRGB variant. The spec only
// recommends against that combination, so the file is legal. The check is isolated by parsing a copy of the buffer
// with the transfer function changed to linear: if libktx then accepts the file, the transfer function was the whole
// reason it refused, which also proves the vkFormat is known to libktx. The copy is allocated without exceptions.
enum class SrgbProbe { Fired, NotThisRule, NoMemory };
SrgbProbe srgb_rule_fired(const std::uint8_t* data, std::size_t size, std::uint64_t dfd_offset) {
  std::uint8_t* copy = new (std::nothrow) std::uint8_t[size];
  if (copy == nullptr) return SrgbProbe::NoMemory;
  std::memcpy(copy, data, size);
  copy[dfd_offset + 14] = static_cast<std::uint8_t>(KHR_DF_TRANSFER_LINEAR);  // dfd + 14 is inside the section
  ktxTexture2* probe = nullptr;
  const KTX_error_code r =
      ktxTexture2_CreateFromMemory(copy, static_cast<ktx_size_t>(size), KTX_TEXTURE_CREATE_NO_FLAGS, &probe);
  if (r == KTX_SUCCESS) ktxTexture2_Destroy(probe);
  delete[] copy;
  return r == KTX_SUCCESS ? SrgbProbe::Fired : SrgbProbe::NotThisRule;
}

// libktx reports one code for every structural failure, so a failure after our own checks have passed is one of
// the rules libktx adds on top of the contract. Unsupported is used only for a file that is valid under the KTX 2.0
// specification and that libktx cannot read; a file that is not valid keeps the status that names its defect.
Status attribute_libktx_failure(const std::uint8_t* data, std::size_t size, const Descriptor& d, Scheme scheme,
                                std::uint32_t vk_format, std::uint64_t dfd_offset,
                                std::uint64_t dfd_length, std::uint64_t kvd_offset, std::uint64_t kvd_length,
                                KTX_error_code e) {
  if (e == KTX_OUT_OF_MEMORY) return Status::LimitExceeded;
  // KTX_UNSUPPORTED_TEXTURE_TYPE: the descriptor passed our framing, version and block-size checks, so what is left
  // is a layout libktx cannot size (a depth or stencil sample group it has no rule for). A valid file.
  if (e == KTX_UNSUPPORTED_TEXTURE_TYPE) return Status::Unsupported;
  // KTX_UNSUPPORTED_FEATURE: a 3D array texture, or a vkFormat libktx does not define (it separates that from a
  // prohibited vkFormat, which is a data error). An unknown vkFormat may come from a newer Vulkan, so the file is
  // not shown to be invalid. The third place libktx returns this code is a supercompression scheme outside the four
  // it knows; it is unreachable for us only because our own check rejects a scheme above 3 first.
  if (e == KTX_UNSUPPORTED_FEATURE) return Status::Unsupported;
  // libktx requires the key/value data to start immediately after the descriptor.
  if (kvd_length != 0 && kvd_offset != align_up4(dfd_offset + dfd_length)) return Status::BadKvd;
  // libktx requires the ETC1S and UASTC models to describe 4x4x1 blocks.
  if (d.color_model == KHR_DF_MODEL_ETC1S || d.color_model == KHR_DF_MODEL_UASTC) {
    if (d.block_width != 4 || d.block_height != 4 || d.block_depth != 1) return Status::BadDfd;
  }
  // libktx requires a BasisLZ payload to carry the ETC1S model and an undefined Vulkan format.
  if (scheme == Scheme::BasisLz) {
    if (d.color_model != KHR_DF_MODEL_ETC1S) return Status::BadDfd;
    if (vk_format != 0) return Status::BadHeader;
  }
  if (d.transfer_function == KHR_DF_TRANSFER_SRGB) {
    switch (srgb_rule_fired(data, size, dfd_offset)) {
      case SrgbProbe::Fired: return Status::Unsupported;
      case SrgbProbe::NoMemory: return Status::LimitExceeded;
      case SrgbProbe::NotThisRule: break;
    }
  }
  return Status::BadHeader;
}

void fnv_u32(std::uint64_t& h, std::uint32_t v) {
  for (int i = 0; i < 4; ++i) {
    h ^= (v >> (8 * i)) & 0xffu;
    h *= 0x100000001b3ull;
  }
}

void fnv_u64(std::uint64_t& h, std::uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    h ^= (v >> (8 * i)) & 0xffu;
    h *= 0x100000001b3ull;
  }
}

void fnv_bytes(std::uint64_t& h, const std::uint8_t* p, std::size_t n) {
  for (std::size_t i = 0; i < n; ++i) {
    h ^= p[i];
    h *= 0x100000001b3ull;
  }
}

}  // namespace

const char* status_text(Status s) {
  switch (s) {
    case Status::Ok: return "ok";
    case Status::TooSmall: return "too small";
    case Status::BadMagic: return "bad magic";
    case Status::BadHeader: return "bad header";
    case Status::BadIndex: return "bad index";
    case Status::BadLevelIndex: return "bad level index";
    case Status::BadDfd: return "bad dfd";
    case Status::BadKvd: return "bad kvd";
    case Status::LimitExceeded: return "limit exceeded";
    case Status::Unsupported: return "unsupported";
  }
  return "unsupported";
}

std::span<const std::uint8_t> Container::level_bytes(std::uint32_t level) const {
  if (level >= levels.size() || bytes == nullptr) return {};
  const Level& l = levels[level];
  return {bytes + l.offset, static_cast<std::size_t>(l.length)};
}

Status Container::image_bytes(std::uint32_t level, std::uint32_t layer, std::uint32_t face,
                              std::span<const std::uint8_t>& out) const {
  out = {};
  if (level >= levels.size() || layer >= layer_count || face >= face_count || bytes == nullptr) {
    return Status::BadLevelIndex;
  }
  if (scheme != Scheme::None) return Status::Unsupported;
  const Level& l = levels[level];
  const Descriptor& d = descriptor;
  const std::uint64_t blocks_x = (l.width + d.block_width - 1) / d.block_width;
  const std::uint64_t blocks_y = (l.height + d.block_height - 1) / d.block_height;
  const std::uint64_t blocks_z = (l.depth + d.block_depth - 1) / d.block_depth;
  const std::uint64_t image_size = blocks_x * blocks_y * blocks_z * d.bytes_per_block;
  const std::uint64_t index = static_cast<std::uint64_t>(layer) * face_count + face;
  if (image_size == 0 || (index + 1) * image_size > l.length) return Status::BadLevelIndex;
  out = {bytes + l.offset + index * image_size, static_cast<std::size_t>(image_size)};
  return Status::Ok;
}

ParseResult parse(const std::uint8_t* data, std::size_t size, const Limits& limits) {
  const auto fail = [](Status s) { return ParseResult{s, {}}; };
  if (data == nullptr || size < kHeaderSize) return fail(Status::TooSmall);

  // 1. TooSmall: header plus the level index of max(1, levelCount) entries.
  const std::uint32_t raw_level_count = read_u32(data + 40);
  const std::uint64_t level_count = raw_level_count == 0 ? 1 : raw_level_count;
  if (static_cast<std::uint64_t>(size) < kHeaderSize + kLevelIndexEntrySize * level_count) {
    return fail(Status::TooSmall);
  }

  // 2. BadMagic.
  if (std::memcmp(data, kIdentifier, kIdentifierSize) != 0) return fail(Status::BadMagic);

  // Header fields.
  const std::uint32_t vk_format = read_u32(data + 12);
  const std::uint32_t type_size = read_u32(data + 16);
  const std::uint32_t pixel_width = read_u32(data + 20);
  const std::uint32_t raw_height = read_u32(data + 24);
  const std::uint32_t raw_depth = read_u32(data + 28);
  const std::uint32_t raw_layers = read_u32(data + 32);
  const std::uint32_t face_count = read_u32(data + 36);
  const std::uint32_t scheme_id = read_u32(data + 44);
  const std::uint32_t dfd_offset = read_u32(data + 48);
  const std::uint32_t dfd_length = read_u32(data + 52);
  const std::uint32_t kvd_offset = read_u32(data + 56);
  const std::uint32_t kvd_length = read_u32(data + 60);
  const std::uint64_t sgd_offset = read_u64(data + 64);
  const std::uint64_t sgd_length = read_u64(data + 72);
  const std::uint32_t pixel_height = raw_height == 0 ? 1 : raw_height;
  const std::uint32_t pixel_depth = raw_depth == 0 ? 1 : raw_depth;
  const std::uint32_t layer_count = raw_layers == 0 ? 1 : raw_layers;

  // 3. Limits.
  if (static_cast<std::uint64_t>(size) > limits.max_file_bytes || level_count > limits.max_levels ||
      layer_count > limits.max_layers || dfd_length > limits.max_dfd_bytes ||
      kvd_length > limits.max_kvd_bytes) {
    return fail(Status::LimitExceeded);
  }

  // 4. Header fields, then Unsupported schemes.
  if (pixel_width == 0) return fail(Status::BadHeader);
  if (face_count != 1 && face_count != 6) return fail(Status::BadHeader);
  if (face_count == 6 && (pixel_height != pixel_width || pixel_depth != 1)) {
    return fail(Status::BadHeader);
  }
  std::uint32_t max_dim = std::max({pixel_width, pixel_height, pixel_depth});
  std::uint32_t pyramid = 0;
  while (max_dim != 0) {
    ++pyramid;
    max_dim >>= 1u;
  }
  if (level_count > pyramid) return fail(Status::BadHeader);
  if (scheme_id > kMaxScheme) return fail(Status::Unsupported);
  const Scheme scheme = static_cast<Scheme>(scheme_id);
  if (scheme != Scheme::BasisLz && sgd_length != 0) return fail(Status::Unsupported);

  // 5. Section placement: alignment, zero-length zero-offset, inside the buffer, no overlap with the header, the
  // level index or each other.
  const std::uint64_t fixed_end = kHeaderSize + kLevelIndexEntrySize * level_count;
  const std::uint64_t sz = size;
  const auto placed = [&](std::uint64_t off, std::uint64_t len, std::uint64_t align) {
    if (len == 0) return off == 0;
    return off % align == 0 && off + len <= sz && off >= fixed_end;
  };
  if (!placed(dfd_offset, dfd_length, 4)) return fail(Status::BadIndex);
  if (!placed(kvd_offset, kvd_length, 4)) return fail(Status::BadIndex);
  if (!placed(sgd_offset, sgd_length, 8)) return fail(Status::BadIndex);
  if (ranges_overlap(dfd_offset, dfd_length, kvd_offset, kvd_length) ||
      ranges_overlap(dfd_offset, dfd_length, sgd_offset, sgd_length) ||
      ranges_overlap(kvd_offset, kvd_length, sgd_offset, sgd_length)) {
    return fail(Status::BadIndex);
  }

  // 6. Descriptor: the KHR basic block. The fields are read again from libktx's copy below; this pass is the
  // contract's framing check and gives the bytes per block the level index needs.
  if (dfd_length == 0) return fail(Status::BadDfd);
  const std::uint8_t* dfd = data + dfd_offset;
  if (dfd_length < 4) return fail(Status::BadDfd);
  const std::uint32_t dfd_total_size = read_u32(dfd);
  if (dfd_total_size != dfd_length) return fail(Status::BadDfd);
  if (dfd_total_size < 12) return fail(Status::BadDfd);  // vendor/type and version/blockSize follow
  const std::uint32_t vendor_type = read_u32(dfd + 4);
  const std::uint32_t version_blocksize = read_u32(dfd + 8);
  const std::uint32_t block_size = version_blocksize >> 16u;
  if (block_size < 24 || 4ull + block_size > dfd_length) return fail(Status::BadDfd);
  const std::uint32_t vendor = vendor_type & 0xffffu;
  const std::uint32_t dtype = vendor_type >> 16u;
  if (vendor != 0 || dtype != 0) return fail(Status::Unsupported);
  const Descriptor framed = descriptor_from_dfd(dfd);
  if (framed.version != 2) return fail(Status::BadDfd);  // the KHR basic descriptor version of KTX 2.0
  {  // the descriptor blocks must tile the section exactly
    std::uint64_t pos = 4;
    while (pos < dfd_total_size) {
      if (pos + 8 > dfd_total_size) return fail(Status::BadDfd);
      const std::uint64_t size_of_block = read_u32(dfd + pos + 4) >> 16u;
      if (size_of_block < 8 || pos + size_of_block > dfd_total_size) return fail(Status::BadDfd);
      pos += size_of_block;
    }
  }
  if (framed.bytes_per_block == 0) return fail(Status::BadDfd);
  // A basic block with no samples is malformed. libktx reads the first sample of the block without checking that
  // one exists, so this must be rejected here, before libktx is asked.
  if (framed.sample_count == 0) return fail(Status::BadDfd);
  // Sample consistency, for the models libktx sizes from the samples (everything but ETC1S and UASTC, whose single
  // sample is the whole block). KTX 2.0 uses one plane, so only bytesPlane0 counts; the high nibble of a sample's
  // channel type holds qualifier flags (linear, exponent, signed, float), not a plane index. Every sample must have
  // a non-zero bit length and lie inside the block, and the lengths must not add up to more than the block size.
  if (framed.color_model != KHR_DF_MODEL_ETC1S && framed.color_model != KHR_DF_MODEL_UASTC) {
    const std::uint64_t block_bits = static_cast<std::uint64_t>(dfd[20]) * 8;
    std::uint64_t sum = 0;
    for (std::uint64_t i = 0; i < framed.sample_count; ++i) {
      const std::uint32_t word = read_u32(dfd + 4 + 24 + 16 * i);  // inside the block: 24 + 16 * count <= blockSize
      const std::uint64_t bit_offset = word & 0xffffu;
      const std::uint64_t bit_length = ((word >> 16u) & 0xffu) + 1;
      if (bit_offset + bit_length > block_bits) return fail(Status::BadDfd);
      sum += bit_length;
    }
    if (sum > block_bits) return fail(Status::BadDfd);  // a total under the block is not shown invalid
  }

  // 7. Key/value data framing: 4-byte length, key with its NUL, value, then padding to a 4-byte boundary. The
  // entries themselves come from libktx below.
  if (kvd_length != 0) {
    const std::uint8_t* kvd = data + kvd_offset;
    std::uint64_t pos = 0;
    std::uint64_t entries = 0;
    while (pos < kvd_length) {
      if (pos + 4 > kvd_length) return fail(Status::BadKvd);
      const std::uint32_t entry_len = read_u32(kvd + pos);
      if (entry_len < 2) return fail(Status::BadKvd);
      if (pos + 4 + entry_len > kvd_length) return fail(Status::BadKvd);
      const std::uint8_t* entry = kvd + pos + 4;
      std::uint32_t key_len = 0;
      while (key_len < entry_len && entry[key_len] != 0) ++key_len;
      if (key_len == 0 || key_len == entry_len) return fail(Status::BadKvd);
      if (entries >= limits.max_kvd_entries) return fail(Status::LimitExceeded);
      if (key_len > limits.max_key_bytes) return fail(Status::LimitExceeded);
      ++entries;
      pos = align_up4(pos + 4 + entry_len);
      if (pos > kvd_length) return fail(Status::BadKvd);
    }
  }

  // 8. Level index: base level at index 0, offsets descending as the index rises.
  const std::uint8_t* index = data + kHeaderSize;
  std::uint64_t align = 1;
  if (scheme == Scheme::None) {
    align = std::lcm(static_cast<std::uint64_t>(framed.bytes_per_block), std::uint64_t{4});
  }
  std::vector<Level> levels(level_count);
  std::uint64_t prev_offset = 0;
  for (std::uint64_t i = 0; i < level_count; ++i) {
    const std::uint8_t* e = index + i * kLevelIndexEntrySize;
    Level& l = levels[i];
    l.offset = read_u64(e);
    l.length = read_u64(e + 8);
    l.uncompressed_length = read_u64(e + 16);
    l.width = std::max(1u, pixel_width >> i);
    l.height = std::max(1u, pixel_height >> i);
    l.depth = std::max(1u, pixel_depth >> i);
    if (l.offset % align != 0) return fail(Status::BadLevelIndex);
    if (l.length == 0) return fail(Status::BadLevelIndex);
    if (l.offset + l.length > sz) return fail(Status::BadLevelIndex);
    // The previous (larger) level sits after this one in the file: offsets descend as the index rises and the
    // ranges must not overlap, so this level must end at or before the previous one starts.
    if (i != 0 && l.offset + l.length > prev_offset) return fail(Status::BadLevelIndex);
    if (scheme == Scheme::None) {
      if (l.length != l.uncompressed_length) return fail(Status::BadLevelIndex);
      const std::uint64_t bx = (l.width + framed.block_width - 1) / framed.block_width;
      const std::uint64_t by = (l.height + framed.block_height - 1) / framed.block_height;
      const std::uint64_t bz = (l.depth + framed.block_depth - 1) / framed.block_depth;
      const std::uint64_t total = bx * by * bz * framed.bytes_per_block *
                                  static_cast<std::uint64_t>(layer_count) * face_count;
      if (l.length != total) return fail(Status::BadLevelIndex);
    }
    if (scheme == Scheme::BasisLz && l.uncompressed_length != 0) return fail(Status::BadLevelIndex);
    const std::uint64_t images = static_cast<std::uint64_t>(face_count) * layer_count;
    if (l.uncompressed_length % images != 0) return fail(Status::BadLevelIndex);
    prev_offset = l.offset;
  }

  // 9. libktx parses the container. Everything above passed, so a failure here is a rule libktx adds.
  ktxTexture2* texture = nullptr;
  const KTX_error_code ktx_result =
      ktxTexture2_CreateFromMemory(data, static_cast<ktx_size_t>(size), KTX_TEXTURE_CREATE_NO_FLAGS, &texture);
  if (ktx_result != KTX_SUCCESS) {
    const Status attributed =
        attribute_libktx_failure(data, size, framed, scheme, vk_format, dfd_offset,
                                 dfd_length, kvd_offset, kvd_length, ktx_result);
    return fail(attributed);
  }
  // libktx owns the texture until it is destroyed here; nothing of its memory escapes: the descriptor, the
  // key/value entries and the level index are copied into our own container below.
  const Descriptor descriptor = descriptor_from_dfd(reinterpret_cast<const std::uint8_t*>(texture->pDfd));
  std::vector<KeyValue> key_values;
  for (ktxHashListEntry* entry = texture->kvDataHead; entry != nullptr; entry = ktxHashList_Next(entry)) {
    unsigned int key_length = 0;
    unsigned int value_length = 0;
    char* key = nullptr;
    void* value = nullptr;
    const KTX_error_code key_result = ktxHashListEntry_GetKey(entry, &key_length, &key);
    const KTX_error_code value_result = ktxHashListEntry_GetValue(entry, &value_length, &value);
    // The library's key length includes the terminating NUL; the contract's key does not.
    if (key_result != KTX_SUCCESS || value_result != KTX_SUCCESS || key == nullptr || key_length == 0 ||
        key[key_length - 1] != 0) {
      ktxTexture2_Destroy(texture);
      return fail(Status::BadKvd);
    }
    const std::uint32_t text_length = key_length - 1;
    if (key_values.size() >= limits.max_kvd_entries || text_length > limits.max_key_bytes) {
      ktxTexture2_Destroy(texture);
      return fail(Status::LimitExceeded);
    }
    KeyValue kv;
    kv.key.assign(key, text_length);
    const auto* first = static_cast<const std::uint8_t*>(value);
    kv.value.assign(first, first + value_length);
    key_values.push_back(std::move(kv));
  }
  ktxTexture2_Destroy(texture);

  ParseResult result;
  result.status = Status::Ok;
  Container& c = result.container;
  c.bytes = data;
  c.size = size;
  c.vk_format = vk_format;
  c.type_size = type_size;
  c.pixel_width = pixel_width;
  c.pixel_height = pixel_height;
  c.pixel_depth = pixel_depth;
  c.layer_count = layer_count;
  c.face_count = face_count;
  c.scheme = scheme;
  c.descriptor = descriptor;
  c.levels = std::move(levels);
  c.key_values = std::move(key_values);
  c.sgd_offset = sgd_offset;
  c.sgd_length = sgd_length;
  return result;
}

std::uint64_t digest_container(const Container& c) {
  std::uint64_t h = 0xcbf29ce484222325ull;
  fnv_u32(h, c.vk_format);
  fnv_u32(h, c.type_size);
  fnv_u32(h, c.pixel_width);
  fnv_u32(h, c.pixel_height);
  fnv_u32(h, c.pixel_depth);
  fnv_u32(h, c.layer_count);
  fnv_u32(h, c.face_count);
  fnv_u32(h, static_cast<std::uint32_t>(c.scheme));
  fnv_u32(h, c.descriptor.version);
  fnv_u32(h, c.descriptor.color_model);
  fnv_u32(h, c.descriptor.color_primaries);
  fnv_u32(h, c.descriptor.transfer_function);
  fnv_u32(h, c.descriptor.flags);
  fnv_u32(h, c.descriptor.block_width);
  fnv_u32(h, c.descriptor.block_height);
  fnv_u32(h, c.descriptor.block_depth);
  fnv_u32(h, c.descriptor.bytes_per_block);
  fnv_u32(h, c.descriptor.sample_count);
  fnv_u32(h, static_cast<std::uint32_t>(c.levels.size()));
  for (const Level& l : c.levels) {
    fnv_u32(h, l.width);
    fnv_u32(h, l.height);
    fnv_u32(h, l.depth);
    fnv_u64(h, l.offset);
    fnv_u64(h, l.length);
    fnv_u64(h, l.uncompressed_length);
  }
  fnv_u32(h, static_cast<std::uint32_t>(c.key_values.size()));
  // The pair order in libktx's key/value list is the library's own, so the digest sorts the pairs by key
  // first: byte-wise lexicographic on the key bytes (memcmp order; a strict prefix sorts before its
  // extension). Keys are unique in a parsed container, so the order is total.
  std::vector<const KeyValue*> sorted;
  sorted.reserve(c.key_values.size());
  for (const KeyValue& kv : c.key_values) sorted.push_back(&kv);
  std::sort(sorted.begin(), sorted.end(), [](const KeyValue* a, const KeyValue* b) { return a->key < b->key; });
  for (const KeyValue* kv : sorted) {
    fnv_u32(h, static_cast<std::uint32_t>(kv->key.size()));
    fnv_bytes(h, reinterpret_cast<const std::uint8_t*>(kv->key.data()), kv->key.size());
    fnv_u32(h, static_cast<std::uint32_t>(kv->value.size()));
    fnv_bytes(h, kv->value.data(), kv->value.size());
  }
  return h;
}

}  // namespace lumora::ktx2
