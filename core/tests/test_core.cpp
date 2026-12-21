// Component tests for core helpers and the public C API.

#include "rumi/rumi.hpp"
#include "rumi/thread_pool.hpp"

#include "openzl/zl_compress.h"
#include "openzl/zl_compressor.h"
#include "openzl/zl_ctransform.h"
#include "openzl/zl_version.h"

#include <atomic>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#  include <csignal>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace {

// UNIT_REGISTRY rows the tests name: one tile, then one non-spatial axis
// before or after h w.
constexpr std::uint8_t UNIT_HW  = 0;
constexpr std::uint8_t UNIT_AHW = 1;
constexpr std::uint8_t UNIT_HWA = 2;
static_assert(rumi::UNIT_REGISTRY[UNIT_HW].ndim == 2);
static_assert(rumi::UNIT_REGISTRY[UNIT_AHW].axes[0] == rumi::AXIS_ONE);
static_assert(rumi::UNIT_REGISTRY[UNIT_HWA].axes[2] == rumi::AXIS_ONE);

int failures = 0;
int checks   = 0;
const char* current = "";

void fail(int line, const std::string& what)
{
    ++failures;
    std::printf("  FAIL %s:%d  %s\n", current, line, what.c_str());
}

template <typename A, typename B>
void eq_at(int line, const A& got, const B& want, const char* expr)
{
    ++checks;
    if (!(got == static_cast<A>(want))) {
        fail(line, std::string(expr) + " gave " + std::to_string(got)
                 + ", wanted " + std::to_string(want));
    }
}

void ok_at(int line, bool cond, const char* expr)
{
    ++checks;
    if (!cond) fail(line, std::string(expr) + " is false");
}

#define EQ(got, want) eq_at(__LINE__, (got), (want), #got)
#define OK(cond)      ok_at(__LINE__, (cond), #cond)
#define CASE(name)    current = name; std::printf("%s\n", name);

// Independent base-offset formula from the specification.
std::uint64_t derived_base(std::uint32_t bands, std::uint64_t tiles)
{
    const std::uint64_t ifd = 8 + 20 * 13 + 8;   // FrameUnit and TimeCount
    std::uint64_t external = 128 + 32;
    if (bands >= 5) external += 2 * bands * 2;      // 258 and 339
    if (tiles >= 2) external += 8 * tiles;          // 324
    if (tiles >= 3) external += 4 * tiles;          // 325
    return 16 + ifd + external;
}

rumi::WriteDesc desc_of(std::uint32_t w, std::uint32_t h, std::uint16_t tile,
                        std::uint16_t bands, const double* transform,
                        std::uint32_t epsg)
{
    rumi::WriteDesc d{};
    d.image_width       = w;
    d.image_length      = h;
    d.tile_size         = tile;
    d.samples_per_pixel = bands;
    d.dtype             = RUMI_DT_UINT16;
    d.transform         = transform;
    d.epsg              = epsg;
    return d;
}

// Every written file names its bands and dates its steps; most tests only need
// some text and some days.
void label(rumi::WriteDesc& d)
{
    d.trailer.bands.clear();
    for (std::uint16_t b = 0; b < d.samples_per_pixel; ++b) {
        d.trailer.bands.push_back("band " + std::to_string(b));
    }
    d.trailer.time = rumi::TimeAxis{rumi::TIME_INSTANT, 86400, {}};
    for (std::uint32_t t = 0; t < d.time_count; ++t) {
        d.trailer.time.coords.push_back(19723 + t);  // 2024-01-01 onwards
    }
}

std::uint64_t tiles_of(std::uint32_t w, std::uint32_t h, std::uint16_t t,
                       std::uint16_t bands)
{
    return std::uint64_t((w + t - 1) / t) * ((h + t - 1) / t) * bands;
}

const double NORTH_UP[6] = {30.0, 0.0, 500000.0, 0.0, -30.0, 8000000.0};
const double ROTATED[6]  = {30.0, 5.0, 500000.0, 5.0, -30.0, 8000000.0};


std::vector<std::byte> make_blob(std::uint32_t w, std::uint32_t h,
                                 std::uint16_t tile, std::uint16_t bands,
                                 const std::vector<std::uint32_t>& counts,
                                 std::uint8_t bits = 16,
                                 std::uint8_t sample_format = 1)
{
    const rumi::CountPacking cp = rumi::plan_counts(counts);

    std::vector<std::byte> blob(rumi::HEADER_SIZE + cp.bytes);
    rumi::BlobHeader bh{};
    bh.magic             = rumi::MAGIC;
    bh.version           = rumi::VERSION;
    bh.image_width       = w;
    bh.image_length      = h;
    bh.time_count        = 1;
    bh.tile_width        = tile;
    bh.tile_length       = tile;
    bh.samples_per_pixel = bands;
    bh.bits_per_sample   = bits;
    bh.sample_format     = sample_format;
    bh.count_min         = cp.min;
    bh.count_bits        = cp.bits;
    std::memcpy(blob.data(), &bh, rumi::HEADER_SIZE);
    rumi::pack_counts(counts, cp, blob.data() + rumi::HEADER_SIZE);
    return blob;
}

void test_c_api_metadata()
{
    CASE("the C API reports the linked library versions")
    EQ(rumi_api_version(), RUMI_API_VERSION);
    OK(std::strcmp(rumi_version_string(), RUMI_VERSION_STRING) == 0);
    EQ(rumi_openzl_format_version(), rumi::openzl_format_version());

    CASE("the C API error can be cleared")
    unsigned char* dir = nullptr;
    unsigned char* dbl = nullptr;
    unsigned char* ascii = nullptr;
    std::size_t dir_n = 0;
    std::size_t dbl_n = 0;
    std::size_t ascii_n = 0;
    EQ(rumi_geokeys(999999, 0, &dir, &dir_n, &dbl, &dbl_n,
                    &ascii, &ascii_n), RUMI_ERR_INVALID);
    OK(rumi_last_error() != nullptr && std::strlen(rumi_last_error()) > 0);
    rumi_clear_error();
    OK(rumi_last_error() == nullptr);

    CASE("an error message keeps a path longer than any fixed buffer")
    const std::string path(1000, 'p');
    const std::string message =
        rumi::errf("could not open %s for writing", path.c_str()).error();
    EQ(message.size(), path.size() + 27);
    OK(message.find(path) != std::string::npos);
}

void test_base_offset_matches_the_spec()
{
    CASE("base_offset follows the derivation")
    struct Row { std::uint32_t w, h; std::uint16_t tile, bands; };
    const Row rows[] = {
        {16, 16, 16, 1},        // one tile, both arrays inline
        {70, 40, 16, 2},
        {64, 64, 16, 4},        // BitsPerSample still inline at four bands
        {64, 64, 16, 5},        // and external at five
        {512, 512, 256, 13},
        {256, 256, 256, 64},
    };
    for (const Row& r : rows) {
        const std::uint64_t want =
            derived_base(r.bands, tiles_of(r.w, r.h, r.tile, r.bands));
        auto geo   = rumi::base_offset(desc_of(r.w, r.h, r.tile, r.bands,
                                               NORTH_UP, 32718));
        auto plain = rumi::base_offset(desc_of(r.w, r.h, r.tile, r.bands,
                                               nullptr, 0));
        OK(geo.has_value());
        OK(plain.has_value());
        if (geo)   EQ(*geo, want);
        if (plain) EQ(*plain, want);
    }
}

void test_frame_start_without_frames()
{
    CASE("frame_start needs only bands and the derived frame count")
    struct Row { std::uint32_t bands; std::uint64_t frames; };
    const Row rows[] = {{1, 1}, {2, 30}, {5, 15}, {13, 180}};
    for (const Row& r : rows) {
        std::uint64_t got = 0;
        EQ(rumi_frame_start(r.bands, r.frames, &got), RUMI_OK);
        EQ(got, derived_base(r.bands, r.frames));
    }

    std::uint64_t unchanged = 99;
    EQ(rumi_frame_start(0, 1, &unchanged), RUMI_ERR_INVALID);
    EQ(unchanged, 99u);
    EQ(rumi_frame_start(1, 0, &unchanged), RUMI_ERR_INVALID);
    EQ(unchanged, 99u);
    EQ(rumi_frame_start(1, 1, nullptr), RUMI_ERR_INVALID);
}

void test_georeferencing_does_not_change_the_size()
{
    CASE("georeferencing changes what the header says, never how long it is")
    auto plain = rumi::base_offset(desc_of(70, 40, 16, 2, nullptr, 0));
    auto up    = rumi::base_offset(desc_of(70, 40, 16, 2, NORTH_UP, 32718));
    auto rot   = rumi::base_offset(desc_of(70, 40, 16, 2, ROTATED, 32718));
    auto geog  = rumi::base_offset(desc_of(70, 40, 16, 2, NORTH_UP, 4326));
    OK(plain && up && rot && geog);
    if (plain && up && rot && geog) {
        EQ(*up, *plain);
        EQ(*rot, *plain);
        EQ(*geog, *plain);
    }
}

void test_base_offset_accepts_valid_tile_sizes()
{
    CASE("tile dimensions accept positive uint16 values")
    OK(!rumi::base_offset(desc_of(64, 64, 0, 1, nullptr, 0)).has_value());
    for (std::uint16_t good : {std::uint16_t(1), std::uint16_t(8),
                               std::uint16_t(17), std::uint16_t(100),
                               std::uint16_t(65535)}) {
        OK(rumi::base_offset(
            desc_of(64, 64, good, 1, nullptr, 0)).has_value());
    }
}

void test_writer_rejects_a_noncanonical_frame_unit()
{
    CASE("the writer requires a frame unit valid for the raster extents")
    auto d = desc_of(32, 32, 16, 1, nullptr, 0);
    d.frame_unit = UNIT_AHW;
    auto result = rumi::base_offset(d);
    OK(!result.has_value());
    if (!result) OK(result.error().find("not valid") != std::string::npos);
}

void test_geokeys()
{
    CASE("the geokey directory is three keys and 32 bytes, always")
    struct Row { std::uint32_t epsg; std::uint16_t model, crs_key; };
    const Row rows[] = {
        {32718, 1, 3072},      // projected
        {4326,  2, 2048},      // geographic
        {4037,  1, 3072},      // geographic block, projected code
        {0,     0, 2048},      // undefined
    };
    for (const Row& r : rows) {
        auto keys = rumi::build_geokeys(r.epsg, false);
        OK(keys.has_value());
        if (!keys) continue;
        EQ(keys->directory.size(), std::size_t(32));
        OK(keys->double_params.empty());
        OK(keys->ascii_params.empty());

        std::uint16_t v[16];
        std::memcpy(v, keys->directory.data(), 32);
        EQ(v[0], 1); EQ(v[1], 1); EQ(v[2], 0); EQ(v[3], 3);
        EQ(v[4], 1024); EQ(v[7], r.model);
        EQ(v[8], 1025); EQ(v[11], 1);
        EQ(v[12], r.crs_key);
        EQ(v[15], r.epsg);
    }

    CASE("pixel is point rides on the raster key")
    auto point = rumi::build_geokeys(32718, true);
    OK(point.has_value());
    if (point) {
        std::uint16_t v[16];
        std::memcpy(v, point->directory.data(), 32);
        EQ(v[11], 2);
    }

    CASE("a code no registry names is refused")
    OK(!rumi::build_geokeys(999999, false).has_value());

    CASE("the geokey C API returns caller-owned buffers")
    unsigned char *dir = nullptr, *dbl = nullptr, *ascii = nullptr;
    std::size_t dir_n = 0, dbl_n = 0, ascii_n = 0;
    EQ(rumi_geokeys(32718, 0, &dir, &dir_n, &dbl, &dbl_n,
                    &ascii, &ascii_n), RUMI_OK);
    EQ(dir_n, std::size_t(32));
    OK(dir != nullptr);
    OK(dbl == nullptr && dbl_n == 0);
    OK(ascii == nullptr && ascii_n == 0);
    rumi_free(dir);

    unsigned char* untouched = nullptr;
    std::size_t untouched_n = 7;
    EQ(rumi_geokeys(999999, 0, &untouched, &untouched_n, &dbl, &dbl_n,
                    &ascii, &ascii_n), RUMI_ERR_INVALID);
    OK(untouched == nullptr);
    EQ(untouched_n, std::size_t(7));

    CASE("the C API gives the model of a code rumi's table has")
    EQ(rumi_epsg_model(32718), 1);
    EQ(rumi_epsg_model(4326), 2);
    EQ(rumi_epsg_model(0), 0);
    EQ(rumi_epsg_model(4978), 0);    // geocentric
    EQ(rumi_epsg_model(4001), 0);    // deprecated
    EQ(rumi_epsg_model(999999), 0);
}

void test_parse_blob()
{
    CASE("a well formed blob parses")
    const std::vector<std::uint32_t> counts{10, 20, 30, 40};
    auto h = rumi::parse_blob(make_blob(32, 32, 16, 1, counts));
    OK(h.has_value());
    if (h) {
        EQ(h->tiles_across, 2u);
        EQ(h->tiles_down, 2u);
        EQ(h->frame_count, 4u);
        EQ(h->bytes_per_sample, std::size_t(2));
        EQ(h->base_frame_offset, rumi::derived_base_offset(1, 4));
    }

    CASE("offsets are a prefix sum from the base")
    if (h) {
        EQ(h->frame_offset(0), std::uint64_t(500));
        EQ(h->frame_offset(1), std::uint64_t(510));
        EQ(h->frame_offset(2), std::uint64_t(530));
        EQ(h->frame_offset(3), std::uint64_t(560));
        EQ(h->data_end(), std::uint64_t(600));
    }

    CASE("the frame index walks row major with the band innermost")
    auto multi = rumi::parse_blob(make_blob(64, 32, 16, 3,
                                            std::vector<std::uint32_t>(24, 5)));
    OK(multi.has_value());
    if (multi) {
        EQ(multi->tiles_across, 4u);
        EQ(multi->frame_index(0, 0, 0, 0), 0u);
        EQ(multi->frame_index(0, 0, 2, 0), 2u);
        EQ(multi->frame_index(0, 1, 0, 0), 3u);
        EQ(multi->frame_index(1, 0, 0, 0), 12u);
    }

    CASE("bool uses one decoded byte at any tile size")
    auto boolean = rumi::parse_blob(make_blob(
        17, 13, 5, 1, std::vector<std::uint32_t>(12, 5), 1, 1));
    OK(boolean.has_value());
    if (boolean) {
        EQ(boolean->bytes_per_sample, std::size_t(1));
        EQ(boolean->max_frame_size, std::size_t(25));
    }

    CASE("a nominal tile larger than the raster uses its clipped size")
    const std::uint64_t prior_limit = rumi::max_frame_bytes();
    rumi::set_max_frame_bytes(64 * 64 * 2);
    auto clipped = rumi::parse_blob(make_blob(
        64, 64, 16384, 3, std::vector<std::uint32_t>(3, 5)));
    rumi::set_max_frame_bytes(prior_limit);
    OK(clipped.has_value());
    if (clipped) EQ(clipped->max_frame_size, std::size_t(64 * 64 * 2));

    CASE("a malformed blob is refused")
    auto bad_magic = make_blob(32, 32, 16, 1, {1, 2, 3, 4});
    std::uint32_t wrong = 0xDEADBEEF;
    std::memcpy(bad_magic.data(), &wrong, 4);
    OK(!rumi::parse_blob(bad_magic).has_value());

    auto bad_version = make_blob(32, 32, 16, 1, {1, 2, 3, 4});
    std::uint16_t other = rumi::VERSION + 1;
    std::memcpy(bad_version.data() + 4, &other, 2);
    OK(!rumi::parse_blob(bad_version).has_value());

    auto short_blob = make_blob(32, 32, 16, 1, {1, 2, 3, 4});
    short_blob.pop_back();
    OK(!rumi::parse_blob(short_blob).has_value());

    OK(!rumi::parse_blob(make_blob(32, 32, 16, 1, {1, 0, 3, 4})).has_value());
    OK(!rumi::parse_blob(std::span<const std::byte>{}).has_value());

    CASE("constant counts cannot amplify a tiny blob into a huge allocation")
    rumi::BlobHeader constant{};
    constant.magic             = rumi::MAGIC;
    constant.version           = rumi::VERSION;
    constant.time_count        = 1;
    constant.image_width       = 385896268;  // minimized fuzz regression
    constant.image_length      = 262144;
    constant.tile_width        = 11567;
    constant.tile_length       = 55040;
    constant.samples_per_pixel = 11016;
    constant.bits_per_sample   = 1;
    constant.sample_format     = 1;
    constant.count_min         = 65536;
    std::vector<std::byte> tiny(rumi::HEADER_SIZE);
    std::memcpy(tiny.data(), &constant, rumi::HEADER_SIZE);
    auto compact = rumi::parse_blob(tiny);
    OK(compact.has_value());
    if (compact) {
        OK(compact->frame_count > 500000000u);
        OK(compact->frame_byte_counts.empty());
        OK(compact->frame_offsets.empty());
        EQ(compact->frame_byte_count(123), 65536u);
        EQ(compact->frame_offset(123),
           compact->base_frame_offset + std::uint64_t(123) * 65536);
        const int first_band[] = {1};
        const int one_time[] = {1};
        const auto ranges = rumi::plan_ranges(*compact, one_time, first_band,
                                               0, 1, 0, 1);
        EQ(ranges.size(), std::size_t(1));
        if (!ranges.empty()) {
            EQ(ranges[0].offset, compact->base_frame_offset);
            EQ(ranges[0].length, std::uint64_t(65536));
        }
    }

    CASE("a variable-count index is bounded before allocating")
    constexpr std::uint32_t too_many = static_cast<std::uint32_t>(
        rumi::MAX_PARSED_INDEX_BYTES
        / (sizeof(std::uint32_t) + sizeof(std::uint64_t)) + 1);
    rumi::BlobHeader variable{};
    variable.magic             = rumi::MAGIC;
    variable.version           = rumi::VERSION;
    variable.time_count        = 1;
    variable.image_width       = too_many;
    variable.image_length      = 1;
    variable.tile_width        = 1;
    variable.tile_length       = 1;
    variable.samples_per_pixel = 1;
    variable.bits_per_sample   = 8;
    variable.sample_format     = 1;
    variable.count_min         = 1;
    variable.count_bits        = 1;
    std::vector<std::byte> bounded(
        rumi::HEADER_SIZE + (std::size_t(too_many) + 7) / 8);
    std::memcpy(bounded.data(), &variable, rumi::HEADER_SIZE);
    bounded[rumi::HEADER_SIZE] = std::byte{1};
    auto rejected = rumi::parse_blob(bounded);
    OK(!rejected.has_value());
    if (!rejected) OK(rejected.error() == rumi::ParseError::index_too_large);

    CASE("the writer and parser share the variable-index boundary")
    constexpr std::uint64_t largest = rumi::MAX_PARSED_INDEX_BYTES
                                    / (sizeof(std::uint32_t)
                                       + sizeof(std::uint64_t));
    OK(rumi::expanded_index_fits(largest, 1));
    OK(!rumi::expanded_index_fits(largest + 1, 1));
    OK(rumi::expanded_index_fits(largest + 1, 0));
}

