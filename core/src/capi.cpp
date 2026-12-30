#include "rumi/rumi.hpp"

#include <cstdlib>
#include <memory>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Error state.

namespace {

// The public C API promises per-thread error text.
thread_local std::string g_last_error;

struct FreeDeleter {
    void operator()(void* ptr) const noexcept { std::free(ptr); }
};

struct DlpackDataFree {
    void operator()(std::byte* ptr) const noexcept { rumi::free_dlpack_data(ptr); }
};
using DlpackData = std::unique_ptr<std::byte, DlpackDataFree>;

// Move assignment avoids a newer libstdc++ symbol required by assign().
void set_error(std::string_view msg) noexcept
{
    try { g_last_error = std::string(msg); } catch (...) { g_last_error.clear(); }
}

template <typename F>
rumi_status capi_call(F&& body) noexcept
{
    // Each API call owns its error state.
    g_last_error.clear();
    try {
        return body();
    } catch (const std::bad_alloc&) {
        set_error("allocation failed");
        return RUMI_ERR_OOM;
    } catch (const std::length_error& e) {
        // Containers may reject an impossible plan before they allocate it.
        set_error(e.what());
        return RUMI_ERR_OOM;
    } catch (const std::exception& e) {
        set_error(e.what());
        return RUMI_ERR_INTERNAL;
    } catch (...) {
        set_error("unknown exception");
        return RUMI_ERR_INTERNAL;
    }
}

// Avoid loading an out-of-range C enum value in C++.
rumi_dtype checked_dtype(const rumi_dtype& dtype) noexcept
{
    int value = 0;
    static_assert(sizeof value == sizeof dtype);
    std::memcpy(&value, &dtype, sizeof value);
    const rumi_dtype_info* table = nullptr;
    const size_t rows = rumi_dtype_registry(&table);
    for (size_t i = 0; i < rows; ++i) {
        if (table[i].code == value) return static_cast<rumi_dtype>(value);
    }
    return RUMI_DT_UNKNOWN;
}

}  // namespace


// Global.

extern "C" int rumi_api_version(void)
{
    return RUMI_API_VERSION;
}

extern "C" const char* rumi_axis_name(uint8_t axis)
{
    const std::string_view n = rumi::axis_name(axis);
    return n.empty() ? nullptr : n.data();
}

extern "C" rumi_status
rumi_check_samples(const void* data, size_t n_bytes, rumi_dtype dtype)
{
    return capi_call([&]() -> rumi_status {
        const rumi_dtype dt = checked_dtype(dtype);
        if (!data && n_bytes) {
            set_error("rumi_check_samples: null argument");
            return RUMI_ERR_INVALID;
        }
        if (dt == RUMI_DT_UNKNOWN) {
            set_error("rumi_check_samples: unknown dtype");
            return RUMI_ERR_INVALID;
        }
        if (dt != RUMI_DT_BOOL) return RUMI_OK;
        const auto* p = static_cast<const unsigned char*>(data);
        for (size_t i = 0; i < n_bytes; ++i) {
            if (p[i] > 1) {
                set_error("sample " + std::to_string(i)
                          + " is not a boolean byte; expected 0 or 1");
                return RUMI_ERR_INVALID;
            }
        }
        return RUMI_OK;
    });
}

extern "C" const char* rumi_version_string(void)
{
    return RUMI_VERSION_STRING;
}

extern "C" int rumi_openzl_format_version(void)
{
    return rumi::openzl_format_version();
}

extern "C" size_t rumi_dtype_info_size(void)
{
    return sizeof(rumi_dtype_info);
}

extern "C" size_t rumi_dtype_registry(const rumi_dtype_info** out)
{
    std::size_t n = 0;
    const rumi_dtype_info* t = rumi::dtype_table(&n);
    if (out) *out = t;
    return n;
}

extern "C" const char* rumi_last_error(void)
{
    return g_last_error.empty() ? nullptr : g_last_error.c_str();
}

extern "C" void rumi_clear_error(void)
{
    g_last_error.clear();
}

extern "C" void rumi_free(void* ptr)
{
    std::free(ptr);
}

// Threads.

extern "C" uint64_t rumi_set_max_frame_bytes(uint64_t n)
{
    return rumi::set_max_frame_bytes(n);
}

extern "C" uint64_t rumi_get_max_frame_bytes(void)
{
    return rumi::max_frame_bytes();
}

extern "C" rumi_status rumi_set_num_threads(int n)
{
    return capi_call([&]() -> rumi_status {
        if (n < 1 || n > 1024) {
            set_error("num_threads must be in [1, 1024]");
            return RUMI_ERR_INVALID;
        }
        const int effective = rumi::set_num_threads(n);
        if (effective != n) {
            set_error("thread count is pinned at " + std::to_string(effective)
                      + ", not " + std::to_string(n));
            return RUMI_ERR_STATE;
        }
        return RUMI_OK;
    });
}

extern "C" rumi_status rumi_get_num_threads(int* out)
{
    return capi_call([&]() -> rumi_status {
        if (!out) {
            set_error("rumi_get_num_threads: null output");
            return RUMI_ERR_INVALID;
        }
        if (const char* error = rumi::thread_configuration_error()) {
            set_error(error);
            return RUMI_ERR_INVALID;
        }
        *out = rumi::num_threads();
        return RUMI_OK;
    });
}

// Checksums.

extern "C" rumi_status rumi_set_checksum_verification(int on)
{
    return capi_call([&]() -> rumi_status {
        if (on != 0 && on != 1) {
            set_error("checksum verification must be 0 or 1");
            return RUMI_ERR_INVALID;
        }
        const bool effective = rumi::set_checksum_verification(on != 0);
        if (effective != (on != 0)) {
            set_error("checksum verification is pinned at "
                      + std::to_string(effective ? 1 : 0) + ", not "
                      + std::to_string(on));
            return RUMI_ERR_STATE;
        }
        return RUMI_OK;
    });
}

extern "C" rumi_status rumi_get_checksum_verification(int* out)
{
    return capi_call([&]() -> rumi_status {
        if (!out) {
            set_error("rumi_get_checksum_verification: null output");
            return RUMI_ERR_INVALID;
        }
        if (const char* error = rumi::checksum_configuration_error()) {
            set_error(error);
            return RUMI_ERR_INVALID;
        }
        *out = rumi::checksum_verification() ? 1 : 0;
        return RUMI_OK;
    });
}

// Layout.

namespace {
// Default output axes for single and multi-item reads.
const char* default_pattern(size_t n, uint32_t times)
{
    if (n > 1) return times > 1 ? "n t b y x" : "n b y x";
    return times > 1 ? "t b y x" : "b y x";
}

void fill_layout(const rumi::LayoutPlan& plan, rumi_layout* out)
{
    std::memset(out, 0, sizeof(*out));
    out->ndim = static_cast<int>(plan.shape.size());
    for (size_t i = 0; i < plan.shape.size() && i < RUMI_OUT_NDIM; ++i) {
        out->shape[i] = plan.shape[i];
    }
    for (size_t i = 0; i < RUMI_OUT_NDIM; ++i) out->stride[i] = plan.stride[i];
    out->native = plan.native ? 1 : 0;
}

}  // namespace

extern "C" const char* rumi_default_pattern(size_t n_items, uint32_t times)
{
    return default_pattern(n_items, times ? times : 1);
}

extern "C" rumi_status
rumi_compile_layout(const char* pattern,
                    int64_t n, int64_t t, int64_t b, int64_t y, int64_t x,
                    rumi_layout* out)
{
    return capi_call([&]() -> rumi_status {
        if (!out) {
            set_error("rumi_compile_layout: null argument");
            return RUMI_ERR_INVALID;
        }
        // Keep default-pattern selection in the core for all bindings.
        const char* pat = pattern ? pattern
            : default_pattern(static_cast<size_t>(n),
                              static_cast<uint32_t>(t < 1 ? 1 : t));
        auto plan = rumi::compile_layout(pat, n, t, b, y, x);
        if (!plan) {
            set_error(plan.error());
            return RUMI_ERR_INVALID;
        }
        fill_layout(*plan, out);
        return RUMI_OK;
    });
}


