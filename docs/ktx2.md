# KTX 2.0 container reader (core/ktx2)

`core/ktx2/ktx2.h` and `ktx2.cpp` validate a KTX 2.0 (`.ktx2`) file held in untrusted bytes and expose the metadata
plus the raw bytes of every mip level as views into the caller's buffer. It is pure CPU code with no file system and
no GPU. Evidence label: software (CPU) only. Supercompressed payloads stay opaque: inflating them (Zstandard, ZLIB)
and transcoding Basis Universal data belong to later modules that consume these views.

## Supported subset

Anything outside this list returns `Unsupported`, never a guess:

- Supercompression schemes 0 (none), 1 (BasisLZ), 2 (Zstandard) and 3 (ZLIB), all read as opaque payloads. Reserved
  and vendor schemes, and global data on a scheme that has none, are `Unsupported`.
- The first descriptor block of the data format descriptor, which must be the KHR basic descriptor (vendor id 0,
  descriptor type 0). Any other first block is `Unsupported`.
- A basic descriptor block with no samples gives `BadDfd`. libktx reads the first sample without checking that one
  exists, so this is checked before libktx is asked.
- For models other than ETC1S and UASTC, a descriptor sample that lies outside the block, or samples whose total
  exceeds the block, gives `BadDfd`. A total under the block is not rejected by this check.
- No Vulkan format table: `vkFormat` is recorded as it stands and never cross-checked against the descriptor, and
  `typeSize` is recorded as it stands.

## How parsing is split

The container parse itself is libktx (KTX-Software 4.4.2, the read-only library target `ktx_read`, linked privately):
it reads the header, the level index, the data format descriptor and the key/value data, and it supplies the
published descriptor fields and key/value entries. Using the Khronos reference library for this keeps one source of
truth for the KHR descriptor and the format rules instead of a second implementation that can drift from it.

The reader keeps its own policy checks ahead of libktx, in the order the contract in `ktx2.h` documents: size, the
identifier, the limits the header settles, header fields and scheme, section placement and alignment, descriptor
framing, key/value framing, and the level index. libktx does not make these checks and reports every structural
failure as one code, so they stay ours and their statuses stay exact. Only after all of them pass does libktx parse
the buffer. A failure there is a rule libktx adds beyond the contract; it is attributed to the closest existing
status from the container fields. Unsupported is used when the file is valid under the KTX 2.0 specification and either lies outside the subset this module supports, meaning a supercompression scheme above 3, global data on a scheme that has none, or a first DFD block that is not vendor 0 type 0, or cannot be read by libktx; a file that is not valid keeps the status that names its defect.

An unknown vkFormat is reported as Unsupported, not as a bad header: libktx separates it from a prohibited vkFormat, and a value this module does not know may come from a newer Vulkan, so the file is not shown to be invalid. A prohibited vkFormat value is a `BadHeader`. An undefined vkFormat (0) is accepted on any scheme and recorded as it stands; BasisLZ requires it (see the table below). These are the behaviour of the pinned library (KTX-Software 4.4.2), and our reader follows it: we keep no format table of our own. Whoever bumps KTX-Software must re-measure these cases.

Boundary rules: `ktx.h` appears in `ktx2.cpp` and nowhere else, no libktx type appears in the public interface, no
exception crosses the boundary (the create call is `noexcept` C), and every libktx result maps to a `Status`.

## Rules libktx adds (narrowings)

These inputs pass the contract's own checks but libktx rejects them. Each maps to the closest existing status, and
each has a named `SECTION` in the narrowing test case in `tests/ktx2/ktx2_tests.cpp`. They come in two groups.

**(a) Spec rules we now enforce.** The KTX 2.0 specification requires these; the contract's own checks never did,
so the reader gains them by delegation. No libktx bump can remove them.