// Independent frame-count unpacker used to verify the parser.
std::vector<std::uint32_t> unpack_by_hand(const std::vector<std::byte>& blob,
                                          std::size_t n)
{
    rumi::BlobHeader bh{};
    std::memcpy(&bh, blob.data(), rumi::HEADER_SIZE);

    std::vector<std::uint32_t> out(n);
    for (std::size_t i = 0; i < n; ++i) {
        std::uint64_t v = 0;
        for (std::uint8_t k = 0; k < bh.count_bits; ++k) {
            const std::uint64_t bit = std::uint64_t(i) * bh.count_bits + k;
            const auto byte = std::to_integer<unsigned>(
                blob[rumi::HEADER_SIZE + std::size_t(bit / 8)]);
            if ((byte >> (bit % 8)) & 1u) v |= std::uint64_t(1) << k;
        }
        out[i] = static_cast<std::uint32_t>(bh.count_min + v);
    }
    return out;
}

std::uint32_t next_random(std::uint64_t& state)
{
    state = state * 6364136223846793005ull + 1442695040888963407ull;
    return static_cast<std::uint32_t>(state >> 32);
}

void test_count_packing()
{
    CASE("counts survive every width from 0 to 32")
    std::uint64_t rng = 20260813;
    for (int bits = 0; bits <= 32; ++bits) {
        // For nonzero widths, 96 residuals cross multiple byte boundaries.
        std::vector<std::uint32_t> counts(96);
        // Set the top required bit without overflowing the 32-bit case after
        // adding count_min.
        const std::uint64_t top = bits == 0 ? 0 : std::uint64_t(1) << (bits - 1);
        for (auto& c : counts) {
            c = static_cast<std::uint32_t>(
                1 + (bits == 0 ? 0 : next_random(rng) % (top + 1)));
        }
        counts[0] = 1;                                             // the minimum
        if (bits > 0) counts[1] = static_cast<std::uint32_t>(1 + top);  // the width

        const auto cp = rumi::plan_counts(counts);
        EQ(int(cp.bits), bits);
        EQ(cp.bytes, (counts.size() * std::size_t(bits) + 7) / 8);

        auto blob = make_blob(64, 64, 16, 6, counts);
        EQ(blob.size(), rumi::HEADER_SIZE + cp.bytes);
        OK(unpack_by_hand(blob, counts.size()) == counts);

        auto h = rumi::parse_blob(blob);
        OK(h.has_value());
        if (h) OK(h->frame_byte_counts == counts);
    }

    CASE("equal counts need no bits and no bytes")
    auto flat = make_blob(32, 32, 16, 1, {7, 7, 7, 7});
    EQ(flat.size(), rumi::HEADER_SIZE);
    auto fh = rumi::parse_blob(flat);
    OK(fh.has_value());
    if (fh) {
        EQ(fh->frame_byte_counts[3], 7u);
        EQ(fh->frame_offset(3), rumi::derived_base_offset(1, 4) + 21);
    }

    CASE("a single frame is always the flat case")
    auto one = make_blob(16, 16, 16, 1, {1234});
    EQ(one.size(), rumi::HEADER_SIZE);
    auto oh = rumi::parse_blob(one);
    OK(oh.has_value());
    if (oh) EQ(oh->frame_byte_counts[0], 1234u);

    CASE("the same counts always give the same bytes")
    const std::vector<std::uint32_t> twice{9, 400000, 17, 250};
    OK(make_blob(32, 32, 16, 1, twice) == make_blob(32, 32, 16, 1, twice));

    CASE("a width wider than the counts need is refused")
    // Counts 40..47 require three bits; encode them with a non-canonical four.
    const std::vector<std::uint32_t> counts{40, 41, 42, 47};
    auto wide = make_blob(32, 32, 16, 1, counts);
    {
        rumi::BlobHeader bh{};
        std::memcpy(&bh, wide.data(), rumi::HEADER_SIZE);
        EQ(int(bh.count_bits), 3);
        bh.count_bits = 4;
        rumi::CountPacking cp{bh.count_min, 4, (counts.size() * 4 + 7) / 8};
        wide.resize(rumi::HEADER_SIZE + cp.bytes);
        std::memcpy(wide.data(), &bh, rumi::HEADER_SIZE);
        rumi::pack_counts(counts, cp, wide.data() + rumi::HEADER_SIZE);
    }
    OK(!rumi::parse_blob(wide).has_value());

    CASE("a minimum below the smallest count is refused")
    auto low = make_blob(32, 32, 16, 1, counts);
    {
        rumi::BlobHeader bh{};
        std::memcpy(&bh, low.data(), rumi::HEADER_SIZE);
        rumi::CountPacking cp{bh.count_min - 8, 6, (counts.size() * 6 + 7) / 8};
        low.resize(rumi::HEADER_SIZE + cp.bytes);
        bh.count_min  = cp.min;
        bh.count_bits = cp.bits;
        std::memcpy(low.data(), &bh, rumi::HEADER_SIZE);
        rumi::pack_counts(counts, cp, low.data() + rumi::HEADER_SIZE);
    }
    OK(!rumi::parse_blob(low).has_value());

    CASE("spare bits in the last byte must be clear")
    auto spare = make_blob(32, 32, 16, 1, counts);   // 4 x 3 bits, 4 bits spare
    spare.back() |= std::byte{0x80};
    OK(!rumi::parse_blob(spare).has_value());

    CASE("a width above 32 is refused")
    auto huge = make_blob(32, 32, 16, 1, counts);
    huge[rumi::HEADER_SIZE - 1] = std::byte{33};
    OK(!rumi::parse_blob(huge).has_value());

    CASE("frame_unit names a layout and nothing else")
    auto bad_unit = make_blob(32, 32, 16, 1, counts);
    bad_unit[26] = std::byte{0xFF};   // bits no axis claims
    OK(!rumi::parse_blob(bad_unit).has_value());

    // Cell layouts have one count per grid position. Their internal axis order
    // does not change header parsing.
    for (std::uint8_t unit : {UNIT_AHW, UNIT_HWA}) {
        auto cell = make_blob(32, 32, 16, 3, std::vector<std::uint32_t>(4, 9));
        cell[26] = std::byte{unit};
        auto cp = rumi::parse_blob(cell);
        OK(cp.has_value());
        if (cp) {
            EQ(cp->frame_unit, unit);
            EQ(cp->frame_count, 4u);
            EQ(cp->frame_index(1, 1, 0, 0), 3u);
            EQ(cp->frame_index(1, 1, 2, 0), 3u);  // band is ignored here
        }
    }

    CASE("a count of zero is refused whichever side it comes from")
    OK(!rumi::parse_blob(make_blob(32, 32, 16, 1, {1, 0, 3, 4})).has_value());
    OK(!rumi::parse_blob(make_blob(32, 32, 16, 1, {0, 0, 0, 0})).has_value());
}

void write_read_check(std::uint32_t w, std::uint32_t h, std::uint16_t tile,
                std::uint16_t bands, std::uint64_t seed, bool geo)
{
    std::mt19937_64 rng(seed);
    const std::size_t across = (w + tile - 1) / tile;
    const std::size_t down   = (h + tile - 1) / tile;
    const std::size_t n      = across * down * bands;

    std::vector<std::vector<unsigned char>> payload(n);
    std::vector<const unsigned char*> ptrs(n);
    std::vector<std::size_t> sizes(n);
    for (std::size_t i = 0; i < n; ++i) {
        payload[i].resize(40 + rng() % 900);
        for (auto& b : payload[i]) b = (unsigned char)(rng() & 0xFF);
        ptrs[i]  = payload[i].data();
        sizes[i] = payload[i].size();
    }

    const double tf[6] = {10, 0, 500000, 0, -10, 8000000};
    rumi::WriteDesc d{};
    d.image_width = w; d.image_length = h; d.tile_size = tile;
    d.samples_per_pixel = bands; d.dtype = RUMI_DT_UINT16;
    if (geo) { d.transform = tf; d.epsg = 32718; }
    label(d);

    char path[64];
    std::snprintf(path, sizeof path, "/tmp/e2e_%llu.rumi", (unsigned long long)seed);

    auto written = rumi::write_file(path, d, ptrs.data(), sizes.data(), n);
    if (!written) { fail(__LINE__, "write: " + written.error().message); return; }

    auto rebuilt = rumi::build_blob_from_file(path);
    if (!rebuilt) { fail(__LINE__, "reread: " + rebuilt.error().message); return; }

    OK(*written == *rebuilt);                       // same canonical header
    // count_bits is the final byte of the fixed header.
    OK(written->size() == rumi::HEADER_SIZE
          + (n * (std::size_t)std::to_integer<unsigned>(
                     (*written)[rumi::HEADER_SIZE - 1]) + 7) / 8);

    auto ph = rumi::parse_blob(*written);
    OK(ph.has_value());
    if (!ph) return;

    OK(ph->frame_count == n);
    for (std::size_t i = 0; i < n; ++i) OK(ph->frame_byte_counts[i] == sizes[i]);

    // Reconstructed offsets must point to the written payloads.
    std::FILE* f = std::fopen(path, "rb");
    OK(f != nullptr);
    if (!f) return;
    for (std::size_t i = 0; i < n; ++i) {
        std::vector<unsigned char> got(sizes[i]);
        std::fseek(f, (long)ph->frame_offset((std::uint32_t)i), SEEK_SET);
        OK(std::fread(got.data(), 1, sizes[i], f) == sizes[i]);
        OK(got == payload[i]);
    }
    // Frame data ends where the trailer begins, and the file ends with it.
    auto trailer = rumi::encode_trailer(d.trailer, bands, d.time_count);
    OK(trailer.has_value());
    std::fseek(f, 0, SEEK_END);
    if (trailer) {
        OK((std::uint64_t)std::ftell(f) == ph->data_end() + trailer->size());
    }
    std::fclose(f);
    std::remove(path);
}


void test_write_then_read_back()
{
    CASE("a written file rereads to the same blob, and the offsets are real")
    write_read_check(32,   32,  16,  1, 1, false);
    write_read_check(64,   32,  16,  3, 2, true);
    write_read_check(1024, 768, 64,  4, 3, true);
    write_read_check(100,  100, 16,  7, 4, true);   // ragged edges, over four bands
    write_read_check(16,   16,  16,  1, 5, false);  // one tile, so count_bits is 0
    write_read_check(512,  512, 512, 13, 6, true);  // one cell, thirteen bands
}

void test_plan_ranges()
{
    CASE("a window names exactly the tiles it touches")
    auto h = rumi::parse_blob(make_blob(64, 64, 16, 2,
                                        std::vector<std::uint32_t>(32, 100)));
    OK(h.has_value());
    if (!h) return;

    const int one_band[] = {1};
    const int one_time[] = {1};
    auto r = rumi::plan_ranges(*h, one_time, one_band, 0, 16, 0, 16);
    EQ(r.size(), std::size_t(1));
    if (!r.empty()) {
        EQ(r[0].offset, h->frame_offset(h->frame_index(0, 0, 0, 0)));
        EQ(r[0].length, std::uint64_t(100));
    }

    CASE("a window that straddles four tiles asks for four, per band")
    auto four = rumi::plan_ranges(*h, one_time, one_band, 8, 16, 8, 16);
    EQ(four.size(), std::size_t(4));
    const int both[] = {1, 2};
    EQ(rumi::plan_ranges(*h, one_time, both, 8, 16, 8, 16).size(), std::size_t(8));

    CASE("the whole image asks for every frame")
    EQ(rumi::plan_ranges(*h, one_time, both, 0, 64, 0, 64).size(), std::size_t(32));

    CASE("range limits count only axes that index separate frames")
    auto cell_blob = make_blob(
        1024, 1024, 16, 2, std::vector<std::uint32_t>(4096, 100));
    rumi::BlobHeader cell_header{};
    std::memcpy(&cell_header, cell_blob.data(), sizeof(cell_header));
    cell_header.time_count = 100;
    cell_header.frame_unit = 3;  // b t h w: both axes live inside each frame.
    std::memcpy(cell_blob.data(), &cell_header, sizeof(cell_header));
    auto cell = rumi::parse_blob(cell_blob);
    OK(cell.has_value());
    if (cell) {
        std::vector<int> all_times(100);
        for (int i = 0; i < 100; ++i) all_times[i] = i + 1;
        const std::uint64_t prior_limit = rumi::max_frame_bytes();
        rumi::set_max_frame_bytes(1024 * 1024);
        auto planned = rumi::plan_ranges_checked(
            *cell, all_times, both, 0, 1024, 0, 1024);
        rumi::set_max_frame_bytes(prior_limit);
        OK(planned.has_value());
        if (planned) EQ(planned->size(), std::size_t(4096));
    }

}

void test_plan_ranges_c_api_rejects_invalid_requests()
{
    CASE("the range C API rejects invalid bands and windows")
    auto blob = make_blob(64, 64, 16, 2,
                          std::vector<std::uint32_t>(32, 100));
    rumi_spec* spec = nullptr;
    EQ(rumi_spec_parse(reinterpret_cast<const unsigned char*>(blob.data()),
                       blob.size(), &spec), RUMI_OK);
    if (!spec) return;

    rumi_range* ranges = nullptr;
    std::size_t count = 0;
    const int bad_band[] = {999};
    EQ(rumi_plan_ranges(spec, nullptr, 0, bad_band, 1, 0, 1, 0, 1,
                        &ranges, &count), RUMI_ERR_INVALID);
    OK(std::strcmp(rumi_last_error(),
                   "bands selects the 999th band, but this file has 2") == 0);
    EQ(rumi_plan_ranges(spec, nullptr, 0, nullptr, 0, -1, 1, 0, 1,
                        &ranges, &count), RUMI_ERR_INVALID);
    EQ(rumi_plan_ranges(spec, nullptr, 0, nullptr, 0, 0, 65, 0, 64,
                        &ranges, &count), RUMI_ERR_INVALID);
    EQ(rumi_plan_ranges(spec, nullptr, 0, bad_band, 0, 0, 1, 0, 1,
                        &ranges, &count), RUMI_ERR_INVALID);

    rumi_spec_destroy(spec);
}

void test_read_c_api_rejects_invalid_requests()
{
    CASE("the read C API rejects invalid selections")
    constexpr std::size_t n = 4;
    std::vector<std::vector<unsigned char>> payload(n);
    std::vector<const unsigned char*> ptrs(n);
    std::vector<std::size_t> sizes(n);
    for (std::size_t i = 0; i < n; ++i) {
        payload[i].assign(64, static_cast<unsigned char>(i));
        ptrs[i]  = payload[i].data();
        sizes[i] = payload[i].size();
    }

    rumi::WriteDesc desc{};
    desc.image_width       = 32;
    desc.image_length      = 32;
    desc.tile_size         = 16;
    desc.samples_per_pixel = 1;
    desc.dtype             = RUMI_DT_UINT16;
    label(desc);

    const std::string path = "/tmp/rumi_capi_guard_"
                           + std::to_string(std::random_device{}()) + ".rumi";
    auto blob = rumi::write_file(path.c_str(), desc, ptrs.data(), sizes.data(), n);
    if (!blob) {
        std::remove(path.c_str());
        fail(__LINE__, "write: " + blob.error().message);
        return;
    }

    rumi_spec* spec = nullptr;
    EQ(rumi_spec_parse(reinterpret_cast<const unsigned char*>(blob->data()),
                       blob->size(), &spec), RUMI_OK);
    rumi_source* src = nullptr;
    EQ(rumi_source_file(path.c_str(), &src), RUMI_OK);
    if (!spec || !src) {
        rumi_spec_destroy(spec);
        rumi_source_free(src);
        std::remove(path.c_str());
        return;
    }

    std::vector<std::uint16_t> dst(32 * 32);
    const std::size_t dst_size = dst.size() * sizeof(std::uint16_t);
    auto read = [&](const int* bands, std::size_t n_bands,
                    const int* times, std::size_t n_times,
                    int y_off, int y_size, int x_off, int x_size) {
        return rumi_read(src, spec, times, n_times, bands, n_bands,
                         y_off, y_size, x_off, x_size, nullptr,
                         dst.data(), dst_size);
    };
    auto rejects = [&](rumi_status status, const char* message) {
        EQ(status, RUMI_ERR_INVALID);
        const char* error = rumi_last_error();
        OK(error != nullptr && std::strstr(error, message) != nullptr);
    };

    const int zero = 0, past = 2, band1 = 1, time2 = 2;
    rejects(read(&zero, 1, nullptr, 0, 0, 32, 0, 32),
            "bands selects a band before the first");
    rejects(read(&past, 1, nullptr, 0, 0, 32, 0, 32),
            "bands selects the 2nd band, but this file has 1");
    rejects(read(&band1, 1, &time2, 1, 0, 32, 0, 32),
            "time selects the 2nd time step, but this file has 1");
    rejects(read(&band1, 0, nullptr, 0, 0, 32, 0, 32),
            "bands selects no band");
    rejects(read(nullptr, 1, nullptr, 0, 0, 32, 0, 32),
            "bands is NULL but n_bands is not zero");
    rejects(read(&band1, 1, nullptr, 0, 0, 32, 30, 4),
            "the window extends past the image, which is 32 rows by 32 columns");
    rejects(read(&band1, 1, nullptr, 0, -1, 32, 0, 32),
            "the window starts before the image");
    rejects(read(&band1, 1, nullptr, 0, 0, 0, 0, 32),
            "must be positive");
    // Bounds are checked before the destination, so a past window names them.
    rejects(read(&band1, 1, nullptr, 0, 0, 33, 0, 32),
            "extends past the image");
    rejects(rumi_read(src, spec, nullptr, 0, &band1, 1, 0, 32, 0, 32, nullptr,
                      dst.data(), dst_size - 1),
            "dst buffer too small");

    rumi_layout layout{};
    std::size_t need = 0;
    EQ(rumi_read_layout(spec, nullptr, 0, &band1, 1, 4, 8, 2, 16, nullptr,
                        &layout, &need), RUMI_OK);
    EQ(layout.ndim, 3);
    EQ(layout.shape[0], 1);
    EQ(layout.shape[1], 8);
    EQ(layout.shape[2], 16);
    EQ(need, std::size_t{8 * 16 * sizeof(std::uint16_t)});
    rejects(rumi_read_layout(spec, nullptr, 0, &past, 1, 0, 32, 0, 32, nullptr,
                             &layout, nullptr),
            "bands selects the 2nd band");

    const rumi_read_item items[] = {{src, spec, 0, 0}, {src, spec, 0, 24}};
    EQ(rumi_read_many_layout(items, 1, nullptr, 0, nullptr, 0, 8, 8, nullptr,
                             &layout, &need), RUMI_OK);
    EQ(layout.ndim, 4);
    EQ(layout.shape[0], 1);
    rejects(rumi_read_many_layout(items, 2, nullptr, 0, nullptr, 0, 16, 16,
                                  nullptr, &layout, &need),
            "item 2: the window extends past the image");

    rumi_source_free(src);
    rumi_spec_destroy(spec);
    std::remove(path.c_str());
}

