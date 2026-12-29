#include "uri.hpp"

#include "text.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <limits>

namespace karu {
namespace {

constexpr std::string_view VSI_SUBFILE = "/vsisubfile/";
constexpr std::string_view VSI_CURL = "/vsicurl/";
constexpr std::string_view BYTES_FRAGMENT = "#bytes=";

std::expected<std::uint64_t, ResolveError> parse_u64(std::string_view text) {
    if (text.empty())
        return std::unexpected("expected a number");
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
        return std::unexpected("'" + std::string(text) + "' is not a byte count");
    return value;
}

std::expected<std::pair<std::string_view, std::string_view>, ResolveError>
split_object(std::string_view text, std::string_view grammar) {
    const std::size_t slash = text.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= text.size())
        return std::unexpected("expected " + std::string(grammar) + " in '" + std::string(text) +
                               "'");
    return std::pair{text.substr(0, slash), text.substr(slash + 1)};
}

// The bucket, container or account becomes a request host or a path segment.
// Reject only what could change the URL around it; the providers enforce their
// own naming rules, and S3 decides separately whether a name can be a host.
std::expected<void, ResolveError> check_container(std::string_view name) {
    const bool structural = std::ranges::any_of(name, [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte <= 0x20 || byte == 0x7f || std::string_view("/?#@:%\\[]").contains(c);
    });
    if (structural)
        return std::unexpected("bucket, container and account names cannot contain spaces, "
                               "control characters or any of / ? # @ : % \\ [ ]");
    return {};
}

// Owner and repository names as huggingface_hub validates them: word
// characters, '-' and '.', with a word character at both ends and no "--" or "..".
bool hugging_face_name(std::string_view name) {
    return !name.empty() && name.size() <= 96 &&
           (ascii_alnum(name.front()) || name.front() == '_') &&
           (ascii_alnum(name.back()) || name.back() == '_') && !name.contains("--") &&
           !name.contains("..") && std::ranges::all_of(name, [](char c) {
               return ascii_alnum(c) || c == '_' || c == '-' || c == '.';
           });
}

int hex_digit(char c) {
    if (ascii_digit(c))
        return c - '0';
    c = ascii_lower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

std::expected<std::string, ResolveError> percent_decode(std::string_view text,
                                                        std::string_view what) {
    std::string result;
    result.reserve(text.size());
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] != '%') {
            result.push_back(text[index]);
            continue;
        }
        const int high = text.size() - index > 2 ? hex_digit(text[index + 1]) : -1;
        const int low = high < 0 ? -1 : hex_digit(text[index + 2]);
        if (low < 0 || (high == 0 && low == 0))
            return std::unexpected(std::string(what) + " has an invalid percent escape");
        result.push_back(static_cast<char>(high * 16 + low));
        index += 2;
    }
    return result;
}

std::expected<void, ResolveError> take_bytes_fragment(std::string& uri, std::uint64_t& offset,
                                                      std::uint64_t& length) {
    const std::size_t hash = uri.rfind('#');
    if (hash == std::string::npos)
        return {};
    std::string_view fragment(uri.data() + hash, uri.size() - hash);
    if (!fragment.starts_with(BYTES_FRAGMENT))
        return {};

    fragment.remove_prefix(BYTES_FRAGMENT.size());
    const std::size_t dash = fragment.find('-');
    if (dash == std::string_view::npos)
        return std::unexpected("#bytes= wants FIRST-LAST");
    auto first = parse_u64(fragment.substr(0, dash));
    if (!first)
        return std::unexpected(first.error());
    const std::string_view last_text = fragment.substr(dash + 1);
    if (last_text.empty()) {
        offset = *first;
        length = TO_END;
    } else {
        auto last = parse_u64(last_text);
        if (!last)
            return std::unexpected(last.error());
        if (*last < *first)
            return std::unexpected("#bytes= ends before it starts");
        const std::uint64_t distance = *last - *first;
        if (distance == std::numeric_limits<std::uint64_t>::max())
            return std::unexpected("#bytes= range is too large");
        offset = *first;
        length = distance + 1;
    }
    uri.resize(hash);
    return {};
}

