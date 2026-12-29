#include "download.hpp"

#include "client.hpp"
#include "error.hpp"
#include "locator.hpp"
#include "platform.hpp"
#include "runtime/engine.hpp"
#include "runtime/local_file.hpp"
#include "text.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace karu {
namespace {

constexpr std::uint64_t kProbeSize = UINT64_C(1) << 20;

void add_saturated(std::uint64_t& destination, std::uint64_t value) {
    if (value > std::numeric_limits<std::uint64_t>::max() - destination)
        destination = std::numeric_limits<std::uint64_t>::max();
    else
        destination += value;
}

// Takes karu_batch_stats and transport::RangeStats, which name these counters alike.
template <typename Stats> void add_stats(DownloadSummary& summary, const Stats& stats) {
    add_saturated(summary.received_bytes, stats.received_bytes);
    add_saturated(summary.retries, stats.retries);
    add_saturated(summary.throttled, stats.throttled);
    add_saturated(summary.new_connections, stats.new_connections);
    add_saturated(summary.resumed, stats.resumed);
    add_saturated(summary.credential_refreshes, stats.credential_refreshes);
}

// The temporary file, with the byte count and progress callback that go with each write.
class Output {
  public:
    Output(std::string_view destination, const DownloadSettings& settings, DownloadSummary& summary)
        : destination_(destination), settings_(settings), summary_(summary) {}

    karu_status create() {
        const std::error_code error = file_.create_near(destination_, settings_.overwrite);
        if (error == std::errc::file_exists) {
            set_error(concat(destination_, ": destination already exists"));
            return KARU_ERR_IO;
        }
        return report("create temporary output", error);
    }

    // Reserves the final size, known once the source has been probed.
    karu_status resize(std::uint64_t size) {
        summary_.size = size;
        return report("resize temporary output", file_.resize(size));
    }

    karu_status write(std::span<const std::byte> bytes, std::uint64_t offset) {
        if (const std::error_code error = file_.write_at(bytes.data(), bytes.size(), offset))
            return report("write temporary output", error);
        add_saturated(summary_.downloaded, bytes.size());
        if (settings_.progress != nullptr &&
            settings_.progress(settings_.progress_user_data, summary_.downloaded, summary_.size) ==
                0) {
            set_error(concat(destination_, ": download cancelled by progress callback"));
            return KARU_ERR_CANCELLED;
        }
        return KARU_OK;
    }

    karu_status publish() {
        return report("publish downloaded file", file_.publish(settings_.overwrite));
    }

  private:
    karu_status report(std::string_view action, const std::error_code& error) {
        if (!error)
            return KARU_OK;
        set_error(concat(destination_, ": cannot ", action, ": ", error.message()));
        return KARU_ERR_IO;
    }

    std::string_view destination_;
    const DownloadSettings& settings_;
    DownloadSummary& summary_;
    os::OutputFile file_;
};

// Copies through one descriptor, so a source replaced meanwhile is still copied whole.
karu_status copy_local(const Resolved& source, Output& output, const DownloadSettings& settings,
                       DownloadSummary& summary) {
    LocalFile file;
    if (const karu_status status = file.open(source); status != KARU_OK)
        return status;
    if (const karu_status status = output.resize(file.size()); status != KARU_OK)
        return status;
    std::vector<std::byte> buffer(
        static_cast<std::size_t>(std::min(settings.chunk_size, file.size())));
    for (std::uint64_t offset = 0; offset < file.size(); offset += buffer.size()) {
        const auto chunk = std::span(buffer).first(
            static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), file.size() - offset)));
        if (const karu_status status = file.read(offset, chunk); status != KARU_OK)
            return status;
        add_saturated(summary.received_bytes, chunk.size());
        if (const karu_status status = output.write(chunk, offset); status != KARU_OK)
            return status;
    }
    return KARU_OK;
}

struct BatchDeleter {
    void operator()(karu_batch* batch) const { karu_batch_free(batch); }
};

// One chunk in flight.
struct Slot {
    std::vector<std::byte> buffer;
    std::uint64_t offset = 0;
    std::size_t length = 0;
    std::unique_ptr<karu_batch, BatchDeleter> batch;
};

// The chunks after the probe, a bounded number of them at a time.
class ChunkWindow {
  public:
    ChunkWindow(karu_client* client, const Locator& locator, const ObjectState& object,
                std::uint64_t first, const DownloadSettings& settings)
        : client_(client), locator_(locator), object_(object), next_(first),
          chunk_size_(std::min(settings.chunk_size, object.size - first)) {
        const std::uint64_t remaining = object.size - first;
        const std::uint64_t chunks = remaining == 0 ? 0 : 1 + (remaining - 1) / chunk_size_;
        slots_.resize(static_cast<std::size_t>(std::min(settings.parallelism, chunks)));
        for (Slot& slot : slots_)
            slot.buffer.resize(static_cast<std::size_t>(chunk_size_));
    }