void test_dtype_table()
{
    CASE("every dtype round trips through its sample encoding")
    std::size_t n = 0;
    const rumi_dtype_info* rows = rumi::dtype_table(&n);
    OK(n > 0);
    for (std::size_t i = 0; i < n; ++i) {
        const auto back = rumi::sample_to_dtype(rows[i].sample_format,
                                                rows[i].bits);
        EQ(static_cast<int>(back), static_cast<int>(rows[i].code));
        EQ(rows[i].storage_bytes,
           std::uint8_t((rows[i].dl_bits * rows[i].dl_lanes + 7) / 8));
        OK(rows[i].component_bytes == rows[i].storage_bytes ||
           rows[i].component_bytes * 2 == rows[i].storage_bytes);
        OK(rows[i].component_bytes == 1 || rows[i].component_bytes == 2 ||
           rows[i].component_bytes == 4 || rows[i].component_bytes == 8);
        OK(rows[i].dl_lanes == 1);
        for (std::size_t j = i + 1; j < n; ++j) {
            OK(rows[i].sample_format != rows[j].sample_format ||
               rows[i].bits != rows[j].bits);
        }
    }
    OK(rumi::sample_to_dtype(1, 3) == RUMI_DT_UNKNOWN);
    OK(rumi::sample_to_dtype(99, 8) == RUMI_DT_UNKNOWN);
    EQ(rumi::dtype_size(RUMI_DT_BOOL), std::size_t(1));

    const rumi_dtype_info* public_rows = nullptr;
    EQ(rumi_dtype_registry(&public_rows), n);
    OK(public_rows == rows);
    EQ(rumi_dtype_info_size(), sizeof(rumi_dtype_info));

    CASE("sample validation is specific to boolean bytes")
    const std::uint8_t booleans[] = {0, 1};
    const std::uint8_t invalid[]  = {2};
    const std::uint8_t ordinary[] = {255};
    EQ(rumi_check_samples(booleans, sizeof booleans, RUMI_DT_BOOL), RUMI_OK);
    EQ(rumi_check_samples(invalid, sizeof invalid, RUMI_DT_BOOL),
       RUMI_ERR_INVALID);
    EQ(rumi_check_samples(ordinary, sizeof ordinary, RUMI_DT_UINT8), RUMI_OK);
    EQ(rumi_check_samples(ordinary, sizeof ordinary, RUMI_DT_UNKNOWN),
       RUMI_ERR_INVALID);
}

void test_dlpack_wrappers()
{
    CASE("bool has byte storage and the DLPack bool type")
    void* data = rumi::allocate_dlpack_data(3);
    const std::int64_t shape[] = {3};
    DLManagedTensorVersioned* tensor =
        rumi::build_dlpack(data, RUMI_DT_BOOL, shape, 1);
    OK(tensor != nullptr);
    if (!tensor) {
        rumi::free_dlpack_data(data);
        return;
    }
    EQ(tensor->dl_tensor.dtype.code, std::uint8_t(kDLBool));
    EQ(tensor->dl_tensor.dtype.bits, std::uint8_t(8));
    EQ(tensor->dl_tensor.dtype.lanes, std::uint16_t(1));
    OK(tensor->flags == 0);
    DLManagedTensor* bool_legacy = rumi_dlpack_legacy(tensor);
    OK(bool_legacy != nullptr);
    if (bool_legacy) bool_legacy->deleter(bool_legacy);
    else rumi_dlpack_free(tensor);

    CASE("a legacy DLPack wrapper owns the versioned tensor")
    data = rumi::allocate_dlpack_data(4 * sizeof(std::uint16_t));
    const std::int64_t legacy_shape[] = {4};
    tensor = rumi::build_dlpack(data, RUMI_DT_UINT16, legacy_shape, 1);
    OK(tensor != nullptr);
    if (!tensor) {
        rumi::free_dlpack_data(data);
        return;
    }

    DLManagedTensor* legacy = rumi_dlpack_legacy(tensor);
    OK(legacy != nullptr);
    if (!legacy) {
        rumi_dlpack_free(tensor);
        return;
    }
    OK(legacy->dl_tensor.data == data);
    EQ(legacy->dl_tensor.ndim, 1);
    EQ(legacy->dl_tensor.shape[0], std::int64_t(4));
    OK(legacy->manager_ctx == tensor);
    OK(legacy->deleter == rumi_dlpack_legacy_free);
    legacy->deleter(legacy);
}

// Only the name and pointer matter to the destructor.
struct FakeCapsule {
    const char* name;
    void*       pointer;
};

int fake_is_valid(void* capsule, const char* name)
{
    const auto* c = static_cast<FakeCapsule*>(capsule);
    return c->pointer && std::strcmp(c->name, name) == 0;
}

void* fake_pointer(void* capsule, const char*)
{
    return static_cast<FakeCapsule*>(capsule)->pointer;
}

int g_deleted = 0;

void count_delete(DLManagedTensorVersioned*) { ++g_deleted; }

void test_dlpack_capsule_destructor()
{
    CASE("the capsule destructor frees only a capsule no consumer took")
    DLManagedTensorVersioned tensor{};
    tensor.deleter = count_delete;
    FakeCapsule capsule{"dltensor_versioned", &tensor};

    g_deleted = 0;
    rumi_dlpack_capsule_api(nullptr, nullptr);
    rumi_dlpack_capsule_destructor(&capsule);
    EQ(g_deleted, 0);

    rumi_dlpack_capsule_api(fake_is_valid, fake_pointer);
    rumi_dlpack_capsule_destructor(&capsule);
    EQ(g_deleted, 1);

    capsule.name = "used_dltensor_versioned";
    rumi_dlpack_capsule_destructor(&capsule);
    EQ(g_deleted, 1);

    CASE("the capsule destructor frees a legacy wrapper and its tensor")
    void* data = rumi::allocate_dlpack_data(2 * sizeof(std::uint16_t));
    const std::int64_t shape[] = {2};
    DLManagedTensorVersioned* inner =
        rumi::build_dlpack(data, RUMI_DT_UINT16, shape, 1);
    OK(inner != nullptr);
    if (!inner) {
        rumi::free_dlpack_data(data);
        return;
    }
    DLManagedTensor* legacy = rumi_dlpack_legacy(inner);
    OK(legacy != nullptr);
    if (!legacy) {
        rumi_dlpack_free(inner);
        return;
    }
    FakeCapsule old{"dltensor", legacy};
    rumi_dlpack_capsule_destructor(&old);
    rumi_dlpack_capsule_api(nullptr, nullptr);
}

// Pinning is tested in isolated Python processes.
void test_checksum_verification()
{
    CASE("checksum verification is off by default and stays settable")
    OK(!rumi::checksum_verification());
    OK(rumi::set_checksum_verification(true));
    OK(rumi::checksum_verification());
    OK(!rumi::set_checksum_verification(false));
    OK(!rumi::checksum_verification());

    CASE("the C API validates values and output pointers")
    EQ(rumi_set_checksum_verification(2), RUMI_ERR_INVALID);
    EQ(rumi_get_checksum_verification(nullptr), RUMI_ERR_INVALID);
    int value = -1;
    EQ(rumi_get_checksum_verification(&value), RUMI_OK);
    EQ(value, 0);
}

// These checks run before pool creation. Pinned behavior is tested in isolated
// Python processes.
void test_thread_count()
{
    CASE("the thread count moves until the pool exists")
    OK(rumi::global_thread_pool_size() == 0);
    EQ(rumi::set_num_threads(4), 4);
    EQ(rumi::num_threads(), 4);
    // Out-of-range values are clamped.
    EQ(rumi::set_num_threads(0), 1);
    EQ(rumi::set_num_threads(1 << 20), 1024);
    EQ(rumi::num_threads(), 1024);
    EQ(rumi::set_num_threads(1), 1);

    CASE("the C API validates values and output pointers")
    EQ(rumi_set_num_threads(0), RUMI_ERR_INVALID);
    EQ(rumi_get_num_threads(nullptr), RUMI_ERR_INVALID);
    int value = 0;
    EQ(rumi_get_num_threads(&value), RUMI_OK);
    EQ(value, 1);
}

#if !defined(_WIN32) && !defined(RUMI_TSAN)
void test_gpu_thread_count()
{
    CASE("a GPU context pins the process-wide thread count")
    const pid_t child = ::fork();
    if (child == 0) {
        const bool ok = rumi::set_num_threads(4) == 4
                     && rumi::detail::pinned_thread_count() == 0
                     && rumi::detail::pin_thread_count(4) == 4
                     && rumi::detail::pinned_thread_count() == 4
                     && rumi::detail::pin_thread_count(2) == 4
                     && rumi::set_num_threads(2) == 4;
        ::_exit(ok ? 0 : 1);
    }
    int status = 0;
    OK(child > 0);
    if (child > 0) {
        OK(::waitpid(child, &status, 0) == child);
        OK(WIFEXITED(status));
        if (WIFEXITED(status)) EQ(WEXITSTATUS(status), 0);
    }
}
#endif

void test_failed_pool_construction_releases_the_count()
{
    CASE("a failed pool construction releases its thread count")
    EQ(rumi::set_num_threads(4), 4);
    bool threw = false;
    try {
        (void) rumi::global_thread_pool(
            [] { return rumi::detail::reserve_thread_count(0); },
            [](unsigned n) { rumi::detail::rollback_thread_count(n); },
            [](unsigned) -> rumi::ThreadPool* { throw std::bad_alloc{}; });
    } catch (const std::bad_alloc&) {
        threw = true;
    }
    OK(threw);
    EQ(rumi::global_thread_pool_size(), 0u);
    // Rollback must leave the count configurable.
    EQ(rumi::set_num_threads(2), 2);
}