std::expected<Resolved, ResolveError> http_object(std::string_view uri) {
    const std::size_t authority = uri.find("://") + 3;
    const std::size_t end = uri.find_first_of("/?#", authority);
    if (authority == uri.size() || end == authority)
        return std::unexpected("HTTP URL has no authority");
    Resolved result;
    result.backend = Backend::Http;
    result.target = uri;
    result.canonical_uri = uri;
    return result;
}

std::expected<Resolved, ResolveError> source_object(std::string_view uri) {
    constexpr std::string_view grammar = "source://account/product/key";
    const auto account = split_object(uri.substr(9), grammar);
    if (!account)
        return std::unexpected(account.error());
    if (const auto product = split_object(account->second, grammar); !product)
        return std::unexpected(product.error());
    if (auto checked = check_container(account->first); !checked)
        return std::unexpected(checked.error());
    Resolved result;
    result.backend = Backend::Source;
    result.container = std::string(account->first);
    result.key = std::string(account->second);
    result.canonical_uri = "/vsisource/" + result.container + "/" + result.key;
    return result;
}

std::expected<Resolved, ResolveError> hugging_face_object(std::string_view uri) {
    std::string_view rest = uri.substr(5);
    std::string kind;
    for (const std::string_view prefix : {"datasets/", "spaces/"}) {
        if (rest.starts_with(prefix)) {
            kind = std::string(prefix);
            rest.remove_prefix(prefix.size());
            break;
        }
    }
    auto owner = split_object(rest, "hf://owner/name/path");
    if (!owner)
        return std::unexpected(owner.error());
    auto repository = split_object(owner->second, "hf://owner/name/path");
    if (!repository)
        return std::unexpected(repository.error());
    std::string_view name = repository->first;
    std::string revision = "main";
    if (const std::size_t at = name.find('@'); at != std::string_view::npos) {
        // A '/' in a revision such as refs/pr/1 is written as %2F, because a
        // bare '/' starts the file path.
        auto decoded = percent_decode(name.substr(at + 1), "hf:// revision");
        if (!decoded)
            return std::unexpected(decoded.error());
        revision = std::move(*decoded);
        name = name.substr(0, at);
        if (name.empty() || revision.empty())
            return std::unexpected("hf:// has an empty repository or revision");
    }
    if (!hugging_face_name(owner->first) || !hugging_face_name(name)) {
        return std::unexpected("hf:// owner and repository names have up to 96 letters, "
                               "digits, '.', '-' and '_'");
    }
    Resolved result;
    result.backend = Backend::HuggingFace;
    result.canonical_uri = "/vsihf/" + std::string(uri.substr(5));
    result.target = "/" + kind + std::string(owner->first) + "/" + std::string(name) + "/resolve/" +
                    percent_encode(revision, false) + "/" + encode_path(repository->second);
    return result;
}

std::expected<Resolved, ResolveError> file_uri(std::string_view uri) {
    // RFC 8089: the authority names the local host, and the path is percent-encoded.
    std::string_view path = uri.substr(7);
    const auto drive = [](std::string_view text) {
        return text.size() >= 2 && ascii_alpha(text[0]) && text[1] == ':';
    };
    // file://C:/data keeps the drive letter in place of an authority.
    const std::string_view authority =
        drive(path) ? std::string_view{} : path.substr(0, path.find('/'));
    if (!authority.empty() && !ascii_iequal(authority, "localhost"))
        return std::unexpected("file:// accepts only an empty or localhost authority");
    path.remove_prefix(authority.size());
#ifdef _WIN32
    // RFC 8089 E.2: file:///C:/data names C:/data.
    if (path.starts_with('/') && drive(path.substr(1)))
        path.remove_prefix(1);
#endif
    if (path.empty())
        return std::unexpected("file:// has no path");
    auto decoded = percent_decode(path, "file:// path");
    if (!decoded)
        return std::unexpected(decoded.error());
    Resolved result;
    result.backend = Backend::File;
    result.target = std::move(*decoded);
    // Keep the encoded spelling so the canonical URI resolves to the same file.
    result.canonical_uri = "file://" + std::string(path);
    return result;
}

