#include "platform.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <random>
#include <string>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <share.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#endif

namespace karu::os {
namespace {

// _read and _write take an unsigned int, and XNU rejects pread and pwrite
// counts above INT_MAX. Callers loop on short transfers.
constexpr std::size_t MAX_TRANSFER = std::size_t{1} << 30;

// A short name: destination plus a suffix can exceed the filesystem's limit.
std::filesystem::path temporary_beside(const std::filesystem::path& destination) {
    std::random_device random;
    return destination.parent_path() /
           (".karu-" + std::to_string(random()) + "-" + std::to_string(random()) + ".part");
}

#ifndef _WIN32
// Renames unless the target exists, or fails where the filesystem cannot.
int rename_exclusive(const char* source, const char* target) {
#if defined(__APPLE__)
    return ::renamex_np(source, target, RENAME_EXCL);
#elif defined(SYS_renameat2)
    constexpr unsigned int NO_REPLACE = 1; // RENAME_NOREPLACE, absent from old headers
    return static_cast<int>(
        ::syscall(SYS_renameat2, AT_FDCWD, source, AT_FDCWD, target, NO_REPLACE));
#else
    static_cast<void>(source);
    static_cast<void>(target);
    errno = ENOSYS;
    return -1;
#endif
}
#endif

} // namespace

std::expected<std::filesystem::path, std::error_code> checked_path(std::string_view utf8) {
    try {
        return path_from_utf8(utf8);
    } catch (const std::system_error&) {
        return std::unexpected(std::make_error_code(std::errc::illegal_byte_sequence));
    }
}

int pid() {
#ifdef _WIN32
    return ::_getpid();
#else
    return static_cast<int>(::getpid());
#endif
}

std::string environment(const char* name) {
#ifdef _WIN32
    // The C runtime's environment is a copy made at startup, one per runtime;
    // the process environment is the one every runtime writes through.
    const std::string_view narrow(name);
    const std::wstring wide_name(narrow.begin(), narrow.end());
    std::wstring wide;
    DWORD size = GetEnvironmentVariableW(wide_name.c_str(), nullptr, 0);
    // The value can grow between the two calls, so ask again until it fits.
    while (size > 0) {
        wide.resize(size);
        const DWORD written = GetEnvironmentVariableW(wide_name.c_str(), wide.data(), size);
        if (written < size) {
            wide.resize(written);
            break;
        }
        size = written;
    }
    if (wide.empty())
        return {};
    const int length = static_cast<int>(wide.size());
    const int bytes =
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0)
        return {};
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, result.data(), bytes, nullptr, nullptr);
    return result;
#else
    const char* value = std::getenv(name);
    return value == nullptr ? std::string() : std::string(value);
#endif
}