#if !defined(_WIN32) && !defined(RUMI_TSAN)
void test_fork_ignores_an_inherited_construction_lock()
{
    CASE("a forked child never touches the parent's construction mutex")
    rumi::detail::PoolSlot& slot = rumi::detail::process_pool_slot();
    std::atomic<bool> locked{false};
    std::atomic<bool> release{false};
    std::thread blocker([&] {
        std::lock_guard guard(slot.make);
        locked.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    });
    while (!locked.load(std::memory_order_acquire)) std::this_thread::yield();

    const pid_t child = ::fork();
    if (child == 0) {
        rumi::ThreadPool* pool = rumi::global_thread_pool(
            [] { return rumi::detail::reserve_thread_count(2); },
            [](unsigned n) { rumi::detail::rollback_thread_count(n); });
        const bool ok = pool != nullptr
                     && rumi::global_thread_pool_size() == 2;
        ::_exit(ok ? 0 : 1);
    }

    bool exited = child < 0;
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now()
                        + std::chrono::seconds(10);
    while (child > 0 && std::chrono::steady_clock::now() < deadline) {
        const pid_t done = ::waitpid(child, &status, WNOHANG);
        if (done == child) {
            exited = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (child > 0 && !exited) {
        (void) ::kill(child, SIGKILL);
        (void) ::waitpid(child, &status, 0);
    }
    release.store(true, std::memory_order_release);
    blocker.join();

    OK(child > 0);
    OK(exited);
    if (child > 0 && exited) {
        OK(WIFEXITED(status));
        if (WIFEXITED(status)) EQ(WEXITSTATUS(status), 0);
    }
}
#endif

void test_concurrent_global_pool_construction()
{
    CASE("concurrent callers publish one process-global pool")
    constexpr int callers = 16;
    EQ(rumi::set_num_threads(4), 4);

    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<rumi::ThreadPool*> seen(callers);
    std::vector<std::thread> threads;
    threads.reserve(callers);
    for (int i = 0; i < callers; ++i) {
        threads.emplace_back([&, i] {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            seen[i] = rumi::global_thread_pool(
                [] { return rumi::detail::reserve_thread_count(0); },
                [](unsigned n) { rumi::detail::rollback_thread_count(n); });
        });
    }
    while (ready.load(std::memory_order_acquire) != callers) {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    for (std::thread& thread : threads) thread.join();

    OK(seen[0] != nullptr);
    for (rumi::ThreadPool* pool : seen) OK(pool == seen[0]);
    EQ(rumi::global_thread_pool_size(), 4u);
    EQ(rumi::num_threads(), 4);
    EQ(rumi::set_num_threads(2), 4);
}

void test_pinned_configuration_status()
{
    CASE("pinned configuration has a distinct C status")
    int threads = 0;
    EQ(rumi_get_num_threads(&threads), RUMI_OK);
    EQ(rumi_set_num_threads(threads == 1 ? 2 : 1), RUMI_ERR_STATE);

    int checksums = 0;
    EQ(rumi_get_checksum_verification(&checksums), RUMI_OK);
    EQ(rumi_set_checksum_verification(checksums == 0 ? 1 : 0),
       RUMI_ERR_STATE);
}

void test_thread_pool_batches()
{
    CASE("a batch owns its submitted jobs until they finish")
    rumi::ThreadPool pool(4);
    std::atomic<int> ran{0};
    {
        rumi::ThreadPool::Batch batch(pool);
        for (int i = 0; i < 1000; ++i) {
            batch.submit([&ran] { ran.fetch_add(1, std::memory_order_relaxed); });
        }
        // Batch destruction waits for jobs that capture its state.
    }
    EQ(ran.load(std::memory_order_relaxed), 1000);

    CASE("a batch job releases its captures before wait returns")
    std::atomic<bool> released{false};
    {
        rumi::ThreadPool::Batch batch(pool);
        // Slow deletion makes release order observable.
        std::shared_ptr<int> held(new int(0), [&released](int* p) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            delete p;
            released.store(true);
        });
        batch.submit([held = std::move(held)] { (void) held; });
        batch.wait();
        OK(released.load());
        // Keep the flag alive until a late deleter finishes.
        while (!released.load()) std::this_thread::yield();
    }
}

}  // namespace



// Frame-pattern grammar and format constraints.
void test_frame_pattern()
{
    CASE("the three layouts a pattern can name")
    struct { const char* text; std::uint8_t unit; const char* layout; } good[] = {
        {"b (row h) (col w) -> row col (b h w)", UNIT_AHW, "b h w"},
        {"b (row h) (col w) -> row col b (h w)", UNIT_HW,  "h w"},
        {"b (row h) (col w) -> row col (h w b)", UNIT_HWA, "h w b"},
        // Spatial split names are user-defined.
        {"b (r th) (c tw) -> r c (b th tw)",     UNIT_AHW, "b h w"},
        // Input axes may appear in any order.
        {"(row h) (col w) b -> row col (b h w)", UNIT_AHW, "b h w"},
        // Whitespace is insignificant.
        {"  b ( row h )(col w)->row col( b h w ) ", UNIT_AHW, "b h w"},
    };
    for (const auto& g : good) {
        auto p = rumi::compile_frame_pattern(g.text);
        OK(p.has_value());
        if (!p) continue;
        auto unit = rumi::frame_unit_for(*p, 3, 1);
        OK(unit.has_value());
        if (!unit) continue;
        EQ(*unit, g.unit);
        OK(rumi::unit_name(*unit, 3, 1) == std::string(g.layout));
    }

    CASE("the input order is reported, so a caller can reach canonical order")
    auto hwc = rumi::compile_frame_pattern("(row h) (col w) b -> row col (b h w)");
    OK(hwc.has_value());
    if (hwc) {
        EQ(hwc->input_ndim, std::size_t(3));
        EQ(hwc->input[0], std::uint8_t(rumi::AXIS_Y));
        EQ(hwc->input[1], std::uint8_t(rumi::AXIS_X));
        EQ(hwc->input[2], std::uint8_t(rumi::AXIS_BAND));
    }

    CASE("what a pattern may not say")
    struct { const char* text; const char* because; } bad[] = {
        {"b (row h) (col w) row col (b h w)",        "one '->'"},
        {"b (row h) (col w) -> row col (b h w) -> x","one '->'"},
        // Grid axes must lead in row/column order.
        {"b (row h) (col w) -> col row (b h w)",     "grid axes lead"},
        {"b (row h) (col w) -> row (b h w)",         "grid axes lead"},
        // The frame must be the trailing group.
        {"b (row h) (col w) -> (b h w) row col",     "must end in one"},
        {"b (row h) (col w) -> row col (h w) b",     "must end in one"},
        {"b (row h) (col w) -> row col b h w",       "must end in one"},
        // h and w remain adjacent and ordered.
        {"b (row h) (col w) -> row col (b w h)",     "adjacent"},
        {"b (row h) (col w) -> row col (h b w)",     "adjacent"},
        // h and w cannot become frame-index axes.
        {"b (row h) (col w) -> row col h (b w)",     "belongs to the tile"},
        // Output axes must be introduced by the input pattern.
        {"b (row h) (col w) -> row col ghost (b h w)", "never introduced"},
        {"b (row h) (col w) -> row col (b h z)",     "never introduced"},
        {"b (row h) (col w) -> row col (h w)",       "never placed"},
        {"b (row h) (col h) -> row col (b h h)",     "more than once"},
        // Invalid input-axis roles.
        {"y (row h) (col w) -> row col (b h w)",     "a frame may hold"},
        {"b (row h) -> row (b h)",                   "two split axes"},
        {"b (row h) (col w) (d z) -> row col (b h w)", "two split axes"},
        {"b (row h w) (col v) -> row col (b h w)",   "names two axes"},
        // Invalid grouping structure.
        {"b (row (h)) (col w) -> row col (b h w)",   "nested"},
        {"b (row h) (col w -> row col (b h w)",      "unbalanced"},
        {"b (row h) () -> row col (b h w)",          "empty group"},
        {"b (row h) (col w) -> row col (b h w!)",    "unexpected"},
    };
    for (const auto& b : bad) {
        auto p = rumi::compile_frame_pattern(b.text);
        OK(!p.has_value());
        if (!p && p.error().find(b.because) == std::string::npos) {
            fail(__LINE__, std::string(b.text) + " said \"" + p.error()
                         + "\", wanted it to mention \"" + b.because + "\"");
        }
    }

    CASE("a non-ASCII name is refused in available locales")
    // Latin-1 classifies 0xE9 as a letter.
    const char* was = std::setlocale(LC_CTYPE, nullptr);
    const std::string saved = was ? was : "C";
    auto utf8 = rumi::compile_frame_pattern(
        "b (row\xC3\xAA h) (col w) -> row\xC3\xAA col (b h w)");
    OK(!utf8 && utf8.error().find("unexpected byte 0xC3 in the input")
                    != std::string::npos);
    for (const char* locale : {"C", "fr_FR.ISO8859-1", "en_US.UTF-8"}) {
        if (!std::setlocale(LC_CTYPE, locale)) continue;
        auto accented = rumi::compile_frame_pattern(
            "b (row\xE9 h) (col w) -> row\xE9 col (b h w)");
        OK(!accented && accented.error().find("unexpected byte 0xE9 in the input")
                            != std::string::npos);
    }
    std::setlocale(LC_CTYPE, saved.c_str());

    CASE("a layout round trips through its name")
    for (std::uint8_t u : {UNIT_HW, UNIT_AHW, UNIT_HWA}) {
        auto back = rumi::unit_from_name(rumi::unit_name(u, 3, 1), 3, 1);
        OK(back.has_value());
        if (back) EQ(*back, u);
    }
    OK(rumi::unit_name(0xFF, 3, 1).empty());
    OK(!rumi::unit_from_name("b w h", 3, 1).has_value());

    CASE("the grid, the count and where each frame sits")
    // 130 x 100 with 32-pixel tiles gives a 5 x 4 grid and clipped edges.
    std::uint32_t across = 0, down = 0;
    auto n = rumi::frame_geometry(UNIT_HWA, 130, 100, 32, 3, 1,
                                  &across, &down);
    OK(n.has_value());
    EQ(across, 5u);
    EQ(down, 4u);
    if (n) EQ(*n, std::uint64_t(20));

    auto corner = rumi::frame_at_index(UNIT_HWA, 130, 100, 32, 3, 1, 19);
    OK(corner.has_value());
    if (corner) {
        EQ(corner->row, 3u);
        EQ(corner->col, 4u);
        EQ(corner->h, 4u);          // 100 - 3 * 32
        EQ(corner->w, 2u);          // 130 - 4 * 32
        EQ(corner->ndim, std::size_t(3));
        EQ(corner->dims[0], std::int64_t(4));
        EQ(corner->dims[1], std::int64_t(2));
        EQ(corner->dims[2], std::int64_t(3));
    }

    CASE("a frame holding one band makes the index walk bands too")
    auto tiles = rumi::frame_geometry(UNIT_HW, 130, 100, 32, 3, 1,
                                      nullptr, nullptr);
    OK(tiles.has_value());
    if (tiles) EQ(*tiles, std::uint64_t(60));
    auto t19 = rumi::frame_at_index(UNIT_HW, 130, 100, 32, 3, 1, 19);
    OK(t19.has_value());
    if (t19) {
        EQ(t19->band, 1u);          // 19 % 3
        EQ(t19->row, 1u);           // (19 / 3) / 5
        EQ(t19->col, 1u);
        EQ(t19->ndim, std::size_t(2));
    }

    CASE("geometry refuses what it cannot answer")
    OK(!rumi::frame_geometry(0xFF, 130, 100, 32, 3, 1, nullptr, nullptr));
    OK(!rumi::frame_geometry(UNIT_HW, 0, 100, 32, 3, 1, nullptr, nullptr));
    OK(!rumi::frame_geometry(UNIT_HW, 130, 100, 0, 3, 1, nullptr, nullptr));
    OK(!rumi::frame_geometry(UNIT_HW, 130, 100, 32, 0, 1, nullptr, nullptr));
    OK(!rumi::frame_at_index(UNIT_HW, 130, 100, 32, 3, 1, 60));
}


// frame_unit registry behavior across band and time extents.
void test_frame_unit_registry()
{
    using rumi::unit_name;
    using rumi::unit_valid_for;

    CASE("the C API rejects an invalid unit instead of returning no axes")
    std::uint8_t axes[2]{};
    int ndim = -1;
    EQ(rumi_unit_index_axes(255, 3, 1, axes, &ndim), RUMI_ERR_INVALID);

    CASE("a row that places one axis names whichever axis the raster has")
    OK(unit_name(1, 3, 1) == "b h w");
    OK(unit_name(1, 1, 3) == "t h w");
    OK(unit_name(2, 3, 1) == "h w b");
    OK(unit_name(2, 1, 3) == "h w t");
    // Single-axis units are invalid with zero or two non-spatial axes.
    OK(unit_name(1, 3, 3).empty());
    OK(unit_name(1, 1, 1).empty());

    CASE("a row that places two axes needs two to place")
    OK(unit_name(3, 2, 5) == "b t h w");
    OK(unit_name(4, 2, 5) == "t b h w");
    OK(unit_name(5, 2, 5) == "b h w t");
    OK(unit_name(6, 2, 5) == "t h w b");
    OK(unit_name(7, 2, 5) == "h w b t");
    OK(unit_name(8, 2, 5) == "h w t b");
    for (std::uint8_t u = 3; u <= 9; ++u) OK(!unit_valid_for(u, 3, 1));

    CASE("the second index order says nothing until there are two to order")
    OK(unit_valid_for(0, 1, 1));
    OK(!unit_valid_for(9, 3, 1));
    OK(!unit_valid_for(9, 1, 3));
    OK(unit_valid_for(9, 3, 3));
    OK(unit_name(9, 3, 3) == "h w");
    OK(!unit_valid_for(10, 3, 3));  // the registry ends at 9

    CASE("a layout naming an axis of extent one is the one that leaves it out")
    EQ(rumi::effective_unit(3, 2, 1), std::uint8_t(1));   // b t h w -> b h w
    EQ(rumi::effective_unit(4, 1, 5), std::uint8_t(1));   // t b h w -> t h w
    EQ(rumi::effective_unit(7, 2, 1), std::uint8_t(2));   // h w b t -> h w b
    EQ(rumi::effective_unit(8, 1, 5), std::uint8_t(2));   // h w t b -> h w t
    EQ(rumi::effective_unit(1, 1, 1), std::uint8_t(0));
    EQ(rumi::effective_unit(9, 3, 1), std::uint8_t(0));
    // With B > 1 and T > 1, units 0 and 9 remain distinct.
    EQ(rumi::effective_unit(9, 3, 3), std::uint8_t(9));
    EQ(rumi::effective_unit(0, 3, 3), std::uint8_t(0));

    CASE("the index walks what the frame does not hold")
    // 40 x 40 on a 16 tile is 3 x 3, with 2 bands over 5 steps.
    std::uint32_t across = 0, down = 0;
    auto cell = rumi::frame_geometry(3, 40, 40, 16, 2, 5, &across, &down);
    OK(cell.has_value());
    EQ(across, 3u);
    EQ(down, 3u);
    if (cell) EQ(*cell, std::uint64_t(9));
    auto tiles = rumi::frame_geometry(0, 40, 40, 16, 2, 5, nullptr, nullptr);
    OK(tiles.has_value());
    if (tiles) EQ(*tiles, std::uint64_t(9 * 2 * 5));

    CASE("both index orders reach every frame, and disagree on which")
    for (std::uint8_t unit : {std::uint8_t(0), std::uint8_t(9)}) {
        for (std::uint64_t i = 0; i < 90; ++i) {
            auto at = rumi::frame_at_index(unit, 40, 40, 16, 2, 5, i);
            OK(at.has_value());
            if (!at) continue;
            const std::uint64_t spatial = at->row * 3 + at->col;
            const std::uint64_t want = unit == 0
                ? (spatial * 2 + at->band) * 5 + at->time
                : (spatial * 5 + at->time) * 2 + at->band;
            EQ(want, i);
        }
    }
    // Frame 1 distinguishes the b/t index order of units 0 and 9.
    auto bt = rumi::frame_at_index(0, 40, 40, 16, 2, 5, 1);
    auto tb = rumi::frame_at_index(9, 40, 40, 16, 2, 5, 1);
    OK(bt.has_value() && tb.has_value());
    if (bt && tb) {
        EQ(bt->band, 0u);  EQ(bt->time, 1u);
        EQ(tb->band, 1u);  EQ(tb->time, 0u);
    }

    CASE("a cell frame arrives in the order its unit names")
    auto planar = rumi::frame_at_index(3, 40, 40, 16, 2, 5, 8);
    OK(planar.has_value());
    if (planar) {
        EQ(planar->ndim, std::size_t(4));
        EQ(planar->dims[0], std::int64_t(2));   // b
        EQ(planar->dims[1], std::int64_t(5));   // t
        EQ(planar->dims[2], std::int64_t(8));   // a ragged edge, 40 - 2 * 16
        EQ(planar->dims[3], std::int64_t(8));
    }
    auto chunky = rumi::frame_at_index(8, 40, 40, 16, 2, 5, 0);
    OK(chunky.has_value());
    if (chunky) {
        EQ(chunky->dims[0], std::int64_t(16));  // h
        EQ(chunky->dims[1], std::int64_t(16));  // w
        EQ(chunky->dims[2], std::int64_t(5));   // t
        EQ(chunky->dims[3], std::int64_t(2));   // b
    }

    CASE("a pattern names a unit only once the shape is known")
    auto p = rumi::compile_frame_pattern(
        "t b (row h) (col w) -> row col t b (h w)");
    OK(p.has_value());
    if (p) {
        EQ(p->index_ndim, std::size_t(2));
        EQ(p->index[0], std::uint8_t(rumi::AXIS_TIME));
        auto both = rumi::frame_unit_for(*p, 2, 5);
        OK(both.has_value());
        if (both) EQ(*both, std::uint8_t(9));
        // With T == 1, the second index order collapses to unit 0.
        auto flat = rumi::frame_unit_for(*p, 2, 1);
        OK(flat.has_value());
        if (flat) EQ(*flat, std::uint8_t(0));
    }
}

rumi::Trailer monthly_trailer()
{
    const int days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    rumi::Trailer trailer{{"x"}, {rumi::TIME_INSTANT, 86400, {}}};
    std::int64_t at = 18262;
    for (int k = 0; k < 60; ++k) {
        trailer.time.coords.push_back(at);
        at += days[k % 12];
    }
    return trailer;
}

void test_trailer_time()
{
    using rumi::TimeAxis;
    using rumi::Trailer;

    auto trip = [](const Trailer& t, std::uint16_t bands,
                   std::uint32_t steps) -> std::size_t {
        auto enc = rumi::encode_trailer(t, bands, steps);
        OK(enc.has_value());
        if (!enc) return 0;
        auto dec = rumi::decode_trailer(*enc, bands, steps);
        OK(dec.has_value());
        if (dec) {
            OK(dec->bands == t.bands);
            OK(dec->time.coords == t.time.coords);
            EQ(dec->time.type, t.time.type);
            EQ(dec->time.scale, t.time.scale);
        }
        return enc->size();
    };

    // Magic and version, a one-byte text after its length, then time fields.
    constexpr std::size_t fixed = sizeof(rumi::TrailerHead)
                                + sizeof(rumi::TimeFields);
    const std::vector<std::string> one{"x"};
    const std::size_t bare = fixed + 3;
    const std::size_t time_at = sizeof(rumi::TrailerHead) + 3;

    CASE("a band text is stored after its length, in band order")
    {
        const Trailer s2{{"B4, Red, 664.5nm (S2A) / 665nm (S2B)", "B8, NIR"},
                         TimeAxis{rumi::TIME_INSTANT, 86400, {19723}}};
        const std::size_t size = trip(s2, 2, 1);
        EQ(size, fixed + 2 + s2.bands[0].size() + 2 + s2.bands[1].size());
        auto enc = rumi::encode_trailer(s2, 2, 1);
        if (enc) {
            std::uint16_t n = 0;
            std::memcpy(&n, enc->data() + sizeof(rumi::TrailerHead), 2);
            EQ(n, s2.bands[0].size());
            OK(std::memcmp(enc->data() + sizeof(rumi::TrailerHead) + 2,
                           s2.bands[0].data(), n) == 0);
        }
    }

    CASE("arithmetic time axes need no residual bytes")
    Trailer every_fifth{one, TimeAxis{rumi::TIME_INSTANT, 86400, {}}};
    for (int k = 0; k < 73; ++k) every_fifth.time.coords.push_back(k * 5);
    EQ(trip(every_fifth, 1, 73), bare);

    CASE("monthly time axes encode day residuals")
    // Month starts in whole days produce small non-zero residuals.
    const Trailer months = monthly_trailer();
    const std::size_t calendar = trip(months, 1, 60);
    EQ(calendar, bare + 45);

    CASE("second-scale residuals need more bytes")
    // Adding a time of day selects second scale and wider residuals.
    Trailer noon{one, TimeAxis{rumi::TIME_INSTANT, 1, {}}};
    for (std::int64_t d : months.time.coords) {
        noon.time.coords.push_back(d * 86400 + 43200);
    }
    OK(trip(noon, 1, 60) > calendar);

    CASE("whole-day axes require day scale")
    // Whole-day coordinates require day scale.
    Trailer seconds{one, TimeAxis{rumi::TIME_INSTANT, 1, {}}};
    for (std::int64_t d : months.time.coords) {
        seconds.time.coords.push_back(d * 86400);
    }
    OK(!rumi::encode_trailer(seconds, 1, 60));

    CASE("an interval step carries its own start and end")
    // Adjacent intervals may share an endpoint.
    const Trailer spans{one, TimeAxis{rumi::TIME_INTERVAL, 86400,
                                      {0, 31, 31, 59, 59, 90}}};
    OK(trip(spans, 1, 3) >= bare);

    CASE("interval endpoints preserve gaps")
    // Separate interval endpoints preserve gaps.
    const Trailer gappy{one, TimeAxis{rumi::TIME_INTERVAL, 86400,
                                      {0, 31, 59, 90}}};
    OK(trip(gappy, 1, 2) >= bare);

    CASE("a single interval needs no residual bytes")
    // Two coordinates always define the line between them.
    const Trailer window{one, TimeAxis{rumi::TIME_INTERVAL, 1,
                                       {1724596200, 1724596500}}};
    EQ(trip(window, 1, 1), bare);

    CASE("a span past int64 is fine when its slope fits")
    // The endpoint span exceeds int64 while the resulting slope still fits.
    const Trailer wide{one, TimeAxis{rumi::TIME_INSTANT, 1,
                                     {-4611686018427387904LL, 0,
                                      4611686018427387904LL}}};
    EQ(trip(wide, 1, 3), bare);
    auto enc = rumi::encode_trailer(wide, 1, 3);
    OK(enc.has_value());
    if (enc) {
        std::int64_t step = 0;
        std::memcpy(&step, enc->data() + time_at + 10, 8);
        EQ(step, 4611686018427387904LL);
    }

    CASE("invalid time axes are rejected")
    auto axis_refused = [&](TimeAxis axis, std::uint32_t steps) {
        return !rumi::encode_trailer(Trailer{one, std::move(axis)}, 1, steps);
    };
    OK(axis_refused(TimeAxis{rumi::TIME_INSTANT, 86400, {0, 1}}, 3));
    OK(axis_refused(TimeAxis{rumi::TIME_INSTANT, 86400, {5, 3}}, 2));
    // Reject an empty interval and overlapping intervals.
    OK(axis_refused(TimeAxis{rumi::TIME_INTERVAL, 86400, {5, 5}}, 1));
    OK(axis_refused(TimeAxis{rumi::TIME_INTERVAL, 86400, {0, 40, 31, 59}}, 2));
    OK(axis_refused(TimeAxis{rumi::TIME_INSTANT, 0, {7}}, 1));
    // Every step has a coordinate, so there is no undefined axis to write.
    OK(axis_refused(TimeAxis{0, 1, {}}, 1));
    OK(axis_refused(TimeAxis{0, 1, {7}}, 1));
}

void test_trailer_bands()
{
    using rumi::TimeAxis;
    using rumi::Trailer;

    CASE("invalid band texts are rejected")
    const TimeAxis one_day{rumi::TIME_INSTANT, 86400, {19723}};
    auto refusal = [&](std::vector<std::string> texts, std::uint16_t bands) {
        auto out = rumi::encode_trailer(Trailer{std::move(texts), one_day},
                                        bands, 1);
        return out ? std::string() : out.error();
    };
    auto says = [](const std::string& error, const char* what) {
        return error.find(what) != std::string::npos;
    };
    OK(says(refusal({"red", "nir"}, 1), "one text per band"));
    OK(says(refusal({"red"}, 2), "one text per band"));
    OK(says(refusal({""}, 1), "the 1st band has an empty text"));
    OK(says(refusal({"red", std::string("n\0r", 3)}, 2), "the 2nd band text contains a NUL"));
    OK(says(refusal({"red", "nir", "red"}, 3), "the 1st and 3rd bands have the same text"));
    OK(says(refusal({std::string(65536, 'x')}, 1), "past the 65535"));
    OK(refusal({std::string(65535, 'x')}, 1).empty());
    // Overlong forms, surrogates, code points past U+10FFFF, stray and cut
    // sequences are not UTF-8.
    for (const char* bad : {"\x80", "\xC0\xAF", "\xC1\xBF", "\xE0\x80\xAF",
                            "\xF0\x8F\xBF\xBF", "\xED\xA0\x80",
                            "\xF4\x90\x80\x80", "\xF5\x80\x80\x80",
                            "\xE2\x82", "\xE2\x82\x28", "\xFF"}) {
        OK(says(refusal({bad}, 1), "not valid UTF-8"));
    }
    for (const char* good : {"R\xC3\xA9" "flectance, 665 nm",
                             "\xE6\xB3\xA2\xE6\xAE\xB5 4", "\xF0\x9F\x8C\x8D",
                             "\xEF\xBF\xBD", "\xF4\x8F\xBF\xBF"}) {
        OK(refusal({good}, 1).empty());
    }

    CASE("a reader applies the same rules to the texts it finds")
    {
        auto pair = rumi::encode_trailer(Trailer{{"ab", "cd"}, one_day}, 2, 1);
        OK(pair.has_value());
        if (pair) {
            // The second text starts after the head, "ab" and two lengths.
            const std::size_t second = sizeof(rumi::TrailerHead) + 2 + 2 + 2;
            auto twin = *pair;
            twin[second] = std::byte{'a'};
            twin[second + 1] = std::byte{'b'};
            auto dec = rumi::decode_trailer(twin, 2, 1);
            OK(!dec && says(dec.error(), "the 1st and 2nd bands have the same text"));

            auto broken = *pair;
            broken[second] = std::byte{0xFF};
            dec = rumi::decode_trailer(broken, 2, 1);
            OK(!dec && says(dec.error(), "the 2nd band text is not valid UTF-8"));

            auto nul = *pair;
            nul[second] = std::byte{0};
            dec = rumi::decode_trailer(nul, 2, 1);
            OK(!dec && says(dec.error(), "the 2nd band text contains a NUL"));
        }

        rumi::TrailerHead head{rumi::TRAILER_MAGIC, rumi::TRAILER_VERSION};
        rumi::TimeFields fields{rumi::TIME_INSTANT, 0, 19723, 0, 86400};
        std::vector<std::byte> empty(sizeof head + 2 + sizeof fields);
        std::memcpy(empty.data(), &head, sizeof head);
        std::memcpy(empty.data() + sizeof head + 2, &fields, sizeof fields);
        auto dec = rumi::decode_trailer(empty, 1, 1);
        OK(!dec && says(dec.error(), "the 1st band has an empty text"));
    }
}

void test_trailer_malformed()
{
    const auto months = monthly_trailer();
    constexpr std::size_t time_at = sizeof(rumi::TrailerHead) + 3;
    auto says = [](const std::string& error, const char* what) {
        return error.find(what) != std::string::npos;
    };

    CASE("a trailer that is not canonical is refused")
    auto good = rumi::encode_trailer(months, 1, 60);
    OK(good.has_value());
    if (good) {
        // The same residuals repacked one bit wider break only the width rule.
        const std::size_t first = time_at + sizeof(rumi::TimeFields);
        const unsigned bits = std::to_integer<unsigned>((*good)[time_at + 1]);
        std::vector<std::byte> widened(good->begin(), good->begin() + first);
        widened[time_at + 1] = std::byte(bits + 1);
        widened.resize(first + (60 * (bits + 1) + 7) / 8);
        for (std::size_t i = 0; i < 60; ++i) {
            for (std::size_t j = 0; j < bits; ++j) {
                const std::size_t from = i * bits + j, to = i * (bits + 1) + j;
                if ((std::to_integer<unsigned>((*good)[first + from / 8])
                     >> (from % 8)) & 1u) {
                    widened[first + to / 8] |= std::byte(1u << (to % 8));
                }
            }
        }
        auto wide = rumi::decode_trailer(widened, 1, 60);
        OK(!wide && says(wide.error(), "time_bits is not the width"));

        // residual(0) must be zero because time_epoch is the first coordinate.
        auto nudged = *good;
        nudged[time_at + sizeof(rumi::TimeFields)] |= std::byte{1};
        OK(!rumi::decode_trailer(nudged, 1, 60));

        // Changing epoch consistently produces a different valid axis.
        auto moved = *good;
        moved[time_at + 2] = std::byte(std::uint8_t(moved[time_at + 2]) + 1);
        auto later = rumi::decode_trailer(moved, 1, 60);
        OK(later.has_value());
        if (later) EQ(later->time.coords.front(), months.time.coords.front() + 1);

        auto wrong_magic = *good;
        wrong_magic[0] = std::byte{0};
        OK(!rumi::decode_trailer(wrong_magic, 1, 60));

        // The required trailer magic is TAIL, not TIME.
        auto time_magic = *good;
        std::memcpy(time_magic.data(), "TIME", 4);
        OK(!rumi::decode_trailer(time_magic, 1, 60));

        auto longer = *good;
        longer.push_back(std::byte{0});
        auto dec = rumi::decode_trailer(longer, 1, 60);
        OK(!dec && says(dec.error(), "1 extra byte after the time residuals"));

        auto shorter = *good;
        shorter.pop_back();
        dec = rumi::decode_trailer(shorter, 1, 60);
        OK(!dec && says(dec.error(), "the time residuals need"));

        auto overrun = *good;
        const std::uint16_t past = 0xFFFF;
        std::memcpy(overrun.data() + sizeof(rumi::TrailerHead), &past, 2);
        dec = rumi::decode_trailer(overrun, 1, 60);
        OK(!dec && says(dec.error(), "runs past the end of the trailer"));
    }
}

void test_trailer_budgets()
{
    using rumi::TimeAxis;
    using rumi::Trailer;
    constexpr std::size_t time_at = sizeof(rumi::TrailerHead) + 3;
    constexpr std::size_t bare = time_at + sizeof(rumi::TimeFields);
    const TimeAxis one_day{rumi::TIME_INSTANT, 86400, {19723}};
    auto says = [](const std::string& error, const char* what) {
        return error.find(what) != std::string::npos;
    };

    CASE("time conversion rejects axes over the coordinate budget")
    {
        std::vector<std::int64_t> seconds(
            rumi::MAX_TIME_COORD_BYTES / sizeof(std::int64_t) + 1, 0);
        auto axis = rumi::axis_from_seconds(rumi::TIME_INSTANT, seconds);
        OK(!axis && says(axis.error(), "time coordinates"));
    }

    CASE("the writer keeps time to the years 1 to 9999")
    {
        const std::int64_t first = -62135596800, last = 253402300799;
        const std::int64_t inside[] = {first, last};
        OK(rumi::axis_from_seconds(rumi::TIME_INSTANT, inside).has_value());
        const std::int64_t early[] = {0, first - 1};
        auto axis = rumi::axis_from_seconds(rumi::TIME_INSTANT, early);
        OK(!axis && says(axis.error(), "the 2nd time step falls outside the years 1 to 9999"));
        const std::int64_t late[] = {0, 86400, 86400, last + 1};
        axis = rumi::axis_from_seconds(rumi::TIME_INTERVAL, late);
        OK(!axis && says(axis.error(), "the 2nd time step falls outside the years 1 to 9999"));
    }

    CASE("a tiny arithmetic trailer cannot expand past the time-axis budget")
    {
        rumi::TrailerHead head{rumi::TRAILER_MAGIC, rumi::TRAILER_VERSION};
        rumi::TimeFields huge{rumi::TIME_INSTANT, 0, 0, 0, 1};
        const std::uint16_t n = 1;
        std::vector<std::byte> tiny(bare);
        std::memcpy(tiny.data(), &head, sizeof head);
        std::memcpy(tiny.data() + sizeof head, &n, 2);
        tiny[sizeof head + 2] = std::byte{'x'};
        std::memcpy(tiny.data() + time_at, &huge, sizeof huge);
        const auto too_many = static_cast<std::uint32_t>(
            rumi::MAX_TIME_COORD_BYTES / sizeof(std::int64_t) + 1);
        auto bounded = rumi::decode_trailer(tiny, 1, too_many);
        OK(!bounded && says(bounded.error(), "time coordinates"));
    }

    CASE("a writer will not produce a trailer its reader refuses")
    {
        // 1030 texts at the length limit pass 64 MiB before any time field.
        std::vector<std::string> long_texts;
        for (int b = 0; b < 1030; ++b) {
            std::string text = std::to_string(b);
            text.resize(rumi::MAX_BAND_TEXT_BYTES, 'x');
            long_texts.push_back(std::move(text));
        }
        auto big = rumi::encode_trailer(Trailer{std::move(long_texts), one_day},
                                        1030, 1);
        OK(!big && says(big.error(), "a reader accepts"));
    }
}

// Filler frames exercise validation before decoding.
struct FillerFile {
    std::string path;
    rumi_spec*  spec = nullptr;
    rumi_source* src = nullptr;

    FillerFile(std::uint32_t w, std::uint32_t h, std::uint16_t tile,
               std::uint16_t bands, rumi_dtype dtype, std::size_t frames)
    {
        std::vector<std::vector<unsigned char>> payload(frames);
        std::vector<const unsigned char*>       ptrs(frames);
        std::vector<std::size_t>                sizes(frames);
        for (std::size_t i = 0; i < frames; ++i) {
            payload[i].assign(64, static_cast<unsigned char>(i));
            ptrs[i]  = payload[i].data();
            sizes[i] = payload[i].size();
        }
        rumi::WriteDesc desc{};
        desc.image_width       = w;
        desc.image_length      = h;
        desc.tile_size         = tile;
        desc.samples_per_pixel = bands;
        desc.dtype             = dtype;
        label(desc);

        path = "/tmp/rumi_batch_" + std::to_string(std::random_device{}())
             + ".rumi";
        auto blob = rumi::write_file(path.c_str(), desc, ptrs.data(),
                                     sizes.data(), frames);
        if (!blob) { std::remove(path.c_str()); path.clear(); return; }
        rumi_spec_parse(reinterpret_cast<const unsigned char*>(blob->data()),
                        blob->size(), &spec);
        rumi_source_file(path.c_str(), &src);
    }

    ~FillerFile()
    {
        rumi_spec_destroy(spec);
        rumi_source_free(src);
        if (!path.empty()) std::remove(path.c_str());
    }

    [[nodiscard]] bool ok() const { return spec != nullptr && src != nullptr; }
};

void test_info_c_api()
{
    CASE("info unifies source and external-header metadata")
    FillerFile file(32, 32, 16, 1, RUMI_DT_UINT16, 4);
    if (!file.ok()) {
        fail(__LINE__, "could not build the info fixture");
        return;
    }

    rumi_metadata source{};
    EQ(rumi_info(file.src, nullptr, 0, &source), RUMI_OK);
    EQ(source.fields.image_width, 32u);
    EQ(source.fields.image_length, 32u);
    EQ(source.has_source, 1);
    OK(source.blob != nullptr && source.blob_size >= rumi::HEADER_SIZE);
    EQ(source.band_text_count, std::size_t(1));
    OK(source.band_texts != nullptr
       && std::strcmp(source.band_texts[0], "band 0") == 0);
    EQ(source.time_type, std::uint8_t(rumi::TIME_INSTANT));
    EQ(source.time_coords, std::size_t(1));

    rumi_metadata header{};
    EQ(rumi_info(nullptr, source.blob, source.blob_size, &header), RUMI_OK);
    EQ(header.fields.image_width, source.fields.image_width);
    EQ(header.has_source, 0);
    OK(header.time == nullptr);
    OK(header.band_texts == nullptr);
    EQ(header.band_text_count, std::size_t(0));

    rumi_metadata matched{};
    EQ(rumi_info(file.src, source.blob, source.blob_size, &matched), RUMI_OK);

    std::vector<unsigned char> wrong(source.blob,
                                     source.blob + source.blob_size);
    wrong[6] ^= 1;  // image width
    rumi_metadata untouched{};
    EQ(rumi_info(file.src, wrong.data(), wrong.size(), &untouched),
       RUMI_ERR_INVALID);
    OK(untouched.blob == nullptr);

    CASE("a trailer past the reader's budget is refused before it is read")
    {
        std::vector<unsigned char> bytes;
        if (std::FILE* f = std::fopen(file.path.c_str(), "rb")) {
            for (int c; (c = std::fgetc(f)) != EOF;) {
                bytes.push_back(static_cast<unsigned char>(c));
            }
            std::fclose(f);
        }
        bytes.resize(bytes.size() + rumi::MAX_TRAILER_BYTES, 0);
        rumi_source* padded = nullptr;
        EQ(rumi_source_memory(bytes.data(), bytes.size(), &padded), RUMI_OK);
        rumi_metadata refused{};
        EQ(rumi_info(padded, nullptr, 0, &refused), RUMI_ERR_FORMAT);
        OK(std::strstr(rumi_last_error(), "this reader will read") != nullptr);
        rumi_source_free(padded);
    }

    rumi_metadata_free(&source);
    rumi_metadata_free(&header);
    rumi_metadata_free(&matched);
    rumi_metadata_free(nullptr);
}

// Serves a file from memory and counts how the builder reaches it.
class CountingSource final : public rumi::Source {
public:
    explicit CountingSource(std::vector<std::byte> bytes)
        : bytes_(std::move(bytes)), memory_(bytes_.data(), bytes_.size()) {}

    std::size_t read(rumi::TransportSession& transport, std::uint64_t offset,
                     std::size_t count, void* buffer,
                     const char* if_match) noexcept override
    {
        ++reads;
        return memory_.read(transport, offset, count, buffer, if_match);
    }

    std::expected<std::uint64_t, std::string>
    size(rumi::TransportSession& transport) const override
    {
        ++sizes;
        return memory_.size(transport);
    }

    std::expected<rumi::SourceEnds, std::string>
    read_ends(rumi::TransportSession& transport, std::span<std::byte> head,
              std::span<std::byte> tail) const override
    {
        ++ends;
        return memory_.read_ends(transport, head, tail);
    }

    int         reads = 0;
    mutable int sizes = 0;
    mutable int ends  = 0;

private:
    std::vector<std::byte> bytes_;
    rumi::MemorySource     memory_;
};

void test_metadata_from_both_ends()
{
    CASE("metadata comes from both ends, with one request per part past them")
    struct Layout {
        const char*   name;
        std::uint32_t width;
        std::uint32_t length;
        std::size_t   payload;
        std::size_t   text;
        int           reads;
    };
    // 50 by 40 tiles of 16 pixels need a 24452-byte header region, and a
    // 20000-byte band text a longer trailer than the 16 KiB each end holds.
    const Layout layouts[] = {
        {"a small file", 32, 32, 100, 6, 0},
        {"a small file with a long trailer", 32, 32, 100, 20000, 0},
        {"a long header region", 800, 640, 40, 6, 1},
        {"a long trailer", 32, 32, 5000, 20000, 1},
        {"a long header region and trailer", 800, 640, 40, 20000, 2},
    };
    for (const Layout& layout : layouts) {
        current = layout.name;
        rumi::WriteDesc d = desc_of(layout.width, layout.length, 16, 1,
                                    nullptr, 0);
        label(d);
        d.trailer.bands[0] = std::string(layout.text, 'b');
        const std::size_t n = tiles_of(layout.width, layout.length, 16, 1);
        std::vector<std::vector<unsigned char>> payload(
            n, std::vector<unsigned char>(layout.payload, 7));
        std::vector<const unsigned char*> ptrs(n);
        std::vector<std::size_t> sizes(n, layout.payload);
        for (std::size_t i = 0; i < n; ++i) ptrs[i] = payload[i].data();

        const std::string path = "/tmp/rumi_ends_"
                               + std::to_string(std::random_device{}()) + ".rumi";
        auto written = rumi::write_file(path.c_str(), d, ptrs.data(),
                                        sizes.data(), n);
        std::vector<std::byte> bytes;
        if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
            for (int c; (c = std::fgetc(f)) != EOF;) {
                bytes.push_back(static_cast<std::byte>(c));
            }
            std::fclose(f);
        }
        std::remove(path.c_str());
        OK(written.has_value());
        if (!written) continue;

        CountingSource source(std::move(bytes));
        rumi::Trailer trailer;
        auto rebuilt = rumi::build_blob_from_source(source, nullptr, &trailer);
        OK(rebuilt.has_value() && *rebuilt == *written);
        OK(trailer.bands.size() == 1 && trailer.bands[0].size() == layout.text);
        EQ(source.ends, 1);
        EQ(source.sizes, 0);
        EQ(source.reads, layout.reads);
    }
}

