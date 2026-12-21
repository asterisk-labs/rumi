#include "rumi/rumi.hpp"
#include "rumi/thread_pool.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace rumi {
namespace {

std::unexpected<Error>
transport_error(std::string message, karu_status status)
{
    const char* detail = karu_last_error();
    message += ": ";
    message += detail && *detail ? detail : karu_status_string(status);
    return fail(RUMI_ERR_IO, std::move(message));
}

constexpr int MAX_THREADS = 1024;

int clamp_threads(int n) noexcept
{
    return n < 1 ? 1 : (n > MAX_THREADS ? MAX_THREADS : n);
}

struct ThreadSetting {
    int  count;
    bool valid;
};

ThreadSetting env_threads() noexcept
{
    const std::string value = environment("RUMI_NUM_THREADS");
    const char* s = value.c_str();
    if (!*s) return {1, true};
    if (std::strcmp(s, "ALL_CPUS") == 0) {
        const unsigned n = std::thread::hardware_concurrency();
        if (n == 0) return {1, true};
        return {n > static_cast<unsigned>(MAX_THREADS)
                    ? MAX_THREADS : static_cast<int>(n), true};
    }
    errno = 0;
    char* end = nullptr;
    const long n = std::strtol(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0'
        || n < 1 || n > MAX_THREADS) {
        return {1, false};
    }
    return {static_cast<int>(n), true};
}

// A child must discard inherited state without touching the parent's mutex.
constexpr std::uint32_t THREADS_MASK = 0x3FFFFFFFu;
constexpr std::uint32_t ENV_INVALID  = 0x40000000u;
constexpr std::uint32_t PINNED       = 0x80000000u;

std::atomic<std::uint64_t> g_thread_state{0};
static_assert(decltype(g_thread_state)::is_always_lock_free,
              "post-fork thread state must not hide a library mutex");

std::uint32_t pid_key() noexcept
{
    static_assert(sizeof(detail::pid_type) <= sizeof(std::uint32_t));
    return static_cast<std::uint32_t>(detail::current_pid());
}

std::uint64_t pack_thread_state(std::uint32_t pid, int threads,
                                bool pinned, bool invalid = false) noexcept
{
    const std::uint32_t low = static_cast<std::uint32_t>(threads)
                            | (pinned ? PINNED : 0u)
                            | (invalid ? ENV_INVALID : 0u);
    return (static_cast<std::uint64_t>(pid) << 32) | low;
}

int state_threads(std::uint64_t state) noexcept
{
    return static_cast<int>(static_cast<std::uint32_t>(state) & THREADS_MASK);
}

bool state_pinned(std::uint64_t state) noexcept
{
    return (static_cast<std::uint32_t>(state) & PINNED) != 0;
}

bool state_invalid(std::uint64_t state) noexcept
{
    return (static_cast<std::uint32_t>(state) & ENV_INVALID) != 0;
}

bool state_owned_by(std::uint64_t state, std::uint32_t pid) noexcept
{
    return static_cast<std::uint32_t>(state >> 32) == pid
        && state_threads(state) != 0;
}

// Initialize thread state on first use and after fork.
std::uint64_t process_thread_state() noexcept
{
    const std::uint32_t pid = pid_key();
    std::uint64_t state = g_thread_state.load(std::memory_order_acquire);
    while (!state_owned_by(state, pid)) {
        const ThreadSetting setting = env_threads();
        const std::uint64_t seed = pack_thread_state(
            pid, setting.count, false, !setting.valid);
        if (g_thread_state.compare_exchange_weak(
                state, seed, std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return seed;
        }
    }
    return state;
}

// Pin the process-wide count when an operation needs a fixed worker width.
int pin_num_threads(int requested, bool pin_serial = false) noexcept
{
    const std::uint32_t pid = pid_key();
    std::uint64_t state = process_thread_state();
    for (;;) {
        if (!state_owned_by(state, pid)) {
            state = process_thread_state();
            continue;
        }
        if (state_pinned(state)) return state_threads(state);

        const int want = requested > 0
            ? clamp_threads(requested) : state_threads(state);
        // Serial reads do not create a pool or pin the thread count.
        if (want <= 1 && !pin_serial) return want;
        const std::uint64_t pinned = pack_thread_state(pid, want, true);
        if (g_thread_state.compare_exchange_weak(
                state, pinned, std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return want;
        }
    }
}

// Called while PoolSlot::make still holds the construction lock.
void rollback_pin_num_threads(unsigned threads) noexcept
{
    const std::uint32_t pid = pid_key();
    std::uint64_t expected = pack_thread_state(
        pid, static_cast<int>(threads), true);
    const std::uint64_t desired = pack_thread_state(
        pid, static_cast<int>(threads), false);
    (void) g_thread_state.compare_exchange_strong(
        expected, desired, std::memory_order_acq_rel,
        std::memory_order_acquire);
}

// One pool per process, sized on the first parallel read: how wide it is
// belongs to the process, so a read does not choose. A lone task needs none,
// and asking for one would pin the count for nothing.
ThreadPool* pool_for(std::size_t tasks)
{
    if (tasks <= 1) return nullptr;
    return global_thread_pool(
        [] { return detail::reserve_thread_count(0); },
        [](unsigned threads) { detail::rollback_thread_count(threads); });
}

}  // namespace


namespace detail {

int reserve_thread_count(int requested) noexcept
{
    return pin_num_threads(requested);
}

int pin_thread_count(int requested) noexcept
{
    return pin_num_threads(requested, true);
}

int pinned_thread_count() noexcept
{
    const std::uint64_t state = process_thread_state();
    return state_pinned(state) ? state_threads(state) : 0;
}

void rollback_thread_count(unsigned threads) noexcept
{
    rollback_pin_num_threads(threads);
}

}  // namespace detail


int set_num_threads(int n) noexcept
{
    const int want = clamp_threads(n);
    const std::uint32_t pid = pid_key();
    std::uint64_t state = g_thread_state.load(std::memory_order_acquire);
    for (;;) {
        if (state_owned_by(state, pid) && state_pinned(state)) {
            return state_threads(state);
        }
        const std::uint64_t desired = pack_thread_state(pid, want, false);
        if (g_thread_state.compare_exchange_weak(
                state, desired, std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return want;
        }
    }
}

int num_threads() noexcept
{
    return state_threads(process_thread_state());
}

const char* thread_configuration_error() noexcept
{
    return state_invalid(process_thread_state())
        ? "RUMI_NUM_THREADS must be an integer in [1, 1024] or ALL_CPUS"
        : nullptr;
}


namespace {

FrameSpec make_frame_spec(const Header& h) noexcept
{
    return FrameSpec{
        h.tile_width,
        h.tile_length,
        static_cast<std::uint8_t>(h.bytes_per_sample),
        h.component_bytes,
        h.bits_per_sample,
        h.max_frame_size,
    };
}

template<class T>
void reserve_append(std::vector<T>& values, std::size_t extra)
{
    const std::size_t max = values.max_size();
    if (extra > max - values.size()) {
        throw std::length_error("read plan exceeds vector capacity");
    }
    const std::size_t needed = values.size() + extra;
    if (needed <= values.capacity()) return;
    const std::size_t grown = values.capacity() > max / 2
        ? max : values.capacity() * 2;
    values.reserve(std::max(needed, grown));
}

std::size_t checked_size_product(std::size_t a, std::size_t b)
{
    if (a != 0 && b > std::numeric_limits<std::size_t>::max() / a) {
        throw std::length_error("read plan exceeds addressable memory");
    }
    return a * b;
}

struct Window {
    std::int64_t x_off;
    std::int64_t y_off;
    std::int64_t x_size;
    std::int64_t y_size;
};

struct OutStrides {
    std::int64_t pixel;
    std::int64_t line;
    std::int64_t band;
    std::int64_t time;
};

struct CellFrames {
    std::vector<std::uint64_t>                    index;
    std::vector<std::vector<std::pair<int, int>>> planes;
};

// Held axes share one decoded payload. Indexed axes use separate frames.
void group_planes(const Header& h, std::uint32_t row, std::uint32_t col,
                  std::span<const int> times, std::span<const int> bands,
                  bool walks_t, bool walks_b, CellFrames& out)
{
    const int nt = static_cast<int>(times.size());
    const int nb = static_cast<int>(bands.size());
    const std::size_t groups = static_cast<std::size_t>(walks_t ? nt : 1)
                             * static_cast<std::size_t>(walks_b ? nb : 1);
    out.index.clear();
    out.index.reserve(groups);
    out.planes.resize(groups);
    for (auto& planes : out.planes) planes.clear();
    std::size_t group = 0;
    for (int wt = 0; wt < (walks_t ? nt : 1); ++wt) {
        for (int wb = 0; wb < (walks_b ? nb : 1); ++wb) {
            out.index.push_back(h.frame_index(
                row, col,
                static_cast<std::uint32_t>(bands[walks_b ? wb : 0] - 1),
                static_cast<std::uint32_t>(times[walks_t ? wt : 0] - 1)));
            const int t0 = walks_t ? wt : 0, t1 = walks_t ? wt + 1 : nt;
            const int b0 = walks_b ? wb : 0, b1 = walks_b ? wb + 1 : nb;
            auto& into = out.planes[group++];
            for (int i = t0; i < t1; ++i)
                for (int j = b0; j < b1; ++j) into.emplace_back(i, j);
        }
    }
}

// A common origin means the decoder can write directly to the output.
std::optional<std::int64_t>
direct_origin(std::span<const std::int64_t> src,
              std::span<const std::int64_t> dst) noexcept
{
    std::optional<std::int64_t> origin;
    for (std::size_t k = 0; k < src.size(); ++k) {
        if (src[k] == 0) origin = dst[k];
    }
    if (!origin) return std::nullopt;
    for (std::size_t k = 0; k < src.size(); ++k) {
        if (dst[k] - *origin != src[k]) return std::nullopt;
    }
    return origin;
}

// Append one task per intersecting frame. Band/time pairs that share a frame
// stay in the same task.
void append_read_plan(Plan& plan, const Header& h, Source* source,
                      const Window& win, std::size_t data_offset,
                      std::span<const int> times, std::span<const int> bands,
                      const OutStrides& out, std::size_t item)
{
    const std::int64_t tw = h.tile_width;
    const std::int64_t tl = h.tile_length;
    const std::int64_t img_w = h.image_width;
    const std::int64_t img_h = h.image_length;
    const std::size_t bps = h.bytes_per_sample;
    const std::uint8_t  unit = h.frame_unit;
    const std::uint16_t B = h.samples_per_pixel;
    const std::uint32_t T = h.time_count;
    const std::size_t nb = bands.size();
    const std::size_t nt = times.size();

    const std::int64_t tx_min = win.x_off / tw;
    const std::int64_t ty_min = win.y_off / tl;
    const std::int64_t tx_max = (win.x_off + win.x_size + tw - 1) / tw;
    const std::int64_t ty_max = (win.y_off + win.y_size + tl - 1) / tl;

    // Direct decode requires contiguous pixels; row pitch is checked per tile.
    const bool one_sample_stride = out.pixel == static_cast<std::int64_t>(bps);

    const bool walks_b = unit_indexes_bands(unit, B, T);
    const bool walks_t = unit_indexes_time(unit, B, T);
    const std::size_t src_pixel_stride = bps * unit_pixel_step(unit, B, T);

    const auto x_tiles = static_cast<std::uint64_t>(tx_max - tx_min);
    const auto y_tiles = static_cast<std::uint64_t>(ty_max - ty_min);
    if (x_tiles > std::numeric_limits<std::size_t>::max()
        || y_tiles > std::numeric_limits<std::size_t>::max()) {
        throw std::length_error("read plan exceeds addressable memory");
    }
    const std::size_t tiles = checked_size_product(
        static_cast<std::size_t>(x_tiles), static_cast<std::size_t>(y_tiles));
    const std::size_t frames_per_tile =
        checked_size_product(walks_t ? nt : 1, walks_b ? nb : 1);
    const std::size_t task_count = checked_size_product(tiles, frames_per_tile);
    const std::size_t offset_count = checked_size_product(
        checked_size_product(tiles, nt), nb);
    // This function runs once per item. Grow geometrically so reserving
    // each item's addition does not repeatedly move every earlier item.
    reserve_append(plan.tasks, task_count);
    reserve_append(plan.src_offset, offset_count);
    reserve_append(plan.dst_offset, offset_count);

    CellFrames cell;
    for (std::int64_t ty = ty_min; ty < ty_max; ++ty) {
        if (frames_per_tile > std::numeric_limits<std::size_t>::max()
                            - plan.next_write_group) {
            throw std::length_error("read plan exceeds addressable memory");
        }
        // Workers get separate output-plane tile rows to avoid shared pages.
        const std::size_t group_base = plan.next_write_group;
        for (std::int64_t tx = tx_min; tx < tx_max; ++tx) {
            const std::int64_t tile_px = tx * tw;
            const std::int64_t tile_py = ty * tl;
            // Clip edge tiles to the image bounds.
            const std::int64_t ex_w = std::min(tw, img_w - tile_px);
            const std::int64_t ex_h = std::min(tl, img_h - tile_py);

            const std::int64_t ix0 = std::max(tile_px, win.x_off);
            const std::int64_t iy0 = std::max(tile_py, win.y_off);
            const std::int64_t ix1 = std::min(tile_px + ex_w, win.x_off + win.x_size);
            const std::int64_t iy1 = std::min(tile_py + ex_h, win.y_off + win.y_size);
            if (ix1 <= ix0 || iy1 <= iy0) continue;

            const bool full_tile =
                ix0 == tile_px && iy0 == tile_py &&
                ix1 == tile_px + ex_w && iy1 == tile_py + ex_h;
            const std::size_t area_bytes = checked_size_product(
                checked_size_product(static_cast<std::size_t>(ex_w),
                                     static_cast<std::size_t>(ex_h)), bps);
            std::size_t frame_bytes = area_bytes;
            if (unit_holds(unit, AXIS_BAND, B, T)) {
                frame_bytes = checked_size_product(frame_bytes, B);
            }
            if (unit_holds(unit, AXIS_TIME, B, T)) {
                frame_bytes = checked_size_product(frame_bytes, T);
            }
            // Direct decode also requires adjacent destination rows.
            const bool packed_rows = full_tile && one_sample_stride
                && out.line == ex_w * static_cast<std::int64_t>(bps);

            group_planes(h, static_cast<std::uint32_t>(ty),
                         static_cast<std::uint32_t>(tx), times, bands,
                         walks_t, walks_b, cell);

            const std::size_t base = data_offset
                + static_cast<std::size_t>(iy0 - win.y_off) * out.line
                + static_cast<std::size_t>(ix0 - win.x_off) * out.pixel;

            for (std::size_t g = 0; g < cell.index.size(); ++g) {
                const auto idx = static_cast<std::uint32_t>(cell.index[g]);
                const auto& planes = cell.planes[g];
                const std::size_t at = plan.src_offset.size();
                for (const auto& [i, j] : planes) {
                    const auto tt = static_cast<std::uint32_t>(times[i] - 1);
                    const auto bb = static_cast<std::uint32_t>(bands[j] - 1);
                    plan.src_offset.push_back(static_cast<std::int64_t>(
                        unit_plane_offset(unit, B, T, bb, tt,
                                          static_cast<std::uint32_t>(ex_h),
                                          static_cast<std::uint32_t>(ex_w)) * bps));
                    plan.dst_offset.push_back(i * out.time + j * out.band);
                }

                FrameTask task{};
                task.source          = source;
                task.offset          = h.frame_offset(idx);
                task.compressed_size = h.frame_byte_count(idx);
                task.frame_width     = static_cast<std::uint32_t>(ex_w);
                task.frame_bytes     = frame_bytes;
                task.src_pixel_stride = src_pixel_stride;
                task.offset_at       = at;
                task.plane_count     = planes.size();
                task.item            = item;
                task.write_group     = group_base + g;
                // Decode straight into the result whenever the entire frame
                // maps byte-for-byte onto one contiguous output region. This
                // includes a one-chip b-h-w training sample.
                std::optional<std::int64_t> origin;
                if (packed_rows && planes.size() * area_bytes == frame_bytes) {
                    origin = direct_origin(
                        std::span(plan.src_offset).subspan(at, planes.size()),
                        std::span(plan.dst_offset).subspan(at, planes.size()));
                }
                if (origin) {
                    task.direct = true;
                    task.destination = base + static_cast<std::size_t>(*origin);
                } else {
                    task.destination      = base;
                    task.src_x            = static_cast<std::uint32_t>(ix0 - tile_px);
                    task.src_y            = static_cast<std::uint32_t>(iy0 - tile_py);
                    task.w                = static_cast<std::uint32_t>(ix1 - ix0);
                    task.h                = static_cast<std::uint32_t>(iy1 - iy0);
                    task.dst_pitch        = static_cast<std::size_t>(out.line);
                    task.dst_pixel_stride = static_cast<std::size_t>(out.pixel);
                }
                plan.tasks.push_back(task);
            }
        }
        plan.next_write_group += frames_per_tile;
    }
}


struct ReadItem {
    Source*       source;
    const Header* header;
    int           y_off;
    int           x_off;
    std::size_t   label;
};

struct KaruBufferFree {
    void operator()(void* ptr) const noexcept { karu_free(ptr); }
};
using KaruBuffer = std::unique_ptr<void, KaruBufferFree>;

struct KaruBatchFree {
    void operator()(karu_batch* batch) const noexcept { karu_batch_free(batch); }
};

std::expected<std::uint64_t, std::string>
readable_size(Source& source, TransportSession& transport)
{
    if (const karu_locator* locator = source.remote_locator()) {
        const std::uint64_t window = karu_locator_window_length(locator);
        // An external header already carries every byte range needed for a
        // normal remote read. Avoid a separate metadata request unless the
        // URI itself fixes a smaller addressable window.
        return window == KARU_TO_END
            ? std::numeric_limits<std::uint64_t>::max() : window;
    }
    return source.size(transport);
}

std::expected<void, Error>
decode_tasks(Executor& executor, const Plan& plan,
             std::span<const FrameTask> tasks)
{
    if (executor.run(tasks, plan.spec, plan.transport, plan.output)) return {};
    if (!executor.error().empty()) {
        return fail(executor.status(), executor.error());
    }
    // The worker may have failed before it could allocate an error message.
    return fail(executor.status(), executor.status() == RUMI_ERR_UNSUPPORTED
        ? "file uses a custom OpenZL codec this reader has not registered"
        : "read failed");
}

// Karu returns a merged span only after reading all of it. Smaller local spans
// reduce the wait; remote reads keep Karu's larger limit to save requests.
constexpr std::uint64_t LOCAL_COALESCE_LIMIT = std::uint64_t{4} << 20;

karu_status submit_requests(karu_client* client,
                            std::span<const karu_req> requests,
                            karu_batch** batch) noexcept
{
    karu_submit_options options = KARU_SUBMIT_OPTIONS_INIT;
    const bool local = std::none_of(
        requests.begin(), requests.end(), [](const karu_req& request) {
            return karu_locator_is_remote(request.locator) != 0;
        });
    if (local && environment("KARU_COALESCE_LIMIT").empty())
        options.coalesce_limit = LOCAL_COALESCE_LIMIT;
    return karu_client_submit_with(client, requests.data(), requests.size(),
                                   &options, batch);
}

// Transfer destinations start on cache lines.
constexpr std::size_t TRANSFER_ALIGNMENT = 64;

std::size_t transfer_bytes(std::span<const FrameTask> tasks, auto&& locator_of)
{
    std::size_t total = 0;
    for (const FrameTask& task : tasks) {
        if (!locator_of(*task.source)) continue;
        total = (total + TRANSFER_ALIGNMENT - 1) / TRANSFER_ALIGNMENT
            * TRANSFER_ALIGNMENT;
        total += task.compressed_size;
    }
    return total;
}

// With staging that holds every transfer, Karu reads into it instead of
// allocating a buffer per frame.
std::expected<void, Error>
execute_task_batch(std::span<FrameTask> tasks, TransportSession& transport,
                   auto&& locator_of, auto&& decode,
                   std::span<std::byte> staging = {})
{
    if (std::ranges::none_of(tasks, [&](const FrameTask& task) {
            return locator_of(*task.source) != nullptr;
        })) {
        return decode(tasks);
    }

    std::vector<karu_req> requests;
    std::vector<FrameTask> local_tasks;
    try {
        requests.reserve(tasks.size());
        local_tasks.reserve(tasks.size());
    } catch (const std::bad_alloc&) {
        return fail(RUMI_ERR_OOM, "could not allocate read batch");
    }
    const bool staged = !staging.empty()
        && staging.size() >= transfer_bytes(tasks, locator_of);
    std::size_t staged_at = 0;
    for (FrameTask& task : tasks) {
        const karu_locator* locator = locator_of(*task.source);
        if (locator) {
            void* buffer = nullptr;
            if (staged) {
                staged_at = (staged_at + TRANSFER_ALIGNMENT - 1)
                    / TRANSFER_ALIGNMENT * TRANSFER_ALIGNMENT;
                buffer = staging.data() + staged_at;
                staged_at += task.compressed_size;
            }
            requests.push_back({
                locator,
                task.offset,
                task.compressed_size,
                buffer,
                &task,
                nullptr,
            });
        } else {
            local_tasks.push_back(task);
        }
    }

    karu_client* client = transport.client();
    if (!client) {
        return transport_error("transport initialization failed",
                               transport.status());
    }

    karu_batch* raw_batch = nullptr;
    const karu_status submitted = submit_requests(client, requests, &raw_batch);
    if (submitted != KARU_OK) {
        return transport_error("transport submit failed", submitted);
    }
    std::unique_ptr<karu_batch, KaruBatchFree> batch(raw_batch);

    // Karu keeps reading while the caller handles sources that cannot join the
    // batch and every wave of completed ranges.
    if (auto decoded = decode(local_tasks); !decoded)
        return decoded;

    std::vector<KaruBuffer> buffers;
    std::vector<FrameTask> ready;
    try {
        buffers.reserve(requests.size());
        ready.reserve(requests.size());
    } catch (const std::bad_alloc&) {
        return fail(RUMI_ERR_OOM, "could not retain transport buffers");
    }
    std::size_t completed = 0;

    bool ended = false;
    while (!ended) {
        buffers.clear();
        ready.clear();
        karu_done done{};
        const karu_status step = karu_batch_next(batch.get(), &done, -1);
        if (step == KARU_END) break;
        if (step != KARU_OK) {
            return transport_error("transport failed", step);
        }

        for (;;) {
            KaruBuffer buffer(staged ? nullptr : done.buffer);
            auto* task = static_cast<FrameTask*>(done.tag);
            if (!task) {
                return fail(RUMI_ERR_IO,
                            "transport returned a completion without a task");
            }
            if (done.status != KARU_OK) {
                std::string message = "transport read failed at ";
                message += std::to_string(task->offset);
                return transport_error(std::move(message), done.status);
            }
            if (done.got != task->compressed_size || !done.buffer) {
                return failf(RUMI_ERR_IO,
                             "transport short read at %llu: %llu of %u",
                             static_cast<unsigned long long>(task->offset),
                             static_cast<unsigned long long>(done.got),
                             task->compressed_size);
            }
            buffers.push_back(std::move(buffer));
            FrameTask completed_task = *task;
            completed_task.compressed =
                static_cast<const std::byte*>(done.buffer);
            ready.push_back(completed_task);
            ++completed;

            done = {};
            const karu_status available = karu_batch_next(batch.get(), &done, 0);
            if (available == KARU_OK) continue;
            if (available == KARU_END) {
                ended = true;
            } else if (available != KARU_TIMEOUT) {
                return transport_error("transport failed", available);
            }
            break;
        }

        // Decode every completion already available as one wave. While this
        // call uses the Rumi workers, Karu's I/O threads keep filling the next
        // wave in the background.
        if (auto decoded = decode(ready); !decoded)
            return decoded;
    }
    if (completed != requests.size()) {
        return failf(RUMI_ERR_IO, "transport completed %zu of %zu frame reads",
                     completed, requests.size());
    }
    return {};
}

std::expected<void, Error>
execute_plan_batches(Plan& plan, TransportSession& transport, auto&& decode)
{
    return execute_task_batch(
        plan.tasks, transport,
        [](Source& source) { return source.remote_locator(); },
        decode);
}

const karu_locator* transport_locator(Source& source) noexcept
{
    const auto* transport = dynamic_cast<const TransportSource*>(&source);
    return transport ? transport->transport_locator() : nullptr;
}

std::expected<std::size_t, Error>
gpu_batch_end(std::span<const FrameTask> tasks, std::size_t first,
              std::size_t budget)
{
    std::size_t decoded = 0;
    std::size_t encoded = 0;
    std::size_t last = first;
    while (last < tasks.size()) {
        const FrameTask& task = tasks[last];
        if (task.frame_bytes > budget) {
            return failf(RUMI_ERR_INVALID,
                         "frame %zu needs %zu decoded bytes, GPU budget is %zu",
                         last, task.frame_bytes, budget);
        }
        if (task.compressed_size > budget) {
            return failf(RUMI_ERR_INVALID,
                         "frame %zu has %u compressed bytes, GPU budget is %zu",
                         last, task.compressed_size, budget);
        }
        if (decoded > budget - task.frame_bytes
            || encoded > budget - task.compressed_size) {
            break;
        }
        decoded += task.frame_bytes;
        encoded += task.compressed_size;
        ++last;
    }
    if (last == first) {
        return fail(RUMI_ERR_INVALID, "GPU decode batch is empty");
    }
    return last;
}

std::expected<void, Error>
execute_gpu_plan_batches(Plan& plan, TransportSession& transport,
                         GpuDecoder& gpu, auto&& decode)
{
    const std::size_t budget = gpu.max_decoded_bytes();
    std::size_t first = 0;
    while (first < plan.tasks.size()) {
        auto end = gpu_batch_end(plan.tasks, first, budget);
        if (!end) return std::unexpected(std::move(end.error()));
        const std::size_t last = *end;
        std::span<FrameTask> tasks(plan.tasks.data() + first, last - first);
        auto staging = gpu.transfer_staging(
            transfer_bytes(tasks, transport_locator));
        if (auto decoded = execute_task_batch(
                tasks, transport, transport_locator, decode, staging);
            !decoded) {
            return decoded;
        }
        first = last;
    }
    return {};
}

std::expected<void, Error>
execute_plan(Plan& plan, TransportSession& transport, ThreadPool* pool)
{
    Executor executor(pool);
    return execute_plan_batches(
        plan, transport, [&](std::span<const FrameTask> tasks) {
        return decode_tasks(executor, plan, tasks);
    });
}

}  // namespace

std::expected<void, std::string>
compatible_headers(std::span<const Header* const> headers)
{
    const Header& ref = *headers[0];
    const bool ref_b = unit_holds(ref.frame_unit, AXIS_BAND,
                                  ref.samples_per_pixel, ref.time_count);
    const bool ref_t = unit_holds(ref.frame_unit, AXIS_TIME,
                                  ref.samples_per_pixel, ref.time_count);
    for (std::size_t i = 1; i < headers.size(); ++i) {
        const Header& h = *headers[i];
        if (h.tile_width != ref.tile_width || h.tile_length != ref.tile_length) {
            return errf("item %zu: tile size mismatch", i + 1);
        }
        if (h.samples_per_pixel != ref.samples_per_pixel) {
            return errf("item %zu: band count mismatch", i + 1);
        }
        if (h.dtype != ref.dtype) {
            return errf("item %zu: dtype mismatch", i + 1);
        }
        if (h.time_count != ref.time_count) {
            return errf("item %zu: time step count mismatch", i + 1);
        }
        const bool holds_b = unit_holds(h.frame_unit, AXIS_BAND,
                                        h.samples_per_pixel, h.time_count);
        const bool holds_t = unit_holds(h.frame_unit, AXIS_TIME,
                                        h.samples_per_pixel, h.time_count);
        if (holds_b != ref_b || holds_t != ref_t) {
            return errf("item %zu: frame layout mismatch, '%s' against '%s'",
                        i + 1,
                        unit_name(h.frame_unit, h.samples_per_pixel,
                                  h.time_count).c_str(),
                        unit_name(ref.frame_unit, ref.samples_per_pixel,
                                  ref.time_count).c_str());
        }
    }
    return {};
}

namespace {

std::expected<Plan, Error>
build_read_plan(std::span<const ReadItem> items,
                std::span<const int> times, std::span<const int> bands,
                int y_size, int x_size, const LayoutPlan& layout,
                TransportSession& transport, std::byte* output,
                const char* item_name)
{
    if (const char* error = checksum_configuration_error())
        return fail(RUMI_ERR_INVALID, error);
    if (items.empty()) return fail(RUMI_ERR_INVALID, "a read needs at least one item");
    for (const ReadItem& item : items) {
        if (!item.source || !item.header) {
            return fail(RUMI_ERR_INVALID, "null source or header");
        }
    }

    // Attach batch context at the common exit point.
    const auto item_error = [item_name](const ReadItem& item, rumi_status status,
                                        std::string message) {
        if (item_name) {
            message = format_message("%s %zu: %s", item_name, item.label,
                                     message.c_str());
        }
        return fail(status, std::move(message));
    };

    const Header& ref = *items[0].header;
    const std::size_t bps = ref.bytes_per_sample;
    const std::size_t n_stride =
        static_cast<std::size_t>(layout.stride[OUT_N]) * bps;
    const auto bytes = [&](std::size_t axis) {
        return layout.stride[axis] * static_cast<std::int64_t>(bps);
    };
    const OutStrides strides{bytes(OUT_X), bytes(OUT_Y), bytes(OUT_B), bytes(OUT_T)};

    Plan plan;
    plan.spec = make_frame_spec(ref);
    plan.transport = &transport;
    plan.output = output;
    for (const ReadItem& item : items) {
        plan.spec.frame_bytes =
            std::max(plan.spec.frame_bytes, item.header->max_frame_size);
    }

    for (std::size_t k = 0; k < items.size(); ++k) {
        const ReadItem& item = items[k];
        const Header& h = *item.header;
        if (auto ok = validate_request(h, times, bands,
                                       item.y_off, y_size,
                                       item.x_off, x_size);
            !ok) {
            return item_error(item, RUMI_ERR_INVALID, std::move(ok.error()));
        }
        auto available = readable_size(*item.source, transport);
        if (!available) {
            return item_error(item, RUMI_ERR_IO, std::move(available.error()));
        }
        const std::uint64_t need = h.data_end();
        if (need > *available) {
            return item_error(item, RUMI_ERR_FORMAT, format_message(
                "frame data needs %llu bytes, source has %llu",
                static_cast<unsigned long long>(need),
                static_cast<unsigned long long>(*available)));
        }

        append_read_plan(plan, h, item.source,
                         Window{item.x_off, item.y_off, x_size, y_size},
                         k * n_stride, times, bands, strides, item.label);
    }
    bind_offsets(plan);
    return plan;
}

std::expected<void, Error>
read_items(std::span<const ReadItem> items,
           std::span<const int> times, std::span<const int> bands,
           int y_size, int x_size,
           const LayoutPlan& layout, std::byte* dst,
           const char* item_name)
{
    if (const char* error = thread_configuration_error())
        return fail(RUMI_ERR_INVALID, error);

    TransportSession transport;
    auto built = build_read_plan(items, times, bands, y_size, x_size,
                                 layout, transport, dst, item_name);
    if (!built) return std::unexpected(std::move(built.error()));
    Plan plan = std::move(*built);

    ThreadPool* pool = pool_for(plan.tasks.size());
    return execute_plan(plan, transport, pool);
}

std::expected<void, Error>
read_items_gpu(GpuDecoder& gpu, std::span<const ReadItem> items,
               std::span<const int> times, std::span<const int> bands,
               int y_size, int x_size, const LayoutPlan& layout,
               void* dst, std::size_t dst_size, void* stream, bool force_host,
               const char* item_name)
{
    TransportSession transport;
    auto built = build_read_plan(items, times, bands, y_size, x_size,
                                 layout, transport, nullptr, item_name);
    if (!built) return std::unexpected(std::move(built.error()));
    Plan plan = std::move(*built);
    if (plan.spec.bits_per_sample == 1) {
        return fail(RUMI_ERR_UNSUPPORTED,
                    "GPU reads do not support boolean samples yet");
    }
    auto done = execute_gpu_plan_batches(
        plan, transport, gpu, [&](std::span<const FrameTask> tasks) {
        return gpu.decode(plan, tasks, dst, dst_size, stream, force_host);
    });
    // A failed read releases its target; wait for earlier GPU writes first.
    if (!done) (void) gpu.synchronize();
    return done;
}

}  // namespace


std::expected<void, std::string>
validate_request(const Header& h, std::span<const int> times,
                 std::span<const int> bands,
                 int y_off, int y_size, int x_off, int x_size)
{
    if (bands.empty()) return err("bands selects no band");
    for (int b : bands) {
        if (b < 1) return err("bands selects a band before the first");
        if (b > h.samples_per_pixel) {
            return errf("bands selects the %s band, but this file has %u",
                        ordinal(static_cast<std::uint64_t>(b)).c_str(),
                        h.samples_per_pixel);
        }
    }
    if (times.empty()) return err("time selects no time step");
    for (int t : times) {
        if (t < 1) return err("time selects a time step before the first");
        if (static_cast<std::uint32_t>(t) > h.time_count) {
            return errf("time selects the %s time step, but this file has %u",
                        ordinal(static_cast<std::uint64_t>(t)).c_str(),
                        h.time_count);
        }
    }
    if (x_size <= 0 || y_size <= 0) {
        return err("the window height and width must be positive");
    }
    if (x_off < 0 || y_off < 0) return err("the window starts before the image");
    if (static_cast<std::int64_t>(x_off) + x_size > h.image_width ||
        static_cast<std::int64_t>(y_off) + y_size > h.image_length) {
        return errf("the window extends past the image, which is %u rows by "
                    "%u columns", h.image_length, h.image_width);
    }
    return {};
}

std::expected<std::vector<Range>, std::string>
plan_ranges_checked(const Header& h, std::span<const int> times,
                    std::span<const int> bands,
                    int y_off, int y_size, int x_off, int x_size)
{
    if (auto ok = validate_request(h, times, bands, y_off, y_size, x_off, x_size);
        !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    const std::uint64_t y_last = static_cast<std::uint64_t>(y_off)
                               + static_cast<std::uint64_t>(y_size) - 1;
    const std::uint64_t x_last = static_cast<std::uint64_t>(x_off)
                               + static_cast<std::uint64_t>(x_size) - 1;
    const std::uint64_t tiles =
        (y_last / h.tile_length
         - std::uint64_t(y_off) / h.tile_length + 1)
        * (x_last / h.tile_width
           - std::uint64_t(x_off) / h.tile_width + 1);
    std::uint64_t axes = 1;
    std::uint64_t most = 0;
    bool fits = true;
    if (unit_indexes_time(h.frame_unit, h.samples_per_pixel, h.time_count)) {
        fits = mul_ok(axes, static_cast<std::uint64_t>(times.size()), &axes);
    }
    if (fits && unit_indexes_bands(
            h.frame_unit, h.samples_per_pixel, h.time_count)) {
        fits = mul_ok(axes, static_cast<std::uint64_t>(bands.size()), &axes);
    }
    if (!fits || !mul_ok(tiles, axes, &most)
        || most > max_frame_bytes() / sizeof(Range)) {
        return errf("that window reaches %llu frames, past the %llu bytes of "
                    "ranges this reader will allocate",
                    static_cast<unsigned long long>(most),
                    static_cast<unsigned long long>(max_frame_bytes()));
    }
    return plan_ranges(h, times, bands, y_off, y_size, x_off, x_size);
}

std::vector<Range>
plan_ranges(const Header& h, std::span<const int> times,
            std::span<const int> bands,
            int y_off, int y_size, int x_off, int x_size)
{
    const std::uint32_t r0 = static_cast<std::uint32_t>(y_off) / h.tile_length;
    const std::uint32_t r1 = static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(y_off)
        + static_cast<std::uint64_t>(y_size) - 1) / h.tile_length;
    const std::uint32_t c0 = static_cast<std::uint32_t>(x_off) / h.tile_width;
    const std::uint32_t c1 = static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(x_off)
        + static_cast<std::uint64_t>(x_size) - 1) / h.tile_width;

    // Only indexed axes multiply the number of required frame ranges.
    static constexpr int ONE[] = {1};
    const std::span<const int> walk_t =
        unit_indexes_time(h.frame_unit, h.samples_per_pixel, h.time_count)
            ? times : std::span<const int>(ONE);
    const std::span<const int> walk_b =
        unit_indexes_bands(h.frame_unit, h.samples_per_pixel, h.time_count)
            ? bands : std::span<const int>(ONE);

    std::vector<Range> out;
    out.reserve(std::size_t(r1 - r0 + 1) * (c1 - c0 + 1)
                * walk_t.size() * walk_b.size());
    // Return unique ranges in frame-index order regardless of selection order.
    std::vector<std::uint32_t> at;
    at.reserve(walk_t.size() * walk_b.size());
    for (std::uint32_t row = r0; row <= r1; ++row) {
        for (std::uint32_t col = c0; col <= c1; ++col) {
            at.clear();
            for (const int t : walk_t) {
                for (const int b : walk_b) {
                    at.push_back(static_cast<std::uint32_t>(h.frame_index(
                        row, col, static_cast<std::uint32_t>(b - 1),
                        static_cast<std::uint32_t>(t - 1))));
                }
            }
            std::sort(at.begin(), at.end());
            at.erase(std::unique(at.begin(), at.end()), at.end());
            for (const std::uint32_t i : at) {
                out.push_back({h.frame_offset(i), h.frame_byte_count(i)});
            }
        }
    }
    return out;
}


std::expected<void, Error>
read_window(Source& src, const Header& h,
            std::span<const int> times, std::span<const int> bands,
            int y_off, int y_size, int x_off, int x_size,
            const LayoutPlan& layout, std::byte* dst)
{
    const ReadItem item{&src, &h, y_off, x_off, 0};
    return read_items(std::span<const ReadItem>(&item, 1), times, bands,
                      y_size, x_size, layout, dst, nullptr);
}


std::expected<void, Error>
read_many(std::span<Source* const> sources,
          std::span<const Header* const> headers,
          std::span<const int> y_offs, std::span<const int> x_offs,
          std::span<const int> times, std::span<const int> bands,
          int y_size, int x_size,
          const LayoutPlan& layout, std::byte* dst)
{
    const std::size_t n = sources.size();
    if (n == 0) return fail(RUMI_ERR_INVALID, "read_many needs at least one item");
    if (headers.size() != n || y_offs.size() != n || x_offs.size() != n) {
        return fail(RUMI_ERR_INVALID,
                    "sources, headers and offsets must all be the same length");
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (!sources[i]) return failf(RUMI_ERR_INVALID, "null source at item %zu", i + 1);
        if (!headers[i]) return failf(RUMI_ERR_INVALID, "null header at item %zu", i + 1);
    }

    if (auto ok = compatible_headers(headers); !ok) {
        return fail(RUMI_ERR_INVALID, std::move(ok.error()));
    }

    std::vector<ReadItem> items;
    items.reserve(n);
    for (std::size_t k = 0; k < n; ++k) {
        items.push_back({sources[k], headers[k], y_offs[k], x_offs[k],
                         k + 1});
    }
    return read_items(items, times, bands, y_size, x_size,
                      layout, dst, "item");
}


std::expected<void, Error>
read_window_gpu(GpuDecoder& gpu, Source& src, const Header& h,
                std::span<const int> times, std::span<const int> bands,
                int y_off, int y_size, int x_off, int x_size,
                const LayoutPlan& layout, void* dst, std::size_t dst_size,
                void* stream, bool force_host)
{
    const ReadItem item{&src, &h, y_off, x_off, 0};
    return read_items_gpu(gpu, std::span<const ReadItem>(&item, 1),
                          times, bands, y_size, x_size, layout,
                          dst, dst_size, stream, force_host, nullptr);
}


std::expected<void, Error>
read_many_gpu(GpuDecoder& gpu,
              std::span<Source* const> sources,
              std::span<const Header* const> headers,
              std::span<const int> y_offs, std::span<const int> x_offs,
              std::span<const int> times, std::span<const int> bands,
              int y_size, int x_size, const LayoutPlan& layout,
              void* dst, std::size_t dst_size, void* stream, bool force_host)
{
    const std::size_t n = sources.size();
    if (n == 0) return fail(RUMI_ERR_INVALID, "read_many needs at least one item");
    if (headers.size() != n || y_offs.size() != n || x_offs.size() != n) {
        return fail(RUMI_ERR_INVALID,
                    "sources, headers and offsets must all be the same length");
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (!sources[i]) return failf(RUMI_ERR_INVALID, "null source at item %zu", i + 1);
        if (!headers[i]) return failf(RUMI_ERR_INVALID, "null header at item %zu", i + 1);
    }
    if (auto ok = compatible_headers(headers); !ok) {
        return fail(RUMI_ERR_INVALID, std::move(ok.error()));
    }

    std::vector<ReadItem> items;
    items.reserve(n);
    for (std::size_t k = 0; k < n; ++k) {
        items.push_back({sources[k], headers[k], y_offs[k], x_offs[k], k + 1});
    }
    return read_items_gpu(gpu, items, times, bands, y_size, x_size,
                          layout, dst, dst_size, stream, force_host, "item");
}


}  // namespace rumi
