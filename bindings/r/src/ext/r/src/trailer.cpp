#include "rumi/rumi.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <initializer_list>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rumi {
namespace {

// A prediction can overflow int64 before its residual brings it back in range.
__extension__ typedef __int128 wide_int;

std::uint64_t zigzag(std::int64_t x) noexcept
{
    return (static_cast<std::uint64_t>(x) << 1) ^
           static_cast<std::uint64_t>(x >> 63);
}

std::int64_t unzigzag(std::uint64_t p) noexcept
{
    return static_cast<std::int64_t>((p >> 1) ^ (~(p & 1) + 1));
}

// Canonical slope. Compute the endpoint span at wider precision because the
// difference may exceed int64 even when the rounded slope does not.
std::expected<std::int64_t, std::string>
slope_of(const std::vector<std::int64_t>& c)
{
    if (c.size() < 2) return 0;
    const auto span = static_cast<wide_int>(c.back())
                    - static_cast<wide_int>(c.front());
    const auto n    = static_cast<wide_int>(c.size() - 1);
    // Round to nearest with exact halves toward positive infinity.
    wide_int q = span / n;
    wide_int r = span - q * n;
    if (r < 0) { --q; r += n; }
    if (2 * r >= n) ++q;
    if (q > std::numeric_limits<std::int64_t>::max()
        || q < std::numeric_limits<std::int64_t>::min()) {
        return err("the slope the coordinates imply does not fit in int64");
    }
    return static_cast<std::int64_t>(q);
}

// Zigzag-encoded residuals, or an error if an int64 residual cannot represent
// the coordinate.
std::expected<std::vector<std::uint64_t>, std::string>
residuals_of(const std::vector<std::int64_t>& c, std::int64_t epoch,
             std::int64_t step)
{
    std::vector<std::uint64_t> packed(c.size());
    for (std::size_t i = 0; i < c.size(); ++i) {
        // Compute the prediction at wider precision; only the residual is
        // required to fit int64.
        const wide_int predicted = static_cast<wide_int>(epoch)
                                 + static_cast<wide_int>(i)
                                 * static_cast<wide_int>(step);
        const wide_int residual = static_cast<wide_int>(c[i]) - predicted;
        if (residual > std::numeric_limits<std::int64_t>::max()
            || residual < std::numeric_limits<std::int64_t>::min()) {
            return errf("time residual %zu does not fit in int64", i);
        }
        packed[i] = zigzag(static_cast<std::int64_t>(residual));
    }
    return packed;
}

std::uint8_t width_of(const std::vector<std::uint64_t>& packed) noexcept
{
    std::uint64_t widest = 0;
    for (std::uint64_t p : packed) widest = p > widest ? p : widest;
    return static_cast<std::uint8_t>(std::bit_width(widest));
}

// Canonical scale: use days only when every coordinate is day-aligned.
std::expected<void, std::string>
check_scale(std::uint32_t scale, const std::vector<std::int64_t>& coords)
{
    if (scale != 1 && scale != TIME_DAY) {
        return errf("time_scale is %u; rumi stores seconds (1) or whole days "
                    "(%lld)", scale, static_cast<long long>(TIME_DAY));
    }
    if (scale != 1 || coords.empty()) return {};
    for (const std::int64_t c : coords) {
        if (c % TIME_DAY != 0) return {};
    }
    return err("time_scale is seconds but every coordinate falls on a whole "
               "day, which rumi stores as days");
}

std::expected<void, std::string>
check_order(const TimeAxis& axis)
{
    const auto& c = axis.coords;
    if (axis.type == TIME_INTERVAL) {
        // Intervals must be non-empty, ordered, and non-overlapping.
        const std::size_t steps = c.size() / 2;
        for (std::size_t i = 0; i < steps; ++i) {
            if (c[2 * i] >= c[2 * i + 1]) {
                return errf("the %s time step starts at or after it ends, so "
                            "it covers nothing", ordinal(i + 1).c_str());
            }
            if (i + 1 < steps && c[2 * i + 1] > c[2 * i + 2]) {
                return errf("the %s time step ends after the %s starts; rumi "
                            "records steps that meet or leave a gap, never "
                            "steps that overlap", ordinal(i + 1).c_str(),
                            ordinal(i + 2).c_str());
            }
        }
        return {};
    }
    for (std::size_t i = 1; i < c.size(); ++i) {
        if (c[i] < c[i - 1]) {
            return errf("the %s time step goes backwards",
                        ordinal(i + 1).c_str());
        }
    }
    return {};
}

std::expected<void, std::string>
check_type(std::uint8_t type)
{
    if (type == TIME_INTERVAL || type == TIME_INSTANT) return {};
    return errf("time_type is %u; rumi records intervals (1) or instants (2)",
                type);
}

// With time_bits == 0, trailer size does not bound coordinate count. Time
// metadata has its own fixed budget; the per-frame decode limit is not an
// appropriate bound for an axis reconstructed from a tiny trailer.
std::expected<void, std::string>
check_coord_budget(std::uint64_t count)
{
    if (count <= MAX_TIME_COORD_BYTES / sizeof(std::int64_t)) return {};
    return errf("%llu time coordinates need %llu bytes, past the %llu this "
                "reader will allocate",
                static_cast<unsigned long long>(count),
                static_cast<unsigned long long>(count * sizeof(std::int64_t)),
                static_cast<unsigned long long>(MAX_TIME_COORD_BYTES));
}

// Well-formed UTF-8 as RFC 3629 defines it: no overlong forms, no surrogates,
// and nothing past U+10FFFF.
bool valid_utf8(std::string_view text) noexcept
{
    const auto* p = reinterpret_cast<const unsigned char*>(text.data());
    const std::size_t n = text.size();
    for (std::size_t i = 0; i < n;) {
        const unsigned lead = p[i];
        if (lead < 0x80) { ++i; continue; }
        // The second byte's range is what rules out overlong forms and
        // surrogates.
        std::size_t len = 0;
        unsigned lo = 0x80, hi = 0xBF;
        if      (lead >= 0xC2 && lead <= 0xDF) len = 2;
        else if (lead == 0xE0)                 { len = 3; lo = 0xA0; }
        else if (lead == 0xED)                 { len = 3; hi = 0x9F; }
        else if (lead >= 0xE1 && lead <= 0xEF) len = 3;
        else if (lead == 0xF0)                 { len = 4; lo = 0x90; }
        else if (lead >= 0xF1 && lead <= 0xF3) len = 4;
        else if (lead == 0xF4)                 { len = 4; hi = 0x8F; }
        else return false;
        if (n - i < len || p[i + 1] < lo || p[i + 1] > hi) return false;
        for (std::size_t k = 2; k < len; ++k) {
            if (p[i + k] < 0x80 || p[i + k] > 0xBF) return false;
        }
        i += len;
    }
    return true;
}

// A text must survive as a C string, and each band needs its own.
std::expected<void, std::string>
check_bands(const std::vector<std::string>& texts, std::uint16_t bands)
{
    if (texts.size() != bands) {
        return errf("a file with %u band%s needs one text per band; got %zu",
                    bands, bands == 1 ? "" : "s", texts.size());
    }
    for (std::size_t b = 0; b < texts.size(); ++b) {
        const std::string& text = texts[b];
        const std::string nth = ordinal(b + 1);
        if (text.empty()) return errf("the %s band has an empty text", nth.c_str());
        if (text.size() > MAX_BAND_TEXT_BYTES) {
            return errf("the %s band text is %zu bytes, past the %zu a trailer "
                        "stores", nth.c_str(), text.size(), MAX_BAND_TEXT_BYTES);
        }
        if (text.find('\0') != std::string::npos) {
            return errf("the %s band text contains a NUL byte", nth.c_str());
        }
        if (!valid_utf8(text)) {
            return errf("the %s band text is not valid UTF-8", nth.c_str());
        }
    }

    // Sorting indices finds a repeated text without comparing every pair.
    std::vector<std::size_t> order(texts.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const int c = texts[a].compare(texts[b]);
        return c < 0 || (c == 0 && a < b);
    });
    for (std::size_t k = 1; k < order.size(); ++k) {
        if (texts[order[k - 1]] == texts[order[k]]) {
            return errf("the %s and %s bands have the same text",
                        ordinal(order[k - 1] + 1).c_str(),
                        ordinal(order[k] + 1).c_str());
        }
    }
    return {};
}

