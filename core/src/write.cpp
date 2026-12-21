#include "rumi/rumi.hpp"

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <initializer_list>
#include <string>
#include <vector>

namespace rumi {
namespace {

// The build requires a little-endian host, so values can be copied directly.
template <typename T>
void put(std::vector<std::byte>& out, T value)
{
    const std::size_t at = out.size();
    out.resize(at + sizeof(T));
    std::memcpy(out.data() + at, &value, sizeof(T));
}

struct Entry {
    std::uint16_t          tag;
    std::uint16_t          type;
    std::uint64_t          count;
    std::vector<std::byte> payload;
};

template <typename T>
Entry pack(std::uint16_t tag, std::uint16_t type, std::initializer_list<T> values)
{
    Entry e{tag, type, values.size(), {}};
    e.payload.reserve(values.size() * sizeof(T));
    for (T v : values) put(e.payload, v);
    return e;
}

template <typename T>
Entry pack(std::uint16_t tag, std::uint16_t type, const std::vector<T>& values)
{
    Entry e{tag, type, values.size(), {}};
    e.payload.reserve(values.size() * sizeof(T));
    for (T v : values) put(e.payload, v);
    return e;
}

// Wrap an encoded GeoKey payload in an IFD entry.
Entry adopt(std::uint16_t tag, std::uint16_t type,
            const std::vector<std::byte>& raw)
{
    const std::uint64_t count = raw.size() / tiff_field_bytes(type);
    return Entry{tag, type, count, raw};
}

// Look up the on-disk sample encoding in the dtype registry.
bool sample_encoding(rumi_dtype dt, std::uint8_t* sf, std::uint8_t* bits) noexcept
{
    const rumi_dtype_info* row = find_dtype(dt);
    if (!row) return false;
    *sf   = row->sample_format;
    *bits = row->bits;
    return true;
}

// user_model is the GeoTIFF model of a CRS the trailer defines.
std::expected<std::vector<Entry>, std::string>
geo_entries(const WriteDesc& d, std::uint16_t user_model)
{
    static const double IDENTITY[6] = {1.0, 0.0, 0.0, 0.0, 1.0, 0.0};
    const double* t = d.transform ? d.transform : IDENTITY;

    std::vector<Entry> out;
    out.push_back(pack(TAG_MODEL_TRANSFORMATION, TIFF_DOUBLE,
                       {t[0], t[1], 0.0, t[2],
                        t[3], t[4], 0.0, t[5],
                        0.0,  0.0,  0.0, 0.0,
                        0.0,  0.0,  0.0, 1.0}));

    auto keys = d.transform && d.epsg == CRS_USER_DEFINED
        ? build_user_geokeys(user_model, d.pixel_is_point)
        : build_geokeys(d.transform ? d.epsg : 0, d.pixel_is_point);
    if (!keys) return std::unexpected(keys.error());
    out.push_back(adopt(TAG_GEO_KEY_DIRECTORY, TIFF_SHORT, keys->directory));
    return out;
}


std::vector<Entry>
base_entries(const WriteDesc& d, std::uint64_t frame_count,
             std::uint8_t sf, std::uint8_t bits)
{
    const std::uint16_t spp = d.samples_per_pixel;
    std::vector<Entry> e;
    e.push_back(pack(TAG_IMAGE_WIDTH,       TIFF_LONG,  {d.image_width}));
    e.push_back(pack(TAG_IMAGE_LENGTH,      TIFF_LONG,  {d.image_length}));
    e.push_back(pack(TAG_BITS_PER_SAMPLE,   TIFF_SHORT,
                     std::vector<std::uint16_t>(spp, bits)));
    e.push_back(pack(TAG_SAMPLES_PER_PIXEL, TIFF_SHORT, {spp}));
    e.push_back(pack(TAG_TILE_WIDTH,        TIFF_SHORT, {d.tile_size}));
    e.push_back(pack(TAG_TILE_LENGTH,       TIFF_SHORT, {d.tile_size}));
    e.push_back(Entry{TAG_TILE_OFFSETS,     TIFF_LONG8, frame_count, {}});
    e.push_back(Entry{TAG_TILE_BYTE_COUNTS, TIFF_LONG,  frame_count, {}});
    e.push_back(pack(TAG_SAMPLE_FORMAT,     TIFF_SHORT,
                     std::vector<std::uint16_t>(spp, sf)));
    return e;
}

// Place external values in entry order and return the following byte offset.
std::uint64_t place_external(const std::vector<Entry>& entries,
                             std::uint64_t cursor,
                             std::vector<std::uint64_t>& at)
{
    at.assign(entries.size(), 0);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const std::uint64_t size =
            tiff_field_bytes(entries[i].type) * entries[i].count;
        if (size <= IFD_INLINE_BYTES) continue;
        at[i] = cursor;
        cursor += size + (size & 1);
    }
    return cursor;
}

struct Grid {
    std::uint32_t across;
    std::uint32_t down;
    std::uint64_t frames;
    std::uint8_t  sample_format;
    std::uint8_t  bits;
};

std::expected<Grid, std::string> grid_of(const WriteDesc& d)
{
    if (d.image_width == 0 || d.image_length == 0)
        return errf("image is %ux%u, both dimensions must be non-zero",
                   d.image_width, d.image_length);
    if (d.tile_size == 0)
        return errf("tile_size must be at least 1");
    if (d.time_count == 0)
        return errf("time_count must be at least 1");
    if (d.samples_per_pixel == 0)
        return errf("samples_per_pixel must be at least 1");
    if (!unit_is_defined(d.frame_unit))
        return errf("frame_unit is %u; the registry runs 0 to %zu",
                   unsigned(d.frame_unit), UNIT_REGISTRY.size() - 1);
    if (!unit_valid_for(d.frame_unit, d.samples_per_pixel, d.time_count))
        return errf("frame_unit %u is not valid for %u bands and %u time steps",
                    unsigned(d.frame_unit), unsigned(d.samples_per_pixel),
                    d.time_count);
    if ((d.transform == nullptr) != (d.epsg == 0))
        return errf("transform and a CRS must be given together");
    static constexpr const char* COEFFICIENT[6] = {
        "x_res", "row_rot", "x_origin", "col_rot", "y_res", "y_origin"};
    for (int i = 0; d.transform && i < 6; ++i) {
        if (!std::isfinite(d.transform[i]))
            return errf("transform %s is %g; every coefficient must be finite",
                        COEFFICIENT[i], d.transform[i]);
    }

    Grid g{};
    if (!sample_encoding(d.dtype, &g.sample_format, &g.bits))
        return errf("unknown dtype");

    g.across = 1 + (d.image_width  - 1) / d.tile_size;
    g.down   = 1 + (d.image_length - 1) / d.tile_size;
    // Indexed axes multiply frames per grid position.
    if (!frame_count_of(d.frame_unit, g.across, g.down, d.samples_per_pixel,
                        d.time_count, &g.frames))
        return errf("frame count overflows uint64");
    if (g.frames > 0xFFFFFFFFu)
        return errf("frame count overflows uint32: %llu",
                   static_cast<unsigned long long>(g.frames));
    return g;
}

// Planned IFD, external values, and first frame offset.
struct Layout {
    std::vector<Entry>         entries;
    std::vector<std::uint64_t> external;
    std::uint64_t              base;
};

std::expected<Layout, std::string>
plan(const WriteDesc& d, const Grid& g, std::uint16_t user_model)
{
    Layout l;
    l.entries = base_entries(d, g.frames, g.sample_format, g.bits);

    auto geo = geo_entries(d, user_model);
    if (!geo) return std::unexpected(geo.error());
    l.entries.insert(l.entries.end(),
                     std::make_move_iterator(geo->begin()),
                     std::make_move_iterator(geo->end()));

    // Rumi's two private tags are last in the fixed profile.
    l.entries.push_back(pack(TAG_FRAME_UNIT, TIFF_SHORT,
        {static_cast<std::uint16_t>(d.frame_unit)}));
    l.entries.push_back(pack(TAG_TIME_COUNT, TIFF_LONG, {d.time_count}));

    l.base = place_external(l.entries, IFD_OFFSET + IFD_SIZE, l.external);

    // The writer builds the complete pre-frame region in memory.
    if (l.base > 0xFFFFFFFFu)
        return errf("the header would be %llu bytes, past what this writer builds",
                   static_cast<unsigned long long>(l.base));
    return l;
}

}  // namespace