void test_write_c_api_band_texts()
{
    CASE("the write C API stores every band text and info returns them")
    constexpr std::size_t n = 8;  // 32 by 32 in 16-pixel tiles, two bands
    std::vector<std::vector<unsigned char>> payload(n);
    std::vector<const unsigned char*> ptrs(n);
    std::vector<std::size_t> sizes(n);
    for (std::size_t i = 0; i < n; ++i) {
        payload[i].assign(64, static_cast<unsigned char>(i));
        ptrs[i]  = payload[i].data();
        sizes[i] = payload[i].size();
    }
    const char* texts[2] = {"B4, Red, 665nm", "B8, NIR, 842nm"};
    const std::int64_t day[1] = {1704067200};  // 2024-01-01T00:00:00Z

    rumi_write_desc desc{};
    desc.image_width       = 32;
    desc.image_length      = 32;
    desc.time_count        = 1;
    desc.tile_size         = 16;
    desc.samples_per_pixel = 2;
    desc.dtype             = RUMI_DT_UINT16;
    desc.band_texts        = texts;
    desc.band_text_count   = 2;
    desc.time_type         = rumi::TIME_INSTANT;
    desc.time              = day;
    desc.time_coords       = 1;

    const std::string path = "/tmp/rumi_band_texts_"
                           + std::to_string(std::random_device{}()) + ".rumi";
    auto write = [&]() {
        unsigned char* blob = nullptr;
        std::size_t blob_size = 0;
        const rumi_status st = rumi_write(path.c_str(), &desc, ptrs.data(),
                                          sizes.data(), n, &blob, &blob_size);
        rumi_free(blob);
        return st;
    };
    EQ(write(), RUMI_OK);

    rumi_source* src = nullptr;
    rumi_metadata meta{};
    EQ(rumi_source_file(path.c_str(), &src), RUMI_OK);
    if (src) EQ(rumi_info(src, nullptr, 0, &meta), RUMI_OK);
    EQ(meta.band_text_count, std::size_t(2));
    if (meta.band_texts && meta.band_text_count == 2) {
        OK(std::strcmp(meta.band_texts[0], texts[0]) == 0);
        OK(std::strcmp(meta.band_texts[1], texts[1]) == 0);
    }
    EQ(meta.time_type, std::uint8_t(rumi::TIME_INSTANT));
    EQ(meta.time_coords, std::size_t(1));
    if (meta.time && meta.time_coords == 1) EQ(meta.time[0], day[0]);
    rumi_metadata_free(&meta);
    rumi_source_free(src);
    std::remove(path.c_str());

    CASE("a missing text, a short list or an unlabelled axis writes nothing")
    const char* holed[2] = {"B4, Red, 665nm", nullptr};
    desc.band_texts = holed;
    EQ(write(), RUMI_ERR_INVALID);
    OK(std::strcmp(rumi_last_error(), "band text 1 is null") == 0);

    desc.band_texts = nullptr;
    EQ(write(), RUMI_ERR_INVALID);
    OK(std::strcmp(rumi_last_error(),
                   "band_texts is null but band_text_count is 2") == 0);

    desc.band_texts      = texts;
    desc.band_text_count = 1;
    EQ(write(), RUMI_ERR_INVALID);
    OK(std::strstr(rumi_last_error(), "one text per band") != nullptr);

    desc.band_text_count = 0;
    EQ(write(), RUMI_ERR_INVALID);
    OK(std::strstr(rumi_last_error(), "one text per band") != nullptr);

    desc.band_text_count = 2;
    desc.time_coords     = 2;
    EQ(write(), RUMI_ERR_INVALID);
    OK(std::strstr(rumi_last_error(),
                   "one entry per time step, so 1 of them; got 2") != nullptr);

    desc.time_coords = 1;
    desc.time_type   = 0;
    EQ(write(), RUMI_ERR_INVALID);
    OK(std::strstr(rumi_last_error(), "time_type is 0") != nullptr);

    desc.time_type = rumi::TIME_INSTANT;
    desc.time = nullptr;
    EQ(write(), RUMI_ERR_INVALID);
    OK(std::strcmp(rumi_last_error(), "time is null") == 0);
    desc.time = day;

    CASE("a C dtype outside the registry is refused without loading it")
    // memcpy avoids loading an invalid enum value in C++.
    std::uint64_t unused = 0;
    for (const int bad : {257, -1, 12}) {
        std::memcpy(&desc.dtype, &bad, sizeof bad);
        EQ(write(), RUMI_ERR_INVALID);
        OK(std::strcmp(rumi_last_error(), "unknown dtype") == 0);
        EQ(rumi_write_base_offset(&desc, &unused), RUMI_ERR_INVALID);
        OK(std::strcmp(rumi_last_error(), "unknown dtype") == 0);
    }
    desc.dtype = RUMI_DT_UINT16;

    CASE("base offset does not inspect invalid trailer metadata")
    std::uint64_t base = 0;
    desc.band_texts = nullptr;
    EQ(rumi_write_base_offset(&desc, &base), RUMI_OK);
    EQ(base, derived_base(2, n));

    CASE("C band texts are bounded before copying")
    // No terminator: a bounded scan must reject this without reading past it.
    std::vector<char> oversized(rumi::MAX_BAND_TEXT_BYTES + 1, 'x');
    const char* too_long[2] = {texts[0], oversized.data()};
    desc.band_texts = too_long;
    desc.time_type = rumi::TIME_INSTANT;
    EQ(write(), RUMI_ERR_INVALID);
    OK(std::strstr(rumi_last_error(), "exceeds the 65535 bytes") != nullptr);

    CASE("C band texts are bounded in total before copying")
    const std::string longest(rumi::MAX_BAND_TEXT_BYTES, 'x');
    const std::vector<const char*> many(1030, longest.c_str());
    desc.band_texts = many.data();
    desc.band_text_count = many.size();
    desc.samples_per_pixel = static_cast<std::uint16_t>(many.size());
    EQ(write(), RUMI_ERR_INVALID);
    OK(std::strstr(rumi_last_error(), "trailer size") != nullptr);

    std::FILE* left = std::fopen(path.c_str(), "rb");
    OK(left == nullptr);
    if (left) {
        std::fclose(left);
        std::remove(path.c_str());
    }
}