// PROJ writes PROJJSON nested 4 to 7 levels deep. The cap bounds the open
// containers a hostile definition makes the scan keep.
constexpr std::size_t MAX_CRS_DEPTH = 32;

// What the model takes from a PROJJSON definition. A repeated member counts
// once, the last time, as in PROJ and in JSON.parse.
struct CrsFacts {
    std::string                type;
    std::string                source_type;
    std::optional<std::size_t> axes;
    std::optional<std::size_t> source_axes;
};

// A container the scan is inside: the member an object is reading, or the
// values an array holds so far.
struct Open {
    bool        object{};
    std::string key{};
    std::size_t count{};
};

bool json_space(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

std::optional<std::uint32_t> hex4(std::string_view s, std::size_t at) noexcept
{
    if (s.size() - at < 4) return std::nullopt;
    std::uint32_t v = 0;
    for (std::size_t k = at; k < at + 4; ++k) {
        const char c = s[k];
        v <<= 4;
        if      (c >= '0' && c <= '9') v |= std::uint32_t(c - '0');
        else if (c >= 'a' && c <= 'f') v |= std::uint32_t(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= std::uint32_t(c - 'A' + 10);
        else return std::nullopt;
    }
    return v;
}

void put_utf8(std::string& out, std::uint32_t cp)
{
    if (cp < 0x80) {
        out.push_back(char(cp));
    } else if (cp < 0x800) {
        out.push_back(char(0xC0 | (cp >> 6)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(char(0xE0 | (cp >> 12)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(char(0xF0 | (cp >> 18)));
        out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    }
}

std::unexpected<std::string> not_json(const char* what, std::size_t at)
{
    return errf("the CRS definition is not valid JSON: %s at byte %zu", what, at);
}

// Decodes the string whose quote is at s[at] into out and returns the byte
// after its closing quote. \u0000 and unpaired surrogates are refused, so
// every reader decodes the same text.
std::expected<std::size_t, std::string>
json_string(std::string_view s, std::size_t at, std::string& out)
{
    out.clear();
    for (std::size_t i = at + 1; i < s.size(); ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c == '"') return i + 1;
        if (c < 0x20) return not_json("a control character in a string", i);
        if (c != '\\') {
            out.push_back(char(c));
            continue;
        }
        const std::size_t escape = i++;
        if (i == s.size()) break;
        switch (s[i]) {
        case '"':  out.push_back('"');  break;
        case '\\': out.push_back('\\'); break;
        case '/':  out.push_back('/');  break;
        case 'b':  out.push_back('\b'); break;
        case 'f':  out.push_back('\f'); break;
        case 'n':  out.push_back('\n'); break;
        case 'r':  out.push_back('\r'); break;
        case 't':  out.push_back('\t'); break;
        case 'u': {
            auto cp = hex4(s, i + 1);
            if (!cp) return not_json("a bad \\u escape", escape);
            i += 4;
            if (*cp == 0) return not_json("a \\u0000 escape", escape);
            if (*cp >= 0xDC00 && *cp <= 0xDFFF) {
                return not_json("an unpaired surrogate escape", escape);
            }
            if (*cp >= 0xD800 && *cp <= 0xDBFF) {
                const bool pair = s.size() - i > 2 && s[i + 1] == '\\'
                               && s[i + 2] == 'u';
                auto low = pair ? hex4(s, i + 3) : std::nullopt;
                if (!low || *low < 0xDC00 || *low > 0xDFFF) {
                    return not_json("an unpaired surrogate escape", escape);
                }
                cp = 0x10000 + ((*cp - 0xD800) << 10) + (*low - 0xDC00);
                i += 6;
            }
            put_utf8(out, *cp);
            break;
        }
        default:
            return not_json("a bad escape", escape);
        }
    }
    return not_json("an unterminated string", at);
}

// Returns the byte after the number that starts at s[at].
std::expected<std::size_t, std::string>
json_number(std::string_view s, std::size_t at)
{
    auto digit = [&](std::size_t k) {
        return k < s.size() && s[k] >= '0' && s[k] <= '9';
    };
    std::size_t i = at;
    if (s[i] == '-') ++i;
    if (!digit(i)) return not_json("a bad number", at);
    if (s[i] == '0') ++i;
    else while (digit(i)) ++i;
    if (i < s.size() && s[i] == '.') {
        if (!digit(++i)) return not_json("a bad number", at);
        while (digit(i)) ++i;
    }
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
        if (!digit(i)) return not_json("a bad number", at);
        while (digit(i)) ++i;
    }
    return i;
}

// One pass over the text with an explicit stack, so nesting costs heap, not
// call depth. It keeps only the members the model needs.
std::expected<CrsFacts, std::string> scan_projjson(std::string_view s)
{
    CrsFacts facts;
    std::vector<Open> open;
    std::string text;
    std::size_t i = 0;

    auto skip = [&] { while (i < s.size() && json_space(s[i])) ++i; };
    // True when the open objects, outermost first, are reading these members.
    auto at = [&](std::initializer_list<std::string_view> keys) {
        if (open.size() != keys.size()) return false;
        std::size_t k = 0;
        for (const std::string_view key : keys) {
            if (!open[k].object || open[k].key != key) return false;
            ++k;
        }
        return true;
    };
    // A value replaces what an earlier member of the same name left.
    auto starts = [&] {
        if (at({"coordinate_system"})) facts.axes.reset();
        if (at({"source_crs"})) {
            facts.source_type.clear();
            facts.source_axes.reset();
        }
        if (at({"source_crs", "coordinate_system"})) facts.source_axes.reset();
    };
    auto ends = [&](bool is_string, bool is_array, std::size_t count) {
        if (at({"type"})) facts.type = is_string ? text : std::string();
        if (at({"source_crs", "type"})) {
            facts.source_type = is_string ? text : std::string();
        }
        const std::optional<std::size_t> axes =
            is_array ? std::optional(count) : std::nullopt;
        if (at({"coordinate_system", "axis"})) facts.axes = axes;
        if (at({"source_crs", "coordinate_system", "axis"})) {
            facts.source_axes = axes;
        }
        if (!open.empty() && !open.back().object) ++open.back().count;
    };
    // Reads a member name and its colon, leaving i at the value.
    auto member = [&]() -> std::expected<void, std::string> {
        skip();
        if (i == s.size() || s[i] != '"') return not_json("a member name expected", i);
        auto end = json_string(s, i, open.back().key);
        if (!end) return std::unexpected(std::move(end.error()));
        i = *end;
        skip();
        if (i == s.size() || s[i] != ':') return not_json("':' expected", i);
        ++i;
        return {};
    };
    auto close = [&] {
        const Open done = std::move(open.back());
        open.pop_back();
        ends(false, !done.object, done.count);
    };

    bool want_value = true;
    for (;;) {
        skip();
        if (want_value) {
            if (i == s.size()) return not_json("a value expected", i);
            starts();
            const char c = s[i];
            if (c == '{' || c == '[') {
                if (open.size() == MAX_CRS_DEPTH) {
                    return errf("the CRS definition nests deeper than %zu "
                                "levels", MAX_CRS_DEPTH);
                }
                open.push_back({c == '{', {}, 0});
                ++i;
                skip();
                if (i < s.size() && s[i] == (c == '{' ? '}' : ']')) {
                    ++i;
                    close();
                    want_value = false;
                } else if (c == '{') {
                    if (auto ok = member(); !ok) return std::unexpected(ok.error());
                }
                continue;
            }
            std::expected<std::size_t, std::string> end;
            if (c == '"') {
                end = json_string(s, i, text);
            } else if (c == '-' || (c >= '0' && c <= '9')) {
                end = json_number(s, i);
            } else if (s.substr(i, 4) == "true" || s.substr(i, 4) == "null") {
                end = i + 4;
            } else if (s.substr(i, 5) == "false") {
                end = i + 5;
            } else {
                return not_json("a value expected", i);
            }
            if (!end) return std::unexpected(std::move(end.error()));
            i = *end;
            ends(c == '"', false, 0);
            want_value = false;
            continue;
        }
        if (open.empty()) {
            if (i != s.size()) return not_json("text after the object", i);
            return facts;
        }
        if (i == s.size()) return not_json("the text ends inside a container", i);
        if (s[i] == ',') {
            ++i;
            if (open.back().object) {
                if (auto ok = member(); !ok) return std::unexpected(ok.error());
            }
            want_value = true;
        } else if (s[i] == (open.back().object ? '}' : ']')) {
            ++i;
            close();
        } else {
            return not_json("',' or a closing bracket expected", i);
        }
    }
}

// A type name goes into an error message only when it is a short identifier,
// so a hostile definition cannot write into the message.
bool plain_name(std::string_view name) noexcept
{
    return name.size() <= 40
        && std::all_of(name.begin(), name.end(), [](char c) {
               return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                   || (c >= '0' && c <= '9');
           });
}

}  // namespace

std::expected<std::uint16_t, std::string>
crs_definition_model(std::string_view text)
{
    if (text.empty()) return err("the CRS definition is empty");
    if (text.size() > MAX_CRS_TEXT_BYTES) {
        return errf("the CRS definition is %zu bytes, past the %zu a trailer "
                    "stores", text.size(), MAX_CRS_TEXT_BYTES);
    }
    if (text.find('\0') != std::string_view::npos) {
        return err("the CRS definition contains a NUL byte");
    }
    if (!valid_utf8(text)) return err("the CRS definition is not valid UTF-8");
    // WKT, PROJ strings and authority codes stop here with a clear message.
    if (text.front() != '{' || text.back() != '}') {
        return err("the CRS definition is not a PROJJSON object: it must start "
                   "with '{' and end with '}'");
    }
    auto facts = scan_projjson(text);
    if (!facts) return std::unexpected(std::move(facts.error()));

    // A BoundCRS adds a transformation to WGS 84; its source CRS is the one
    // the coordinates are in.
    const bool bound = facts->type == "BoundCRS";
    const std::string_view type = bound ? facts->source_type : facts->type;
    const std::optional<std::size_t> axes = bound ? facts->source_axes
                                                  : facts->axes;
    const char* what = bound ? "the source of the BoundCRS" : "the CRS definition";
    if (type.empty()) return errf("%s has no type", what);
    std::uint16_t model = MODEL_UNDEFINED;
    if (type == "GeographicCRS" || type == "DerivedGeographicCRS") {
        model = MODEL_GEOGRAPHIC;
    } else if (type == "ProjectedCRS" || type == "DerivedProjectedCRS") {
        model = MODEL_PROJECTED;
    } else if (plain_name(type)) {
        return errf("%s is of type %.*s; rumi stores a 2-D geographic or "
                    "projected CRS", what, int(type.size()), type.data());
    } else {
        return errf("%s has a type rumi does not store", what);
    }
    if (!axes) return errf("%s has no coordinate_system axis list", what);
    if (*axes != 2) {
        return errf("%s has %zu axes; rumi stores a 2-D geographic or "
                    "projected CRS", what, *axes);
    }
    return model;
}

std::expected<TimeAxis, std::string>
axis_from_seconds(std::uint8_t type, std::span<const std::int64_t> seconds)
{
    if (auto ok = check_type(type); !ok) return std::unexpected(ok.error());
    if (auto ok = check_coord_budget(seconds.size()); !ok) {
        return std::unexpected(ok.error());
    }
    // Every binding's date type holds 0001-01-01 to 9999-12-31 UTC, so the writer
    // keeps to it and each reader can return what any binding wrote.
    constexpr std::int64_t first_second = -62135596800;
    constexpr std::int64_t last_second = 253402300799;
    for (std::size_t i = 0; i < seconds.size(); ++i) {
        if (seconds[i] < first_second || seconds[i] > last_second) {
            const std::size_t step = type == TIME_INTERVAL ? i / 2 : i;
            return errf("the %s time step falls outside the years 1 to 9999",
                        ordinal(step + 1).c_str());
        }
    }
    TimeAxis axis;
    axis.type  = type;
    axis.scale = TIME_DAY;
    for (const std::int64_t s : seconds) {
        if (s % TIME_DAY != 0) { axis.scale = 1; break; }
    }
    axis.coords.reserve(seconds.size());
    for (const std::int64_t s : seconds) {
        axis.coords.push_back(s / static_cast<std::int64_t>(axis.scale));
    }
    return axis;
}

std::expected<std::vector<std::byte>, std::string>
encode_trailer(const Trailer& trailer, std::uint16_t bands,
               std::uint32_t time_count)
{
    if (auto ok = check_bands(trailer.bands, bands); !ok) {
        return std::unexpected(ok.error());
    }
    const bool has_crs = !trailer.crs.empty();
    if (has_crs) {
        if (auto ok = crs_definition_model(trailer.crs); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
    }

    const TimeAxis& axis = trailer.time;
    if (auto ok = check_type(axis.type); !ok) return std::unexpected(ok.error());
    if (time_count == 0) return err("time_count must be at least 1");
    if (auto ok = check_scale(axis.scale, axis.coords); !ok) {
        return std::unexpected(ok.error());
    }

    const std::uint64_t want = time_coord_count(axis.type, time_count);
    if (axis.coords.size() != want) {
        return errf("a %s axis over %u time steps needs %llu coordinates, got %zu",
                    axis.type == TIME_INTERVAL ? "interval" : "instant",
                    time_count, static_cast<unsigned long long>(want),
                    axis.coords.size());
    }
    if (auto ok = check_coord_budget(want); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = check_order(axis); !ok) return std::unexpected(ok.error());

    TimeFields tf{};
    tf.time_type  = axis.type;
    tf.time_scale = axis.scale;
    tf.time_epoch = axis.coords.front();
    auto slope = slope_of(axis.coords);
    if (!slope) return std::unexpected(slope.error());
    tf.time_step = *slope;
    auto packed = residuals_of(axis.coords, tf.time_epoch, tf.time_step);
    if (!packed) return std::unexpected(packed.error());
    tf.time_bits = width_of(*packed);

    // A writer must not produce a trailer its own reader refuses.
    const std::size_t bits = tf.time_bits;
    std::size_t size = sizeof(TrailerHead) + sizeof(TimeFields)
                     + (packed->size() * bits + 7) / 8;
    for (const std::string& text : trailer.bands) size += 2 + text.size();
    if (has_crs) size += 2 + trailer.crs.size();
    if (size > MAX_TRAILER_BYTES) {
        return errf("the trailer would be %zu bytes, past the %zu a reader "
                    "accepts", size, MAX_TRAILER_BYTES);
    }

    std::vector<std::byte> out(size, std::byte{0});
    // Version 1 whenever it suffices, so readers of version 1 keep reading
    // every file whose CRS has an EPSG code.
    const TrailerHead head{TRAILER_MAGIC,
                           has_crs ? TRAILER_VERSION_CRS : TRAILER_VERSION};
    std::memcpy(out.data(), &head, sizeof head);
    std::size_t at = sizeof head;
    for (const std::string& text : trailer.bands) {
        const auto n = static_cast<std::uint16_t>(text.size());
        std::memcpy(out.data() + at, &n, sizeof n);
        std::memcpy(out.data() + at + sizeof n, text.data(), text.size());
        at += sizeof n + text.size();
    }
    std::memcpy(out.data() + at, &tf, sizeof tf);
    at += sizeof tf;

    for (std::size_t i = 0; i < packed->size() && bits; ++i) {
        const std::size_t first = i * bits;
        for (std::size_t b = 0; b < bits; ++b) {
            if (((*packed)[i] >> b) & 1u) {
                out[at + (first + b) / 8] |=
                    std::byte(1u << ((first + b) % 8));
            }
        }
    }
    at += (packed->size() * bits + 7) / 8;

    if (has_crs) {
        const auto n = static_cast<std::uint16_t>(trailer.crs.size());
        std::memcpy(out.data() + at, &n, sizeof n);
        std::memcpy(out.data() + at + sizeof n, trailer.crs.data(),
                    trailer.crs.size());
    }
    return out;
}

std::expected<Trailer, std::string>
decode_trailer(std::span<const std::byte> bytes, std::uint16_t bands,
               std::uint32_t time_count)
{
    TrailerHead head{};
    if (bytes.size() < sizeof head) {
        return errf("a trailer starts with %zu bytes of magic and version, "
                    "got %zu", sizeof head, bytes.size());
    }
    std::memcpy(&head, bytes.data(), sizeof head);
    if (head.magic != TRAILER_MAGIC) return err("no trailer here");
    if (head.version != TRAILER_VERSION && head.version != TRAILER_VERSION_CRS) {
        return errf("trailer version %u, this reader implements %u and %u",
                    head.version, TRAILER_VERSION, TRAILER_VERSION_CRS);
    }
    if (time_count == 0) return err("time_count must be at least 1");

    Trailer out;
    std::size_t at = sizeof head;
    for (std::size_t b = 0; b < bands; ++b) {
        std::uint16_t n = 0;
        if (bytes.size() - at < sizeof n) {
            return errf("the trailer ends before the length of the %s band",
                        ordinal(b + 1).c_str());
        }
        std::memcpy(&n, bytes.data() + at, sizeof n);
        at += sizeof n;
        if (bytes.size() - at < n) {
            return errf("the %s band text runs past the end of the trailer",
                        ordinal(b + 1).c_str());
        }
        out.bands.emplace_back(
            reinterpret_cast<const char*>(bytes.data() + at), n);
        at += n;
    }
    if (auto ok = check_bands(out.bands, bands); !ok) {
        return std::unexpected(ok.error());
    }

    TimeFields tf{};
    if (bytes.size() - at < sizeof tf) {
        return err("the trailer ends before its time fields");
    }
    std::memcpy(&tf, bytes.data() + at, sizeof tf);
    at += sizeof tf;

    if (auto ok = check_type(tf.time_type); !ok) {
        return std::unexpected(ok.error());
    }
    if (tf.time_bits > 64)  return errf("time_bits is %u, past 64", tf.time_bits);

    const std::uint64_t count = time_coord_count(tf.time_type, time_count);
    if (auto ok = check_coord_budget(count); !ok) {
        return std::unexpected(ok.error());
    }
    const std::size_t bits = tf.time_bits;
    const std::size_t need = (count * bits + 7) / 8;
    const std::size_t have = bytes.size() - at;
    if (have < need) {
        return errf("the time residuals need %zu bytes, the trailer has %zu",
                    need, have);
    }
    const std::byte* packed = bytes.data() + at;
    at += need;

    const char* last = "time residuals";
    if (head.version == TRAILER_VERSION_CRS) {
        std::uint16_t n = 0;
        if (bytes.size() - at < sizeof n) {
            return err("the trailer ends before the length of its CRS definition");
        }
        std::memcpy(&n, bytes.data() + at, sizeof n);
        at += sizeof n;
        if (bytes.size() - at < n) {
            return err("the CRS definition runs past the end of the trailer");
        }
        out.crs.assign(reinterpret_cast<const char*>(bytes.data() + at), n);
        at += n;
        if (auto ok = crs_definition_model(out.crs); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        last = "CRS definition";
    }
    if (bytes.size() > at) {
        const std::size_t extra = bytes.size() - at;
        return errf("the trailer has %zu extra byte%s after the %s; a file ends "
                    "with its trailer", extra, extra == 1 ? "" : "s", last);
    }

    TimeAxis axis;
    axis.type  = tf.time_type;
    axis.scale = tf.time_scale;
    axis.coords.resize(static_cast<std::size_t>(count));

    for (std::size_t i = 0; i < axis.coords.size(); ++i) {
        std::uint64_t value = 0;
        for (std::size_t b = 0; b < bits; ++b) {
            const std::size_t bit = i * bits + b;
            if ((packed[bit / 8] & std::byte(1u << (bit % 8))) != std::byte{0}) {
                value |= std::uint64_t{1} << b;
            }
        }
        const std::int64_t residual = unzigzag(value);
        const wide_int coord = static_cast<wide_int>(tf.time_epoch)
                             + static_cast<wide_int>(i)
                             * static_cast<wide_int>(tf.time_step)
                             + static_cast<wide_int>(residual);
        if (coord > std::numeric_limits<std::int64_t>::max()
            || coord < std::numeric_limits<std::int64_t>::min()) {
            return errf("time coordinate %zu does not fit in int64", i);
        }
        axis.coords[i] = static_cast<std::int64_t>(coord);
    }

    // Bits after the final residual must be zero for canonical packing.
    const std::size_t used  = axis.coords.size() * bits;
    const std::size_t spare = (8 - used % 8) % 8;
    if (spare) {
        const auto last = static_cast<std::uint8_t>(packed[need - 1]);
        if (last >> (8 - spare)) {
            return err("the unused bits of the last residual byte are not zero");
        }
    }

    // Recompute the prediction and width to verify canonical encoding.
    if (axis.coords.front() != tf.time_epoch) {
        return err("time_epoch is not the first coordinate");
    }
    auto slope = slope_of(axis.coords);
    if (!slope) return std::unexpected(slope.error());
    if (*slope != tf.time_step) {
        return err("time_step is not the slope the coordinates imply");
    }
    auto again = residuals_of(axis.coords, tf.time_epoch, tf.time_step);
    if (!again) return std::unexpected(again.error());
    if (width_of(*again) != tf.time_bits) {
        return err("time_bits is not the width the residuals need");
    }
    if (auto ok = check_scale(tf.time_scale, axis.coords); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = check_order(axis); !ok) return std::unexpected(ok.error());

    out.time = std::move(axis);
    return out;
}

}  // namespace rumi