std::expected<std::uint64_t, std::string>
base_offset(const WriteDesc& d) noexcept
try {
    auto g = grid_of(d);
    if (!g) return std::unexpected(g.error());

    // The model sets two GeoKey values, not the layout, so the offset does not
    // need the CRS definition.
    auto l = plan(d, *g, MODEL_PROJECTED);
    if (!l) return std::unexpected(l.error());
    return l->base;
}
catch (const std::exception& e) {
    return errf("base_offset: %s", e.what());
}


std::expected<std::vector<std::byte>, Error>
write_file(const char* path, const WriteDesc& d,
           const unsigned char* const* frames, const std::size_t* sizes,
           std::size_t frame_count) noexcept
try {
    auto g = grid_of(d);
    if (!g) return fail(RUMI_ERR_INVALID, std::move(g.error()));

    if (frame_count != g->frames)
        return failf(RUMI_ERR_INVALID, "expected %llu frames for this grid, got %zu",
                     static_cast<unsigned long long>(g->frames), frame_count);

    for (std::size_t i = 0; i < frame_count; ++i) {
        if (!frames[i])
            return failf(RUMI_ERR_INVALID, "the %s frame is null",
                         ordinal(i + 1).c_str());
        if (sizes[i] == 0)
            return failf(RUMI_ERR_INVALID, "the %s frame has an empty payload",
                         ordinal(i + 1).c_str());
        if (sizes[i] > 0xFFFFFFFFu)
            return failf(RUMI_ERR_INVALID,
                         "the %s frame is %zu bytes, over the uint32 the header holds",
                         ordinal(i + 1).c_str(), sizes[i]);
    }

    const std::uint16_t spp = d.samples_per_pixel;
    const auto n = static_cast<std::size_t>(g->frames);

    std::vector<std::uint32_t> counts(n);
    for (std::size_t i = 0; i < n; ++i)
        counts[i] = static_cast<std::uint32_t>(sizes[i]);

    const CountPacking cp = plan_counts(counts);
    if (!expanded_index_fits(g->frames, cp.bits)) {
        return failf(RUMI_ERR_INVALID,
                     "%llu variable-size frames need an expanded index larger "
                     "than this reader accepts",
                     static_cast<unsigned long long>(g->frames));
    }

    // EPSG 32767 names the CRS the trailer defines, and only it. The GeoKeys
    // take the model from the definition.
    if ((d.epsg == CRS_USER_DEFINED) != !d.trailer.crs.empty()) {
        return fail(RUMI_ERR_INVALID, d.trailer.crs.empty()
            ? "EPSG 32767 names a CRS defined in PROJJSON, but none was given"
            : "a PROJJSON CRS needs EPSG 32767, the user-defined value");
    }
    std::uint16_t model = MODEL_UNDEFINED;
    if (!d.trailer.crs.empty()) {
        auto m = crs_definition_model(d.trailer.crs);
        if (!m) return fail(RUMI_ERR_INVALID, std::move(m.error()));
        model = *m;
    }

    auto l = plan(d, *g, model);
    if (!l) return fail(RUMI_ERR_INVALID, std::move(l.error()));

    // Derive TileOffsets by prefix sum in frame-index order.
    std::vector<std::uint64_t> offsets(n);
    std::uint64_t running = l->base;
    for (std::size_t i = 0; i < n; ++i) {
        offsets[i] = running;
        running += sizes[i];
    }
    for (auto& e : l->entries) {
        if (e.tag == TAG_TILE_OFFSETS) {
            e.payload.reserve(n * sizeof(std::uint64_t));
            for (std::size_t i = 0; i < n; ++i) put(e.payload, offsets[i]);
        } else if (e.tag == TAG_TILE_BYTE_COUNTS) {
            e.payload.reserve(n * sizeof(std::uint32_t));
            for (std::uint32_t c : counts) put(e.payload, c);
        }
    }

    std::vector<std::byte> head;
    head.reserve(static_cast<std::size_t>(l->base));
    put<std::uint32_t>(head, FILE_MAGIC);
    put<std::uint16_t>(head, FILE_VERSION);
    put<std::uint16_t>(head, 0);            // reserved
    put<std::uint64_t>(head, IFD_OFFSET);
    put<std::uint64_t>(head, l->entries.size());

    std::vector<std::byte> ext;
    for (std::size_t i = 0; i < l->entries.size(); ++i) {
        const Entry& e = l->entries[i];
        put(head, e.tag);
        put(head, e.type);
        put(head, e.count);
        if (e.payload.size() <= IFD_INLINE_BYTES) {
            const std::size_t at = head.size();
            head.resize(at + IFD_INLINE_BYTES, std::byte{0});
            std::memcpy(head.data() + at, e.payload.data(), e.payload.size());
        } else {
            put(head, l->external[i]);
            ext.insert(ext.end(), e.payload.begin(), e.payload.end());
            if (e.payload.size() & 1) ext.push_back(std::byte{0});
        }
    }
    put<std::uint64_t>(head, 0);  // one IFD, no next
    head.insert(head.end(), ext.begin(), ext.end());
    head.resize(static_cast<std::size_t>(l->base), std::byte{0});

    // Validate and encode the trailer before creating the output file.
    auto encoded = encode_trailer(d.trailer, spp, d.time_count);
    if (!encoded) return fail(RUMI_ERR_INVALID, std::move(encoded.error()));
    const std::vector<std::byte>& trailer = *encoded;

    std::FILE* fp = std::fopen(path, "wb");
    if (!fp) {
        return failf(RUMI_ERR_IO, "could not open %s for writing: %s", path,
                     std::strerror(errno));
    }

    bool ok = std::fwrite(head.data(), 1, head.size(), fp) == head.size();
    for (std::size_t i = 0; ok && i < frame_count; ++i)
        ok = std::fwrite(frames[i], 1, sizes[i], fp) == sizes[i];

    // The trailer immediately follows the final frame.
    if (ok) ok = std::fwrite(trailer.data(), 1, trailer.size(), fp)
                 == trailer.size();
    const int write_errno = errno;
    const bool closed = std::fclose(fp) == 0;
    if (!ok || !closed) {
        const int why = ok ? errno : write_errno;
        std::remove(path);
        return failf(RUMI_ERR_IO, "write to %s failed: %s", path,
                     std::strerror(why));
    }

    struct Unless {
        const char* path;
        bool        keep{false};
        ~Unless() { if (!keep) std::remove(path); }
    } leave_nothing{path};

    BlobHeader bh{};
    bh.image_width       = d.image_width;
    bh.image_length      = d.image_length;
    bh.time_count        = d.time_count;
    bh.tile_width        = d.tile_size;
    bh.tile_length       = d.tile_size;
    bh.samples_per_pixel = spp;
    bh.bits_per_sample   = g->bits;
    bh.sample_format     = g->sample_format;
    bh.frame_unit        = d.frame_unit;

    // Verify the planned base offset against the format formula.
    if (l->base != derived_base_offset(spp, n)) {
        return failf(RUMI_ERR_INTERNAL,
                     "laid the frames at %llu, the profile puts them at %llu",
                     static_cast<unsigned long long>(l->base),
                     static_cast<unsigned long long>(derived_base_offset(spp, n)));
    }

    std::vector<std::byte> blob = encode_blob(bh, counts);

    leave_nothing.keep = true;
    return blob;
}
catch (const std::bad_alloc&) {
    return failf(RUMI_ERR_OOM, "allocation failed while writing %s", path);
}
catch (const std::exception& e) {
    return failf(RUMI_ERR_INTERNAL, "write_file: %s", e.what());
}

}  // namespace rumi