    karu_status run(Output& output, DownloadSummary& summary) {
        for (Slot& slot : slots_) {
            if (const karu_status status = submit(slot); status != KARU_OK)
                return status;
        }
        // Start each pass after the last finished slot, so none is always first.
        std::size_t start = 0;
        for (std::size_t active = slots_.size(); active > 0;) {
            bool waited = false;
            const std::size_t pass = start++;
            for (std::size_t step = 0; step < slots_.size(); ++step) {
                Slot& slot = slots_[(pass + step) % slots_.size()];
                if (!slot.batch)
                    continue;
                karu_done done{};
                const karu_status waiting =
                    karu_batch_next(slot.batch.get(), &done, waited ? 0 : 10);
                waited = true;
                if (waiting == KARU_TIMEOUT)
                    continue;
                if (waiting != KARU_OK)
                    return waiting;
                if (done.status != KARU_OK)
                    return done.status;
                if (const karu_status status = finish(slot, output, summary); status != KARU_OK)
                    return status;
                start = pass + step + 1;
                if (next_ == object_.size) {
                    --active;
                } else if (const karu_status status = submit(slot); status != KARU_OK) {
                    return status;
                }
            }
        }
        return KARU_OK;
    }

  private:
    karu_status submit(Slot& slot) {
        slot.offset = next_;
        slot.length = static_cast<std::size_t>(std::min(chunk_size_, object_.size - next_));
        next_ += slot.length;
        const Request request{.locator = &locator_,
                              .offset = slot.offset,
                              .length = slot.length,
                              .buffer = slot.buffer.data(),
                              .tag = nullptr,
                              .if_match = object_.etag,
                              .object_size = object_.total};
        auto engine = client_->acquire_engine();
        karu_status status = KARU_OK;
        auto batch =
            engine->submit(std::span(&request, 1), client_->config.client_options(), status);
        if (status != KARU_OK)
            return status;
        batch->owner = std::move(engine);
        slot.batch.reset(batch.release());
        return KARU_OK;
    }

    karu_status finish(Slot& slot, Output& output, DownloadSummary& summary) {
        karu_batch_stats stats = KARU_BATCH_STATS_INIT;
        if (const karu_status status = karu_batch_get_stats(slot.batch.get(), &stats);
            status != KARU_OK) {
            return status;
        }
        add_stats(summary, stats);
        slot.batch.reset();
        return output.write(std::span(slot.buffer).first(slot.length), slot.offset);
    }

    karu_client* client_;
    const Locator& locator_;
    const ObjectState& object_;
    std::uint64_t next_;
    std::uint64_t chunk_size_;
    std::vector<Slot> slots_;
};

karu_status fetch_remote(karu_client* client, const Locator& locator, Output& output,
                         const DownloadSettings& settings, DownloadSummary& summary) {
    std::vector<std::byte> probe(
        static_cast<std::size_t>(std::min(settings.chunk_size, kProbeSize)));
    ObjectState object;
    transport::RangeStats probe_stats;
    if (const karu_status status =
            client->acquire_engine()->read_ends(locator, probe, {}, object, &probe_stats);
        status != KARU_OK) {
        return status;
    }
    add_stats(summary, probe_stats);
    summary.etag = object.etag;
    if (const karu_status status = output.resize(object.size); status != KARU_OK)
        return status;

    probe.resize(static_cast<std::size_t>(std::min<std::uint64_t>(probe.size(), object.size)));
    if (!probe.empty()) {
        if (const karu_status status = output.write(probe, 0); status != KARU_OK)
            return status;
    }
    return ChunkWindow(client, locator, object, probe.size(), settings).run(output, summary);
}

} // namespace

karu_status download(karu_client* client, const karu_locator* locator, std::string_view destination,
                     const DownloadSettings& settings, DownloadSummary& summary) {
    Output output(destination, settings, summary);
    if (const karu_status status = output.create(); status != KARU_OK)
        return status;
    const karu_status copied = locator->resolved.backend == Backend::File
                                   ? copy_local(locator->resolved, output, settings, summary)
                                   : fetch_remote(client, *locator, output, settings, summary);
    return copied == KARU_OK ? output.publish() : copied;
}

} // namespace karu