// A bucket and a key: s3://, gs://, az:// and abfs://.
struct CloudScheme {
    std::string_view prefix;
    std::string_view grammar;
    std::string_view vsi;
    Backend backend;
    bool azure_dfs = false;
};

constexpr std::array<CloudScheme, 4> CLOUD_SCHEMES{{
    {"s3://", "s3://bucket/key", "/vsis3/", Backend::S3},
    {"gs://", "gs://bucket/key", "/vsigs/", Backend::Gcs},
    {"az://", "az://container/blob", "/vsiaz/", Backend::Azure},
    {"abfs://", "abfs://container/blob", "/vsiadls/", Backend::Azure, true},
}};

std::expected<Resolved, ResolveError> cloud_object(std::string_view uri,
                                                   const CloudScheme& scheme) {
    const auto pieces = split_object(uri.substr(scheme.prefix.size()), scheme.grammar);
    if (!pieces)
        return std::unexpected(pieces.error());
    if (auto checked = check_container(pieces->first); !checked)
        return std::unexpected(checked.error());
    Resolved result;
    result.backend = scheme.backend;
    result.container = std::string(pieces->first);
    result.key = std::string(pieces->second);
    result.azure_dfs = scheme.azure_dfs;
    result.canonical_uri = concat(scheme.vsi, result.container, "/", result.key);
    return result;
}

std::expected<Resolved, ResolveError> object_of(std::string_view uri) {
    for (const CloudScheme& scheme : CLOUD_SCHEMES) {
        if (uri.starts_with(scheme.prefix))
            return cloud_object(uri, scheme);
    }
    if (uri.starts_with("http://") || uri.starts_with("https://"))
        return http_object(uri);
    if (uri.starts_with("source://"))
        return source_object(uri);
    if (uri.starts_with("hf://"))
        return hugging_face_object(uri);
    if (uri.starts_with("file://"))
        return file_uri(uri);
    if (uri.contains("://"))
        return std::unexpected("unknown scheme in '" + redact_url(uri) + "'");
    if (uri.empty())
        return std::unexpected("empty path");
    Resolved result;
    result.backend = Backend::File;
    result.target = uri;
    result.canonical_uri = uri;
    return result;
}

std::expected<Resolved, ResolveError> terminal(std::string uri) {
    std::uint64_t offset = 0;
    std::uint64_t length = TO_END;
    if (auto parsed = take_bytes_fragment(uri, offset, length); !parsed)
        return std::unexpected(parsed.error());
    auto result = object_of(uri);
    if (result && (offset != 0 || length != TO_END)) {
        if (auto applied = apply_window(*result, offset, length); !applied)
            return std::unexpected(applied.error());
    }
    return result;
}

} // namespace

