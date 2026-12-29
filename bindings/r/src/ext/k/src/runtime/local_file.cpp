#include "local_file.hpp"

#include "../error.hpp"
#include "../text.hpp"

namespace karu {
namespace {

karu_status io_error(const Resolved& resolved, const std::error_code& error) {
    set_error(concat(resolved.target, ": ", error.message()));
    return KARU_ERR_IO;
}

} // namespace

karu_status LocalFile::open(const Resolved& resolved) {
    // Refuses directories and pipes, which open() would accept or wait for.
    if (const auto by_path = os::file_size(resolved.target); !by_path)
        return io_error(resolved, by_path.error());
    if (const std::error_code error = file_.open(resolved.target))
        return io_error(resolved, error);
    const auto total = file_.size();
    if (!total)
        return io_error(resolved, total.error());
    resolved_ = &resolved;
    size_ = visible_size(resolved, *total);
    return KARU_OK;
}

karu_status LocalFile::read(std::uint64_t offset, std::span<std::byte> destination) {
    const std::uint64_t first = resolved_->window_offset + offset;
    std::size_t done = 0;
    while (done < destination.size()) {
        const auto read =
            file_.read_at(destination.data() + done, destination.size() - done, first + done);
        if (!read)
            return io_error(*resolved_, read.error());
        if (*read == 0) {
            set_error(ended_early(*resolved_, first + done, first, destination.size()));
            return KARU_ERR_RANGE;
        }
        done += *read;
    }
    return KARU_OK;
}

} // namespace karu