void test_read_many_c_api()
{
    CASE("the read-many C API rejects malformed calls")
    FillerFile a(32, 32, 16, 1, RUMI_DT_UINT16, 4);
    FillerFile b(32, 32, 16, 1, RUMI_DT_UINT16, 4);
    if (!a.ok() || !b.ok()) { fail(__LINE__, "could not build the fixtures"); return; }

    int y_offs[2]               = {0, 16};
    int x_offs[2]               = {0, 16};
    std::vector<std::uint16_t> dst(2 * 16 * 16);
    const std::size_t dst_size  = dst.size() * sizeof(std::uint16_t);

    auto call = [&](std::size_t n, const int* ys, const int* xs,
                    int y_size, int x_size, void* out, std::size_t out_size) {
        rumi_read_item items[2] = {
            {a.src, a.spec, ys ? ys[0] : 0, xs ? xs[0] : 0},
            {b.src, b.spec, ys ? ys[1] : 0, xs ? xs[1] : 0},
        };
        return rumi_read_many(items, n, nullptr, 0, nullptr, 0,
                              y_size, x_size, "n b y x", out, out_size);
    };

    EQ(call(0, y_offs, x_offs, 16, 16, dst.data(), dst_size), RUMI_ERR_INVALID);
    EQ(call(2, y_offs, x_offs, 16, 16, nullptr, dst_size), RUMI_ERR_INVALID);

    CASE("a batch will not write past the buffer it was given")
    EQ(call(2, y_offs, x_offs, 16, 16, dst.data(), dst_size - 1),
       RUMI_ERR_INVALID);

    CASE("a window is checked against its own item's header")
    int past[2] = {0, 24};   // 24 + 16 runs off a 32-pixel image
    EQ(call(2, past, x_offs, 16, 16, dst.data(), dst_size), RUMI_ERR_INVALID);

    CASE("null entries are named rather than dereferenced")
    rumi_read_item with_null_src[2] = {
        {a.src, a.spec, 0, 0}, {nullptr, b.spec, 16, 16},
    };
    rumi_read_item with_null_spec[2] = {
        {a.src, a.spec, 0, 0}, {b.src, nullptr, 16, 16},
    };
    EQ(rumi_read_many(with_null_src, 2, nullptr, 0, nullptr, 0,
                       16, 16, "n b y x", dst.data(), dst_size),
       RUMI_ERR_INVALID);
    EQ(rumi_read_many(with_null_spec, 2, nullptr, 0, nullptr, 0,
                       16, 16, "n b y x", dst.data(), dst_size),
       RUMI_ERR_INVALID);

    CASE("a batch refuses items the merged plan could not share")
    {
        FillerFile wrong_tile(32, 32, 8, 1, RUMI_DT_UINT16, 16);
        FillerFile wrong_bands(32, 32, 16, 2, RUMI_DT_UINT16, 8);
        FillerFile wrong_dtype(32, 32, 16, 1, RUMI_DT_UINT8, 4);
        if (wrong_tile.ok() && wrong_bands.ok() && wrong_dtype.ok()) {
            for (const FillerFile* other :
                     {&wrong_tile, &wrong_bands, &wrong_dtype}) {
                rumi_read_item mixed[2] = {
                    {a.src, a.spec, y_offs[0], x_offs[0]},
                    {other->src, other->spec, y_offs[1], x_offs[1]},
                };
                EQ(rumi_read_many(mixed, 2, nullptr, 0, nullptr, 0,
                                  16, 16, "n b y x", dst.data(), dst_size),
                   RUMI_ERR_INVALID);
            }
        } else {
            fail(__LINE__, "could not build the mismatched fixtures");
        }
    }

    CASE("images of different extents are allowed into one batch")
    {
        // Filler frames fail at decode, after compatibility validation.
        FillerFile wide(64, 32, 16, 1, RUMI_DT_UINT16, 8);
        if (wide.ok()) {
            rumi_read_item mixed[2] = {
                {a.src, a.spec, y_offs[0], x_offs[0]},
                {wide.src, wide.spec, y_offs[1], x_offs[1]},
            };
            const rumi_status st =
                rumi_read_many(mixed, 2, nullptr, 0, nullptr, 0,
                               16, 16, "n b y x", dst.data(), dst_size);
            OK(st != RUMI_ERR_INVALID);
        } else {
            fail(__LINE__, "could not build the wide fixture");
        }
    }
}

// A frame whose one codec copies its samples under ctid, a CTid none of the
// decoders Rumi registers knows. Empty when OpenZL cannot write it.
std::vector<unsigned char> foreign_frame(ZL_IDType ctid,
                                         const std::vector<std::uint16_t>& tile)
{
    static const ZL_Type numeric[1] = {ZL_Type_numeric};
    ZL_TypedEncoderDesc desc{};
    desc.gd.CTid = ctid;
    desc.gd.inStreamType = ZL_Type_numeric;
    desc.gd.outStreamTypes = numeric;
    desc.gd.nbOutStreams = 1;
    desc.transform_f = [](ZL_Encoder* e, const ZL_Input* in) noexcept {
        const std::size_t n = ZL_Input_numElts(in), w = ZL_Input_eltWidth(in);
        ZL_Output* out = ZL_Encoder_createTypedStream(e, 0, n, w);
        if (!out) return ZL_returnError(ZL_ErrorCode_allocation);
        std::memcpy(ZL_Output_ptr(out), ZL_Input_ptr(in), n * w);
        return ZL_Output_commit(out, n);
    };
    desc.name = "foreign";
    std::vector<unsigned char> frame(ZL_compressBound(tile.size() * 2));
    ZL_Compressor* c = ZL_Compressor_create();
    ZL_CCtx* cctx = ZL_CCtx_create();
    ZL_TypedRef* in = ZL_TypedRef_createNumeric(tile.data(), 2, tile.size());
    ZL_Report r = ZL_returnError(ZL_ErrorCode_allocation);
    if (c && cctx && in) {
        const ZL_NodeID node = ZL_Compressor_registerTypedEncoder(c, &desc);
        const ZL_GraphID graph =
            ZL_Compressor_registerStaticGraph_fromNode1o(c, node, ZL_GRAPH_STORE);
        // Equal sizes would otherwise let OpenZL store the input instead.
        (void) ZL_CCtx_setParameter(cctx, ZL_CParam_storeOnExpansion,
                                    ZL_TernaryParam_disable);
        (void) ZL_CCtx_setParameter(cctx, ZL_CParam_formatVersion,
                                    ZL_MAX_FORMAT_VERSION);
        if (!ZL_isError(ZL_Compressor_selectStartingGraphID(c, graph))
            && !ZL_isError(ZL_CCtx_refCompressor(cctx, c))) {
            r = ZL_CCtx_compressTypedRef(cctx, frame.data(), frame.size(), in);
        }
    }
    ZL_TypedRef_free(in);
    ZL_CCtx_free(cctx);
    ZL_Compressor_free(c);
    frame.resize(ZL_isError(r) ? 0 : ZL_validResult(r));
    return frame;
}

