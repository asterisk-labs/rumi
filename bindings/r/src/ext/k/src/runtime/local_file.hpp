// Reads of a local object, shared by the engine and whole-object downloads.
// Failures are reported through set_error().
#ifndef KARU_LOCAL_FILE_HPP
#define KARU_LOCAL_FILE_HPP

#include "../locator.hpp"
#include "../platform.hpp"
#include "karu/karu.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace karu {

// The size comes from the open descriptor, so it always matches the bytes read
// even when the path is replaced meanwhile.
class LocalFile {
  public:
    karu_status open(const Resolved& resolved);
    // Bytes visible through the locator.
    [[nodiscard]] std::uint64_t size() const noexcept { return size_; }
    // Fills destination from a visible offset. A file that ends earlier is KARU_ERR_RANGE.
    karu_status read(std::uint64_t offset, std::span<std::byte> destination);

  private:
    os::File file_;
    const Resolved* resolved_ = nullptr;
    std::uint64_t size_ = 0;
};

} // namespace karu

#endif