std::filesystem::path path_from_utf8(std::string_view utf8) {
    return std::filesystem::path(
        std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

std::filesystem::path long_path(const std::filesystem::path& path) {
#ifdef _WIN32
    // CreateDirectoryW stops 12 characters short of MAX_PATH, so this starts there.
    // The prefix also turns off Win32 path normalization, which absolute() has
    // already done: the result has backslashes and no . or .. components.
    constexpr std::size_t LIMIT = MAX_PATH - 12;
    std::error_code error;
    const std::filesystem::path full = std::filesystem::absolute(path, error);
    if (error)
        return path;
    const std::wstring& text = full.native();
    if (text.size() < LIMIT || text.starts_with(LR"(\\?\)") || text.starts_with(LR"(\\.\)"))
        return path;
    if (text.starts_with(LR"(\\)"))
        return std::filesystem::path(LR"(\\?\UNC\)" + text.substr(2));
    return std::filesystem::path(LR"(\\?\)" + text);
#else
    return path;
#endif
}

std::expected<std::uint64_t, std::error_code> file_size(std::string_view utf8_path) {
    const auto path = checked_path(utf8_path);
    if (!path)
        return std::unexpected(path.error());
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(long_path(*path), error);
    if (error)
        return std::unexpected(error);
    return static_cast<std::uint64_t>(size);
}

bool hard_links_unavailable(int error) noexcept {
#ifdef _WIN32
    static_cast<void>(error);
    return false;
#else
    return error == ENOTSUP || error == EOPNOTSUPP || error == ENOSYS || error == EPERM;
#endif
}

File::~File() {
    if (fd_ < 0)
        return;
#ifdef _WIN32
    ::_close(fd_);
#else
    ::close(fd_);
#endif
}

std::error_code File::open(std::string_view utf8_path) {
    if (fd_ >= 0)
        return std::make_error_code(std::errc::device_or_resource_busy);
    const auto path = checked_path(utf8_path);
    if (!path)
        return path.error();
#ifdef _WIN32
    fd_ = ::_wopen(long_path(*path).c_str(), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
#else
    fd_ = ::open(path->c_str(), O_RDONLY | O_CLOEXEC);
#endif
    if (fd_ < 0)
        return {errno, std::generic_category()};
    return {};
}

std::expected<std::uint64_t, std::error_code> File::size() const {
#ifdef _WIN32
    const std::int64_t size = ::_filelengthi64(fd_);
    if (size < 0)
        return std::unexpected(std::error_code(errno, std::generic_category()));
    return static_cast<std::uint64_t>(size);
#else
    struct stat status{};
    if (::fstat(fd_, &status) != 0)
        return std::unexpected(std::error_code(errno, std::generic_category()));
    return static_cast<std::uint64_t>(status.st_size);
#endif
}

std::expected<std::size_t, std::error_code> File::read_at(void* buf, std::size_t n,
                                                          std::uint64_t offset) {
    if (fd_ < 0)
        return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
#ifdef _WIN32
    if (offset > static_cast<std::uint64_t>(std::numeric_limits<long long>::max())) {
        return std::unexpected(std::make_error_code(std::errc::value_too_large));
    }
    if (::_lseeki64(fd_, static_cast<long long>(offset), SEEK_SET) < 0) {
        return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    const auto want = static_cast<unsigned int>(std::min(n, MAX_TRANSFER));
    const int got = ::_read(fd_, buf, want);
    if (got < 0) {
        return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    return static_cast<std::size_t>(got);
#else
    if (offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
        return std::unexpected(std::make_error_code(std::errc::value_too_large));
    }
    n = std::min(n, MAX_TRANSFER);
    for (;;) {
        const ssize_t got = ::pread(fd_, buf, n, static_cast<off_t>(offset));
        if (got >= 0)
            return static_cast<std::size_t>(got);
        if (errno == EINTR)
            continue;
        return std::unexpected(std::error_code(errno, std::generic_category()));
    }
#endif
}

OutputFile::~OutputFile() {
    static_cast<void>(close());
    if (!temporary_.empty()) {
        std::error_code ignored;
        std::filesystem::remove(long_path(temporary_), ignored);
    }
}

std::error_code OutputFile::create_near(std::string_view utf8_destination, bool overwrite) {
    if (fd_ >= 0 || !temporary_.empty())
        return std::make_error_code(std::errc::device_or_resource_busy);
    auto destination = checked_path(utf8_destination);
    if (!destination)
        return destination.error();
    destination_ = std::move(*destination);
    if (destination_.empty())
        return std::make_error_code(std::errc::invalid_argument);

    // Refuse here what publish() would refuse after the whole transfer.
    std::error_code status_error;
    const std::filesystem::file_status existing =
        std::filesystem::symlink_status(long_path(destination_), status_error);
    if (std::filesystem::exists(existing)) {
        if (!overwrite)
            return std::make_error_code(std::errc::file_exists);
        if (std::filesystem::is_directory(existing))
            return std::make_error_code(std::errc::is_a_directory);
        if (!std::filesystem::is_regular_file(existing) && !std::filesystem::is_symlink(existing))
            return std::make_error_code(std::errc::invalid_argument);
    } else if (existing.type() != std::filesystem::file_type::not_found) {
        return status_error;
    }

    temporary_ = temporary_beside(destination_);
#ifdef _WIN32
    const errno_t error = ::_wsopen_s(&fd_, long_path(temporary_).c_str(),
                                      _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT,
                                      _SH_DENYNO, _S_IREAD | _S_IWRITE);
    if (error != 0)
        fd_ = -1;
#else
    fd_ = ::open(temporary_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    const int error = fd_ < 0 ? errno : 0;
#endif
    if (error == 0)
        return {};
    // The name belongs to another file, or to none.
    temporary_.clear();
    return {static_cast<int>(error), std::generic_category()};
}

std::error_code OutputFile::resize(std::uint64_t size) {
    if (fd_ < 0)
        return std::make_error_code(std::errc::bad_file_descriptor);
    if (size > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        return std::make_error_code(std::errc::value_too_large);
#ifdef _WIN32
    const errno_t result = ::_chsize_s(fd_, static_cast<std::int64_t>(size));
    if (result != 0)
        return {static_cast<int>(result), std::generic_category()};
#else
    if (::ftruncate(fd_, static_cast<off_t>(size)) != 0)
        return {errno, std::generic_category()};
#endif
    return {};
}

std::error_code OutputFile::write_at(const void* buf, std::size_t n, std::uint64_t offset) {
    if (fd_ < 0)
        return std::make_error_code(std::errc::bad_file_descriptor);
    const auto* bytes = static_cast<const unsigned char*>(buf);
    std::size_t written = 0;
    while (written < n) {
        if (offset > std::numeric_limits<std::uint64_t>::max() - written)
            return std::make_error_code(std::errc::value_too_large);
        const std::uint64_t position = offset + written;
#ifdef _WIN32
        if (position > static_cast<std::uint64_t>(std::numeric_limits<long long>::max()))
            return std::make_error_code(std::errc::value_too_large);
        if (::_lseeki64(fd_, static_cast<long long>(position), SEEK_SET) < 0)
            return {errno, std::generic_category()};
        const auto want = static_cast<unsigned int>(std::min(n - written, MAX_TRANSFER));
        const int count = ::_write(fd_, bytes + written, want);
        if (count < 0)
            return {errno, std::generic_category()};
#else
        if (position > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()))
            return std::make_error_code(std::errc::value_too_large);
        const std::size_t want = std::min(n - written, MAX_TRANSFER);
        const ssize_t count = ::pwrite(fd_, bytes + written, want, static_cast<off_t>(position));
        if (count < 0) {
            if (errno == EINTR)
                continue;
            return {errno, std::generic_category()};
        }
#endif
        if (count == 0)
            return std::make_error_code(std::errc::io_error);
        written += static_cast<std::size_t>(count);
    }
    return {};
}

std::error_code OutputFile::close() {
    if (fd_ < 0)
        return {};
#ifdef _WIN32
    const int result = ::_close(fd_);
#else
    const int result = ::close(fd_);
#endif
    fd_ = -1;
    return result == 0 ? std::error_code{} : std::error_code(errno, std::generic_category());
}

std::error_code OutputFile::publish(bool overwrite) {
    if (const std::error_code error = close())
        return error;
    if (temporary_.empty() || destination_.empty())
        return std::make_error_code(std::errc::bad_file_descriptor);
#ifdef _WIN32
    const DWORD flags = overwrite ? MOVEFILE_REPLACE_EXISTING : 0;
    if (!::MoveFileExW(long_path(temporary_).c_str(), long_path(destination_).c_str(), flags))
        return {static_cast<int>(::GetLastError()), std::system_category()};
#else
    if (overwrite) {
        if (::rename(temporary_.c_str(), destination_.c_str()) != 0)
            return {errno, std::generic_category()};
    } else {
        if (::link(temporary_.c_str(), destination_.c_str()) == 0) {
            // Both names refer to the completed file. Failure to remove the private
            // name must not turn a successfully published destination into failure.
            static_cast<void>(::unlink(temporary_.c_str()));
        } else {
            if (!hard_links_unavailable(errno))
                return {errno, std::generic_category()};
            if (rename_exclusive(temporary_.c_str(), destination_.c_str()) != 0) {
                if (errno == EEXIST)
                    return {errno, std::generic_category()};

                // This filesystem has no no-replace primitive, so another process
                // may still create destination between the check and the rename.
                std::error_code exists_error;
                const std::filesystem::file_status destination_status =
                    std::filesystem::symlink_status(destination_, exists_error);
                if (exists_error && exists_error != std::errc::no_such_file_or_directory)
                    return exists_error;
                if (!exists_error && std::filesystem::exists(destination_status))
                    return std::make_error_code(std::errc::file_exists);
                if (::rename(temporary_.c_str(), destination_.c_str()) != 0)
                    return {errno, std::generic_category()};
            }
        }
    }
#endif
    temporary_.clear();
    destination_.clear();
    return {};
}

} // namespace karu::os
