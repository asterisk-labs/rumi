#include "rumi/rumi.hpp"
#include "rumi/thread_pool.hpp"

#include "geozl/geozl.h"

#include "openzl/zl_decompress.h"    // ZL_DCtx, ZL_DCtx_decompressTyped, ZL_OutputInfo
#include "openzl/zl_common_types.h"  // ZL_TernaryParam
#include "openzl/zl_version.h"       // ZL_MAX_FORMAT_VERSION

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <numeric>
#include <vector>

namespace rumi {
namespace {

// Fixed when the first decoder context is created.
constexpr std::uint32_t CHECKSUM_ON     = 1u;
constexpr std::uint32_t CHECKSUM_PINNED = 2u;
constexpr std::uint32_t CHECKSUM_READY  = 4u;
constexpr std::uint32_t CHECKSUM_INVALID = 8u;

std::atomic<std::uint32_t> g_checksum_state{0};

struct ChecksumSetting {
    bool value;
    bool valid;
};

ChecksumSetting env_checksum_verification() noexcept
{
    const std::string value = environment("RUMI_VERIFY");
    const char* s = value.c_str();
    if (!*s) return {false, true};
    if (std::strcmp(s, "1") == 0 || std::strcmp(s, "true") == 0
        || std::strcmp(s, "on") == 0 || std::strcmp(s, "yes") == 0) {
        return {true, true};
    }
    if (std::strcmp(s, "0") == 0 || std::strcmp(s, "false") == 0
        || std::strcmp(s, "off") == 0 || std::strcmp(s, "no") == 0) {
        return {false, true};
    }
    return {false, false};
}

std::uint32_t checksum_state() noexcept
{
    std::uint32_t state = g_checksum_state.load(std::memory_order_acquire);
    if (state & CHECKSUM_READY) return state;
    const ChecksumSetting setting = env_checksum_verification();
    const std::uint32_t seed = CHECKSUM_READY
        | (setting.value ? CHECKSUM_ON : 0u)
        | (setting.valid ? 0u : CHECKSUM_INVALID);
    if (g_checksum_state.compare_exchange_strong(state, seed,
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {
        return seed;
    }
    return state;
}

bool pin_checksum_setting() noexcept
{
    std::uint32_t state = checksum_state();
    while (!(state & CHECKSUM_PINNED)) {
        if (g_checksum_state.compare_exchange_weak(
                state, state | CHECKSUM_PINNED, std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            break;
        }
    }
    return (state & CHECKSUM_ON) != 0;
}

struct DCtxFree {
    void operator()(ZL_DCtx* dctx) const noexcept { ZL_DCtx_free(dctx); }
};
using DCtxPtr = std::unique_ptr<ZL_DCtx, DCtxFree>;

// A decoder context with the GeoZL codecs and the pinned checksum setting, or
// null when OpenZL cannot allocate or register them.
DCtxPtr make_dctx() noexcept
{
    DCtxPtr dctx(ZL_DCtx_create());
    if (!dctx || ZL_isError(geozl_register_decoders(dctx.get()))) return nullptr;
    const ZL_TernaryParam check = pin_checksum_setting()
        ? ZL_TernaryParam_enable : ZL_TernaryParam_disable;
    (void) ZL_DCtx_setParameter(dctx.get(), ZL_DParam_stickyParameters, 1);
    (void) ZL_DCtx_setParameter(dctx.get(), ZL_DParam_checkCompressedChecksum,
                                check);
    (void) ZL_DCtx_setParameter(dctx.get(), ZL_DParam_checkContentChecksum,
                                check);
    return dctx;
}

// Decoder context and reusable buffers for one worker.
struct WorkerState {
    DCtxPtr                dctx = make_dctx();
    std::vector<std::byte> compressed;
    std::vector<std::byte> scratch;

    // A context that could not be made is tried again on the next frame, so
    // one allocation failure does not disable the worker for good.
    ZL_DCtx* context() noexcept
    {
        if (!dctx) dctx = make_dctx();
        return dctx.get();
    }
};

// Windows DLL teardown can invalidate this thread-local state before its destructor.
#ifndef _WIN32
WorkerState& worker_state() noexcept
{
    thread_local WorkerState ws;
    return ws;
}
#endif

// Compile-time widths avoid a variable-size memcpy per sample.
template <std::size_t N>
void copy_samples(const FrameTask& t, std::size_t bps, std::size_t src_pitch,
                  const std::byte* plane, std::byte* dst) noexcept
{
    const std::size_t n = N ? N : bps;
    const std::size_t sps = t.src_pixel_stride;
    for (std::uint32_t row = 0; row < t.h; ++row) {
        const std::byte* src = plane
            + static_cast<std::size_t>(t.src_y + row) * src_pitch
            + static_cast<std::size_t>(t.src_x) * sps;
        std::byte* out = dst + static_cast<std::size_t>(row) * t.dst_pitch;
        for (std::uint32_t col = 0; col < t.w; ++col) {
            std::memcpy(out + static_cast<std::size_t>(col) * t.dst_pixel_stride,
                        src + static_cast<std::size_t>(col) * sps, n);
        }
    }
}

// Copy a plane row-wise when pixels are contiguous, otherwise sample-wise.
void copy_one_plane(const FrameTask& t, std::size_t bps, std::size_t src_pitch,
                    const std::byte* plane, std::byte* dst) noexcept
{
    const std::size_t sps = t.src_pixel_stride;
    if (t.dst_pixel_stride == bps && sps == bps) {
        const std::size_t row_bytes = static_cast<std::size_t>(t.w) * bps;
        for (std::uint32_t row = 0; row < t.h; ++row) {
            const std::byte* src = plane
                + static_cast<std::size_t>(t.src_y + row) * src_pitch
                + static_cast<std::size_t>(t.src_x) * sps;
            std::memcpy(dst + static_cast<std::size_t>(row) * t.dst_pitch,
                        src, row_bytes);
        }
        return;
    }

    switch (bps) {
    case 1:  return copy_samples<1>(t, bps, src_pitch, plane, dst);
    case 2:  return copy_samples<2>(t, bps, src_pitch, plane, dst);
    case 4:  return copy_samples<4>(t, bps, src_pitch, plane, dst);
    case 8:  return copy_samples<8>(t, bps, src_pitch, plane, dst);
    case 16: return copy_samples<16>(t, bps, src_pitch, plane, dst);
    default: return copy_samples<0>(t, bps, src_pitch, plane, dst);
    }
}

// Copy every selected plane from one decoded frame.
void copy_rect(const FrameTask& t, const FrameSpec& spec,
               const std::byte* frame, std::byte* output) noexcept
{
    const std::size_t bps       = spec.bytes_per_sample;
    const std::size_t src_pitch = static_cast<std::size_t>(t.frame_width)
                                * t.src_pixel_stride;

    for (std::size_t k = 0; k < t.plane_count; ++k) {
        copy_one_plane(t, bps, src_pitch, frame + t.src_offset[k],
                       output + t.destination + t.dst_offset[k]);
    }
}

// OpenZL reports a missing custom decoder as an invalid graph. Pull out the
// CTid so the error can name the missing codec.
bool missing_custom_codec(const char* ctx, unsigned long* ctid) noexcept
{
    if (!ctx) return false;
    static const char marker[] = "Custom decoder transform ";
    const char* p = std::strstr(ctx, marker);
    if (!p) return false;
    p += sizeof(marker) - 1;
    char* end = nullptr;
    const unsigned long id = std::strtoul(p, &end, 10);
    if (end == p) return false;
    *ctid = id;
    return true;
}

// Format one task failure for Executor.
RUMI_PRINTF_LIKE(2, 3)
void say(std::string& out, const char* fmt, ...) noexcept
{
    std::va_list ap;
    va_start(ap, fmt);
    try { out = vformat_message(fmt, ap); } catch (...) { out.clear(); }
    va_end(ap);
}

rumi_status execute_task(const FrameTask& t, const FrameSpec& spec,
                         TransportSession* transport,
                         std::byte* output,
                         std::string& msg,
                         WorkerState& ws) noexcept
{
    char item[32] = "";
    if (t.item) std::snprintf(item, sizeof item, " (item %zu)", t.item);

    ZL_DCtx* const dctx = ws.context();
    if (!dctx) {
        say(msg, "rumi: could not allocate OpenZL decompression context");
        return RUMI_ERR_OOM;
    }

    const std::byte* compressed = t.compressed;
    if (!compressed) {
        if (!transport) {
            say(msg, "rumi: read plan has no transport session%s", item);
            return RUMI_ERR_IO;
        }
        if (ws.compressed.size() < t.compressed_size) {
            try {
                ws.compressed.resize(t.compressed_size);
            } catch (const std::bad_alloc&) {
                say(msg, "rumi: out of memory growing compressed scratch");
                return RUMI_ERR_OOM;
            }
        }

        // Local and memory sources read positionally in the decode worker.
        const std::size_t got = t.source->read(
            *transport, t.offset, t.compressed_size, ws.compressed.data(),
            nullptr);
        if (got != t.compressed_size) {
            say(msg, "rumi: short read at %llu: %llu of %llu%s",
                static_cast<unsigned long long>(t.offset),
                static_cast<unsigned long long>(got),
                static_cast<unsigned long long>(t.compressed_size), item);
            return RUMI_ERR_IO;
        }
        compressed = ws.compressed.data();
    }

    // Direct tasks decode into output; all others decode into scratch. OpenZL
    // skips its alignment check when a codec writes in place, so a direct
    // frame whose samples would land misaligned goes through scratch too.
    const std::size_t align = std::min<std::size_t>(spec.bytes_per_sample, 8);
    const bool direct = t.direct
        && reinterpret_cast<std::uintptr_t>(output + t.destination) % align == 0;
    std::byte* frame = direct ? output + t.destination : nullptr;
    if (!direct) {
        if (ws.scratch.size() < spec.frame_bytes) {
            try {
                ws.scratch.resize(spec.frame_bytes);
            } catch (const std::bad_alloc&) {
                say(msg, "rumi: out of memory growing frame scratch");
                return RUMI_ERR_OOM;
            }
        }
        frame = ws.scratch.data();
    }

    // Validate decoded type and size before copying samples.
    ZL_OutputInfo info;
    const ZL_Report rep = ZL_DCtx_decompressTyped(
        dctx, &info, frame, t.frame_bytes,
        compressed, t.compressed_size);

    if (ZL_isError(rep)) {
        const char* ctx = ZL_DCtx_getErrorContextString(dctx, rep);
        unsigned long ctid = 0;
        if (missing_custom_codec(ctx, &ctid)) {
            const char* what = geozl_owns_ctid(ctid)
                ? "a geozl codec this build lacks, update geozl"
                : "an unknown OpenZL custom codec";
            say(msg, "rumi: file uses %s (CTid %lu)%s", what, ctid, item);
            return RUMI_ERR_UNSUPPORTED;
        }
        say(msg, "rumi: OpenZL decode failed: %s%s", ctx, item);
        return RUMI_ERR_DECODE;
    }
    if (info.type != ZL_Type_numeric ||
        (info.fixedWidth != spec.bytes_per_sample &&
         info.fixedWidth != spec.component_bytes) ||
        info.decompressedByteSize != t.frame_bytes) {
        char widths[32];
        if (spec.component_bytes != spec.bytes_per_sample) {
            std::snprintf(widths, sizeof widths, "%u or %u",
                          static_cast<unsigned>(spec.bytes_per_sample),
                          static_cast<unsigned>(spec.component_bytes));
        } else {
            std::snprintf(widths, sizeof widths, "%u",
                          static_cast<unsigned>(spec.bytes_per_sample));
        }
        say(msg, "rumi: unexpected frame output (type %u, width %u, size %llu; "
            "expected numeric width %s, size %llu)%s",
            static_cast<unsigned>(info.type),
            static_cast<unsigned>(info.fixedWidth),
            static_cast<unsigned long long>(info.decompressedByteSize),
            widths,
            static_cast<unsigned long long>(t.frame_bytes), item);
        return RUMI_ERR_DECODE;
    }

    // The OR pass vectorizes; locate the bad byte only on failure.
    if (spec.bits_per_sample == 1) {
        const std::span<const std::byte> bytes(frame, t.frame_bytes);
        std::byte any{0};
        for (const std::byte b : bytes) any |= b;
        if (any > std::byte{1}) {
            const auto bad = std::ranges::find_if(
                bytes, [](std::byte b) { return b > std::byte{1}; });
            say(msg, "rumi: byte %zu of a decoded bool frame is neither "
                "0 nor 1%s", static_cast<std::size_t>(bad - bytes.begin()),
                item);
            return RUMI_ERR_DECODE;
        }
    }

    if (direct) return RUMI_OK;
    if (t.direct) {
        std::memcpy(output + t.destination, frame, t.frame_bytes);
    } else {
        copy_rect(t, spec, frame, output);
    }
    return RUMI_OK;
}

}  // namespace


int openzl_format_version() noexcept
{
    return ZL_MAX_FORMAT_VERSION;
}


bool set_checksum_verification(bool on) noexcept
{
    std::uint32_t state = checksum_state();
    for (;;) {
        if (state & CHECKSUM_PINNED) return (state & CHECKSUM_ON) != 0;
        const std::uint32_t desired = CHECKSUM_READY
            | (on ? CHECKSUM_ON : 0u);
        if (g_checksum_state.compare_exchange_weak(
                state, desired, std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return on;
        }
    }
}

bool checksum_verification() noexcept
{
    return (checksum_state() & CHECKSUM_ON) != 0;
}

bool pin_checksum_verification() noexcept
{
    return pin_checksum_setting();
}

const char* checksum_configuration_error() noexcept
{
    return (checksum_state() & CHECKSUM_INVALID)
        ? "RUMI_VERIFY must be 0, 1, false, true, off, on, no, or yes"
        : nullptr;
}


Executor::Executor(ThreadPool* pool) noexcept : pool_(pool) {}

bool Executor::run(std::span<const FrameTask> tasks,
                   const FrameSpec& spec,
                   TransportSession* transport,
                   std::byte* output) const
{
    status_ = RUMI_OK;
    error_.clear();
    if (tasks.empty()) return true;

    std::atomic<int> st{RUMI_OK};
    std::mutex       first;

    const auto run_one = [&st, &first, this, &spec, transport, output](
        const FrameTask& t, WorkerState& ws) {
        if (st.load(std::memory_order_relaxed) != RUMI_OK) return;
        std::string msg;
        const rumi_status r = execute_task(t, spec, transport, output, msg, ws);
        if (r != RUMI_OK) {
            int expected = RUMI_OK;
            if (st.compare_exchange_strong(expected, r,
                                           std::memory_order_relaxed)) {
                std::lock_guard lock(first);
                error_ = std::move(msg);
            }
        }
    };

    if (pool_ != nullptr && tasks.size() > 1) {
        std::vector<std::size_t> order(tasks.size());
        std::iota(order.begin(), order.end(), 0);
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            if (tasks[a].write_group != tasks[b].write_group)
                return tasks[a].write_group < tasks[b].write_group;
            return a < b;
        });

        std::vector<std::size_t> groups;
        groups.reserve(tasks.size() + 1);
        groups.push_back(0);
        for (std::size_t i = 1; i < order.size(); ++i) {
            const std::size_t previous = tasks[order[i - 1]].write_group;
            if (previous == 0 || tasks[order[i]].write_group != previous) {
                groups.push_back(i);
            }
        }
        groups.push_back(order.size());

        std::atomic<std::size_t> next{0};
        const auto drain = [&] {
#ifdef _WIN32
            WorkerState ws;
#else
            WorkerState& ws = worker_state();
#endif
            for (;;) {
                if (st.load(std::memory_order_relaxed) != RUMI_OK) return;
                const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
                if (i + 1 >= groups.size()) return;
                for (std::size_t k = groups[i]; k < groups[i + 1]; ++k) {
                    if (st.load(std::memory_order_relaxed) != RUMI_OK) return;
                    run_one(tasks[order[k]], ws);
                }
            }
        };

        ThreadPool::Batch batch(*pool_);
        const std::size_t workers = std::min(pool_->size(), groups.size() - 1);
        for (std::size_t i = 0; i < workers; ++i) {
            batch.submit(drain);
        }
        batch.wait();
    } else {
#ifdef _WIN32
        WorkerState ws;
#else
        WorkerState& ws = worker_state();
#endif
        for (const FrameTask& t : tasks) {
            run_one(t, ws);
            if (st.load(std::memory_order_relaxed) != RUMI_OK) break;
        }
    }

    status_ = static_cast<rumi_status>(st.load(std::memory_order_relaxed));
    return status_ == RUMI_OK;
}

rumi_status Executor::status() const noexcept { return status_; }

}  // namespace rumi
