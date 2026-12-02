// Fuzz target: ktx2. Feeds raw bytes to lumora::ktx2::parse with a 1 MiB file limit. A success must give level
// views inside the caller's buffer, a coherent header and descriptor, image_bytes in its documented index, scheme
// and extent order, and a stable digest. A failure must leave the container empty. Anything else aborts, so the
// fuzzer reports it as a crash.
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

#include "ktx2.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  using namespace lumora::ktx2;
  Limits lim;
  lim.max_file_bytes = 1u << 20;
  const ParseResult r = parse(data, size, lim);
  if (!r.ok()) {
    if (!r.container.levels.empty() || !r.container.key_values.empty()) std::abort();
    if (r.container.bytes != nullptr) std::abort();
    return 0;
  }
  const Container& c = r.container;
  if (c.bytes != data || c.size != size) std::abort();
  if (c.levels.empty() || c.pixel_width == 0) std::abort();
  if (c.face_count != 1 && c.face_count != 6) std::abort();
  if (c.descriptor.bytes_per_block == 0) std::abort();
  for (std::size_t i = 0; i < c.levels.size(); ++i) {
    const Level& l = c.levels[i];
    if (l.width == 0 || l.length == 0) std::abort();
    if (l.offset + l.length > size) std::abort();
    if (i != 0 && l.offset >= c.levels[i - 1].offset) std::abort();  // smallest level first in the file
    const std::span<const std::uint8_t> v = c.level_bytes(static_cast<std::uint32_t>(i));
    if (v.size() != l.length) std::abort();
    if (v.data() != c.bytes + l.offset) std::abort();
  }
  if (!c.level_bytes(static_cast<std::uint32_t>(c.levels.size())).empty()) std::abort();
  if (c.sgd_offset + c.sgd_length > size) std::abort();
  if ((c.sgd_length == 0) != (c.sgd_offset == 0)) std::abort();
  for (const KeyValue& kv : c.key_values)
    if (kv.key.empty()) std::abort();

  // image_bytes: the index range is checked first, then the scheme, then the extent.
  std::span<const std::uint8_t> img;
  if (c.image_bytes(static_cast<std::uint32_t>(c.levels.size()), 0, 0, img) != Status::BadLevelIndex ||
      !img.empty())
    std::abort();
  if (c.scheme == Scheme::None) {
    for (std::uint32_t layer = 0; layer < c.layer_count; ++layer) {
      for (std::uint32_t face = 0; face < c.face_count; ++face) {
        if (c.image_bytes(0, layer, face, img) != Status::Ok) std::abort();
        const Level& base = c.levels[0];
        if (img.empty() || img.data() < c.bytes + base.offset ||
            img.data() + img.size() > c.bytes + base.offset + base.length)
          std::abort();
      }
    }
    if (c.image_bytes(0, c.layer_count, 0, img) != Status::BadLevelIndex || !img.empty()) std::abort();
    if (c.image_bytes(0, 0, c.face_count, img) != Status::BadLevelIndex || !img.empty()) std::abort();
  } else {
    if (c.image_bytes(0, 0, 0, img) != Status::Unsupported || !img.empty()) std::abort();
  }

  if (digest_container(c) != digest_container(c)) std::abort();
  return 0;
}
