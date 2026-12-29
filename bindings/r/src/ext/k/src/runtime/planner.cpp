#include "planner.hpp"

#include "../error.hpp"
#include "../text.hpp"

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string_view>
#include <tuple>

namespace karu {
namespace {

struct ValidatedRequest {
    const Request* request;
    std::uint64_t absolute_offset;
    std::uint64_t last_byte;
};

bool same_resource(const Request& left, const Request& right) {
    // Different preconditions must remain different HTTP requests even when
    // they address the same object.
    return left.locator->resolved.backend == right.locator->resolved.backend &&
           left.locator->resolved.canonical_uri == right.locator->resolved.canonical_uri &&
           left.if_match == right.if_match && left.object_size == right.object_size;
}

bool resource_less(const Request& left, const Request& right) {
    return std::tie(left.locator->resolved.backend, left.locator->resolved.canonical_uri,
                    left.if_match, left.object_size) <
           std::tie(right.locator->resolved.backend, right.locator->resolved.canonical_uri,
                    right.if_match, right.object_size);
}

std::string range_error(const Request& request, std::string_view reason) {
    return concat(shown_uri(request.locator->resolved), ": range [", request.offset, ", +",
                  request.length, ") ", reason);
}

std::optional<ValidatedRequest> validate(const Request& request, std::string& error) {
    const auto& resolved = request.locator->resolved;
    if (resolved.window_length != TO_END &&
        (request.offset > resolved.window_length ||
         request.length > resolved.window_length - request.offset)) {
        error = range_error(request, "leaves the locator window");
        return std::nullopt;
    }
    if (request.offset > std::numeric_limits<std::uint64_t>::max() - resolved.window_offset) {
        error = range_error(request, "overflows its absolute offset");
        return std::nullopt;
    }
    const auto absolute = resolved.window_offset + request.offset;
    // convert_requests() in karu.cpp rejects empty requests.
    assert(request.length > 0);
    if (request.length - 1 > std::numeric_limits<std::uint64_t>::max() - absolute) {
        error = range_error(request, "overflows its end offset");
        return std::nullopt;
    }
    return ValidatedRequest{&request, absolute, absolute + request.length - 1};
}

bool allocate_part(Part& part) {
    if (part.buffer != nullptr)
        return true;
    if (part.length > std::numeric_limits<std::size_t>::max())
        return false;
    part.owned_buffer.reset(std::malloc(static_cast<std::size_t>(part.length)));
    part.buffer = part.owned_buffer.get();
    return part.buffer != nullptr;
}

bool excessive_amplification(std::uint64_t span, std::uint64_t useful,
                             std::uint64_t maximum) noexcept {
    if (useful > std::numeric_limits<std::uint64_t>::max() / maximum)
        return false;
    return span > useful * maximum;
}

Completion refused(const Request& request, karu_status status, std::string detail) {
    Completion completion{};
    completion.tag = request.tag;
    completion.status = status;
    completion.buffer = request.buffer;
    completion.detail = std::move(detail);
    return completion;
}

Part part_of(const ValidatedRequest& read, std::uint64_t transfer_offset) {
    Part part{};
    part.relative_offset = read.absolute_offset - transfer_offset;
    part.length = read.request->length;
    part.buffer = read.request->buffer;
    part.tag = read.request->tag;
    return part;
}

// Starts with the first of the sorted reads and grows while the next one is
// close enough. Returns the end of the reads it took.
std::size_t merge_reads(Transfer& transfer, std::span<const ValidatedRequest> reads,
                        const ClientOptions& options) {
    constexpr std::uint64_t maximum = std::numeric_limits<std::uint64_t>::max();
    const ValidatedRequest& head = reads.front();
    // A local pread gains no round-trip savings from reading through gaps.
    const std::uint64_t gap =
        head.request->locator->resolved.backend == Backend::File ? 0 : options.coalesce_gap;
    transfer.offset = head.absolute_offset;
    transfer.parts.push_back(part_of(head, transfer.offset));
    std::uint64_t last_byte = head.last_byte;
    std::uint64_t useful_bytes = head.request->length;
    std::size_t taken = 1;
    for (; options.coalesce_gap > 0 && taken < reads.size(); ++taken) {
        const ValidatedRequest& next = reads[taken];
        if (!same_resource(*head.request, *next.request) ||
            transfer.parts.size() == options.coalesce_parts)
            break;
        if (next.absolute_offset > last_byte && next.absolute_offset - last_byte - 1 > gap)
            break;
        const std::uint64_t merged_last = std::max(last_byte, next.last_byte);
        // The length of the whole 64-bit range does not fit in 64 bits.
        if (merged_last - transfer.offset == maximum)
            break;
        const std::uint64_t merged_length = merged_last - transfer.offset + 1;
        const std::uint64_t merged_useful = next.request->length > maximum - useful_bytes
                                                ? maximum
                                                : useful_bytes + next.request->length;
        if (merged_length > options.coalesce_limit ||
            excessive_amplification(merged_length, merged_useful, options.coalesce_amplification))
            break;
        transfer.parts.push_back(part_of(next, transfer.offset));
        last_byte = merged_last;
        useful_bytes = merged_useful;
    }
    transfer.length = last_byte - transfer.offset + 1;
    transfer.scattered = transfer.parts.size() != 1;
    return taken;
}

} // namespace

TransferPlan plan_transfers(BatchCore& batch, std::span<const Request> requests,
                            const ClientOptions& options, karu_status& status) {
    TransferPlan plan;
    status = KARU_OK;

    std::vector<ValidatedRequest> valid;
    valid.reserve(requests.size());
    for (const Request& request : requests) {
        const Resolved& resolved = request.locator->resolved;
        std::string detail;
        if (resolved.backend == Backend::File && !request.if_match.empty()) {
            plan.immediate.push_back(refused(
                request, KARU_ERR_UNSUPPORTED,
                resolved.canonical_uri + ": ETag preconditions are not available for local files"));
        } else if (const auto checked = validate(request, detail)) {
            valid.push_back(*checked);
        } else {
            plan.immediate.push_back(refused(request, KARU_ERR_RANGE, std::move(detail)));
        }
    }

    std::stable_sort(valid.begin(), valid.end(),
                     [](const ValidatedRequest& left, const ValidatedRequest& right) {
                         if (resource_less(*left.request, *right.request))
                             return true;
                         if (resource_less(*right.request, *left.request))
                             return false;
                         return left.absolute_offset < right.absolute_offset;
                     });

    // Transfers of one object share a copy of its locator.
    std::shared_ptr<const Locator> locator;
    for (std::span<const ValidatedRequest> left(valid); !left.empty();) {
        const Request& head = *left.front().request;
        const Resolved& resolved = head.locator->resolved;
        if (!locator || locator->resolved.backend != resolved.backend ||
            locator->resolved.canonical_uri != resolved.canonical_uri) {
            locator = std::make_shared<Locator>(*head.locator);
        }
        auto transfer = std::make_unique<Transfer>();
        transfer->batch = &batch;
        transfer->locator = locator;
        transfer->if_match = head.if_match;
        transfer->object_size = head.object_size;
        if (resolved.backend != Backend::File)
            transfer->exchange = std::make_unique<HttpExchange>();
        left = left.subspan(merge_reads(*transfer, left, options));

        for (Part& part : transfer->parts) {
            if (!allocate_part(part)) {
                set_error("out of memory allocating a read buffer");
                status = KARU_ERR_NOMEM;
                return plan;
            }
        }
        plan.transfers.push_back(std::move(transfer));
    }
    return plan;
}

} // namespace karu