extern "C" rumi_status
rumi_compile_frame_pattern(const char* pattern, rumi_frame_pattern* out)
{
    return capi_call([&]() -> rumi_status {
        if (!pattern || !out) {
            set_error("rumi_compile_frame_pattern: null argument");
            return RUMI_ERR_INVALID;
        }
        auto p = rumi::compile_frame_pattern(pattern);
        if (!p) {
            set_error(p.error());
            return RUMI_ERR_INVALID;
        }
        std::memset(out, 0, sizeof(*out));
        out->input_ndim = static_cast<int>(p->input_ndim);
        out->frame_ndim = static_cast<int>(p->frame_ndim);
        out->index_ndim = static_cast<int>(p->index_ndim);
        for (std::size_t i = 0; i < p->input_ndim; ++i) out->input[i] = p->input[i];
        for (std::size_t i = 0; i < p->frame_ndim; ++i) out->frame[i] = p->frame[i];
        for (std::size_t i = 0; i < p->index_ndim; ++i) out->index[i] = p->index[i];
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_frame_unit(const rumi_frame_pattern* pattern, uint16_t bands,
                uint32_t times, uint8_t* out)
{
    return capi_call([&]() -> rumi_status {
        if (!pattern || !out) {
            set_error("rumi_frame_unit: null argument");
            return RUMI_ERR_INVALID;
        }
        rumi::FramePattern p{};
        p.input_ndim = static_cast<std::size_t>(pattern->input_ndim);
        p.frame_ndim = static_cast<std::size_t>(pattern->frame_ndim);
        p.index_ndim = static_cast<std::size_t>(pattern->index_ndim);
        if (p.input_ndim > RUMI_MAX_AXES || p.frame_ndim > RUMI_MAX_AXES
            || p.index_ndim > 2) {
            set_error("rumi_frame_unit: pattern names too many axes");
            return RUMI_ERR_INVALID;
        }
        for (std::size_t i = 0; i < p.input_ndim; ++i) p.input[i] = pattern->input[i];
        for (std::size_t i = 0; i < p.frame_ndim; ++i) p.frame[i] = pattern->frame[i];
        for (std::size_t i = 0; i < p.index_ndim; ++i) p.index[i] = pattern->index[i];
        auto u = rumi::frame_unit_for(p, bands, times);
        if (!u) {
            set_error(u.error());
            return RUMI_ERR_INVALID;
        }
        *out = *u;
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_unit_name(uint8_t unit, uint16_t bands, uint32_t times, char* out,
               size_t out_size)
{
    return capi_call([&]() -> rumi_status {
        if (!out || out_size == 0) {
            set_error("rumi_unit_name: null argument");
            return RUMI_ERR_INVALID;
        }
        const std::string n = rumi::unit_name(unit, bands, times);
        if (n.empty()) {
            set_error("frame_unit names no layout for this raster");
            return RUMI_ERR_INVALID;
        }
        if (n.size() + 1 > out_size) {
            set_error("rumi_unit_name: buffer too small");
            return RUMI_ERR_INVALID;
        }
        std::memcpy(out, n.c_str(), n.size() + 1);
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_unit_index_axes(uint8_t unit, uint16_t bands, uint32_t times,
                     uint8_t* out, int* out_ndim)
{
    return capi_call([&]() -> rumi_status {
        if (!out || !out_ndim) {
            set_error("rumi_unit_index_axes: null argument");
            return RUMI_ERR_INVALID;
        }
        if (!rumi::unit_valid_for(unit, bands, times)) {
            set_error("frame_unit names no layout for this raster");
            return RUMI_ERR_INVALID;
        }
        std::array<std::uint8_t, 2> axes{};
        const std::size_t n = rumi::unit_index_axes(unit, bands, times, axes);
        for (std::size_t i = 0; i < n; ++i) out[i] = axes[i];
        *out_ndim = static_cast<int>(n);
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_unit_from_name(const char* name, uint16_t bands, uint32_t times,
                    uint8_t* out)
{
    return capi_call([&]() -> rumi_status {
        if (!name || !out) {
            set_error("rumi_unit_from_name: null argument");
            return RUMI_ERR_INVALID;
        }
        auto u = rumi::unit_from_name(name, bands, times);
        if (!u) {
            set_error(u.error());
            return RUMI_ERR_INVALID;
        }
        *out = *u;
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_frame_count(uint8_t unit, uint32_t width, uint32_t length, uint16_t tile,
                 uint16_t bands, uint32_t times, uint32_t* out_across,
                 uint32_t* out_down, uint64_t* out_frames)
{
    return capi_call([&]() -> rumi_status {
        std::uint32_t across = 0, down = 0;
        auto n = rumi::frame_geometry(unit, width, length, tile, bands, times,
                                      &across, &down);
        if (!n) {
            set_error(n.error());
            return RUMI_ERR_INVALID;
        }
        if (out_across) *out_across = across;
        if (out_down)   *out_down   = down;
        if (out_frames) *out_frames = *n;
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_frame_locate(uint8_t unit, uint32_t width, uint32_t length, uint16_t tile,
                  uint16_t bands, uint32_t times, uint64_t index,
                  rumi_frame_at* out)
{
    return capi_call([&]() -> rumi_status {
        if (!out) {
            set_error("rumi_frame_locate: null argument");
            return RUMI_ERR_INVALID;
        }
        auto at = rumi::frame_at_index(unit, width, length, tile, bands, times,
                                       index);
        if (!at) {
            set_error(at.error());
            return RUMI_ERR_INVALID;
        }
        std::memset(out, 0, sizeof(*out));
        out->row  = at->row;  out->col = at->col; out->band = at->band;
        out->time = at->time;
        out->h    = at->h;    out->w   = at->w;
        out->ndim = static_cast<int>(at->ndim);
        for (std::size_t i = 0; i < at->ndim; ++i) {
            out->dims[i] = at->dims[i];
            out->perm[i] = at->perm[i];
        }
        return RUMI_OK;
    });
}


namespace {

// Compute the requested output size without overflowing size_t.
bool checked_read_size(std::initializer_list<size_t> extents,
                       size_t bytes_per_sample, size_t* out) noexcept
{
    size_t need = bytes_per_sample;
    for (size_t v : extents) {
#if defined(__GNUC__) || defined(__clang__)
        if (__builtin_mul_overflow(need, v, &need)) return false;
#else
        if (v != 0 && need > static_cast<size_t>(-1) / v) return false;
        need *= v;
#endif
    }
    *out = need;
    return true;
}

bool checked_mul_i64(std::int64_t value, std::int64_t positive,
                     std::int64_t* out) noexcept
{
    if (positive <= 0) return false;
    if (value > std::numeric_limits<std::int64_t>::max() / positive
        || value < std::numeric_limits<std::int64_t>::min() / positive) {
        return false;
    }
    *out = value * positive;
    return true;
}

// (NULL, 0) selects every index in file order; an array names at least one.
const char* selection_error(const int* values, size_t n, bool time) noexcept
{
    if (!values && n) {
        return time ? "times is NULL but n_times is not zero"
                    : "bands is NULL but n_bands is not zero";
    }
    if (values && !n) {
        return time ? "time selects no time step" : "bands selects no band";
    }
    return nullptr;
}

// NULL/0 means all 1-based positions in file order. Expanding all time steps
// is unavailable when time_count exceeds the signed int index range.
const char* times_fit(const int* times, size_t n_times, uint32_t tc) noexcept
{
    if (times && n_times > 0) return nullptr;      // the caller named them
    if (tc > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
        return "this file has more time steps than a read can index, so the "
               "ones past INT_MAX cannot be named at all";
    }
    if (static_cast<uint64_t>(tc) * sizeof(int) > rumi::max_frame_bytes()) {
        return "selecting every time step is past what this reader will "
               "allocate; pass the steps you want";
    }
    return nullptr;
}

std::vector<int> resolve_times(const int* times, size_t n_times, uint32_t tc)
{
    if (times && n_times > 0) {
        return std::vector<int>(times, times + n_times);
    }
    std::vector<int> all;
    all.reserve(tc);
    for (uint32_t i = 1; i <= tc; ++i) all.push_back(static_cast<int>(i));
    return all;
}

std::vector<int> resolve_bands(const int* bands, size_t n_bands, uint16_t spp)
{
    if (bands && n_bands > 0) {
        return std::vector<int>(bands, bands + n_bands);
    }
    std::vector<int> all;
    all.reserve(spp);
    for (int i = 1; i <= spp; ++i) all.push_back(i);
    return all;
}

void fill_header(const rumi::Header& h, rumi_header* out);

}  // namespace


// Sources.

struct rumi_source {
    std::unique_ptr<rumi::Source> impl;
    explicit rumi_source(std::unique_ptr<rumi::Source> p) noexcept
        : impl(std::move(p)) {}
};

extern "C" rumi_status rumi_source_file(const char* path, rumi_source** out)
{
    return capi_call([&]() -> rumi_status {
        if (!path || !out) {
            set_error("rumi_source_file: null argument");
            return RUMI_ERR_INVALID;
        }
        auto src = rumi::TransportSource::open(path);
        if (!src) {
            set_error(src.error());
            return RUMI_ERR_IO;
        }
        *out = new rumi_source(std::move(*src));
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_source_memory(const void* data, size_t size, rumi_source** out)
{
    return capi_call([&]() -> rumi_status {
        if (!data || !out) {
            set_error("rumi_source_memory: null argument");
            return RUMI_ERR_INVALID;
        }
        *out = new rumi_source(std::make_unique<rumi::MemorySource>(data, size));
        return RUMI_OK;
    });
}

extern "C" void rumi_source_free(rumi_source* src)
{
    delete src;
}

extern "C" void rumi_metadata_free(rumi_metadata* metadata)
{
    if (!metadata) return;
    std::free(metadata->blob);
    std::free(metadata->band_texts);
    std::free(metadata->time);
    std::free(metadata->crs_projjson);
    // A cleared value is safe to inspect or release again.
    std::memset(metadata, 0, sizeof(*metadata));
}

extern "C" rumi_status
rumi_info(rumi_source* source,
          const unsigned char* header, size_t header_size,
          rumi_metadata* out)
{
    return capi_call([&]() -> rumi_status {
        if (!out || (!source && !header)
            || ((header == nullptr) != (header_size == 0))) {
            set_error("info needs a source, a header, or both");
            return RUMI_ERR_INVALID;
        }

        std::vector<std::byte> canonical;
        rumi::FileGeo geo{};
        rumi::Trailer trailer{};
        if (source) {
            auto indexed = rumi::build_blob_from_source(
                *source->impl, &geo, &trailer);
            if (!indexed) {
                set_error(indexed.error().message);
                return indexed.error().status;
            }
            canonical = std::move(*indexed);
            if (header && (header_size != canonical.size()
                || std::memcmp(header, canonical.data(), header_size) != 0)) {
                set_error("external header does not match source");
                return RUMI_ERR_INVALID;
            }
        } else {
            canonical.assign(
                reinterpret_cast<const std::byte*>(header),
                reinterpret_cast<const std::byte*>(header) + header_size);
        }

        auto parsed = rumi::parse_blob(canonical);
        if (!parsed) {
            set_error(std::string(rumi::describe(parsed.error())));
            return RUMI_ERR_PARSE;
        }

        // Publish only a complete result so out stays unchanged on failure.
        rumi_metadata result{};
        fill_header(*parsed, &result.fields);
        result.has_source = source ? 1 : 0;
        if (source) {
            for (int i = 0; i < 6; ++i) result.transform[i] = geo.transform[i];
            result.epsg = geo.epsg;
            result.pixel_is_point = geo.pixel_is_point ? 1 : 0;
            result.time_type = trailer.time.type;
        }
        const rumi::TimeAxis& axis = trailer.time;

        std::unique_ptr<void, FreeDeleter> blob(
            std::malloc(canonical.empty() ? 1 : canonical.size()));
        if (!blob) {
            set_error("allocation failed");
            return RUMI_ERR_OOM;
        }
        if (!canonical.empty()) {
            std::memcpy(blob.get(), canonical.data(), canonical.size());
        }

        // One allocation holds the pointers and the texts they point into, so
        // rumi_metadata_free releases both.
        std::unique_ptr<void, FreeDeleter> texts;
        if (source) {
            std::size_t bytes = trailer.bands.size() * sizeof(char*);
            for (const std::string& text : trailer.bands) bytes += text.size() + 1;
            texts.reset(std::malloc(bytes));
            if (!texts) {
                set_error("allocation failed");
                return RUMI_ERR_OOM;
            }
            auto** slots = static_cast<char**>(texts.get());
            char* at = reinterpret_cast<char*>(slots + trailer.bands.size());
            for (std::size_t b = 0; b < trailer.bands.size(); ++b) {
                const std::string& text = trailer.bands[b];
                slots[b] = at;
                std::memcpy(at, text.data(), text.size());
                at[text.size()] = '\0';
                at += text.size() + 1;
            }
        }

        std::unique_ptr<void, FreeDeleter> times;
        if (source && !axis.coords.empty()) {
            if (axis.coords.size() > std::numeric_limits<size_t>::max()
                                     / sizeof(std::int64_t)) {
                set_error("time coordinate array is too large");
                return RUMI_ERR_OOM;
            }
            times.reset(std::malloc(axis.coords.size() * sizeof(std::int64_t)));
            if (!times) {
                set_error("allocation failed");
                return RUMI_ERR_OOM;
            }
            auto* dst = static_cast<std::int64_t*>(times.get());
            const auto scale = static_cast<std::int64_t>(axis.scale);
            for (size_t i = 0; i < axis.coords.size(); ++i) {
                if (!checked_mul_i64(axis.coords[i], scale, &dst[i])) {
                    set_error("a time coordinate in seconds does not fit in int64");
                    return RUMI_ERR_FORMAT;
                }
            }
        }

        std::unique_ptr<void, FreeDeleter> crs;
        if (source && !trailer.crs.empty()) {
            crs.reset(std::malloc(trailer.crs.size() + 1));
            if (!crs) {
                set_error("allocation failed");
                return RUMI_ERR_OOM;
            }
            std::memcpy(crs.get(), trailer.crs.data(), trailer.crs.size());
            static_cast<char*>(crs.get())[trailer.crs.size()] = '\0';
        }

        result.blob = static_cast<unsigned char*>(blob.release());
        result.blob_size = canonical.size();
        result.band_texts = static_cast<char**>(texts.release());
        result.band_text_count = source ? trailer.bands.size() : 0;
        result.time = static_cast<std::int64_t*>(times.release());
        result.time_coords = source ? axis.coords.size() : 0;
        result.crs_projjson = static_cast<char*>(crs.release());
        *out = result;
        return RUMI_OK;
    });
}


// Spec.

struct rumi_spec {
    rumi::Header h;
    explicit rumi_spec(rumi::Header&& hh) noexcept : h(std::move(hh)) {}
};

extern "C" rumi_status
rumi_plan_ranges(const rumi_spec* spec,
                 const int* times, size_t n_times,
                 const int* bands, size_t n_bands,
                 int y_off, int y_size, int x_off, int x_size,
                 rumi_range** out, size_t* out_count)
{
    return capi_call([&]() -> rumi_status {
        if (!spec || !out || !out_count) {
            set_error("rumi_plan_ranges: null argument");
            return RUMI_ERR_INVALID;
        }
        for (const char* why : {selection_error(bands, n_bands, false),
                                 selection_error(times, n_times, true)}) {
            if (why) {
                set_error(why);
                return RUMI_ERR_INVALID;
            }
        }
        const auto& h = spec->h;
        const auto picked   = resolve_bands(bands, n_bands, h.samples_per_pixel);
        if (const char* why = times_fit(times, n_times, h.time_count)) {
            set_error(why);
            return RUMI_ERR_INVALID;
        }
        const auto picked_t = resolve_times(times, n_times, h.time_count);
        auto planned = rumi::plan_ranges_checked(
            h, std::span<const int>(picked_t), std::span<const int>(picked),
            y_off, y_size, x_off, x_size);
        if (!planned) {
            set_error(planned.error());
            return RUMI_ERR_INVALID;
        }
        const auto& ranges = *planned;

        const size_t n = ranges.size();
        if (n > std::numeric_limits<size_t>::max() / sizeof(rumi_range)) {
            set_error("range array size overflows size_t");
            return RUMI_ERR_OOM;
        }
        auto* buf = static_cast<rumi_range*>(
            std::malloc(n ? n * sizeof(rumi_range) : 1));
        if (!buf) {
            set_error("allocation failed");
            return RUMI_ERR_OOM;
        }
        for (size_t i = 0; i < n; ++i)
            buf[i] = rumi_range{ranges[i].offset, ranges[i].length};
        *out = buf;
        *out_count = n;
        return RUMI_OK;
    });
}

namespace {

void fill_header(const rumi::Header& h, rumi_header* out)
{
    std::memset(out, 0, sizeof(*out));
    out->image_width       = h.image_width;
    out->image_length      = h.image_length;
    out->time_count        = h.time_count;
    out->tile_width        = h.tile_width;
    out->tile_length       = h.tile_length;
    out->samples_per_pixel = h.samples_per_pixel;
    out->bits_per_sample   = h.bits_per_sample;
    out->sample_format     = h.sample_format;
    out->frame_unit        = h.frame_unit;
    out->dtype             = h.dtype;
    out->tiles_across      = h.tiles_across;
    out->tiles_down        = h.tiles_down;
    out->base_frame_offset = h.base_frame_offset;
}

}  // namespace

extern "C" rumi_status
rumi_spec_parse(const unsigned char* blob, size_t blob_size,
                rumi_spec** out)
{
    return capi_call([&]() -> rumi_status {
        if (!blob || blob_size == 0 || !out) {
            set_error("rumi_spec_parse: null or empty argument");
            return RUMI_ERR_INVALID;
        }
        auto parsed = rumi::parse_blob(std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(blob), blob_size));
        if (!parsed) {
            set_error(std::string(rumi::describe(parsed.error())));
            return RUMI_ERR_PARSE;
        }
        *out = new rumi_spec(std::move(*parsed));
        return RUMI_OK;
    });
}

extern "C" void rumi_spec_destroy(rumi_spec* spec)
{
    delete spec;
}

extern "C" rumi_status
rumi_spec_header(const rumi_spec* spec, rumi_header* out)
{
    return capi_call([&]() -> rumi_status {
        if (!spec || !out) {
            set_error("rumi_spec_header: null argument");
            return RUMI_ERR_INVALID;
        }
        fill_header(spec->h, out);
        return RUMI_OK;
    });
}


// Read.

namespace {

struct SelectionSetup {
    std::vector<int> picked_b;
    std::vector<int> picked_t;
    rumi::LayoutPlan layout;
    size_t           need = 0;
};

// Selection expansion, default-layout choice, and output sizing must stay
// identical for caller-owned and DLPack output paths.
rumi_status prepare_selection(const rumi::Header& h, size_t n_items,
                              bool keep_single_n,
                              const int* times, size_t n_times,
                              const int* bands, size_t n_bands,
                              int y_size, int x_size, const char* pattern,
                              SelectionSetup* out)
{
    for (const char* why : {selection_error(bands, n_bands, false),
                             selection_error(times, n_times, true)}) {
        if (why) {
            set_error(why);
            return RUMI_ERR_INVALID;
        }
    }
    if (n_items == 0) {
        set_error("a read needs at least one item");
        return RUMI_ERR_INVALID;
    }
    if (y_size <= 0 || x_size <= 0) {
        set_error("the window height and width must be positive");
        return RUMI_ERR_INVALID;
    }
    if (n_items > static_cast<size_t>(
            std::numeric_limits<std::int64_t>::max())) {
        set_error("read item count exceeds the layout index range");
        return RUMI_ERR_INVALID;
    }

    out->picked_b = resolve_bands(bands, n_bands, h.samples_per_pixel);
    if (const char* why = times_fit(times, n_times, h.time_count)) {
        set_error(why);
        return RUMI_ERR_INVALID;
    }
    out->picked_t = resolve_times(times, n_times, h.time_count);

    const size_t default_n = keep_single_n && n_items == 1 ? 2 : n_items;
    const char* default_output = default_pattern(default_n, h.time_count);
    auto layout = rumi::compile_layout(
        pattern ? pattern : default_output,
        static_cast<int64_t>(n_items),
        static_cast<int64_t>(out->picked_t.size()),
        static_cast<int64_t>(out->picked_b.size()),
        static_cast<int64_t>(y_size), static_cast<int64_t>(x_size));
    if (!layout) {
        set_error(layout.error());
        return RUMI_ERR_INVALID;
    }
    out->layout = std::move(*layout);

    if (!checked_read_size({n_items, out->picked_t.size(),
                            out->picked_b.size(), static_cast<size_t>(y_size),
                            static_cast<size_t>(x_size)},
                           h.bytes_per_sample, &out->need)) {
        set_error("requested read size overflows size_t");
        return RUMI_ERR_INVALID;
    }
    return RUMI_OK;
}

// item is the one-based batch position, or zero for a single read.
rumi_status check_item(const rumi::Header& h, const SelectionSetup& setup,
                       int y_off, int y_size, int x_off, int x_size,
                       size_t item)
{
    auto ok = rumi::validate_request(h, setup.picked_t, setup.picked_b,
                                     y_off, y_size, x_off, x_size);
    if (ok) return RUMI_OK;
    set_error(item ? rumi::format_message("item %zu: %s", item, ok.error().c_str())
                   : ok.error());
    return RUMI_ERR_INVALID;
}

rumi_status prepare_read(const rumi::Header& h,
                         const int* times, size_t n_times,
                         const int* bands, size_t n_bands,
                         int y_off, int y_size, int x_off, int x_size,
                         const char* pattern, SelectionSetup* out)
{
    if (const rumi_status status = prepare_selection(
            h, 1, false, times, n_times, bands, n_bands,
            y_size, x_size, pattern, out);
        status != RUMI_OK) {
        return status;
    }
    return check_item(h, *out, y_off, y_size, x_off, x_size, 0);
}

rumi_status finish_read(const std::expected<void, rumi::Error>& result)
{
    if (result) return RUMI_OK;
    set_error(result.error().message);
    return result.error().status;
}

}  // namespace

extern "C" rumi_status
rumi_read(rumi_source* src, const rumi_spec* spec,
          const int* times, size_t n_times,
          const int* bands, size_t n_bands,
          int y_off, int y_size, int x_off, int x_size,
          const char* pattern, void* dst, size_t dst_size)
{
    return capi_call([&]() -> rumi_status {
        if (!src || !spec || !dst) {
            set_error("rumi_read: null argument");
            return RUMI_ERR_INVALID;
        }
        const auto& h = spec->h;
        SelectionSetup setup;
        if (const rumi_status status = prepare_read(
                h, times, n_times, bands, n_bands,
                y_off, y_size, x_off, x_size, pattern, &setup);
            status != RUMI_OK) {
            return status;
        }
        if (dst_size < setup.need) {
            set_error("dst buffer too small for the requested read");
            return RUMI_ERR_INVALID;
        }

        auto r = rumi::read_window(*src->impl, h,
                                   std::span<const int>(setup.picked_t),
                                   std::span<const int>(setup.picked_b),
                                   y_off, y_size, x_off, x_size,
                                   setup.layout,
                                   static_cast<std::byte*>(dst));
        return finish_read(r);
    });
}

struct rumi_gpu {
    std::unique_ptr<rumi::GpuDecoder> impl;
    explicit rumi_gpu(std::unique_ptr<rumi::GpuDecoder> p) noexcept
        : impl(std::move(p)) {}
};

extern "C" int rumi_gpu_available(int device_type)
{
    return rumi::GpuDecoder::available(device_type) ? 1 : 0;
}

extern "C" rumi_status rumi_gpu_current_device(int device_type, int* out)
{
    return capi_call([&]() -> rumi_status {
        if (!out) {
            set_error("rumi_gpu_current_device: null argument");
            return RUMI_ERR_INVALID;
        }
        auto device = rumi::GpuDecoder::current_device(device_type);
        if (!device) return finish_read(std::unexpected(device.error()));
        *out = *device;
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_gpu_create(int device_type, int device, size_t threads,
                size_t max_decoded_bytes, rumi_gpu** out)
{
    return capi_call([&]() -> rumi_status {
        if (!out) {
            set_error("rumi_gpu_create: null output");
            return RUMI_ERR_INVALID;
        }
        auto decoder = rumi::GpuDecoder::create(
            device_type, device, nullptr, threads, max_decoded_bytes);
        if (!decoder) {
            set_error(decoder.error().message);
            return decoder.error().status;
        }
        *out = new rumi_gpu(std::move(*decoder));
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_gpu_create_sycl(const void* queue, size_t threads,
                     size_t max_decoded_bytes, rumi_gpu** out)
{
    return capi_call([&]() -> rumi_status {
        if (!queue || !out) {
            set_error("rumi_gpu_create_sycl: null argument");
            return RUMI_ERR_INVALID;
        }
        auto decoder = rumi::GpuDecoder::create(
            RUMI_DEVICE_ONEAPI, 0, queue, threads, max_decoded_bytes);
        if (!decoder) {
            set_error(decoder.error().message);
            return decoder.error().status;
        }
        *out = new rumi_gpu(std::move(*decoder));
        return RUMI_OK;
    });
}

extern "C" void rumi_gpu_destroy(rumi_gpu* gpu)
{
    delete gpu;
}

extern "C" rumi_status rumi_gpu_synchronize(rumi_gpu* gpu)
{
    return capi_call([&]() -> rumi_status {
        if (!gpu) {
            set_error("rumi_gpu_synchronize: null context");
            return RUMI_ERR_INVALID;
        }
        return finish_read(gpu->impl->synchronize());
    });
}

// An Intel GPU decodes with Vulkan, which writes only to GeoZL's own memory.
static bool takes_destination(const rumi_gpu& gpu)
{
    if (gpu.impl->device_type() != RUMI_DEVICE_ONEAPI) return true;
    set_error("an Intel GPU reads only with the DLPack functions");
    return false;
}

extern "C" rumi_status
rumi_read_gpu(rumi_gpu* gpu, rumi_source* src, const rumi_spec* spec,
              const int* times, size_t n_times,
              const int* bands, size_t n_bands,
              int y_off, int y_size, int x_off, int x_size,
              const char* pattern, void* dst, size_t dst_size, void* stream,
              int decode_backend)
{
    return capi_call([&]() -> rumi_status {
        if (!gpu || !src || !spec || !dst) {
            set_error("rumi_read_gpu: null argument");
            return RUMI_ERR_INVALID;
        }
        if (!takes_destination(*gpu)) return RUMI_ERR_UNSUPPORTED;
        if (decode_backend != RUMI_GPU_DECODE_AUTO
            && decode_backend != RUMI_GPU_DECODE_CPU) {
            set_error("invalid GPU decode backend");
            return RUMI_ERR_INVALID;
        }
        const auto& h = spec->h;
        SelectionSetup setup;
        if (const rumi_status status = prepare_read(
                h, times, n_times, bands, n_bands,
                y_off, y_size, x_off, x_size, pattern, &setup);
            status != RUMI_OK) {
            return status;
        }
        if (dst_size < setup.need) {
            set_error("GPU destination is too small for the requested read");
            return RUMI_ERR_INVALID;
        }
        auto result = rumi::read_window_gpu(
            *gpu->impl, *src->impl, h,
            std::span<const int>(setup.picked_t),
            std::span<const int>(setup.picked_b),
            y_off, y_size, x_off, x_size, setup.layout,
            dst, dst_size, stream, decode_backend == RUMI_GPU_DECODE_CPU);
        return finish_read(result);
    });
}

static rumi_status
finish_dlpack(DlpackData buffer,
              const std::expected<void, rumi::Error>& r,
              const rumi::Header& h, const rumi::LayoutPlan& plan,
              DLManagedTensorVersioned** out)
{
    if (!r) return finish_read(r);
    DLManagedTensorVersioned* t = rumi::build_dlpack(
        buffer.get(), h.dtype, plan.shape.data(),
        static_cast<int>(plan.shape.size()));
    if (!t) {
        // Parsed headers always carry a registered DLPack dtype.
        set_error("out of memory allocating DLPack metadata");
        return RUMI_ERR_OOM;
    }
    (void) buffer.release();  // the tensor deleter frees it
    *out = t;
    return RUMI_OK;
}

// Queued work may still write the memory of a failed read, so wait first.
static rumi_status
finish_gpu_dlpack(rumi::GpuDecoder& gpu, rumi::GpuOutput* memory,
                  std::expected<void, rumi::Error> r,
                  const rumi::Header& h, const rumi::LayoutPlan& plan,
                  DLManagedTensorVersioned** out)
{
    if (r) r = gpu.finish(memory);
    if (!r) {
        (void) gpu.finish(memory);
        (void) gpu.synchronize();
        rumi::GpuDecoder::release(memory);
        return finish_read(r);
    }
    DLManagedTensorVersioned* t = rumi::build_gpu_dlpack(
        memory, h.dtype, plan.shape.data(),
        static_cast<int>(plan.shape.size()));
    if (!t) {
        rumi::GpuDecoder::release(memory);
        set_error("out of memory allocating DLPack metadata");
        return RUMI_ERR_OOM;
    }
    *out = t;
    return RUMI_OK;
}

extern "C" rumi_status
rumi_read_gpu_dlpack(rumi_gpu* gpu, rumi_source* src, const rumi_spec* spec,
                     const int* times, size_t n_times,
                     const int* bands, size_t n_bands,
                     int y_off, int y_size, int x_off, int x_size,
                     const char* pattern, int decode_backend,
                     DLManagedTensorVersioned** out)
{
    return capi_call([&]() -> rumi_status {
        if (!gpu || !src || !spec || !out) {
            set_error("rumi_read_gpu_dlpack: null argument");
            return RUMI_ERR_INVALID;
        }
        if (decode_backend != RUMI_GPU_DECODE_AUTO
            && decode_backend != RUMI_GPU_DECODE_CPU) {
            set_error("invalid GPU decode backend");
            return RUMI_ERR_INVALID;
        }
        const auto& h = spec->h;
        SelectionSetup setup;
        if (const rumi_status status = prepare_read(
                h, times, n_times, bands, n_bands,
                y_off, y_size, x_off, x_size, pattern, &setup);
            status != RUMI_OK) {
            return status;
        }
        auto memory = gpu->impl->allocate(setup.need);
        if (!memory) return finish_read(std::unexpected(memory.error()));
        auto r = rumi::read_window_gpu(
            *gpu->impl, *src->impl, h,
            std::span<const int>(setup.picked_t),
            std::span<const int>(setup.picked_b),
            y_off, y_size, x_off, x_size, setup.layout,
            rumi::GpuDecoder::target(*memory), setup.need,
            gpu->impl->stream(),
            decode_backend == RUMI_GPU_DECODE_CPU);
        return finish_gpu_dlpack(*gpu->impl, *memory, r, h, setup.layout, out);
    });
}

extern "C" rumi_status
rumi_dlpack_wait(DLManagedTensorVersioned* tensor, void* stream)
{
    return capi_call([&]() -> rumi_status {
        if (!tensor) {
            set_error("rumi_dlpack_wait: null tensor");
            return RUMI_ERR_INVALID;
        }
        // CPU tensors keep no manager_ctx and are ready already.
        if (tensor->deleter != rumi_dlpack_free || !tensor->manager_ctx) {
            return RUMI_OK;
        }
        return finish_read(rumi::GpuDecoder::hand_off(
            static_cast<rumi::GpuOutput*>(tensor->manager_ctx), stream));
    });
}

extern "C" rumi_status
rumi_read_dlpack(rumi_source* src, const rumi_spec* spec,
                 const int* times, size_t n_times,
                 const int* bands, size_t n_bands,
                 int y_off, int y_size, int x_off, int x_size,
                 const char* pattern, DLManagedTensorVersioned** out)
{
    return capi_call([&]() -> rumi_status {
        if (!src || !spec || !out) {
            set_error("rumi_read_dlpack: null argument");
            return RUMI_ERR_INVALID;
        }
        const auto& h = spec->h;
        SelectionSetup setup;
        if (const rumi_status status = prepare_read(
                h, times, n_times, bands, n_bands,
                y_off, y_size, x_off, x_size, pattern, &setup);
            status != RUMI_OK) {
            return status;
        }

        DlpackData buffer(rumi::allocate_dlpack_data(setup.need));
        if (!buffer) {
            set_error("could not allocate the read buffer");
            return RUMI_ERR_OOM;
        }

        auto r = rumi::read_window(*src->impl, h,
                                   std::span<const int>(setup.picked_t),
                                   std::span<const int>(setup.picked_b),
                                   y_off, y_size, x_off, x_size,
                                   setup.layout, buffer.get());
        return finish_dlpack(std::move(buffer), r, h, setup.layout, out);
    });
}

// Multi-item reads. Both forms share validation and layout setup.
namespace {

struct ManySetup {
    std::vector<const rumi::Header*> headers;
    std::vector<rumi::Source*>       srcs;
    std::vector<int>                 y_offs;
    std::vector<int>                 x_offs;
    SelectionSetup                   selection;
};

rumi_status prepare_many(const rumi_read_item* items, size_t n_items,
                         const int* times, size_t n_times,
                         const int* bands, size_t n_bands,
                         int y_size, int x_size, const char* pattern,
                         const char* who, ManySetup* out)
{
    if (!items || n_items == 0) {
        char msg[96];
        std::snprintf(msg, sizeof(msg), "%s: null or empty argument", who);
        set_error(msg);
        return RUMI_ERR_INVALID;
    }
    for (size_t i = 0; i < n_items; ++i) {
        if (!items[i].source || !items[i].spec) {
            char msg[96];
            std::snprintf(msg, sizeof(msg), "%s: null entry at index %zu",
                          who, i);
            set_error(msg);
            return RUMI_ERR_INVALID;
        }
    }

    const auto& h = items[0].spec->h;
    if (const rumi_status status = prepare_selection(
            h, n_items, true, times, n_times, bands, n_bands,
            y_size, x_size, pattern, &out->selection);
        status != RUMI_OK) {
        return status;
    }

    out->headers.reserve(n_items);
    out->srcs.reserve(n_items);
    out->y_offs.reserve(n_items);
    out->x_offs.reserve(n_items);
    for (size_t i = 0; i < n_items; ++i) {
        out->headers.push_back(&items[i].spec->h);
        out->srcs.push_back(items[i].source->impl.get());
        out->y_offs.push_back(items[i].y_off);
        out->x_offs.push_back(items[i].x_off);
    }
    if (auto ok = rumi::compatible_headers(out->headers); !ok) {
        set_error(ok.error());
        return RUMI_ERR_INVALID;
    }
    for (size_t i = 0; i < n_items; ++i) {
        if (const rumi_status status = check_item(
                items[i].spec->h, out->selection, items[i].y_off, y_size,
                items[i].x_off, x_size, i + 1);
            status != RUMI_OK) {
            return status;
        }
    }
    return RUMI_OK;
}

}  // namespace

extern "C" rumi_status
rumi_read_many(const rumi_read_item* items, size_t n_items,
               const int* times, size_t n_times,
               const int* bands, size_t n_bands,
               int y_size, int x_size,
               const char* pattern, void* dst, size_t dst_size)
{
    return capi_call([&]() -> rumi_status {
        if (!dst) {
            set_error("rumi_read_many: null destination");
            return RUMI_ERR_INVALID;
        }
        ManySetup setup;
        if (const rumi_status st = prepare_many(
                items, n_items, times, n_times, bands, n_bands,
                y_size, x_size, pattern, "rumi_read_many", &setup);
            st != RUMI_OK) {
            return st;
        }
        if (dst_size < setup.selection.need) {
            set_error("dst buffer too small for the requested read");
            return RUMI_ERR_INVALID;
        }

        auto r = rumi::read_many(
            std::span<rumi::Source* const>(setup.srcs.data(), n_items),
            std::span<const rumi::Header* const>(setup.headers.data(), n_items),
            std::span<const int>(setup.y_offs),
            std::span<const int>(setup.x_offs),
            std::span<const int>(setup.selection.picked_t),
            std::span<const int>(setup.selection.picked_b),
            y_size, x_size, setup.selection.layout,
            static_cast<std::byte*>(dst));
        return finish_read(r);
    });
}

extern "C" rumi_status
rumi_read_many_gpu(rumi_gpu* gpu,
                   const rumi_read_item* items, size_t n_items,
                   const int* times, size_t n_times,
                   const int* bands, size_t n_bands,
                   int y_size, int x_size,
                   const char* pattern, void* dst, size_t dst_size,
                   void* stream, int decode_backend)
{
    return capi_call([&]() -> rumi_status {
        if (!gpu || !dst) {
            set_error("rumi_read_many_gpu: null argument");
            return RUMI_ERR_INVALID;
        }
        if (!takes_destination(*gpu)) return RUMI_ERR_UNSUPPORTED;
        if (decode_backend != RUMI_GPU_DECODE_AUTO
            && decode_backend != RUMI_GPU_DECODE_CPU) {
            set_error("invalid GPU decode backend");
            return RUMI_ERR_INVALID;
        }
        ManySetup setup;
        if (const rumi_status status = prepare_many(
                items, n_items, times, n_times, bands, n_bands,
                y_size, x_size, pattern, "rumi_read_many_gpu", &setup);
            status != RUMI_OK) {
            return status;
        }
        if (dst_size < setup.selection.need) {
            set_error("GPU destination is too small for the requested read");
            return RUMI_ERR_INVALID;
        }
        auto result = rumi::read_many_gpu(
            *gpu->impl,
            std::span<rumi::Source* const>(setup.srcs.data(), n_items),
            std::span<const rumi::Header* const>(setup.headers.data(), n_items),
            std::span<const int>(setup.y_offs),
            std::span<const int>(setup.x_offs),
            std::span<const int>(setup.selection.picked_t),
            std::span<const int>(setup.selection.picked_b),
            y_size, x_size, setup.selection.layout,
            dst, dst_size, stream, decode_backend == RUMI_GPU_DECODE_CPU);
        return finish_read(result);
    });
}

extern "C" rumi_status
rumi_read_many_gpu_dlpack(rumi_gpu* gpu,
                          const rumi_read_item* items, size_t n_items,
                          const int* times, size_t n_times,
                          const int* bands, size_t n_bands,
                          int y_size, int x_size,
                          const char* pattern, int decode_backend,
                          DLManagedTensorVersioned** out)
{
    return capi_call([&]() -> rumi_status {
        if (!gpu || !out) {
            set_error("rumi_read_many_gpu_dlpack: null argument");
            return RUMI_ERR_INVALID;
        }
        if (decode_backend != RUMI_GPU_DECODE_AUTO
            && decode_backend != RUMI_GPU_DECODE_CPU) {
            set_error("invalid GPU decode backend");
            return RUMI_ERR_INVALID;
        }
        ManySetup setup;
        if (const rumi_status status = prepare_many(
                items, n_items, times, n_times, bands, n_bands,
                y_size, x_size, pattern, "rumi_read_many_gpu_dlpack", &setup);
            status != RUMI_OK) {
            return status;
        }
        auto memory = gpu->impl->allocate(setup.selection.need);
        if (!memory) return finish_read(std::unexpected(memory.error()));
        auto r = rumi::read_many_gpu(
            *gpu->impl,
            std::span<rumi::Source* const>(setup.srcs.data(), n_items),
            std::span<const rumi::Header* const>(setup.headers.data(), n_items),
            std::span<const int>(setup.y_offs),
            std::span<const int>(setup.x_offs),
            std::span<const int>(setup.selection.picked_t),
            std::span<const int>(setup.selection.picked_b),
            y_size, x_size, setup.selection.layout,
            rumi::GpuDecoder::target(*memory), setup.selection.need,
            gpu->impl->stream(),
            decode_backend == RUMI_GPU_DECODE_CPU);
        return finish_gpu_dlpack(*gpu->impl, *memory, r, items[0].spec->h,
                                 setup.selection.layout, out);
    });
}

extern "C" rumi_status
rumi_read_many_dlpack(const rumi_read_item* items, size_t n_items,
                      const int* times, size_t n_times,
                      const int* bands, size_t n_bands,
                      int y_size, int x_size,
                      const char* pattern,
                      DLManagedTensorVersioned** out)
{
    return capi_call([&]() -> rumi_status {
        if (!out) {
            set_error("rumi_read_many_dlpack: null output");
            return RUMI_ERR_INVALID;
        }
        ManySetup setup;
        if (const rumi_status st = prepare_many(
                items, n_items, times, n_times, bands, n_bands,
                y_size, x_size, pattern, "rumi_read_many_dlpack", &setup);
            st != RUMI_OK) {
            return st;
        }

        DlpackData buffer(rumi::allocate_dlpack_data(setup.selection.need));
        if (!buffer) {
            set_error("could not allocate the read buffer");
            return RUMI_ERR_OOM;
        }

        auto r = rumi::read_many(
            std::span<rumi::Source* const>(setup.srcs.data(), n_items),
            std::span<const rumi::Header* const>(setup.headers.data(), n_items),
            std::span<const int>(setup.y_offs),
            std::span<const int>(setup.x_offs),
            std::span<const int>(setup.selection.picked_t),
            std::span<const int>(setup.selection.picked_b),
            y_size, x_size, setup.selection.layout, buffer.get());
        return finish_dlpack(std::move(buffer), r, items[0].spec->h,
                             setup.selection.layout, out);
    });
}


extern "C" rumi_status
rumi_read_layout(const rumi_spec* spec,
                 const int* times, size_t n_times,
                 const int* bands, size_t n_bands,
                 int y_off, int y_size, int x_off, int x_size,
                 const char* pattern, rumi_layout* out, size_t* out_bytes)
{
    return capi_call([&]() -> rumi_status {
        if (!spec || !out) {
            set_error("rumi_read_layout: null argument");
            return RUMI_ERR_INVALID;
        }
        SelectionSetup setup;
        if (const rumi_status status = prepare_read(
                spec->h, times, n_times, bands, n_bands,
                y_off, y_size, x_off, x_size, pattern, &setup);
            status != RUMI_OK) {
            return status;
        }
        fill_layout(setup.layout, out);
        if (out_bytes) *out_bytes = setup.need;
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_read_many_layout(const rumi_read_item* items, size_t n_items,
                      const int* times, size_t n_times,
                      const int* bands, size_t n_bands,
                      int y_size, int x_size, const char* pattern,
                      rumi_layout* out, size_t* out_bytes)
{
    return capi_call([&]() -> rumi_status {
        if (!out) {
            set_error("rumi_read_many_layout: null output");
            return RUMI_ERR_INVALID;
        }
        ManySetup setup;
        if (const rumi_status status = prepare_many(
                items, n_items, times, n_times, bands, n_bands,
                y_size, x_size, pattern, "rumi_read_many_layout", &setup);
            status != RUMI_OK) {
            return status;
        }
        fill_layout(setup.selection.layout, out);
        if (out_bytes) *out_bytes = setup.selection.need;
        return RUMI_OK;
    });
}


// Compression.

extern "C" rumi_status
rumi_geozl_chain_check(const rumi_geozl_codec* chain, size_t length)
{
    return capi_call([&]() -> rumi_status {
        auto checked = rumi::geozl_chain_check(chain, length);
        if (!checked) {
            set_error(checked.error().message);
            return checked.error().status;
        }
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_geozl_product(const char* name, double rmse, rumi_geozl_codec* out)
{
    return capi_call([&]() -> rumi_status {
        if (!name || !out) {
            set_error("rumi_geozl_product: null argument");
            return RUMI_ERR_INVALID;
        }
        auto found = rumi::geozl_product(name, rmse, out);
        if (!found) {
            set_error(found.error().message);
            return found.error().status;
        }
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_geozl_compress(const rumi_geozl_codec* chain, size_t length,
                    rumi_dtype dtype, const size_t* shape, size_t ndim,
                    const void* tile,
                    unsigned char** out_frame, size_t* out_size)
{
    return capi_call([&]() -> rumi_status {
        if (!out_frame || !out_size) {
            set_error("rumi_geozl_compress: null output");
            return RUMI_ERR_INVALID;
        }
        unsigned char* frame = nullptr;
        auto size = rumi::geozl_compress(chain, length, checked_dtype(dtype),
                                         shape, ndim, tile, &frame);
        if (!size) {
            set_error(size.error().message);
            return size.error().status;
        }
        *out_frame = frame;
        *out_size = *size;
        return RUMI_OK;
    });
}


// Writing.

namespace {

rumi::WriteDesc write_layout(const rumi_write_desc& desc)
{
    rumi::WriteDesc d{};
    d.image_width       = desc.image_width;
    d.image_length      = desc.image_length;
    d.time_count        = desc.time_count;
    d.tile_size         = desc.tile_size;
    d.samples_per_pixel = desc.samples_per_pixel;
    d.dtype             = checked_dtype(desc.dtype);
    d.transform         = desc.transform;
    d.epsg              = desc.epsg;
    d.pixel_is_point    = desc.pixel_is_point != 0;
    d.frame_unit        = desc.frame_unit;
    return d;
}

std::expected<rumi::WriteDesc, std::string>
to_write_desc(const rumi_write_desc& desc)
{
    auto d = write_layout(desc);
    // A count that cannot match the file is refused before any text is copied.
    if (desc.band_text_count != desc.samples_per_pixel) {
        return rumi::errf("a file with %u band%s needs one text per band; got %llu",
                          unsigned(desc.samples_per_pixel),
                          desc.samples_per_pixel == 1 ? "" : "s",
                          static_cast<unsigned long long>(desc.band_text_count));
    }
    if (!desc.band_texts && desc.band_text_count) {
        return rumi::errf("band_texts is null but band_text_count is %llu",
                          static_cast<unsigned long long>(desc.band_text_count));
    }
    std::vector<std::size_t> lengths;
    lengths.reserve(desc.band_text_count);
    std::size_t trailer_bytes = sizeof(rumi::TrailerHead) + sizeof(rumi::TimeFields);
    for (std::uint64_t b = 0; b < desc.band_text_count; ++b) {
        if (!desc.band_texts[b]) {
            return rumi::errf("band text %llu is null",
                              static_cast<unsigned long long>(b));
        }
        const char* text = desc.band_texts[b];
        std::size_t size = 0;
        while (size <= rumi::MAX_BAND_TEXT_BYTES && text[size]) ++size;
        if (size > rumi::MAX_BAND_TEXT_BYTES) {
            return rumi::errf("band %llu text exceeds the %zu bytes a trailer stores",
                              static_cast<unsigned long long>(b),
                              rumi::MAX_BAND_TEXT_BYTES);
        }
        trailer_bytes += sizeof(std::uint16_t) + size;
        if (trailer_bytes > rumi::MAX_TRAILER_BYTES) {
            return rumi::err("band texts exceed the trailer size a reader accepts");
        }
        lengths.push_back(size);
    }
    d.trailer.bands.reserve(lengths.size());
    for (std::size_t b = 0; b < lengths.size(); ++b) {
        d.trailer.bands.emplace_back(desc.band_texts[b], lengths[b]);
    }
    // The scan stops one byte past the limit, so an unterminated text is not
    // read further than that.
    if (const char* crs = desc.crs_projjson) {
        std::size_t size = 0;
        while (size <= rumi::MAX_CRS_TEXT_BYTES && crs[size]) ++size;
        if (size > rumi::MAX_CRS_TEXT_BYTES) {
            return rumi::errf("crs_projjson exceeds the %zu bytes a trailer "
                              "stores", rumi::MAX_CRS_TEXT_BYTES);
        }
        if (size == 0) return rumi::err("crs_projjson is empty");
        d.trailer.crs.assign(crs, size);
    }
    // The same holds for the time coordinates.
    if (desc.time_type != rumi::TIME_INTERVAL
        && desc.time_type != rumi::TIME_INSTANT) {
        return rumi::errf("time_type is %u; rumi records intervals (1) or "
                          "instants (2)", unsigned(desc.time_type));
    }
    const std::uint64_t want =
        rumi::time_coord_count(desc.time_type, desc.time_count);
    const bool pairs = desc.time_type == rumi::TIME_INTERVAL;
    if (desc.time_coords != want && pairs && desc.time_coords % 2) {
        return rumi::errf(
            "an interval axis needs a start and an end per time step, so %llu "
            "coordinates; got %llu", static_cast<unsigned long long>(want),
            static_cast<unsigned long long>(desc.time_coords));
    }
    if (desc.time_coords != want) {
        return rumi::errf(
            "%s axis needs one entry per time step, so %u of them; got %llu",
            pairs ? "an interval" : "an instant", desc.time_count,
            static_cast<unsigned long long>(desc.time_coords / (pairs ? 2 : 1)));
    }
    if (!desc.time) {
        return rumi::err("time is null");
    }
    auto axis = rumi::axis_from_seconds(
        desc.time_type,
        std::span<const std::int64_t>(desc.time, desc.time_coords));
    if (!axis) return std::unexpected(std::move(axis.error()));
    d.trailer.time = std::move(*axis);
    return d;
}

}  // namespace

extern "C" rumi_status
rumi_write(const char*                 path,
           const rumi_write_desc*      desc,
           const unsigned char* const* frames,
           const size_t*               sizes,
           size_t                      frame_count,
           unsigned char**             out_blob,
           size_t*                     out_size)
{
    return capi_call([&]() -> rumi_status {
        if (!path || !desc || !frames || !sizes || !out_blob || !out_size) {
            set_error("rumi_write: null argument");
            return RUMI_ERR_INVALID;
        }

        auto d = to_write_desc(*desc);
        if (!d) {
            set_error(d.error());
            return RUMI_ERR_INVALID;
        }
        auto result = rumi::write_file(path, *d, frames, sizes, frame_count);
        if (!result) {
            set_error(result.error().message);
            return result.error().status;
        }

        auto& blob = *result;
        auto* buf  = static_cast<unsigned char*>(std::malloc(blob.size()));
        if (!buf) {
            set_error("allocation failed");
            return RUMI_ERR_OOM;
        }
        std::memcpy(buf, blob.data(), blob.size());
        *out_blob = buf;
        *out_size = blob.size();
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_write_base_offset(const rumi_write_desc* desc, uint64_t* out)
{
    return capi_call([&]() -> rumi_status {
        if (!desc || !out) {
            set_error("rumi_write_base_offset: null argument");
            return RUMI_ERR_INVALID;
        }

        auto base = rumi::base_offset(write_layout(*desc));
        if (!base) {
            set_error(base.error());
            return RUMI_ERR_INVALID;
        }
        *out = *base;
        return RUMI_OK;
    });
}

extern "C" rumi_status
rumi_frame_start(uint32_t samples_per_pixel, uint64_t frame_count,
                 uint64_t* out)
{
    return capi_call([&]() -> rumi_status {
        if (!out) {
            set_error("rumi_frame_start: out is null");
            return RUMI_ERR_INVALID;
        }
        if (samples_per_pixel == 0
            || samples_per_pixel > std::numeric_limits<std::uint16_t>::max()) {
            set_error("samples_per_pixel must be in [1, 65535]");
            return RUMI_ERR_INVALID;
        }
        if (frame_count == 0
            || frame_count > std::numeric_limits<std::uint32_t>::max()) {
            set_error("frame_count must be in [1, 4294967295]");
            return RUMI_ERR_INVALID;
        }

        const std::uint64_t size = rumi::derived_base_offset(
            samples_per_pixel, frame_count);
        if (size > std::numeric_limits<std::uint32_t>::max()) {
            set_error(rumi::format_message(
                "the header would be %llu bytes, past what this writer builds",
                static_cast<unsigned long long>(size)));
            return RUMI_ERR_INVALID;
        }
        *out = size;
        return RUMI_OK;
    });
}


// Geo keys.

extern "C" rumi_status
rumi_geokeys(uint32_t epsg, int pixel_is_point,
             unsigned char** out_dir,   size_t* out_dir_size,
             unsigned char** out_dbl,   size_t* out_dbl_size,
             unsigned char** out_ascii, size_t* out_ascii_size)
{
    return capi_call([&]() -> rumi_status {
        if (!out_dir || !out_dir_size || !out_dbl || !out_dbl_size
                     || !out_ascii || !out_ascii_size) {
            set_error("rumi_geokeys: null argument");
            return RUMI_ERR_INVALID;
        }

        auto result = rumi::build_geokeys(epsg, pixel_is_point != 0);
        if (!result) {
            set_error(result.error());
            return RUMI_ERR_INVALID;
        }

        // Publish output pointers only after every allocation succeeds.
        unsigned char* bufs[3] = {nullptr, nullptr, nullptr};
        const std::vector<std::byte>* src[3] = {
            &result->directory, &result->double_params, &result->ascii_params};

        for (int i = 0; i < 3; ++i) {
            const size_t n = src[i]->size();
            if (n == 0) continue;
            auto* b = static_cast<unsigned char*>(std::malloc(n));
            if (!b) {
                for (int j = 0; j < i; ++j) std::free(bufs[j]);
                set_error("allocation failed");
                return RUMI_ERR_OOM;
            }
            std::memcpy(b, src[i]->data(), n);
            bufs[i] = b;
        }

        *out_dir   = bufs[0]; *out_dir_size   = result->directory.size();
        *out_dbl   = bufs[1]; *out_dbl_size   = result->double_params.size();
        *out_ascii = bufs[2]; *out_ascii_size = result->ascii_params.size();
        return RUMI_OK;
    });
}

extern "C" uint16_t rumi_epsg_model(uint32_t epsg)
{
    return rumi::epsg_model_type(epsg);
}