void test_geozl_c_api()
{
    std::vector<std::uint16_t> tile(16 * 16);
    for (std::size_t i = 0; i < tile.size(); ++i) {
        tile[i] = static_cast<std::uint16_t>(1000 + (i * 7) % 97);
    }
    const std::size_t bytes = tile.size() * sizeof(std::uint16_t);
    auto open = [&](const char* error, const void* nodata, rumi_dtype dtype,
                    std::uint32_t planes, rumi_geozl_graph** out) {
        return rumi_geozl_graph_open("planar>zigzag>zstd", dtype, tile.data(),
                                     bytes, 16, planes, error, nodata, out);
    };
    auto frame_of = [&](rumi_geozl_graph* graph) {
        unsigned char* frame = nullptr;
        std::size_t size = 0;
        std::vector<unsigned char> out;
        if (rumi_geozl_compress(graph, RUMI_DT_UINT16, tile.data(), bytes,
                                &frame, &size) == RUMI_OK) {
            out.assign(frame, frame + size);
        }
        rumi_free(frame);
        return out;
    };

    CASE("a compressed tile is written and reads back unchanged")
    rumi_geozl_graph* graph = nullptr;
    EQ(open(nullptr, nullptr, RUMI_DT_UINT16, 1, &graph), RUMI_OK);
    const std::vector<unsigned char> frame = frame_of(graph);
    OK(!frame.empty());

    const unsigned char* frames[1] = {frame.data()};
    const std::size_t sizes[1] = {frame.size()};
    const char* texts[1] = {"B4"};
    const std::int64_t day[1] = {1704067200};
    rumi_write_desc desc{};
    desc.image_width = 16; desc.image_length = 16; desc.time_count = 1;
    desc.tile_size = 16; desc.samples_per_pixel = 1; desc.dtype = RUMI_DT_UINT16;
    desc.band_texts = texts; desc.band_text_count = 1;
    desc.time_type = rumi::TIME_INSTANT; desc.time = day; desc.time_coords = 1;
    const std::string path = "/tmp/rumi_geozl_"
                           + std::to_string(std::random_device{}()) + ".rumi";
    unsigned char* blob = nullptr;
    std::size_t blob_size = 0;
    EQ(rumi_write(path.c_str(), &desc, frames, sizes, 1, &blob, &blob_size),
       RUMI_OK);
    rumi_source* src = nullptr;
    rumi_spec* spec = nullptr;
    EQ(rumi_source_file(path.c_str(), &src), RUMI_OK);
    EQ(rumi_spec_parse(blob, blob_size, &spec), RUMI_OK);
    std::vector<std::uint16_t> back(tile.size());
    if (src && spec) {
        EQ(rumi_read(src, spec, nullptr, 0, nullptr, 0, 0, 16, 0, 16, nullptr,
                     back.data(), bytes), RUMI_OK);
    }
    OK(back == tile);

    CASE("a direct read into memory not aligned to its samples goes through scratch")
    std::vector<unsigned char> odd(bytes + 1);
    if (src && spec) {
        EQ(rumi_read(src, spec, nullptr, 0, nullptr, 0, 0, 16, 0, 16, nullptr,
                     odd.data() + 1, bytes), RUMI_OK);
    }
    OK(std::memcmp(odd.data() + 1, tile.data(), bytes) == 0);
    rumi_spec_destroy(spec);
    rumi_source_free(src);
    rumi_free(blob);
    std::remove(path.c_str());

    CASE("a frame needing a codec Rumi lacks names it as unsupported")
    for (const auto& [ctid, what] :
         {std::pair{ZL_IDType{0x72D7FE}, "a geozl codec this build lacks, update geozl"},
          std::pair{ZL_IDType{0x123456}, "an unknown OpenZL custom codec"}}) {
        const std::vector<unsigned char> foreign = foreign_frame(ctid, tile);
        OK(!foreign.empty());
        const unsigned char* one[1] = {foreign.data()};
        const std::size_t one_size[1] = {foreign.size()};
        unsigned char* header = nullptr;
        std::size_t header_size = 0;
        EQ(rumi_write(path.c_str(), &desc, one, one_size, 1, &header, &header_size),
           RUMI_OK);
        rumi_source* file = nullptr;
        rumi_spec* parsed = nullptr;
        EQ(rumi_source_file(path.c_str(), &file), RUMI_OK);
        EQ(rumi_spec_parse(header, header_size, &parsed), RUMI_OK);
        if (file && parsed) {
            EQ(rumi_read(file, parsed, nullptr, 0, nullptr, 0, 0, 16, 0, 16, nullptr,
                         back.data(), bytes), RUMI_ERR_UNSUPPORTED);
            const std::string want = std::string("rumi: file uses ") + what
                                   + " (CTid " + std::to_string(ctid) + ")";
            OK(std::strstr(rumi_last_error(), want.c_str()) != nullptr);
        }
        rumi_spec_destroy(parsed);
        rumi_source_free(file);
        rumi_free(header);
        std::remove(path.c_str());
    }

    CASE("a zero bound in any spelling is the lossless graph")
    for (const char* zero : {"", "0", "-0.0", "0%", "LINEAR:MAX_ERROR=0",
                             "LOG:MAX_ERROR=0e5%", "SQRT:MAX_ERROR=.0N"}) {
        rumi_geozl_graph* same = nullptr;
        EQ(open(zero, nullptr, RUMI_DT_UINT16, 1, &same), RUMI_OK);
        OK(frame_of(same) == frame);
        OK(rumi_geozl_graph_error(same) == nullptr);
        rumi_geozl_graph_close(same);
    }
    OK(rumi_geozl_graph_error(nullptr) == nullptr);

    CASE("a bare number and a percentage are LINEAR and LOG recipes")
    for (const auto& [short_form, recipe] :
         {std::pair{"2", "LINEAR:MAX_ERROR=2"}, std::pair{"1.5%", "LOG:MAX_ERROR=1.5%"}}) {
        rumi_geozl_graph* a = nullptr;
        rumi_geozl_graph* b = nullptr;
        EQ(open(short_form, nullptr, RUMI_DT_UINT16, 1, &a), RUMI_OK);
        EQ(open(recipe, nullptr, RUMI_DT_UINT16, 1, &b), RUMI_OK);
        OK(!frame_of(a).empty() && frame_of(a) == frame_of(b));
        OK(frame_of(a) != frame);
        OK(rumi_geozl_graph_error(a) && std::strcmp(rumi_geozl_graph_error(a), recipe) == 0);
        OK(rumi_geozl_graph_error(b) && std::strcmp(rumi_geozl_graph_error(b), recipe) == 0);
        rumi_geozl_graph_close(a);
        rumi_geozl_graph_close(b);
    }

    CASE("threads that share a graph take turns and write the same frames")
    {
        std::vector<std::thread> threads;
        std::atomic<int> same{0};
        for (int i = 0; i < 4; ++i) {
            threads.emplace_back([&] {
                for (int k = 0; k < 25; ++k) same += frame_of(graph) == frame;
            });
        }
        for (auto& t : threads) t.join();
        EQ(same.load(), 100);
    }

    CASE("a compress call refuses a tile of another dtype")
    unsigned char* out = nullptr;
    std::size_t out_size = 0;
    EQ(rumi_geozl_compress(graph, RUMI_DT_INT16, tile.data(), bytes, &out,
                           &out_size), RUMI_ERR_INVALID);
    OK(std::strcmp(rumi_last_error(),
                   "this graph was built for dtype uint16, got int16") == 0);
    EQ(rumi_geozl_compress(graph, RUMI_DT_UINT16, tile.data(), bytes - 1, &out,
                           &out_size), RUMI_ERR_INVALID);
    OK(out == nullptr);

    CASE("GeoZL refuses a partial row and a misaligned tile as invalid input")
    EQ(rumi_geozl_compress(graph, RUMI_DT_UINT16, tile.data(), 40 * 2, &out,
                           &out_size), RUMI_ERR_INVALID);
    OK(std::strstr(rumi_last_error(),
                   ": 40 samples do not divide into rows of 16 (ZL error code 21)")
       != nullptr);
    std::vector<unsigned char> shifted(bytes + 1);
    std::memcpy(shifted.data() + 1, tile.data(), bytes);
    EQ(rumi_geozl_compress(graph, RUMI_DT_UINT16, shifted.data() + 1, bytes, &out,
                           &out_size), RUMI_ERR_INVALID);
    OK(std::strstr(rumi_last_error(), "src is not aligned to its 2-byte samples")
       != nullptr);
    OK(out == nullptr);
    rumi_geozl_graph_close(graph);
    rumi_geozl_graph_close(nullptr);

    CASE("a bool tile holds only the bytes 0 and 1")
    const unsigned char flags[4] = {0, 1, 1, 0};
    const unsigned char twos[4] = {0, 1, 2, 0};
    rumi_geozl_graph* mask = nullptr;
    EQ(rumi_geozl_graph_open("planar>zigzag>zstd", RUMI_DT_BOOL, flags, 4, 2, 1,
                             nullptr, nullptr, &mask), RUMI_OK);
    EQ(rumi_geozl_compress(mask, RUMI_DT_BOOL, flags, 4, &out, &out_size), RUMI_OK);
    rumi_free(out);
    out = nullptr;
    EQ(rumi_geozl_compress(mask, RUMI_DT_BOOL, twos, 4, &out, &out_size),
       RUMI_ERR_INVALID);
    OK(std::strcmp(rumi_last_error(), "a bool tile holds a byte other than 0 or 1") == 0);
    OK(out == nullptr);
    rumi_geozl_graph_close(mask);

    CASE("the core refuses requests GeoZL would misread")
    rumi_geozl_graph* none = nullptr;
    const std::uint16_t sentinel = 0;
    const std::uint16_t half_nan = 0x7E00;
    const std::uint16_t half_one = 0x3C00;
    struct Refusal {
        const char* error;
        const void* nodata;
        rumi_dtype dtype;
        std::uint32_t planes;
        rumi_status status;
        const char* message;
    };
    const Refusal refusals[] = {
        {"-1", nullptr, RUMI_DT_UINT16, 1, RUMI_ERR_INVALID,
         "error must not be negative, got -1"},
        {"100%", nullptr, RUMI_DT_UINT16, 1, RUMI_ERR_INVALID,
         "relative error must be between 0% and 100%, got \"100%\""},
        {"-5%", nullptr, RUMI_DT_UINT16, 1, RUMI_ERR_INVALID,
         "relative error must be between 0% and 100%, got \"-5%\""},
        {"ten%", nullptr, RUMI_DT_UINT16, 1, RUMI_ERR_INVALID,
         "relative error must look like \"10%\", got \"ten%\""},
        {"inf", nullptr, RUMI_DT_UINT16, 1, RUMI_ERR_INVALID,
         "error must be finite, got inf"},
        {"-Infinity", nullptr, RUMI_DT_UINT16, 1, RUMI_ERR_INVALID,
         "error must be finite, got -Infinity"},
        {"ten", nullptr, RUMI_DT_UINT16, 1, RUMI_ERR_INVALID,
         "error must be a number, a percentage such as \"10%\", or a LINEAR, "
         "LOG or SQRT recipe, got \"ten\""},
        {nullptr, nullptr, RUMI_DT_UINT16, 3, RUMI_ERR_INVALID,
         "3 planes do not split 256 elements into whole rows of 16"},
        {nullptr, nullptr, RUMI_DT_UINT16, 0, RUMI_ERR_INVALID,
         "width and planes must be positive"},
        {"1", nullptr, RUMI_DT_BFLOAT16, 1, RUMI_ERR_INVALID,
         "the quantizers do not support dtype bfloat16"},
        {nullptr, &sentinel, RUMI_DT_BFLOAT16, 1, RUMI_ERR_INVALID,
         "nodata needs a dtype geozl knows, got bfloat16"},
        {nullptr, &half_one, RUMI_DT_FLOAT16, 1, RUMI_ERR_INVALID,
         "a half float carries no sentinel, NaN still works on one"},
        {nullptr, nullptr, static_cast<rumi_dtype>(12), 1, RUMI_ERR_INVALID,
         "unknown dtype"},
    };
    for (const Refusal& r : refusals) {
        EQ(open(r.error, r.nodata, r.dtype, r.planes, &none), r.status);
        const char* got = rumi_last_error();
        OK(got && std::strcmp(got, r.message) == 0);
        OK(none == nullptr);
    }
    EQ(open(nullptr, &half_nan, RUMI_DT_FLOAT16, 1, &none), RUMI_OK);
    rumi_geozl_graph_close(none);
    none = nullptr;
    EQ(rumi_geozl_graph_open("planar>zigzag>zstd", RUMI_DT_COMPLEX128,
                             tile.data(), 32, 1, 1, nullptr, nullptr, &none),
       RUMI_ERR_INVALID);
    OK(std::strcmp(rumi_last_error(), "dtype complex128 is 16 bytes per element, "
                   "an OpenZL numeric stream is 1, 2, 4 or 8") == 0);
    EQ(rumi_geozl_graph_open("no such graph", RUMI_DT_UINT16, tile.data(),
                             bytes, 16, 1, nullptr, nullptr, &none),
       RUMI_ERR_INVALID);
    OK(std::strncmp(rumi_last_error(),
                    "GeoZL graph failed (method = \"no such graph\"): ", 47) == 0);
    OK(std::strstr(rumi_last_error(), " (ZL error code ") != nullptr);
    EQ(rumi_geozl_graph_open(nullptr, RUMI_DT_UINT16, tile.data(), bytes, 16, 1,
                             nullptr, nullptr, &none), RUMI_ERR_INVALID);
    OK(none == nullptr);
}

// PROJJSON for the MODIS sinusoidal grid, as pyproj writes it, cut down.
// What pyproj writes for the MODIS grid, without $schema.
constexpr const char* SINUSOIDAL =
    R"({"type":"ProjectedCRS","name":"MODIS Sinusoidal","base_crs":{"type":"G)"
    R"(eographicCRS","name":"unknown","datum":{"type":"GeodeticReferenceFrame)"
    R"(","name":"unknown","ellipsoid":{"name":"unknown","radius":6371007.181})"
    R"(},"coordinate_system":{"subtype":"ellipsoidal","axis":[{"name":"Longit)"
    R"(ude","abbreviation":"lon","direction":"east","unit":"degree"},{"name":)"
    R"("Latitude","abbreviation":"lat","direction":"north","unit":"degree"}]})"
    R"(},"conversion":{"name":"unknown","method":{"name":"Sinusoidal"},"param)"
    R"(eters":[{"name":"Longitude of natural origin","value":0,"unit":"degree)"
    R"(","id":{"authority":"EPSG","code":8802}},{"name":"False easting","valu)"
    R"(e":0,"unit":"metre","id":{"authority":"EPSG","code":8806}},{"name":"Fa)"
    R"(lse northing","value":0,"unit":"metre","id":{"authority":"EPSG","code")"
    R"(:8807}}]},"coordinate_system":{"subtype":"Cartesian","axis":[{"name":")"
    R"(Easting","abbreviation":"E","direction":"east","unit":"metre"},{"name")"
    R"(:"Northing","abbreviation":"N","direction":"north","unit":"metre"}]}})";

constexpr const char* SPHERE =
    R"({"type":"GeographicCRS","name":"MODIS Sphere","datum":{"type":"Geodet)"
    R"(icReferenceFrame","name":"unknown","ellipsoid":{"name":"unknown","rad)"
    R"(ius":6371007.181}},"coordinate_system":{"subtype":"ellipsoidal","axis)"
    R"(":[{"name":"Longitude","abbreviation":"lon","direction":"east","unit")"
    R"(:"degree"},{"name":"Latitude","abbreviation":"lat","direction":"north)"
    R"(","unit":"degree"}]}})";

void test_crs_definition()
{
    auto model = [](std::string_view text) {
        auto m = rumi::crs_definition_model(text);
        return m ? int(*m) : -1;
    };
    auto says = [](std::string_view text, const char* what) {
        auto m = rumi::crs_definition_model(text);
        const std::string e = m ? std::string() : m.error();
        const bool found = e.find(what) != std::string::npos;
        if (!found) std::printf("  got: %s\n", e.c_str());
        return found;
    };
    const std::string two_axes =
        R"("coordinate_system":{"axis":[{"name":"x"},{"name":"y"}]})";
    auto crs = [&](std::string_view type) {
        return R"({"type":")" + std::string(type) + R"(",)" + two_axes + "}";
    };
    const int projected  = rumi::MODEL_PROJECTED;
    const int geographic = rumi::MODEL_GEOGRAPHIC;

    CASE("the model comes from the PROJJSON type")
    EQ(model(SINUSOIDAL), projected);
    EQ(model(SPHERE), geographic);
    EQ(model(crs("ProjectedCRS")), projected);
    EQ(model(crs("DerivedProjectedCRS")), projected);
    EQ(model(crs("GeographicCRS")), geographic);
    EQ(model(crs("DerivedGeographicCRS")), geographic);
    // A BoundCRS takes the model and the axes of its source CRS.
    const std::string bound = R"({"type":"BoundCRS","source_crs":)"
        + std::string(SINUSOIDAL) + R"(,"target_crs":)" + SPHERE
        + R"(,"transformation":{"name":"x","method":{"name":"y"}}})";
    EQ(model(bound), projected);
    // Whitespace, escapes, numbers and literals the JSON grammar allows; the
    // type is compared after its escapes are decoded.
    const std::string varied =
        "{ \"type\" : \"Geographic\\u0043RS\" ,\n\t\r"
        R"("n":[-0.5e+3,0,1E2,2.25E-1,true,false,null,{},[],"",{"a":[]}],)"
        R"("name":"\"\\\/\b\f\n\r\t🌍é)" "\xC3\xA9\x7F" R"(",)"
        + two_axes + " }";
    EQ(model(varied), geographic);

    CASE("a repeated member counts the last time, as in PROJ and JSON.parse")
    EQ(model(R"({"type":"CompoundCRS","type":"ProjectedCRS",)" + two_axes + "}"),
       projected);
    OK(says(R"({"type":"ProjectedCRS","type":"CompoundCRS",)" + two_axes + "}",
            "is of type CompoundCRS"));
    OK(says(R"({"type":"ProjectedCRS",)" + two_axes
                + R"(,"coordinate_system":{}})",
            "has no coordinate_system axis list"));
    OK(says(R"({"type":"ProjectedCRS","coordinate_system":{"axis":[{},{}],)"
            R"("axis":[{},{},{}]}})", "has 3 axes"));
    OK(says(R"({"type":"BoundCRS","source_crs":)" + crs("ProjectedCRS")
                + R"(,"source_crs":{"type":"EngineeringCRS"}})",
            "the source of the BoundCRS is of type EngineeringCRS"));
    // Only the top level and the source of a BoundCRS count.
    OK(says(R"({"name":"x","datum":{"type":"GeographicCRS",)" + two_axes + "}}",
            "the CRS definition has no type"));
    OK(says(R"({"type":"ProjectedCRS","datum":{)" + two_axes + "}}",
            "has no coordinate_system axis list"));

    CASE("anything but a 2-D geographic or projected CRS is refused")
    OK(says(crs("CompoundCRS"), "the CRS definition is of type CompoundCRS; "
                                "rumi stores a 2-D geographic or projected CRS"));
    OK(says(crs("GeodeticCRS"), "is of type GeodeticCRS"));
    OK(says(crs("EngineeringCRS"), "is of type EngineeringCRS"));
    OK(says(crs("VerticalCRS"), "is of type VerticalCRS"));
    OK(says(R"({"type":"GeographicCRS","coordinate_system":{"axis":[{},{},{}]}})",
            "has 3 axes"));
    OK(says(R"({"type":"ProjectedCRS","coordinate_system":{"axis":[]}})",
            "has 0 axes"));
    OK(says(R"({"type":"ProjectedCRS","coordinate_system":{"axis":{}}})",
            "has no coordinate_system axis list"));
    OK(says(R"({"type":"ProjectedCRS"})", "has no coordinate_system axis list"));
    OK(says(R"({"type":7,)" + two_axes + "}", "the CRS definition has no type"));
    OK(says(R"({"type":"BoundCRS"})", "the source of the BoundCRS has no type"));
    OK(says(R"({"type":"BoundCRS","source_crs":{"type":"ProjectedCRS"}})",
            "the source of the BoundCRS has no coordinate_system axis list"));
    // A type that is not a short identifier is not echoed back.
    OK(says(R"({"type":"Projected CRS\nforged",)" + two_axes + "}",
            "the CRS definition has a type rumi does not store"));
    OK(says(crs(std::string(41, 'A')), "has a type rumi does not store"));

    CASE("the definition is checked as JSON")
    OK(says("", "the CRS definition is empty"));
    OK(says(R"(PROJCRS["x"])", "not a PROJJSON object"));
    OK(says(R"( {"type":"ProjectedCRS"})", "not a PROJJSON object"));
    OK(says(R"({"type":"ProjectedCRS"} )", "not a PROJJSON object"));
    OK(says(R"({"type":"ProjectedCRS"}{"a":1})", "text after the object at byte 23"));
    OK(says(R"({"type":"ProjectedCRS",})", "a member name expected"));
    OK(says(R"({"a":[1,]})", "a value expected"));
    OK(says(R"({"a":})", "a value expected"));
    OK(says(R"({"type" "ProjectedCRS"})", "':' expected"));
    OK(says(R"({"type":"ProjectedCRS" "a":1})", "',' or a closing bracket"));
    OK(says(R"({"a":[1}})", "',' or a closing bracket"));
    OK(says(R"({"a":{"b":1]})", "',' or a closing bracket"));
    OK(says(R"({"a":[1})", "',' or a closing bracket"));
    OK(says(R"({"a":{})", "the text ends inside a container"));
    OK(says(R"({'type':1})", "a member name expected"));
    OK(says(R"({"a":tru})", "a value expected"));
    OK(says(R"({"a":nul})", "a value expected"));
    OK(says(R"({"a":NaN})", "a value expected"));
    OK(says(R"({"a":+1})", "a value expected"));
    OK(says(R"({"a":.5})", "a value expected"));
    OK(says(R"({"a":01})", "',' or a closing bracket"));
    OK(says(R"({"a":1.})", "a bad number"));
    OK(says(R"({"a":1e})", "a bad number"));
    OK(says(R"({"a":-})", "a bad number"));
    OK(says(R"({"a":"x})", "an unterminated string"));
    OK(says(R"({"a":"x\"})", "an unterminated string"));
    OK(says(R"({"a":"x\})", "a bad escape at byte 7"));
    OK(says(R"({"a":"\x"})", "a bad escape at byte 6"));
    OK(says(R"({"a":"\u12G4"})", "a bad \\u escape"));
    OK(says(R"({"a":"\u12"})", "a bad \\u escape"));
    OK(says(R"({"a":"\u0000"})", "a \\u0000 escape"));
    OK(says(R"({"\u0000":1})", "a \\u0000 escape"));
    OK(says(R"({"a":"\udc00"})", "an unpaired surrogate escape"));
    OK(says(R"({"a":"\ud800"})", "an unpaired surrogate escape"));
    OK(says(R"({"a":"\ud800A"})", "an unpaired surrogate escape"));
    OK(says(R"({"a":"\ud800\ud800"})", "an unpaired surrogate escape"));
    OK(says(R"({"a":"\ud800\"})", "an unpaired surrogate escape"));
    OK(says("{\"a\":\"\x01\"}", "a control character in a string"));
    OK(says("{\"a\":\"\t\"}", "a control character in a string"));
    OK(says(std::string("{\"a\":\"\0\"}", 9), "contains a NUL byte"));
    OK(says("{\"a\":\"\xC0\xAF\"}", "not valid UTF-8"));
    OK(says("{\"a\":\"\xED\xA0\x80\"}", "not valid UTF-8"));
    OK(says("{" + std::string(65534, ' ') + "}", "past the 65535"));

    CASE("nesting stops at 32 levels, without recursion")
    auto nested = [](std::size_t levels, char open, char close) {
        return R"({"type":"ProjectedCRS","coordinate_system":{"axis":[{},{}]},)"
               R"("deep":)" + std::string(levels - 1, open)
               + std::string(levels - 1, close) + "}";
    };
    EQ(model(nested(32, '[', ']')), projected);
    OK(says(nested(33, '[', ']'), "nests deeper than 32 levels"));
    // A definition as long as a trailer allows, all brackets, fails fast.
    OK(says("{\"a\":" + std::string(65529, '[') + "}",
            "nests deeper than 32 levels"));
    std::string objects = "{";
    for (int i = 0; i < 40; ++i) objects += R"("a":{)";
    OK(says(objects + std::string(41, '}'), "nests deeper than 32 levels"));
}