| Rule | Status | Covering section |
| --- | --- | --- |
| The key/value data must start immediately after the descriptor (no gap, no overlap) | `BadKvd` | "key/value data must immediately follow the descriptor" |
| The ETC1S and UASTC color models are 4x4x1 block formats | `BadDfd` | "ETC1S and UASTC models describe 4x4x1 blocks" |
| A BasisLZ payload carries the ETC1S color model | `BadDfd` | "BasisLZ carries the ETC1S model" |
| A BasisLZ payload has `vkFormat` 0 (undefined) | `BadHeader` | "BasisLZ requires an undefined Vulkan format" |

**(b) Limits of the library we depend on.** The specification allows these files; libktx refuses them. A libktx
bump can remove one of these, and then the reader accepts the file too.

| Limit | Status | Covering section |
| --- | --- | --- |
| No 3D array texture support | `Unsupported` | "no 3D array textures" |
| sRGB transfer on a non-sRGB format that has an sRGB variant is refused, though the spec only recommends against it | `Unsupported` | "sRGB transfer on a non-sRGB format that has an sRGB variant" |

The corpus in the tests is built so that libktx accepts every valid case; that is why the uncompressed cases carry
four channel samples in the descriptor (libktx interprets the samples of an uncompressed model and refuses a sample
count of 0) and why the `KTXorientation` values are `numDimensions + 1` bytes long, as libktx requires.

## Digest

`digest_container` is FNV-1a 64 over the canonical stream the contract in `ktx2.h` lists. The key/value pairs are
hashed in sorted key order, not file order and not libktx's list order: byte-wise lexicographic on the key bytes
(memcmp order; a strict prefix sorts before its extension). Keys are unique in a parsed container, so the order is
total and the digest cannot depend on the library. The level width, height and depth in the stream are derived values, not file fields: width is max(1, floor(pixelWidth / 2^level)), and the same for height from pixelHeight and depth from pixelDepth. The golden digests in the tests are frozen constants generated
against this sorted order.

## Statuses

The ten statuses and the check order behind them are the contract in `ktx2.h`: `Ok`, `TooSmall`, `BadMagic`,
`BadHeader`, `BadIndex`, `BadLevelIndex`, `BadDfd`, `BadKvd`, `LimitExceeded`, `Unsupported`. The first failing
check decides the status. On any failure the container is empty: no partial metadata and no views.

## Lifetime

The buffer is not copied and not modified: `Container::bytes`, every level view from `level_bytes` and
`image_bytes`, and the supercompression global data range all point into the caller's buffer, which must outlive the
container. `bytes_per_block`, the level index and every range are validated before any view is handed out, and every
offset and length is checked in 64-bit arithmetic against the buffer before use.

## Limits

`Limits` caps the file size, the level count, the layer count, the descriptor size, the key/value data size, the
entry count and the key length. The defaults are in `ktx2.h`; one past every limit gives `LimitExceeded`, and the
tests pin the boundary values.

## Dependency notes

KTX-Software 4.4.2 is fetched and linked by the build wiring (`cmake/Dependencies.cmake`, `core/CMakeLists.txt`),
pinned to C++17 as a subproject and to the read-only static target `ktx_read`. The KTX1 feature stays on: the
read-only library's KTX2 entry points reference the KTX1 constructor, so a KTX1-off build does not link. The ETC
unpack feature is off and the read-only library contains no ETC decoder objects, so no decompression or transcoding
code is pulled in. The reader is pure CPU either way; the evidence label holds because nothing it calls touches a
GPU, a file or the network.

## Evidence

`tests/ktx2/ktx2_tests.cpp` builds the corpus byte by byte and checks the exact metadata and a golden digest per
case, every status, the limits at the boundary and one past, the documented check order, every libktx narrowing, and
a deterministic random-byte sweep. The golden file sizes and digests are frozen constants, generated once with a
parked independent Python reference (`ktx2_ref.py`, kept out of this tree) that shares no code with the C++ reader;
the constants, not the tool, are what the tree depends on. Every libktx narrowing status above was verified against
the built `ktx_read` library before it was pinned in a named `SECTION` of the narrowing test case. A fuzz target (`tools/fuzz/fuzz_ktx2.cpp`) with a seed
corpus under `tools/fuzz/corpus/ktx2/` runs as a replay test on every compiler; the seeds are generated by the same
builder as the tests, never third-party data.