std::string percent_encode(std::string_view text, bool keep_slash) {
    static constexpr char HEX[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(text.size());
    for (const char c : text) {
        if (ascii_alnum(c) || c == '-' || c == '_' || c == '.' || c == '~' ||
            (keep_slash && c == '/')) {
            result.push_back(c);
        } else {
            const auto byte = static_cast<unsigned char>(c);
            result.push_back('%');
            result.push_back(HEX[byte >> 4]);
            result.push_back(HEX[byte & 0x0f]);
        }
    }
    return result;
}

std::string encode_path(std::string_view path) {
    return percent_encode(path, true);
}

std::expected<void, ResolveError> apply_window(Resolved& resolved, std::uint64_t offset,
                                               std::uint64_t length) {
    // Nested subfiles are clipped to the parent window, then expressed as one
    // offset into the terminal object.
    if (resolved.window_offset > std::numeric_limits<std::uint64_t>::max() - offset)
        return std::unexpected("window offset overflows");
    const std::uint64_t start = resolved.window_offset + offset;
    std::uint64_t composed = length;
    if (resolved.window_length != TO_END) {
        if (offset > resolved.window_length)
            return std::unexpected("window starts past the end of its parent");
        composed = std::min(length, resolved.window_length - offset);
    }
    if (composed != TO_END && composed > std::numeric_limits<std::uint64_t>::max() - start)
        return std::unexpected("window end overflows");
    resolved.window_offset = start;
    resolved.window_length = composed;
    return {};
}

namespace {

constexpr std::size_t MAX_SUBFILE_DEPTH = 16;

std::expected<Resolved, ResolveError> resolve_impl(std::string_view uri, std::size_t depth) {
    if (uri.empty())
        return std::unexpected("empty URI");
    if (uri.starts_with(VSI_SUBFILE)) {
        if (depth == MAX_SUBFILE_DEPTH)
            return std::unexpected("/vsisubfile/ nesting exceeds 16 levels");
        const std::string_view rest = uri.substr(VSI_SUBFILE.size());
        const std::size_t comma = rest.find(',');
        if (comma == std::string_view::npos)
            return std::unexpected("/vsisubfile/ wants OFFSET[_LENGTH],<uri>");
        const std::string_view spec = rest.substr(0, comma);
        const std::string_view inner = rest.substr(comma + 1);
        if (inner.empty())
            return std::unexpected("/vsisubfile/ has no inner URI");

        std::uint64_t offset = 0;
        std::uint64_t length = TO_END;
        const std::size_t underscore = spec.find('_');
        auto parsed_offset = parse_u64(spec.substr(0, underscore));
        if (!parsed_offset)
            return std::unexpected(parsed_offset.error());
        offset = *parsed_offset;
        if (underscore != std::string_view::npos) {
            const std::string_view length_text = spec.substr(underscore + 1);
            if (!length_text.empty() && length_text.front() == '-') {
                if (!parse_u64(length_text.substr(1)))
                    return std::unexpected("negative subfile length is malformed");
            } else {
                auto parsed_length = parse_u64(length_text);
                if (!parsed_length)
                    return std::unexpected(parsed_length.error());
                length = *parsed_length;
            }
        }
        auto child = resolve_impl(inner, depth + 1);
        if (!child)
            return child;
        if (auto applied = apply_window(*child, offset, length); !applied)
            return std::unexpected(applied.error());
        return child;
    }

    if (uri.starts_with(VSI_CURL)) {
        const std::string_view rest = uri.substr(VSI_CURL.size());
        if (!rest.starts_with("http://") && !rest.starts_with("https://"))
            return std::unexpected("/vsicurl/ target must be an HTTP URL");
        return terminal(std::string(rest));
    }
    for (const auto& [scheme, prefix] : SCHEME_ALIASES) {
        if (!uri.starts_with(prefix))
            continue;
        const std::string_view rest = uri.substr(prefix.size());
        if (rest.empty())
            return std::unexpected(std::string(prefix) + " has no target");
        return terminal(std::string(scheme) + std::string(rest));
    }

    if (uri.starts_with("/vsi")) {
        const std::size_t end = uri.find('/', 4);
        const std::string handler(
            uri.substr(0, end == std::string_view::npos ? uri.size() : end + 1));
        return std::unexpected(
            ResolveError{ResolveErrorCode::Unsupported,
                         "unsupported virtual filesystem '" + handler +
                             "'; Karu supports /vsisubfile/, /vsicurl/, /vsis3/, /vsigs/, "
                             "/vsiaz/, /vsiadls/, /vsihf/ and /vsisource/ "
                             "(no *_streaming aliases)"});
    }
    return terminal(std::string(uri));
}

} // namespace

std::expected<Resolved, ResolveError> resolve(std::string_view uri) {
    return resolve_impl(uri, 0);
}

} // namespace karu