void test_trailer_crs()
{
    using rumi::TimeAxis;
    using rumi::Trailer;
    const TimeAxis one_day{rumi::TIME_INSTANT, 86400, {19723}};
    auto says = [](const std::string& error, const char* what) {
        return error.find(what) != std::string::npos;
    };

    CASE("a CRS definition makes version 2, which is version 1 plus the text")
    auto v1 = rumi::encode_trailer(Trailer{{"red"}, one_day, ""}, 1, 1);
    auto v2 = rumi::encode_trailer(Trailer{{"red"}, one_day, SINUSOIDAL}, 1, 1);
    OK(v1.has_value() && v2.has_value());
    if (!v1 || !v2) return;
    rumi::TrailerHead head{};
    std::memcpy(&head, v1->data(), sizeof head);
    EQ(head.version, rumi::TRAILER_VERSION);
    std::memcpy(&head, v2->data(), sizeof head);
    EQ(head.version, rumi::TRAILER_VERSION_CRS);
    const std::size_t n = std::strlen(SINUSOIDAL);
    EQ(v2->size(), v1->size() + 2 + n);
    OK(std::equal(v1->begin() + sizeof head, v1->end(),
                  v2->begin() + sizeof head));
    std::uint16_t stored = 0;
    std::memcpy(&stored, v2->data() + v1->size(), 2);
    EQ(stored, n);

    auto back = rumi::decode_trailer(*v2, 1, 1);
    OK(back.has_value());
    if (back) {
        OK(back->crs == SINUSOIDAL);
        OK(back->bands == std::vector<std::string>{"red"});
        EQ(back->time.coords.front(), 19723);
    }
    auto plain = rumi::decode_trailer(*v1, 1, 1);
    OK(plain && plain->crs.empty());

    CASE("the writer stores only a PROJJSON object")
    auto refusal = [&](std::string crs) {
        auto out = rumi::encode_trailer(Trailer{{"red"}, one_day, std::move(crs)},
                                        1, 1);
        return out ? std::string() : out.error();
    };
    OK(says(refusal(R"(PROJCRS["MODIS Sinusoidal"])"), "not a PROJJSON object"));
    OK(says(refusal("ESRI:54009"), "not a PROJJSON object"));
    OK(says(refusal(" {} "), "not a PROJJSON object"));
    OK(says(refusal(std::string("{\0}", 3)), "contains a NUL"));
    OK(says(refusal("{\xC0\xAF}"), "not valid UTF-8"));
    // The longest definition a trailer stores is 65535 bytes.
    const std::size_t pad = rumi::MAX_CRS_TEXT_BYTES - std::strlen(SINUSOIDAL);
    OK(refusal("{" + std::string(pad, ' ') + (SINUSOIDAL + 1)).empty());
    OK(says(refusal("{" + std::string(pad + 1, ' ') + (SINUSOIDAL + 1)),
            "past the 65535"));
    OK(says(refusal(R"({"type":"CompoundCRS"})"), "is of type CompoundCRS"));
    OK(says(refusal(R"({"type":"ProjectedCRS",})"), "not valid JSON"));

    CASE("a reader refuses a damaged CRS definition")
    const std::size_t len_at = v1->size();
    auto empty = *v1;
    head = {rumi::TRAILER_MAGIC, rumi::TRAILER_VERSION_CRS};
    std::memcpy(empty.data(), &head, sizeof head);
    empty.resize(empty.size() + 2, std::byte{0});
    auto dec = rumi::decode_trailer(empty, 1, 1);
    OK(!dec && says(dec.error(), "the CRS definition is empty"));

    auto cut = *v2;
    cut.resize(len_at + 1);
    dec = rumi::decode_trailer(cut, 1, 1);
    OK(!dec && says(dec.error(), "ends before the length of its CRS"));

    auto short_text = *v2;
    short_text.pop_back();
    dec = rumi::decode_trailer(short_text, 1, 1);
    OK(!dec && says(dec.error(), "runs past the end of the trailer"));

    auto longer = *v2;
    longer.push_back(std::byte{0});
    dec = rumi::decode_trailer(longer, 1, 1);
    OK(!dec && says(dec.error(), "1 extra byte after the CRS definition"));

    // A version 1 trailer carrying the text is refused, not read as version 2.
    auto unmarked = *v2;
    head = {rumi::TRAILER_MAGIC, rumi::TRAILER_VERSION};
    std::memcpy(unmarked.data(), &head, sizeof head);
    dec = rumi::decode_trailer(unmarked, 1, 1);
    OK(!dec && says(dec.error(), "extra bytes after the time residuals"));

    auto wkt = *v2;
    wkt[len_at + 2] = std::byte{'P'};
    dec = rumi::decode_trailer(wkt, 1, 1);
    OK(!dec && says(dec.error(), "not a PROJJSON object"));

    auto future = *v2;
    head = {rumi::TRAILER_MAGIC, 3};
    std::memcpy(future.data(), &head, sizeof head);
    dec = rumi::decode_trailer(future, 1, 1);
    OK(!dec && says(dec.error(), "trailer version 3"));
}

std::vector<std::byte> file_bytes(const std::string& path)
{
    std::vector<std::byte> bytes;
    if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        for (int c; (c = std::fgetc(f)) != EOF;) bytes.push_back(std::byte(c));
        std::fclose(f);
    }
    return bytes;
}

std::string index_error(const std::vector<std::byte>& bytes)
{
    rumi::MemorySource memory(bytes.data(), bytes.size());
    auto blob = rumi::build_blob_from_source(memory);
    return blob ? std::string() : blob.error().message;
}

void test_user_defined_crs()
{
    constexpr std::size_t n = 4;  // 32 by 32 in 16-pixel tiles
    std::vector<std::vector<unsigned char>> payload(n);
    std::vector<const unsigned char*> ptrs(n);
    std::vector<std::size_t> sizes(n);
    for (std::size_t i = 0; i < n; ++i) {
        payload[i].assign(64, static_cast<unsigned char>(i));
        ptrs[i]  = payload[i].data();
        sizes[i] = payload[i].size();
    }
    const double modis[6] = {463.3127, 0, -20015109.354, 0, -463.3127,
                             10007554.677};
    auto says = [](const std::string& error, const char* what) {
        return error.find(what) != std::string::npos;
    };
    const std::string base = "/tmp/rumi_crs_" + std::to_string(std::random_device{}());
    const std::string user_path = base + "_user.rumi";
    const std::string epsg_path = base + "_epsg.rumi";

    CASE("a CRS the trailer defines leaves the header and the frames in place")
    auto user = desc_of(32, 32, 16, 1, modis, rumi::CRS_USER_DEFINED);
    label(user);
    user.trailer.crs = SINUSOIDAL;
    auto epsg = desc_of(32, 32, 16, 1, modis, 32718);
    label(epsg);

    auto user_blob = rumi::write_file(user_path.c_str(), user, ptrs.data(),
                                      sizes.data(), n);
    auto epsg_blob = rumi::write_file(epsg_path.c_str(), epsg, ptrs.data(),
                                      sizes.data(), n);
    OK(user_blob && epsg_blob);
    if (!user_blob || !epsg_blob) return;
    OK(*user_blob == *epsg_blob);
    EQ(*rumi::base_offset(user), *rumi::base_offset(epsg));
    const auto user_bytes = file_bytes(user_path);
    const auto epsg_bytes = file_bytes(epsg_path);
    EQ(user_bytes.size(), epsg_bytes.size() + 2 + std::strlen(SINUSOIDAL));

    rumi::FileGeo geo{};
    rumi::Trailer trailer{};
    auto rebuilt = rumi::build_blob_from_file(user_path.c_str(), &geo, &trailer);
    OK(rebuilt && *rebuilt == *user_blob);
    EQ(geo.epsg, rumi::CRS_USER_DEFINED);
    EQ(geo.transform[0], modis[0]);
    OK(trailer.crs == SINUSOIDAL);

    CASE("a geographic definition takes the geographic key")
    for (const std::uint16_t model : {rumi::MODEL_PROJECTED, rumi::MODEL_GEOGRAPHIC}) {
        auto keys = rumi::build_user_geokeys(model, false);
        OK(keys.has_value());
        if (!keys) continue;
        std::uint16_t v[16];
        std::memcpy(v, keys->directory.data(), 32);
        EQ(v[7], model);
        EQ(v[12], model == rumi::MODEL_GEOGRAPHIC ? rumi::GEOGRAPHIC_TYPE
                                                  : rumi::PROJECTED_TYPE);
        EQ(v[15], rumi::CRS_USER_DEFINED);
    }
    OK(!rumi::build_user_geokeys(rumi::MODEL_UNDEFINED, false).has_value());
    OK(!rumi::build_user_geokeys(3, false).has_value());
    OK(!rumi::build_geokeys(rumi::CRS_USER_DEFINED, false).has_value());

    CASE("the GeoKeys take the model of the definition, and a reader checks it")
    auto sphere = user;
    sphere.trailer.crs = SPHERE;
    const std::string sphere_path = base + "_sphere.rumi";
    OK(rumi::write_file(sphere_path.c_str(), sphere, ptrs.data(), sizes.data(),
                        n).has_value());
    const auto sphere_bytes = file_bytes(sphere_path);
    std::remove(sphere_path.c_str());
    OK(index_error(sphere_bytes).empty());
    // A projected header with the sphere's trailer: the frames end alike.
    const std::size_t user_end = user_bytes.size()
        - rumi::encode_trailer(user.trailer, 1, 1)->size();
    std::vector<std::byte> mixed(user_bytes.begin(),
                                 user_bytes.begin() + user_end);
    mixed.insert(mixed.end(), sphere_bytes.begin() + user_end,
                 sphere_bytes.end());
    OK(says(index_error(mixed), "GTModelType 1 is projected, but the CRS "
                                "definition is geographic"));

    CASE("the writer pairs EPSG 32767 with a definition")
    auto refusal = [&](rumi::WriteDesc d) {
        const std::string path = base + "_refused.rumi";
        auto out = rumi::write_file(path.c_str(), d, ptrs.data(), sizes.data(), n);
        std::remove(path.c_str());
        return out ? std::string() : out.error().message;
    };
    auto no_text = user;
    no_text.trailer.crs.clear();
    OK(says(refusal(no_text), "none was given"));
    auto coded = epsg;
    coded.trailer.crs = SINUSOIDAL;
    OK(says(refusal(coded), "needs EPSG 32767"));
    auto compound = user;
    compound.trailer.crs = R"({"type":"CompoundCRS","name":"x","components":[]})";
    OK(says(refusal(compound), "is of type CompoundCRS"));
    // The first frame offset does not depend on the definition.
    OK(rumi::base_offset(no_text) == rumi::base_offset(epsg));
    auto bare = desc_of(32, 32, 16, 1, nullptr, 0);
    label(bare);
    bare.trailer.crs = SINUSOIDAL;
    OK(says(refusal(bare), "needs EPSG 32767"));

    CASE("a reader refuses a GeoKey and a trailer that disagree")
    // Swap trailers between the two files: the frames end at the same offset.
    const std::size_t frames_end = epsg_bytes.size()
        - rumi::encode_trailer(epsg.trailer, 1, 1)->size();
    std::vector<std::byte> lost(user_bytes.begin(),
                                user_bytes.begin() + frames_end);
    lost.insert(lost.end(), epsg_bytes.begin() + frames_end, epsg_bytes.end());
    OK(says(index_error(lost), "the trailer has no CRS definition"));

    std::vector<std::byte> stray(epsg_bytes.begin(),
                                 epsg_bytes.begin() + frames_end);
    stray.insert(stray.end(), user_bytes.begin() + frames_end, user_bytes.end());
    OK(says(index_error(stray), "do not name the user-defined CRS 32767"));

    CASE("the C API writes the definition and info returns it")
    const char* texts[1] = {"band 0"};
    const std::int64_t day[1] = {1704067200};
    rumi_write_desc desc{};
    desc.image_width       = 32;
    desc.image_length      = 32;
    desc.time_count        = 1;
    desc.tile_size         = 16;
    desc.samples_per_pixel = 1;
    desc.dtype             = RUMI_DT_UINT16;
    desc.transform         = modis;
    desc.epsg              = RUMI_CRS_USER_DEFINED;
    desc.band_texts        = texts;
    desc.band_text_count   = 1;
    desc.time_type         = rumi::TIME_INSTANT;
    desc.time              = day;
    desc.time_coords       = 1;
    desc.crs_projjson      = SINUSOIDAL;
    auto write = [&]() {
        unsigned char* blob = nullptr;
        std::size_t blob_size = 0;
        const rumi_status st = rumi_write(user_path.c_str(), &desc, ptrs.data(),
                                          sizes.data(), n, &blob, &blob_size);
        rumi_free(blob);
        return st;
    };
    EQ(write(), RUMI_OK);

    rumi_source* src = nullptr;
    rumi_metadata meta{};
    EQ(rumi_source_file(user_path.c_str(), &src), RUMI_OK);
    if (src) EQ(rumi_info(src, nullptr, 0, &meta), RUMI_OK);
    EQ(meta.epsg, std::uint32_t(RUMI_CRS_USER_DEFINED));
    OK(meta.crs_projjson && std::strcmp(meta.crs_projjson, SINUSOIDAL) == 0);
    rumi_metadata header{};
    EQ(rumi_info(nullptr, meta.blob, meta.blob_size, &header), RUMI_OK);
    OK(header.crs_projjson == nullptr);
    rumi_metadata_free(&header);
    rumi_metadata_free(&meta);
    OK(meta.crs_projjson == nullptr);
    rumi_source_free(src);

    CASE("the C API bounds the scan of an unterminated definition")
    std::vector<char> endless(rumi::MAX_CRS_TEXT_BYTES + 1, '{');
    desc.crs_projjson = endless.data();
    EQ(write(), RUMI_ERR_INVALID);
    OK(says(rumi_last_error(), "exceeds the 65535 bytes"));
    desc.crs_projjson = "";
    EQ(write(), RUMI_ERR_INVALID);
    OK(says(rumi_last_error(), "crs_projjson is empty"));

    std::remove(user_path.c_str());
    std::remove(epsg_path.c_str());
}

int main()
{
    test_checksum_verification();
    test_frame_pattern();
    test_frame_unit_registry();
    test_trailer_time();
    test_trailer_bands();
    test_trailer_malformed();
    test_trailer_budgets();
    test_crs_definition();
    test_trailer_crs();
    test_user_defined_crs();
    test_c_api_metadata();
    test_base_offset_matches_the_spec();
    test_frame_start_without_frames();
    test_georeferencing_does_not_change_the_size();
    test_base_offset_accepts_valid_tile_sizes();
    test_writer_rejects_a_noncanonical_frame_unit();
    test_geokeys();
    test_parse_blob();
    test_count_packing();
    test_write_then_read_back();
    test_plan_ranges();
    test_plan_ranges_c_api_rejects_invalid_requests();
    test_read_c_api_rejects_invalid_requests();
    test_info_c_api();
    test_metadata_from_both_ends();
    test_write_c_api_band_texts();
    test_geozl_c_api();
    test_read_many_c_api();
    test_dtype_table();
    test_dlpack_wrappers();
    test_dlpack_capsule_destructor();
    test_thread_pool_batches();
    test_failed_pool_construction_releases_the_count();
#if !defined(_WIN32) && !defined(RUMI_TSAN)
    test_fork_ignores_an_inherited_construction_lock();
#endif
    test_thread_count();
#if !defined(_WIN32) && !defined(RUMI_TSAN)
    test_gpu_thread_count();
#endif
    test_concurrent_global_pool_construction();
    test_pinned_configuration_status();

    std::printf("\n%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
