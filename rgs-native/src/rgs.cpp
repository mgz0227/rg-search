// rgs.cpp - Native A/B/C field searcher
// C++20 single-binary rewrite of rg-search for authorized local data review.
// No Python, no SQLite, no ripgrep subprocess in the default fast path.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <mutex>
#include <map>
#include <stdexcept>
#include <optional>
#include <queue>
#include <regex>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")
#else
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

#include "checkpoint_dir.h"

#ifndef RGS_VERSION
#define RGS_VERSION "dev"
#endif
static constexpr const char* APP_VERSION = RGS_VERSION;

enum class Mode { Menu, Scan, Dedupe, Split, Gui, Help, Version, SelfTest };

struct Args {
    Mode mode = Mode::Scan;
    bool interactive = false;
    bool resume = false;
    std::vector<std::string> paths;
    std::vector<std::string> keywords;
    std::vector<std::string> keyword_files;
    std::string field = "B";          // ANY, A, B, C
    std::string format;               // csv, txt, jsonl, or infer from output
    std::string columns = "abc";      // scan selects a subset of ABC, or full metadata
    std::string parse_mode = "urlpath"; // simple, url, urlpath
    std::string output;
    std::string output_dir;
    std::string split_prefix;
    std::string split_size = "1G";
    bool split_directory = false;
    bool split_recursive = true;
    std::string summary = "";
    bool regex = false;
    bool ignore_case = false;
    bool dedupe = true;
    bool keep_matches = false;
    bool quiet = false;
    bool debug = false;
    bool no_summary = true;
    bool list_only = false;
    size_t limit = 0;
    size_t progress_every = 1000000;
    size_t max_filesize = 0;
    size_t dedupe_chunk_bytes = 512ULL * 1024ULL * 1024ULL;
    size_t merge_fan_in = 256;
    std::string temp_dir = "";
    unsigned threads = 0;
    std::vector<std::string> include_globs;
    std::vector<std::string> exclude_globs;
};

struct Stats {
    std::atomic<uint64_t> files_seen{0};
    std::atomic<uint64_t> files_scanned{0};
    std::atomic<uint64_t> bytes_scanned{0};
    std::atomic<uint64_t> lines_read{0};
    std::atomic<uint64_t> candidate_lines{0};
    std::atomic<uint64_t> parsed_triples{0};
    std::atomic<uint64_t> field_hits{0};
    std::atomic<uint64_t> written{0};
    std::atomic<uint64_t> duplicates{0};
    std::atomic<uint64_t> errors{0};
    uint64_t parts = 0, oversized_lines = 0, output_bytes = 0;
};

struct TripleView {
    std::string_view a;
    std::string_view b;
    std::string_view c;
};

static std::string now_iso() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::ostringstream os;
    os << std::put_time(&tm, "%Y-%m-%dT%H:%M:%S");
    return os.str();
}

static std::string lower_ascii(std::string s) {
    for (char& ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (c >= 'A' && c <= 'Z') ch = static_cast<char>(c + 32);
    }
    return s;
}

static char lower_ascii_char(char ch) {
    unsigned char c = static_cast<unsigned char>(ch);
    if (c >= 'A' && c <= 'Z') return static_cast<char>(c + 32);
    return ch;
}

static std::string trim_copy(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return std::string(sv);
}

static std::string_view trim_view(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return sv;
}

static bool starts_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.substr(0, p.size()) == p;
}

static bool contains_icase_ascii(std::string_view hay, std::string_view needle_lower) {
    if (needle_lower.empty()) return true;
    if (needle_lower.size() > hay.size()) return false;
    const size_t n = needle_lower.size();
    const char first = needle_lower[0];
    for (size_t i = 0; i + n <= hay.size(); ++i) {
        if (lower_ascii_char(hay[i]) != first) continue;
        size_t j = 1;
        for (; j < n; ++j) {
            if (lower_ascii_char(hay[i + j]) != needle_lower[j]) break;
        }
        if (j == n) return true;
    }
    return false;
}

static bool contains_any_fixed(std::string_view hay, const std::vector<std::string>& needles, bool ignore_case) {
    if (needles.empty()) return true;
    if (!ignore_case) {
        for (const auto& n : needles) {
            if (!n.empty() && hay.find(n) != std::string_view::npos) return true;
        }
        return false;
    }
    for (const auto& n : needles) {
        if (!n.empty() && contains_icase_ascii(hay, n)) return true;
    }
    return false;
}

static bool wildcard_match_impl(std::string_view pat, std::string_view str, bool ignore_case) {
    size_t p = 0, s = 0, star = std::string_view::npos, match = 0;
    auto eq = [ignore_case](char a, char b) {
        return ignore_case ? lower_ascii_char(a) == lower_ascii_char(b) : a == b;
    };
    while (s < str.size()) {
        if (p < pat.size() && (pat[p] == '?' || eq(pat[p], str[s]))) {
            ++p; ++s;
        } else if (p < pat.size() && pat[p] == '*') {
            star = p++;
            match = s;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            s = ++match;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

static std::string path_generic_utf8(const fs::path& path) {
    const auto text = path.generic_u8string();
    return {text.begin(), text.end()};
}

static bool wildcard_match_any(const std::vector<std::string>& patterns, const fs::path& p) {
    if (patterns.empty()) return true;
    std::string full = path_generic_utf8(p);
    std::string name = path_generic_utf8(p.filename());
    for (const auto& pat : patterns) {
        if (wildcard_match_impl(pat, full, false) || wildcard_match_impl(pat, name, false)) return true;
    }
    return false;
}

static bool wildcard_excluded(const std::vector<std::string>& patterns, const fs::path& p) {
    if (patterns.empty()) return false;
    std::string full = path_generic_utf8(p);
    std::string name = path_generic_utf8(p.filename());
    for (const auto& pat : patterns) {
        if (wildcard_match_impl(pat, full, false) || wildcard_match_impl(pat, name, false)) return true;
        // A bare directory/file name exclude also works by substring on normalized path.
        if (pat.find('*') == std::string::npos && pat.find('?') == std::string::npos) {
            if (full.find(pat) != std::string::npos) return true;
        }
    }
    return false;
}

static std::vector<std::string> split_list(const std::string& text, char delim) {
    std::vector<std::string> out;
    std::string item;
    std::istringstream is(text);
    while (std::getline(is, item, delim)) {
        item = trim_copy(item);
        if (!item.empty()) out.push_back(item);
    }
    return out;
}

static std::vector<std::string> load_keywords_from_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("无法打开关键词文件: " + path_generic_utf8(path));
    std::vector<std::string> out;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        line = trim_copy(line);
        if (!line.empty() && line[0] != '#') out.push_back(line);
    }
    return out;
}

static size_t parse_size(std::string_view input, size_t default_unit = 1) {
    const auto text = trim_view(input);
    const auto invalid = [&] { return std::invalid_argument("无效大小，请填写字节数或 512M、1.5G 等大小: " + std::string(input)); };
    const auto n = text.find_first_not_of("0123456789.");
    const auto number = text.substr(0, n);
    if (number.empty()) throw invalid();
    const auto suffix = lower_ascii(trim_copy(text.substr(number.size())));
    size_t unit = default_unit;
    if (suffix == "b") unit = 1;
    else if (!suffix.empty()) {
        const auto power = std::string_view("kmgt").find(suffix.front());
        if (power == std::string_view::npos || (suffix.size() > 1 && suffix.substr(1) != "b" && suffix.substr(1) != "ib"))
            throw invalid();
        unit = 1ULL << (10 * (power + 1));
    }
    double value = 0;
    const auto end = number.data() + number.size();
    const auto parsed = std::from_chars(number.data(), end, value, std::chars_format::fixed);
    const double bytes = value * unit;
    if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(bytes) ||
        bytes >= std::ldexp(1.0, std::numeric_limits<size_t>::digits) || (value > 0 && bytes < 1)) throw invalid();
    return static_cast<size_t>(bytes);
}

static std::string json_escape(std::string_view v) {
    std::string out;
    out.reserve(v.size() + 8);
    for (unsigned char c : v) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

static bool is_utf8_bom_at(std::string_view v, size_t i) {
    return i + 3 <= v.size()
        && static_cast<unsigned char>(v[i]) == 0xEF
        && static_cast<unsigned char>(v[i + 1]) == 0xBB
        && static_cast<unsigned char>(v[i + 2]) == 0xBF;
}

static bool is_zero_width_utf8_at(std::string_view v, size_t i) {
    if (i + 3 > v.size()) return false;
    const unsigned char a = static_cast<unsigned char>(v[i]);
    const unsigned char b = static_cast<unsigned char>(v[i + 1]);
    const unsigned char c = static_cast<unsigned char>(v[i + 2]);
    return a == 0xE2 && b == 0x80 && c >= 0x8B && c <= 0x8F;
}

static std::string normalize_field_for_output(std::string_view v) {
    // Use the same canonical form for output and A/B/C de-duplication. This
    // removes BOM/zero-width bytes and normalizes control whitespace that can
    // make two rows look identical but compare different internally.
    v = trim_view(v);
    if (std::all_of(v.begin(), v.end(), [](unsigned char c) { return c >= 0x20 && c <= 0x7E; })) {
        return std::string(v);
    }
    std::string out;
    out.reserve(v.size());
    bool last_was_space = false;
    for (size_t i = 0; i < v.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(v[i]);
        if (is_utf8_bom_at(v, i)) { i += 2; continue; }
        if (is_zero_width_utf8_at(v, i)) { i += 2; continue; }
        if (i + 2 <= v.size() && c == 0xC2 && static_cast<unsigned char>(v[i + 1]) == 0xA0) {
            if (!last_was_space) out.push_back(' ');
            last_was_space = true;
            ++i;
            continue;
        }
        if (c < 0x20 || c == 0x7F) {
            if (c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f') {
                if (!last_was_space) out.push_back(' ');
                last_was_space = true;
            }
            continue;
        }
        out.push_back(static_cast<char>(c));
        last_was_space = (c == ' ');
    }
    return trim_copy(out);
}

struct OwnedTriple {
    std::string a;
    std::string b;
    std::string c;
    TripleView view() const { return TripleView{std::string_view(a), std::string_view(b), std::string_view(c)}; }
};

static OwnedTriple normalize_triple_for_output(const TripleView& t) {
    return OwnedTriple{
        normalize_field_for_output(t.a),
        normalize_field_for_output(t.b),
        normalize_field_for_output(t.c),
    };
}

static std::string normalized_path_key(const fs::path& p) {
    std::error_code ec;
    fs::path abs = fs::absolute(p, ec);
    if (ec) abs = p;
    fs::path norm = abs.lexically_normal();
    std::string key = norm.generic_string();
#ifdef _WIN32
    key = lower_ascii(key);
#endif
    return key;
}

static bool same_path_key(const fs::path& a, const fs::path& b) {
    if (a.empty() || b.empty()) return false;
    return normalized_path_key(a) == normalized_path_key(b);
}

static uint64_t current_process_id_number() {
#ifdef _WIN32
    return static_cast<uint64_t>(GetCurrentProcessId());
#else
    return static_cast<uint64_t>(getpid());
#endif
}

static fs::path make_temp_output_path(const fs::path& output) {
    fs::path parent = output.parent_path();
    std::string name = output.filename().generic_string();
    if (name.empty()) name = "rgs_output";
    auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    std::ostringstream os;
    os << name << ".tmp." << current_process_id_number() << "." << tick;
    return parent.empty() ? fs::path(os.str()) : (parent / os.str());
}

static bool is_checkpoint_dir(const fs::path& p) {
    if (p.filename().string().starts_with(".rgs-split.tmp.")) {
        static const std::regex staging(R"(\.rgs-split\.tmp\.\d+\.-?\d+)");
        return std::regex_match(p.filename().string(), staging);
    }
    if (p.extension() != ".rgs-resume") return false;
    std::error_code ec;
    return fs::exists(p / ".rgs-owner", ec) || fs::exists(p / ".rgs-owner-keep", ec);
}

static bool skip_input_subdirectory(const fs::path& path) {
#ifdef _WIN32
    // MinGW can report an NTFS junction as a regular directory. Avoid cycles
    // and traversal outside the selected tree, but keep cloud-backed folders.
    const auto attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        WIN32_FIND_DATAW data{};
        const auto handle = FindFirstFileW(path.c_str(), &data);
        if (handle == INVALID_HANDLE_VALUE)
            throw fs::filesystem_error("Cannot inspect directory", path,
                                       std::error_code(GetLastError(), std::system_category()));
        FindClose(handle);
        if (IsReparseTagNameSurrogate(data.dwReserved0)) return true;
    }
#endif
    return is_checkpoint_dir(path);
}

static std::string path_utf8(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

static std::string native_path(std::string_view text) {
#ifdef _WIN32
    fs::path path(std::u8string(text.begin(), text.end()));
    const auto native = path.string();
    if (fs::path(native) != path) throw std::runtime_error("当前 Windows 代码页不能完整表示此路径。");
    return native;
#else
    return std::string(text);
#endif
}

static std::string wizard_path(std::string_view text) {
    if (text.size() >= 2 && text.front() == '"' && text.back() == '"')
        text = text.substr(1, text.size() - 2);
    return native_path(text);
}

static std::string display_path(const fs::path& path) {
    if (path.empty()) return "-";
    std::error_code ec;
    const auto absolute = fs::absolute(path, ec);
    return path_utf8(ec ? path : absolute.lexically_normal());
}

// Windows can embed a system-code-page message between UTF-8 text and file paths.
static std::string diagnostic_utf8(std::string text) {
#ifdef _WIN32
    if (!text.empty() && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.c_str(), -1, nullptr, 0)) {
        const int size = MultiByteToWideChar(CP_ACP, 0, text.c_str(), -1, nullptr, 0);
        std::wstring wide(size, L'\0');
        if (size && MultiByteToWideChar(CP_ACP, 0, text.c_str(), -1, wide.data(), size)) {
            wide.pop_back();
            return path_utf8(fs::path(wide));
        }
    }
#endif
    return text;
}

static std::string exception_text(const std::exception& error) {
#ifdef _WIN32
    if (auto file = dynamic_cast<const fs::filesystem_error*>(&error)) {
        std::string message = file->what();
        const auto reason = file->code().message();
        const auto at = message.find(reason);
        if (!reason.empty() && at != std::string::npos) {
            message.resize(at);
            message += diagnostic_utf8(reason);
            if (!file->path1().empty()) message += " [" + path_utf8(file->path1()) + "]";
            if (!file->path2().empty()) message += " [" + path_utf8(file->path2()) + "]";
            return message;
        }
    }
#endif
    return diagnostic_utf8(error.what());
}

static fs::path executable_directory(std::error_code& ec) {
#ifdef _WIN32
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (!length) {
            ec.assign(GetLastError(), std::system_category());
            return {};
        }
        if (length < path.size()) {
            path.resize(length);
            return fs::path(path).parent_path();
        }
        path.resize(path.size() * 2);
    }
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> path(size);
    if (!size || _NSGetExecutablePath(path.data(), &size) != 0) {
        ec = std::make_error_code(std::errc::filename_too_long);
        return {};
    }
    return fs::canonical(path.data(), ec).parent_path();
#else
    return fs::read_symlink("/proc/self/exe", ec).parent_path();
#endif
}

static bool is_task_log(const fs::path& p) {
    if (p.extension() != ".log") return false;
    const auto name = path_utf8(p.filename());
    if (name == "rgs-summary.log") {
        std::ifstream input(p, std::ios::binary);
        char header[11];
        return input.read(header, sizeof(header)) && std::string_view(header, sizeof(header)) == "rgs-native ";
    }
    if (!name.starts_with("dedupe-") && !name.starts_with("scan-") && !name.starts_with("split-")) return false;
    static const std::regex generated(R"((dedupe|scan|split)-\d{4}-\d{2}-\d{2}T\d{2}-\d{2}-\d{2}-\d+--?\d+\.log)");
    if (!std::regex_match(name, generated)) return false;

    // Match a run log even after it has been moved. A similarly named data file is still input.
    constexpr std::string_view marker = " START 开始 pid=";
    std::array<char, 19 + marker.size()> prefix{};
    std::ifstream input(p, std::ios::binary);
    if (!input.read(prefix.data(), prefix.size()))
        return input.eof() && input.gcount() == 0; // A concurrent run may still be writing START.
    return std::string_view(prefix.data() + 19, marker.size()) == marker;
}

static bool looks_like_output_temp_file(const fs::path& candidate, const fs::path& output) {
    std::string cname = candidate.filename().generic_string();
    std::string oname = output.filename().generic_string();
    if (oname.empty()) return false;
    std::string prefix = oname + ".tmp.";
#ifdef _WIN32
    cname = lower_ascii(cname);
    prefix = lower_ascii(prefix);
#endif
    return starts_with(cname, prefix);
}

static std::string regex_safe_copy(std::string_view v) {
    // Keep regex mode stable on files that contain embedded NUL/control bytes.
    // Fixed-string mode still scans the original bytes directly for maximum speed.
    std::string out;
    out.reserve(v.size());
    for (unsigned char c : v) {
        if ((c < 0x20 && c != '\t') || c == 0x7f) out.push_back(' ');
        else out.push_back(static_cast<char>(c));
    }
    return out;
}

static void append_u64_le(std::string& out, uint64_t value) {
    // Binary length prefixes make the A/B/C de-duplication key unambiguous and fast.
    // std::string may safely contain NUL/control bytes, and unordered_set compares bytes exactly.
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<char>((value >> (i * 8)) & 0xffu));
    }
}

static std::string make_abc_dedupe_key(const TripleView& t) {
    // Exact A -> B -> C key.  This avoids delimiter-collision bugs when fields contain
    // extra ':', control characters, URLs, or the old key separator byte.
    std::string key;
    key.reserve(t.a.size() + t.b.size() + t.c.size() + 24);
    append_u64_le(key, static_cast<uint64_t>(t.a.size()));
    key.append(t.a.data(), t.a.size());
    append_u64_le(key, static_cast<uint64_t>(t.b.size()));
    key.append(t.b.data(), t.b.size());
    append_u64_le(key, static_cast<uint64_t>(t.c.size()));
    key.append(t.c.data(), t.c.size());
    return key;
}

class DedupeStore {
public:
    bool insert(std::string&& key) {
        const size_t h = std::hash<std::string_view>{}(std::string_view(key.data(), key.size()));
        Shard& shard = shards_[h & (SHARD_COUNT - 1)];
        std::lock_guard<std::mutex> lock(shard.mutex);
        return shard.keys.emplace(std::move(key)).second;
    }
private:
    static constexpr size_t SHARD_COUNT = 256;
    struct Shard {
        std::mutex mutex;
        std::unordered_set<std::string> keys;
    };
    static_assert((SHARD_COUNT & (SHARD_COUNT - 1)) == 0, "SHARD_COUNT must be power of two");
    std::array<Shard, SHARD_COUNT> shards_{};
};

static std::optional<TripleView> fields_at(std::string_view line, size_t i, size_t j) {
    if (i == std::string_view::npos || i == 0) return std::nullopt;
    if (j == std::string_view::npos || j <= i + 1) return std::nullopt;
    auto a = trim_view(line.substr(0, i));
    auto b = trim_view(line.substr(i + 1, j - i - 1));
    auto c = trim_view(line.substr(j + 1));
    if (a.empty() || b.empty()) return std::nullopt;
    return TripleView{a, b, c};
}

static std::optional<TripleView> parse_simple(std::string_view line) {
    line = trim_view(line);
    const auto first = line.find(':');
    if (first == line.npos) return std::nullopt;
    return fields_at(line, first, line.find(':', first + 1));
}

// Retain the old URL heuristics only for partially sorted pre-v2 checkpoints.
static std::optional<TripleView> parse_url(std::string_view line) {
    line = trim_view(line);
    if (line.empty()) return std::nullopt;
    size_t scheme = line.find("://");
    if (scheme == std::string_view::npos || scheme == 0) return parse_simple(line);
    size_t scan_start = scheme + 3;
    size_t pathish = std::string_view::npos;
    for (char marker : {'/', '?', '#'}) {
        size_t pos = line.find(marker, scan_start);
        if (pos != std::string_view::npos && (pathish == std::string_view::npos || pos < pathish)) pathish = pos;
    }
    if (pathish != std::string_view::npos) {
        size_t sep = line.find(':', pathish);
        if (sep != std::string_view::npos) {
            size_t next = line.find(':', sep + 1);
            if (next != std::string_view::npos && next > sep + 1) {
                auto a = trim_view(line.substr(0, sep));
                auto b = trim_view(line.substr(sep + 1, next - sep - 1));
                auto c = trim_view(line.substr(next + 1));
                if (!a.empty() && !b.empty()) return TripleView{a, b, c};
            }
        }
    }
    size_t sep = line.find(':', scan_start);
    if (sep == std::string_view::npos) return parse_simple(line);
    size_t next = line.find(':', sep + 1);
    if (next != std::string_view::npos && next > sep + 1) {
        bool port = true;
        for (size_t k = sep + 1; k < next; ++k) {
            if (!std::isdigit(static_cast<unsigned char>(line[k]))) { port = false; break; }
        }
        if (port) {
            sep = next;
            next = line.find(':', sep + 1);
        }
    }
    if (next == std::string_view::npos || next <= sep + 1) return parse_simple(line);
    auto a = trim_view(line.substr(0, sep));
    auto b = trim_view(line.substr(sep + 1, next - sep - 1));
    auto c = trim_view(line.substr(next + 1));
    if (a.empty() || b.empty()) return parse_simple(line);
    return TripleView{a, b, c};
}

static std::optional<TripleView> parse_urlpath(std::string_view line) {
    line = trim_view(line);
    size_t scheme = line.find("://");
    if (scheme != std::string_view::npos && scheme > 0) {
        size_t slash = line.find('/', scheme + 3);
        if (slash != std::string_view::npos) {
            size_t sep = line.find(':', slash);
            if (sep != std::string_view::npos) {
                size_t next = line.find(':', sep + 1);
                if (next != std::string_view::npos && next > sep + 1) {
                    auto a = trim_view(line.substr(0, sep));
                    auto b = trim_view(line.substr(sep + 1, next - sep - 1));
                    auto c = trim_view(line.substr(next + 1));
                    if (!a.empty() && !b.empty()) return TripleView{a, b, c};
                }
            }
        }
    }
    return parse_url(line);
}

// Locate a complete :local@domain: field before interpreting colons inside a URL.
// Only a delimiter hint, not an address validator. Keep both sides of the field intact.
static std::optional<TripleView> parse_email_boundary(std::string_view line, size_t begin) {
    while (begin < line.size()) {
        const auto at = line.find('@', begin);
        if (at == line.npos) break;
        const auto right = line.find(':', at + 1);
        if (right == line.npos) break;
        begin = right + 1;
        const auto left = line.rfind(':', at);
        if (left == line.npos || left == 0) continue;
        const auto mailbox = trim_view(line.substr(left + 1, right - left - 1));
        if (mailbox.front() == '@' || mailbox.back() == '@') continue;
        const auto domain = line.substr(at + 1, right - at - 1);
        if (domain.find('@') != domain.npos) continue;
        // Ignore @ in an authority, path or query component such as /team/@name.
        if (std::any_of(mailbox.begin(), mailbox.end(), [](unsigned char c) {
            return c <= ' ' || c == '/' || c == '\\' || c == '?' || c == '#' || c == 0x7f;
        })) continue;
        auto a = trim_view(line.substr(0, left));
        if (!a.empty()) return TripleView{a, mailbox, trim_view(line.substr(right + 1))};
    }
    return std::nullopt;
}

static std::optional<TripleView> parse_url_fields(std::string_view line) {
    line = trim_view(line);
    const auto first = line.find(':');
    if (first == line.npos || first == 0) return std::nullopt;
    const auto second = line.find(':', first + 1);
    if (second == line.npos) return std::nullopt;
    // With just two delimiters there is only one possible split, even if B starts with //.
    const auto third = line.find(':', second + 1);
    if (third == line.npos) return fields_at(line, first, second);
    // Only a leading scheme belongs to A. A URL in C must not move either separator.
    const bool scheme = line.substr(first).starts_with("://");
    const size_t host_start = scheme ? first + 3 : line.starts_with("//") ? 2 : 0;
    const bool bracketed = host_start < line.size() && line[host_start] == '[';
    auto sep = scheme ? second : first;
    auto next = scheme ? third : second;
    if (bracketed) {
        const auto close = line.find(']', host_start + 1);
        if (close != line.npos) {
            sep = line.find(':', close + 1);
            if (sep == line.npos) return std::nullopt;
            next = line.find(':', sep + 1);
            if (next == line.npos) return std::nullopt;
        }
    }
    const auto extra = next == second ? third : line.find(':', next + 1);
    if (extra == line.npos) return fields_at(line, sep, next);

    // Skip a port only when two field separators remain. A numeric B is legal.
    const auto host = line.substr(host_start, sep - host_start);
    bool has_path = host.find_first_of("/?#") != host.npos;
    if (!has_path && sep + 1 < next && line[sep + 1] >= '0' && line[sep + 1] <= '9') {
        const auto token = line.substr(sep + 1, next - sep - 1);
        const auto digits = token.substr(0, token.find_first_of("/?#"));
        unsigned port = 0;
        const auto end = digits.data() + digits.size();
        const auto parsed = std::from_chars(digits.data(), end, port);
        const bool with_path = digits.size() != token.size();
        const bool url_like = host_start || bracketed || with_path || host.find('.') != host.npos ||
                              host == "localhost" || line.substr(next + 1, extra - next - 1).find('@') != line.npos;
        if (url_like && digits.size() <= 5 && parsed.ec == std::errc{} && parsed.ptr == end && port <= 65535) {
            sep = next;
            next = extra;
            has_path = with_path;
        }
    }
    // A path/query can itself contain colons. With a plain host, do not let an
    // address appearing later in C displace an already unambiguous B.
    if (has_path) {
        if (auto fields = parse_email_boundary(line, sep + 1)) return fields;
    }
    return fields_at(line, sep, next);
}

static std::optional<TripleView> parse_triple(std::string_view line, const std::string& mode, bool legacy = false) {
    if (mode == "simple") return parse_simple(line);
    if (!legacy) return parse_url_fields(line);
    if (mode == "url") return parse_url(line);
    return parse_urlpath(line);
}

struct TextLine {
    std::string_view text;
    size_t ending;
    size_t bytes() const { return text.size() + ending; }
};

// Split before parsing or normalizing. CR is a boundary even without LF.
static TextLine next_text_line(std::string_view input) {
    const auto end = std::find_if(input.begin(), input.end(), [](char c) { return c == '\n' || c == '\r'; });
    if (end == input.end()) return {input, 0};
    const auto length = static_cast<size_t>(end - input.begin());
    const bool crlf = *end == '\r' && length + 1 < input.size() && input[length + 1] == '\n';
    return {input.substr(0, length), crlf ? 2u : 1u};
}

class MappedFile {
public:
    MappedFile() = default;
    ~MappedFile() { close(); }
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    bool open_file(const fs::path& path) {
        close();
#ifdef _WIN32
        file_ = CreateFileW(path.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(file_, &sz) || sz.QuadPart < 0) return false;
        if (!sz.QuadPart) return true;
        size_ = static_cast<size_t>(sz.QuadPart);
        mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!mapping_) return false;
        data_ = static_cast<const char*>(MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0));
        return data_ != nullptr;
#else
        fd_ = ::open(path.c_str(), O_RDONLY);
        if (fd_ < 0) return false;
        struct stat st{};
        if (::fstat(fd_, &st) != 0 || st.st_size < 0) return false;
        if (!st.st_size) return true;
        size_ = static_cast<size_t>(st.st_size);
        void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd_, 0);
        if (p == MAP_FAILED) {
            data_ = nullptr;
            return false;
        }
        data_ = static_cast<const char*>(p);
        return true;
#endif
    }

    const char* data() const { return data_; }
    size_t size() const { return size_; }

    void close() {
#ifdef _WIN32
        if (data_) { UnmapViewOfFile(data_); data_ = nullptr; }
        if (mapping_) { CloseHandle(mapping_); mapping_ = nullptr; }
        if (file_ != INVALID_HANDLE_VALUE) { CloseHandle(file_); file_ = INVALID_HANDLE_VALUE; }
#else
        if (data_) { ::munmap(const_cast<char*>(data_), size_); data_ = nullptr; }
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
#endif
        size_ = 0;
    }
private:
    const char* data_ = nullptr;
    size_t size_ = 0;
#ifdef _WIN32
    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE mapping_ = nullptr;
#else
    int fd_ = -1;
#endif
};

#include "output_options.h"
#include "task_progress.h"

class Writer {
public:
    explicit Writer(const Args& args) : args_(args), final_path_(args.output) {
        if (args.mode == Mode::Scan && args.columns != "abc" && args.columns != "full") {
            selected_ = args.columns;
            for (char& ch : selected_) ch = static_cast<char>(ch - 'a' + 'A');
        }
    }
    ~Writer() {
        if (!committed_ && !tmp_path_.empty()) {
            if (fp_.is_open()) fp_.close();
            std::error_code ec;
            fs::remove(tmp_path_, ec);
        }
    }

    bool open(const fs::path& staging_path = {}) {
        if (!final_path_.parent_path().empty()) {
            std::error_code ec;
            fs::create_directories(final_path_.parent_path(), ec);
        }
        tmp_path_ = staging_path.empty() ? make_temp_output_path(final_path_) : staging_path;
        fp_.open(tmp_path_, std::ios::binary | std::ios::trunc);
        if (!fp_) return false;
        batch_.reserve(batch_bytes);
        if (args_.format == "csv") {
            append({"\xEF\xBB\xBF"});
            if (selected_.empty()) append({args_.columns == "full" ? "A,B,C,file,line,source_line,matches\n" : "A,B,C\n"});
            else write_selected("A", "B");
        }
        return true;
    }

    void write(const TripleView& t, std::string_view file, uint64_t line_no, std::string_view source_line, const std::string& matches) {
        if (!selected_.empty()) {
            write_selected(t.a, t.b);
            return;
        }
        if (args_.format == "csv") {
            csv_field(t.a);
            append({","});
            csv_field(t.b);
            append({","});
            csv_field(t.c);
            if (args_.columns == "full") {
                append({","});
                csv_field(file);
                append({",", std::to_string(line_no), ","});
                csv_field(source_line);
                append({","});
                csv_field(matches);
            }
            append({"\n"});
        } else if (args_.format == "jsonl") {
            append({"{\"A\":"});
            json_string(t.a);
            append({",\"B\":"});
            json_string(t.b);
            append({",\"C\":"});
            json_string(t.c);
            if (args_.columns == "full") {
                append({",\"file\":"});
                json_string(file);
                append({",\"line\":", std::to_string(line_no), ",\"source_line\":"});
                json_string(source_line);
                append({",\"matches\":"});
                json_string(matches);
            }
            append({"}\n"});
        } else {
            // Both callers supply normalized fields, including whitespace and line endings.
            append({t.a, ":", t.b, ":", t.c, "\n"});
        }
    }

    bool good() const { return static_cast<bool>(fp_); }
    uint64_t output_size() const { return submitted_bytes_ + batch_.size(); }

    bool close_and_commit(std::string* error_message = nullptr) {
        flush_batch();
        fp_.flush();
        if (!fp_) {
            if (error_message) *error_message = "Failed while writing temporary output: " + tmp_path_.generic_string();
            fp_.close();
            return false;
        }
        fp_.close();
        if (!fp_) {
            if (error_message) *error_message = "Failed while closing temporary output: " + tmp_path_.string();
            return false;
        }
        try {
            replace_file(tmp_path_, final_path_);
        } catch (const std::exception& e) {
            if (error_message) *error_message = exception_text(e);
            return false;
        }
        committed_ = true;
        return true;
    }

private:
    static constexpr size_t batch_bytes = 1U << 20;

    void write_selected(std::string_view a, std::string_view b) {
        const bool json = args_.format == "jsonl";
        const bool csv = args_.format == "csv";
        if (json) append({"{"});
        for (size_t i = 0; i < selected_.size(); ++i) {
            const auto value = selected_[i] == 'A' ? a : b;
            if (i) append({csv || json ? "," : ":"});
            if (csv) csv_field(value);
            else if (json) {
                append({"\"", std::string_view(selected_).substr(i, 1), "\":"});
                json_string(value);
            }
            else append({value});
        }
        append({json ? "}\n" : "\n"});
    }

    void json_string(std::string_view value) {
        // Common fields need no escaping. Append these views directly to the
        // output buffer, and bound temporary storage even for a very long line.
        append({"\""});
        while (!value.empty()) {
            auto part = value.substr(0, 64 * 1024);
            if (std::any_of(part.begin(), part.end(), [](unsigned char c) {
                    return c == '"' || c == '\\' || c < 0x20;
                })) append({json_escape(part)});
            else append({part});
            value.remove_prefix(part.size());
        }
        append({"\""});
    }

    void csv_field(std::string_view value) {
        const auto quote = std::find_if(value.begin(), value.end(), [](char ch) {
            return ch == ',' || ch == '"' || ch == '\n' || ch == '\r';
        });
        if (quote == value.end()) {
            append({value});
            return;
        }
        append({"\""});
        while (!value.empty()) {
            const auto pos = value.find('"');
            append({value.substr(0, pos)});
            if (pos == value.npos) break;
            append({"\"\""});
            value.remove_prefix(pos + 1);
        }
        append({"\""});
    }

    void flush_batch() {
        if (!batch_.empty()) {
            fp_.write(batch_.data(), static_cast<std::streamsize>(batch_.size()));
            submitted_bytes_ += batch_.size();
            batch_.clear();
        }
    }

    void append(std::initializer_list<std::string_view> parts) {
        for (auto part : parts) {
            if (part.size() > batch_bytes - batch_.size()) flush_batch();
            if (part.size() >= batch_bytes) {
                fp_.write(part.data(), static_cast<std::streamsize>(part.size()));
                submitted_bytes_ += part.size();
            } else {
                batch_.append(part);
            }
        }
    }

    const Args& args_;
    fs::path final_path_;
    fs::path tmp_path_;
    std::string selected_;
    std::ofstream fp_;
    std::string batch_;
    uint64_t submitted_bytes_ = 0;
    bool committed_ = false;
};

class Matcher {
public:
    explicit Matcher(const Args& args) : args_(args) {
        fixed_ = args.keywords;
        if (args.ignore_case) {
            for (auto& k : fixed_) k = lower_ascii(k);
        }
        if (args.regex) {
            auto flags = std::regex::ECMAScript;
            if (args.ignore_case) flags |= std::regex::icase;
            for (const auto& k : args.keywords) {
                bool match_all = (k == ".*" || k == "^.*$" || k == "^.*" || k == ".*$");
                regex_match_all_.push_back(match_all);
                regexes_.emplace_back(match_all ? "a^" : k, flags);
            }
        }
    }

    bool line_candidate(std::string_view line) const {
        if (args_.regex) return true;
        return contains_any_fixed(line, fixed_, args_.ignore_case);
    }

    bool field_matches(const TripleView& t, std::string* matches) const {
        const std::array values{t.a, t.b, t.c};
        std::span<const std::string_view> fields(values);
        if (args_.field.size() == 1) fields = fields.subspan(args_.field[0] - 'A', 1);
        if (args_.regex) return regex_match_fields(fields, matches);
        return fixed_match_fields(fields, matches);
    }
private:
    bool fixed_match_fields(std::span<const std::string_view> fields, std::string* matches) const {
        bool any = false;
        if (args_.keep_matches && matches) matches->clear();
        for (size_t i = 0; i < fixed_.size(); ++i) {
            const auto& needle = fixed_[i];
            bool hit = false;
            for (auto f : fields) {
                if (!args_.ignore_case) {
                    if (f.find(needle) != std::string_view::npos) { hit = true; break; }
                } else {
                    if (contains_icase_ascii(f, needle)) { hit = true; break; }
                }
            }
            if (hit) {
                any = true;
                if (args_.keep_matches && matches) {
                    if (!matches->empty()) matches->push_back(';');
                    matches->append(args_.keywords[i]);
                } else {
                    return true;
                }
            }
        }
        return any;
    }

    bool regex_match_fields(std::span<const std::string_view> fields, std::string* matches) const {
        bool any = false;
        if (args_.keep_matches && matches) matches->clear();
        for (size_t i = 0; i < regexes_.size(); ++i) {
            bool hit = false;
            if (i < regex_match_all_.size() && regex_match_all_[i]) {
                hit = !fields.empty();
            } else {
                for (auto f : fields) {
                    // Regex mode is the slower path; copy and remove dangerous C0 controls
                    // to avoid library crashes on binary-ish input lines.
                    std::string value = regex_safe_copy(f);
                    if (std::regex_search(value, regexes_[i])) { hit = true; break; }
                }
            }
            if (hit) {
                any = true;
                if (args_.keep_matches && matches) {
                    if (!matches->empty()) matches->push_back(';');
                    matches->append(args_.keywords[i]);
                } else {
                    return true;
                }
            }
        }
        return any;
    }

    const Args& args_;
    std::vector<std::string> fixed_;
    std::vector<std::regex> regexes_;
    std::vector<bool> regex_match_all_;
};

struct InputFiles {
    std::vector<fs::path> paths;
    uint64_t bytes = 0;
};

static InputFiles collect_files(const Args& args, Stats& stats, TaskProgress& progress, const fs::path& temp = {}) {
    progress.phase("枚举输入文件");
    const fs::path output(args.output);
    const auto output_key = normalized_path_key(output);
    const auto summary_key = args.summary.empty() ? "" : normalized_path_key(args.summary);
    const auto temp_key = temp.empty() ? "" : normalized_path_key(temp);
    const auto temp_prefix = temp_key + "/";
    InputFiles files;
    auto add = [&](const fs::directory_entry& entry) {
        const auto& path = entry.path();
        ++stats.files_seen;
        if (!wildcard_match_any(args.include_globs, path) || wildcard_excluded(args.exclude_globs, path)) return;
        const auto key = normalized_path_key(path);
        if (key == output_key || key == summary_key || (!temp_key.empty() && key.starts_with(temp_prefix)) ||
            looks_like_output_temp_file(path, output) || is_task_log(path)) return;
        std::error_code ec;
        const auto size = entry.file_size(ec);
        if (!ec) {
            if (args.max_filesize && size > args.max_filesize) return;
            files.bytes += size;
        }
        files.paths.push_back(path);
        progress.matched = files.paths.size();
    };
    for (const auto& raw : args.paths) {
        std::error_code ec;
        const fs::directory_entry root(fs::path(raw), ec);
        if (ec || !root.exists()) throw std::runtime_error("无法访问输入路径: " + path_utf8(raw));
        if (root.is_regular_file(ec)) {
            add(root);
        } else if (root.is_directory(ec) && !is_checkpoint_dir(root.path())) {
            fs::recursive_directory_iterator it(root.path(), fs::directory_options::skip_permission_denied, ec), end;
            while (it != end) {
                const auto& path = it->path();
                if (it->is_directory(ec)) {
                    if (skip_input_subdirectory(path) || (!temp_key.empty() && normalized_path_key(path) == temp_key) ||
                        wildcard_excluded(args.exclude_globs, path)) it.disable_recursion_pending();
                } else if (it->is_regular_file(ec)) {
                    add(*it);
                }
                it.increment(ec);
            }
        }
    }
    return files;
}

class Scanner {
public:
    Scanner(Args args, TaskProgress& progress) : args_(std::move(args)), matcher_(args_), progress_(progress) {}

    bool run(Stats& stats, std::string* error_message = nullptr) {
        start_ = std::chrono::steady_clock::now();
        if (args_.threads == 0) args_.threads = std::max(1u, std::thread::hardware_concurrency());
        if (!validate(error_message)) return false;
        auto [files, input_bytes] = collect_files(args_, stats, progress_);
        if (files.empty()) {
            if (error_message) *error_message = "No input files matched the filters.";
            return false;
        }
        progress_.phase("打开输出文件");
        Writer writer(args_);
        if (!writer.open()) {
            if (error_message) *error_message = "Cannot open output file: " + args_.output;
            return false;
        }
        writer_ = &writer;
        progress_.phase("扫描", input_bytes);
        std::atomic<size_t> index{0};
        unsigned nthreads = std::min<unsigned>(args_.threads, static_cast<unsigned>(files.size()));
        std::exception_ptr failure;
        std::vector<std::jthread> workers;
        for (unsigned i = 0; i < nthreads; ++i) {
            workers.emplace_back([&] {
                try {
                    while (!stop_.load(std::memory_order_relaxed)) {
                        const auto pos = index.fetch_add(1, std::memory_order_relaxed);
                        if (pos >= files.size()) break;
                        scan_file(files[pos], stats);
                        ++progress_.files;
                    }
                } catch (...) {
                    stop_ = true;
                    std::lock_guard lock(write_mutex_);
                    if (!failure) failure = std::current_exception();
                }
            });
        }
        workers.clear();
        if (failure) std::rethrow_exception(failure);
        progress_.phase("提交输出");
        stats.output_bytes = writer.output_size();
        progress_.output_bytes = stats.output_bytes;
        if (!writer.close_and_commit(error_message)) return false;
        progress_.published();
        if (!args_.no_summary && !args_.summary.empty()) progress_.phase("写入摘要");
        write_summary(stats, files.size());
        progress_.phase("完成");
        return true;
    }

    double elapsed_seconds() const {
        auto end = std::chrono::steady_clock::now();
        std::chrono::duration<double> d = end - start_;
        return d.count();
    }

private:
    bool validate(std::string* err) {
        if (args_.paths.empty()) { if (err) *err = "No path provided."; return false; }
        if (args_.keywords.empty()) { if (err) *err = "No keyword provided."; return false; }
        std::string f = lower_ascii(args_.field);
        if (!(f == "any" || f == "a" || f == "b" || f == "c")) { if (err) *err = "field must be ANY/A/B/C"; return false; }
        std::string fmt = lower_ascii(args_.format);
        if (!(fmt == "csv" || fmt == "txt" || fmt == "jsonl")) { if (err) *err = "format must be csv/txt/jsonl"; return false; }
        std::string pm = lower_ascii(args_.parse_mode);
        if (!(pm == "simple" || pm == "url" || pm == "urlpath")) { if (err) *err = "parse mode must be simple/url/urlpath"; return false; }
        args_.field = std::string(f.begin(), f.end());
        std::transform(args_.field.begin(), args_.field.end(), args_.field.begin(), [](unsigned char c){ return static_cast<char>(std::toupper(c)); });
        args_.format = fmt;
        args_.columns = output_columns(Mode::Scan, args_.columns);
        args_.parse_mode = pm;
        return true;
    }

    void scan_file(const fs::path& path, Stats& stats) {
        MappedFile mf;
        if (!mf.open_file(path)) {
            ++stats.errors;
            throw std::runtime_error("Cannot open input: " + path_utf8(path));
        }
        stats.files_scanned.fetch_add(1, std::memory_order_relaxed);
        const char* base = mf.data();
        const size_t size = mf.size();
        size_t pos = 0, reported = 0;
        uint64_t line_no = 1;
        std::string file_string;
        if (args_.columns == "full") file_string = path_generic_utf8(path);
        while (pos < size && !stop_.load(std::memory_order_relaxed)) {
            const auto line = next_text_line({base + pos, size - pos});
            process_line(line.text, file_string, line_no, stats);
            pos += line.bytes();
            if (pos - reported >= (1U << 20)) {
                progress_.done += pos - reported;
                reported = pos;
            }
            ++line_no;
        }
        progress_.done += pos - reported;
        stats.lines_read.fetch_add(line_no - 1, std::memory_order_relaxed);
        stats.bytes_scanned.fetch_add(pos, std::memory_order_relaxed);
    }

    void process_line(std::string_view line, const std::string& file_string, uint64_t line_no, Stats& stats) {
        if (!matcher_.line_candidate(line)) return;
        stats.candidate_lines.fetch_add(1, std::memory_order_relaxed);
        auto parsed = parse_triple(line, args_.parse_mode);
        if (!parsed) return;
        stats.parsed_triples.fetch_add(1, std::memory_order_relaxed);
        std::string matches;
        if (!matcher_.field_matches(*parsed, args_.keep_matches ? &matches : nullptr)) return;
        stats.field_hits.fetch_add(1, std::memory_order_relaxed);

        // Normalize once and use the same A/B/C bytes for both output and de-dupe.
        // This prevents visually identical TXT/CSV rows from being emitted twice
        // because one source row contains a BOM, zero-width marker, or control space.
        OwnedTriple normalized = normalize_triple_for_output(*parsed);
        if (normalized.a.empty() || normalized.b.empty()) return;
        TripleView out_triple = normalized.view();

        if (args_.dedupe) {
            std::string key = make_abc_dedupe_key(out_triple);
            if (!dedupe_.insert(std::move(key))) {
                stats.duplicates.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }

        std::lock_guard<std::mutex> lock(write_mutex_);
        if (args_.limit > 0 && stats.written.load(std::memory_order_relaxed) >= args_.limit) {
            stop_.store(true, std::memory_order_relaxed);
            return;
        }
        writer_->write(out_triple, file_string, line_no, line, matches);
        if (!writer_->good()) throw std::runtime_error("Failed writing output: " + path_utf8(args_.output));
        uint64_t w = stats.written.fetch_add(1, std::memory_order_relaxed) + 1;
        progress_.written.store(w, std::memory_order_relaxed);
        if (args_.limit && w >= args_.limit) stop_ = true;
        if (!args_.quiet && args_.progress_every && w % args_.progress_every == 0) progress_.report();
    }

    void write_summary(const Stats& stats, size_t file_count) {
        if (args_.no_summary || args_.summary.empty()) return;
        std::ostringstream s;
        double elapsed = elapsed_seconds();
        s << "{\n"
          << "  \"version\": \"" << json_escape(APP_VERSION) << "\",\n"
          << "  \"generated_at\": \"" << now_iso() << "\",\n"
          << "  \"mode\": \"abc-native\",\n"
          << "  \"output\": \"" << json_escape(path_utf8(args_.output)) << "\",\n"
          << "  \"format\": \"" << args_.format << "\",\n"
          << "  \"field\": \"" << args_.field << "\",\n"
          << "  \"columns\": \"" << args_.columns << "\",\n"
          << "  \"parse_mode\": \"" << args_.parse_mode << "\",\n"
          << "  \"threads\": " << args_.threads << ",\n"
          << "  \"files_matched_filters\": " << file_count << ",\n"
          << "  \"files_scanned\": " << stats.files_scanned.load() << ",\n"
          << "  \"bytes_scanned\": " << stats.bytes_scanned.load() << ",\n"
          << "  \"lines_read\": " << stats.lines_read.load() << ",\n"
          << "  \"candidate_lines\": " << stats.candidate_lines.load() << ",\n"
          << "  \"skipped_candidates\": " << stats.candidate_lines.load() - stats.parsed_triples.load() << ",\n"
          << "  \"parsed_triples\": " << stats.parsed_triples.load() << ",\n"
          << "  \"field_hits_before_dedupe\": " << stats.field_hits.load() << ",\n"
          << "  \"written_results\": " << stats.written.load() << ",\n"
          << "  \"duplicates_removed\": " << stats.duplicates.load() << ",\n"
          << "  \"elapsed_seconds\": " << std::fixed << std::setprecision(3) << elapsed << ",\n"
          << "  \"written_per_second\": " << (elapsed > 0 ? stats.written.load() / elapsed : 0) << "\n"
          << "}\n";
        save_summary(args_.summary, s.str());
    }

    Args args_;
    Matcher matcher_;
    TaskProgress& progress_;
    Writer* writer_ = nullptr;
    std::mutex write_mutex_;
    DedupeStore dedupe_;
    std::atomic<bool> stop_{false};
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

struct DedupeRecord {
    std::string a;
    std::string b;
    std::string c;
    std::string file;
    std::string source_line;
    uint64_t line = 0;
};

static constexpr auto dedupe_record_less = [](const auto& x, const auto& y) {
    if (x.a != y.a) return x.a < y.a;
    if (x.b != y.b) return x.b < y.b;
    if (x.c != y.c) return x.c < y.c;
    if constexpr (requires { x.file; }) {
        if (x.file != y.file) return x.file < y.file;
        return x.line < y.line;
    }
    return false;
};

static constexpr auto dedupe_record_equal_abc = [](const auto& x, const auto& y) {
    return x.a == y.a && x.b == y.b && x.c == y.c;
};

static size_t string_heap_bytes(const std::string& field) {
    // Short strings live inside the record. Allow for capacity, terminator and heap bookkeeping.
    return field.capacity() <= std::string{}.capacity() ? 0 : field.capacity() + 1 + 2 * sizeof(void*);
}

static bool write_u64_le_stream(std::ofstream& out, uint64_t value) {
    char buf[8];
    for (int i = 0; i < 8; ++i) buf[i] = static_cast<char>((value >> (i * 8)) & 0xffu);
    out.write(buf, sizeof(buf));
    return static_cast<bool>(out);
}

static bool write_string_stream(std::ofstream& out, std::string_view value) {
    if (!write_u64_le_stream(out, static_cast<uint64_t>(value.size()))) return false;
    if (!value.empty()) out.write(value.data(), static_cast<std::streamsize>(value.size()));
    return static_cast<bool>(out);
}

static bool write_record_stream(std::ofstream& out, const auto& r, bool full_columns) {
    if (!write_string_stream(out, r.a)) return false;
    if (!write_string_stream(out, r.b)) return false;
    if (!write_string_stream(out, r.c)) return false;
    if constexpr (requires { r.file; }) {
        if (full_columns) {
            if (!write_string_stream(out, r.file)) return false;
            if (!write_u64_le_stream(out, r.line)) return false;
            if (!write_string_stream(out, r.source_line)) return false;
        }
    }
    return static_cast<bool>(out);
}

struct ChunkRow : TripleView {
    std::string_view file, source_line;
    uint64_t line = 0;
    TripleView view() const { return *this; }
};

class ChunkReader {
public:
    void open(const fs::path& path, size_t window) {
        path_ = path;
        in_.open(path, std::ios::binary | std::ios::ate);
        const std::streamoff size = in_.tellg();
        if (size <= 0 || !in_.seekg(0)) throw std::runtime_error("Cannot read chunk: " + path.generic_string());
        unread_ = static_cast<uint64_t>(size);
        window_ = static_cast<size_t>(std::min<uint64_t>(size, window));
    }

    bool next(bool full_columns) {
        if (available_.empty() && !unread_) return false;
        size_t pos = 0;
        const auto a = field(pos), b = field(pos), c = field(pos);
        Slice file{}, source{};
        if (full_columns) {
            file = field(pos);
            row.line = read_u64(pos);
            source = field(pos);
        }
        ensure(pos);
        // Refill may relocate the buffer. Resolve offsets only after the entire row fits.
        auto view = [&](Slice s) { return available_.substr(s.offset, s.size); };
        row.a = view(a);
        row.b = view(b);
        row.c = view(c);
        row.file = view(file);
        row.source_line = view(source);
        available_.remove_prefix(pos);
        row_bytes = pos;
        return true;
    }

    ChunkRow row;
    size_t row_bytes = 0;
private:
    struct Slice { size_t offset, size; };

    [[noreturn]] void truncated() const { throw std::runtime_error("Truncated chunk: " + path_.generic_string()); }

    void ensure(size_t n) {
        const size_t kept = available_.size();
        if (n <= kept) return;
        if (n - kept > unread_) truncated();
        const size_t target = std::max(window_, n);
        if (buffer_.size() != target) {
            std::vector<char> next(target);
            if (kept) std::memcpy(next.data(), available_.data(), kept);
            buffer_.swap(next);
        } else if (kept && available_.data() != buffer_.data()) {
            std::memmove(buffer_.data(), available_.data(), kept);
        }
        const size_t count = static_cast<size_t>(std::min<uint64_t>(target - kept, unread_));
        if (!in_.read(buffer_.data() + kept, static_cast<std::streamsize>(count))) truncated();
        unread_ -= count;
        available_ = std::string_view(buffer_.data(), kept + count);
    }

    uint64_t read_u64(size_t& pos) {
        if (pos > SIZE_MAX - 8) truncated();
        ensure(pos + 8);
        uint64_t value = 0;
        for (size_t i = 0; i < 8; ++i) {
            value |= static_cast<uint64_t>(static_cast<unsigned char>(available_[pos + i])) << (i * 8);
        }
        pos += 8;
        return value;
    }

    Slice field(size_t& pos) {
        const uint64_t n = read_u64(pos);
        if (n > SIZE_MAX - pos) truncated();
        Slice result{pos, static_cast<size_t>(n)};
        pos += result.size;
        return result;
    }

    fs::path path_;
    std::ifstream in_;
    std::vector<char> buffer_;
    std::string_view available_;
    size_t window_ = 0;
    uint64_t unread_ = 0;
};

template<class Emit>
static uint64_t merge_sorted_chunks(const std::vector<fs::path>& group, bool full_columns, size_t memory,
                                    Emit emit, const std::function<void(uint64_t)>& progress = {}) {
    if (group.empty()) return 0;
    const size_t window = std::min<size_t>(64 * 1024, memory / 2 / group.size());
    std::vector<ChunkReader> readers(group.size());
    auto greater = [&](size_t x, size_t y) { return dedupe_record_less(readers[y].row, readers[x].row); };
    std::priority_queue<size_t, std::vector<size_t>, decltype(greater)> heap(greater);
    for (size_t i = 0; i < readers.size(); ++i) {
        readers[i].open(group[i], window);
        if (readers[i].next(full_columns)) heap.push(i);
    }
    OwnedTriple previous;
    uint64_t unique = 0, pending_bytes = 0;
    while (!heap.empty()) {
        size_t i = heap.top();
        heap.pop();
        const auto& row = readers[i].row;
        // Each chunk is already unique. A single input needs no key copies or comparisons.
        if (group.size() == 1 || !unique || !dedupe_record_equal_abc(previous, row)) {
            emit(row);
            if (group.size() > 1) {
                previous.a = row.a;
                previous.b = row.b;
                previous.c = row.c;
            }
            ++unique;
        }
        if (progress) {
            pending_bytes += readers[i].row_bytes;
            if (pending_bytes >= (1u << 20)) {
                progress(pending_bytes);
                pending_bytes = 0;
            }
        }
        if (readers[i].next(full_columns)) heap.push(i);
    }
    if (pending_bytes) progress(pending_bytes);
    return unique;
}

#include "dedupe_checkpoint.h"

class DirectoryDeduper {
public:
    DirectoryDeduper(Args args, TaskProgress& progress) : args_(std::move(args)), progress_(progress) {}
    ~DirectoryDeduper() { if (!args_.resume) cleanup_temp_dir(); }

    bool run(Stats& stats, std::string* error_message) {
        start_ = std::chrono::steady_clock::now();
        if (args_.threads == 0) args_.threads = 1;
        if (!validate(error_message) || !prepare_temp_dir(error_message)) return false;

        auto [files, input_bytes] = collect_files(args_, stats, progress_, temp_root_);
        if (files.empty()) throw std::runtime_error("No input files matched the filters.");
        const size_t lanes = std::min<size_t>(args_.threads, files.size());
        // Logical lanes are part of existing checkpoints. Limit simultaneous workers independently.
        const size_t active = std::min(lanes, std::max<size_t>(1, args_.dedupe_chunk_bytes / (8ULL << 20)));
        const size_t cap = args_.dedupe_chunk_bytes / active;
        std::vector<ScanCursor> cursors(lanes);
        for (size_t i = 0; i < lanes; ++i) cursors[i].file = i;
        std::string snapshot;
        if (args_.resume) {
            progress_.phase("校验断点");
            std::sort(files.begin(), files.end());
            legacy_url_fields_ = legacy_url_checkpoint(temp_root_, args_.parse_mode);
            snapshot = input_snapshot(args_, files, legacy_url_fields_);
            next_id_ = restore_checkpoint(temp_root_, snapshot, files, cursors, chunks_);
            if (legacy_url_fields_) progress_.phase("沿用旧断点的 URL 解析规则");
            if (next_id_)
                progress_.resumed(chunks_.size());
        }

        uint64_t scanned = 0, finished_files = 0;
        for (size_t i = 0; i < lanes; ++i) {
            scanned += cursors[i].bytes + cursors[i].offset;
            finished_files += (cursors[i].file - i) / lanes;
        }
        progress_.files = finished_files;
        progress_.chunks = chunks_.size();
        progress_.phase("扫描", input_bytes, scanned);
        std::atomic<size_t> next_lane{0}, next_file{lanes};
        std::vector<std::jthread> workers;
        for (size_t w = 0; w < active; ++w) {
            workers.emplace_back([&] {
                try {
                    auto scan = [&](auto rows) {
                        for (size_t lane = next_lane++; lane < lanes && !fatal_.load(); lane = next_lane++) {
                            auto& cursor = cursors[lane];
                            size_t heap_bytes = 0, since_checkpoint = 0;
                            bool advanced = false;
                            while (cursor.file < files.size() && !fatal_.load()) {
                                scan_file(files[cursor.file], lane, cursor, rows, heap_bytes, since_checkpoint, cap, stats);
                                cursor.file = args_.resume ? cursor.file + lanes : next_file.fetch_add(1);
                                cursor.offset = cursor.line = 0;
                                ++progress_.files;
                                advanced = true;
                            }
                            if (advanced && !fatal_.load()) flush_chunk(lane, cursor, rows, heap_bytes);
                        }
                    };
                    // ABC output never needs the file, original line or line number in memory.
                    if (args_.columns == "full") scan(std::vector<DedupeRecord>{});
                    else scan(std::vector<OwnedTriple>{});
                } catch (const std::exception& e) {
                    set_fatal(exception_text(e), error_message);
                }
            });
        }
        workers.clear();  // Join before reading worker cursors or merging chunks.
        if (fatal_.load()) return false;
        for (const auto& c : cursors) {
            stats.files_scanned += c.files;
            stats.bytes_scanned += c.bytes;
            stats.candidate_lines += c.lines;
            stats.parsed_triples += c.parsed;
            stats.field_hits += c.parsed;
        }

        const size_t fan_in = effective_merge_fan_in();
        const size_t groups = chunks_.size() < 2 ? 0 : (chunks_.size() - 2) / (fan_in - 1);
        for (size_t i = 0; i < groups; ++i) merge_group(i + 1, groups, fan_in);
        size_t depth = 0;
        uint64_t final_bytes = 0;
        std::vector<fs::path> final_chunks;
        for (auto [id, chunk] : chunks_) {
            final_chunks.push_back(chunk_path(temp_root_, id));
            final_bytes += chunk.bytes;
            depth = std::max(depth, chunk.depth);
        }
        progress_.phase("打开输出文件");
        Writer writer(args_);
        const auto output_parent = fs::absolute(fs::path(args_.output)).parent_path();
        const bool local_checkpoint = args_.resume && same_path_key(fs::absolute(temp_root_).parent_path(), output_parent);
        if (!writer.open(local_checkpoint ? temp_root_ / "result.part" : fs::path{}))
            throw std::runtime_error("Cannot open output: " + args_.output);
        progress_.phase("最终回写", final_bytes);
        uint64_t written = 0;
        const auto unique = merge_sorted_chunks(final_chunks, args_.columns == "full", args_.dedupe_chunk_bytes, [&](const auto& r) {
            if (!args_.limit || written < args_.limit) {
                writer.write(r.view(), r.file, r.line, r.source_line, "");
                ++written;
            }
        }, [&](uint64_t delta) {
            if (!writer.good()) throw std::runtime_error("Failed writing output: " + args_.output);
            progress_.done += delta;
            progress_.written = written;
            progress_.output_bytes = writer.output_size();
        });
        progress_.written = written;
        progress_.output_bytes = writer.output_size();
        progress_.phase("校验输入并提交输出");
        if (args_.resume && snapshot != input_snapshot(args_, files, legacy_url_fields_))
            throw std::runtime_error("Input files changed during dedupe; output was not published.");
        if (!writer.close_and_commit(error_message)) return false;
        progress_.published();
        stats.written = written;
        stats.output_bytes = writer.output_size();
        stats.duplicates = stats.parsed_triples.load() - unique;
        if (!args_.no_summary && !args_.summary.empty()) progress_.phase("写入摘要");
        write_summary(stats, files.size(), unique, final_chunks.size(), depth);
        if (args_.resume) {
            progress_.phase("清理断点");
            checkpoint_.finish();
        }
        progress_.phase("完成");
        return true;
    }

public:
    double elapsed_seconds() const {
        auto end = std::chrono::steady_clock::now();
        std::chrono::duration<double> d = end - start_;
        return d.count();
    }

private:
    bool validate(std::string* err) {
        if (args_.paths.empty()) { if (err) *err = "No path provided."; return false; }
        std::string fmt = lower_ascii(args_.format);
        if (!(fmt == "csv" || fmt == "txt" || fmt == "jsonl")) { if (err) *err = "format must be csv/txt/jsonl"; return false; }
        std::string cols = lower_ascii(args_.columns);
        if (!(cols == "abc" || cols == "full")) { if (err) *err = "columns must be abc/full"; return false; }
        std::string pm = lower_ascii(args_.parse_mode);
        if (!(pm == "simple" || pm == "url" || pm == "urlpath")) { if (err) *err = "parse mode must be simple/url/urlpath"; return false; }
        args_.format = fmt;
        args_.columns = cols;
        args_.parse_mode = pm;
        if (args_.merge_fan_in < 2) args_.merge_fan_in = 2;
        if (args_.merge_fan_in > 1024) args_.merge_fan_in = 1024;
        if (args_.dedupe_chunk_bytes < 16ULL * 1024ULL * 1024ULL) args_.dedupe_chunk_bytes = 16ULL * 1024ULL * 1024ULL;
        if (args_.interactive) {
            fs::path output(args_.output);
            const auto parent = output.parent_path();
            std::error_code ec;
            if (!parent.empty()) fs::create_directories(parent, ec);
            if (ec) throw std::runtime_error("无法创建输出目录: " + path_utf8(parent) + " (" + std::to_string(ec.value()) + ")");
            if (fs::is_directory(output)) throw std::runtime_error("输出文件路径已被目录占用: " + path_utf8(output));
        }
        return true;
    }

    bool prepare_temp_dir(std::string* error_message) {
        if (args_.resume) {
            fs::path output(args_.output);
            temp_root_ = checkpoint_path(output, args_.temp_dir);
            if (starts_with(normalized_path_key(output), normalized_path_key(temp_root_) + "/"))
                throw std::runtime_error("Output must be outside the checkpoint directory.");
            if (!args_.summary.empty() && (same_path_key(args_.summary, temp_root_) ||
                starts_with(normalized_path_key(args_.summary), normalized_path_key(temp_root_) + "/")))
                throw std::runtime_error("Summary must be outside the checkpoint directory.");
            checkpoint_.open(temp_root_);
            return true;
        }
        fs::path base;
        if (!args_.temp_dir.empty()) base = fs::path(args_.temp_dir);
        else {
            fs::path out(args_.output);
            base = out.parent_path().empty() ? fs::temp_directory_path() : out.parent_path();
        }
        auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        std::ostringstream name;
        name << "rgs_dedupe_tmp_" << current_process_id_number() << "_" << tick;
        temp_root_ = base / name.str();
        std::error_code ec;
        fs::create_directories(temp_root_, ec);
        if (ec) {
            if (error_message) *error_message = "Cannot create temp directory: " + path_utf8(temp_root_) + ": " + diagnostic_utf8(ec.message());
            return false;
        }
        return true;
    }

    void cleanup_temp_dir() {
        if (!temp_root_.empty()) {
            std::error_code ec;
            fs::remove_all(temp_root_, ec);
        }
    }

    void set_fatal(const std::string& msg, std::string* error_message) {
        bool expected = false;
        if (fatal_.compare_exchange_strong(expected, true)) {
            std::lock_guard<std::mutex> lock(error_mutex_);
            if (error_message) *error_message = msg;
        }
    }

    template<typename Row>
    void scan_file(const fs::path& path, size_t lane, ScanCursor& cursor, std::vector<Row>& rows,
                   size_t& memory, size_t& since_checkpoint, size_t cap, Stats& stats) {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in) {
            ++stats.errors;
            throw std::runtime_error("Cannot open input: " + path_utf8(path));
        }
        const auto end = in.tellg();
        if (end < 0) throw std::runtime_error("Cannot determine input size: " + path.string());
        const auto size = static_cast<uint64_t>(end);
        if (cursor.offset > size) throw std::runtime_error("Input shortened: " + path.string());
        if (!size) {
            ++cursor.files;
            return;
        }
        if (cursor.offset && cursor.offset < size) {
            in.seekg(static_cast<std::streamoff>(cursor.offset - 1));
            const auto previous = in.get();
            if (previous != '\n' && (previous != '\r' || in.peek() == '\n'))
                throw std::runtime_error("断点不在完整行的边界，停止续跑: " + path_utf8(path));
        } else {
            in.seekg(static_cast<std::streamoff>(cursor.offset));
        }
        if (!in) throw std::runtime_error("Cannot seek input: " + path.string());
        constexpr bool full = requires(Row row) { row.file; };
        const std::string file = full ? path_generic_utf8(path) : "";
        auto consume = [&](std::string_view line, size_t ending) {
            const size_t consumed = line.size() + ending;
            ++cursor.line;
            ++cursor.lines;
            if (auto parsed = parse_triple(line, args_.parse_mode, legacy_url_fields_)) {
                auto fields = normalize_triple_for_output(*parsed);
                if (!fields.a.empty() && !fields.b.empty()) {
                    if (rows.size() == rows.capacity()) rows.reserve(rows.empty() ? 1 : rows.size() * 2);
                    auto& r = rows.emplace_back();
                    r.a = std::move(fields.a);
                    r.b = std::move(fields.b);
                    r.c = std::move(fields.c);
                    if constexpr (full) {
                        r.file = file;
                        r.line = cursor.line;
                        r.source_line = line;
                        memory += string_heap_bytes(r.file) + string_heap_bytes(r.source_line);
                    }
                    memory += string_heap_bytes(r.a) + string_heap_bytes(r.b) + string_heap_bytes(r.c);
                    ++cursor.parsed;
                }
            }
            since_checkpoint += consumed;
            cursor.offset += consumed;
            const size_t storage = rows.capacity() * sizeof(Row);
            // reserve(2*N) temporarily needs both the old N slots and the new 2*N slots.
            const bool growth_would_exceed_cap = rows.size() == rows.capacity() && storage > (cap - std::min(cap, memory)) / 3;
            if (growth_would_exceed_cap || memory + storage >= cap || (args_.resume && since_checkpoint >= cap)) {
                flush_chunk(lane, cursor, rows, memory);
                since_checkpoint = 0;
            }
        };
        const size_t block_size = std::min<uint64_t>(256 * 1024, size);
        std::vector<char> buffer(block_size + 1);
        std::string partial;
        uint64_t remaining = size - cursor.offset;
        while (remaining && !fatal_.load(std::memory_order_relaxed)) {
            auto n = static_cast<size_t>(std::min<uint64_t>(remaining, block_size));
            if (!in.read(buffer.data(), n)) throw std::runtime_error("Cannot read input: " + path_utf8(path));
            remaining -= n;
            // Keep a CRLF pair together, including the byte offset saved in a checkpoint.
            if (remaining && buffer[n - 1] == '\r' && in.peek() == '\n') {
                if (!in.get(buffer[n++])) throw std::runtime_error("Cannot read input: " + path_utf8(path));
                --remaining;
            }
            std::string_view block(buffer.data(), n);
            while (!block.empty()) {
                const auto line = next_text_line(block);
                if (!line.ending && remaining) {
                    partial.append(block);
                    break;
                }
                if (partial.empty()) consume(line.text, line.ending);
                else {
                    partial.append(line.text);
                    consume(partial, line.ending);
                    if (partial.capacity() > buffer.size()) std::string().swap(partial);
                    else partial.clear();
                }
                block.remove_prefix(line.bytes());
            }
            progress_.done += n;
        }
        ++cursor.files;
        cursor.bytes += size;
    }

    template<typename Row>
    void flush_chunk(size_t lane, ScanCursor& cursor, std::vector<Row>& rows, size_t& memory) {
        if (rows.empty() && !args_.resume) return;
        const uint64_t id = next_id_.fetch_add(1);
        uint64_t size = 0;
        if (!rows.empty()) {
            ++progress_.sorting;
            if (!std::is_sorted(rows.begin(), rows.end(), dedupe_record_less))
                std::sort(rows.begin(), rows.end(), dedupe_record_less);
            --progress_.sorting;
            ++progress_.spilling;
            auto path = chunk_path(temp_root_, id);
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.exceptions(std::ios::failbit | std::ios::badbit);
            const Row* prev = nullptr;
            for (const auto& r : rows) {
                if (!prev || !dedupe_record_equal_abc(*prev, r)) {
                    write_record_stream(out, r, args_.columns == "full");
                    prev = &r;
                }
            }
            size = static_cast<uint64_t>(out.tellp());
            out.close();
            std::vector<Row>().swap(rows);
            --progress_.spilling;
            memory = 0;
        }
        if (args_.resume) {
            std::ostringstream s;
            s << "S " << size << ' ' << lane << ' ' << ++cursor.sequence << ' ' << cursor.file << ' ' << cursor.offset << ' '
              << cursor.line << ' ' << cursor.lines << ' ' << cursor.parsed << ' ' << cursor.files
              << ' ' << cursor.bytes << '\n';
            publish_metadata(commit_path(temp_root_, id), s.str());
        }
        if (size) {
            std::lock_guard<std::mutex> lock(chunk_mutex_);
            chunks_.emplace(id, SortedChunk{size, 0});
            progress_.chunks = chunks_.size();
        }
    }

    size_t effective_merge_fan_in() const {
#ifdef _WIN32
        const long limit = _getmaxstdio();
#else
        const long limit = ::sysconf(_SC_OPEN_MAX);
#endif
        // Leave file slots for standard streams, output, and runtime-owned files.
        if (limit < 0) return args_.merge_fan_in;
        return std::min(args_.merge_fan_in, static_cast<size_t>(std::max(2L, limit - 8)));
    }

    void merge_group(size_t number, size_t groups, size_t fan_in) {
        std::vector<fs::path> group;
        std::ostringstream inputs;
        size_t depth = 0;
        uint64_t total = 0;
        auto end = chunks_.begin();
        for (size_t i = 0; i < fan_in; ++i, ++end) {
            group.push_back(chunk_path(temp_root_, end->first));
            total += end->second.bytes;
            inputs << ' ' << end->first;
            depth = std::max(depth, end->second.depth + 1);
        }
        const uint64_t id = next_id_++;
        const auto path = chunk_path(temp_root_, id);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        const bool full = args_.columns == "full";
        progress_.phase("中间归并 " + std::to_string(number) + "/" + std::to_string(groups), total);
        merge_sorted_chunks(group, full, args_.dedupe_chunk_bytes,
            [&](const auto& r) { write_record_stream(out, r, full); },
            [&](uint64_t delta) { progress_.done += delta; });
        const auto bytes = static_cast<uint64_t>(out.tellp());
        out.close();
        if (args_.resume) {
            std::ostringstream s;
            s << "M " << bytes << ' ' << group.size() << inputs.str() << '\n';
            publish_metadata(commit_path(temp_root_, id), s.str());
        }
        chunks_.erase(chunks_.begin(), end);
        chunks_.emplace(id, SortedChunk{bytes, depth});
        for (const auto& p : group) fs::remove(p);
    }

    void write_summary(const Stats& stats, size_t file_count, uint64_t unique_total, size_t final_chunks, size_t merge_passes) {
        if (args_.no_summary || args_.summary.empty()) return;
        std::ostringstream s;
        double elapsed = elapsed_seconds();
        s << "{\n"
          << "  \"version\": \"" << json_escape(APP_VERSION) << "\",\n"
          << "  \"generated_at\": \"" << now_iso() << "\",\n"
          << "  \"mode\": \"abc-directory-dedupe-external-sort\",\n"
          << "  \"output\": \"" << json_escape(path_utf8(args_.output)) << "\",\n"
          << "  \"format\": \"" << args_.format << "\",\n"
          << "  \"parse_mode\": \"" << args_.parse_mode << "\",\n"
          << "  \"threads\": " << args_.threads << ",\n"
          << "  \"chunk_memory_bytes\": " << args_.dedupe_chunk_bytes << ",\n"
          << "  \"legacy_url_fields\": " << (legacy_url_fields_ ? "true" : "false") << ",\n"
          << "  \"merge_fan_in\": " << args_.merge_fan_in << ",\n"
          << "  \"final_chunks\": " << final_chunks << ",\n"
          << "  \"merge_passes\": " << merge_passes << ",\n"
          << "  \"files_matched_filters\": " << file_count << ",\n"
          << "  \"files_scanned\": " << stats.files_scanned.load() << ",\n"
          << "  \"bytes_scanned\": " << stats.bytes_scanned.load() << ",\n"
          << "  \"lines_read\": " << stats.candidate_lines.load() << ",\n"
          << "  \"skipped_lines\": " << stats.candidate_lines.load() - stats.parsed_triples.load() << ",\n"
          << "  \"parsed_triples_before_dedupe\": " << stats.parsed_triples.load() << ",\n"
          << "  \"unique_triples\": " << unique_total << ",\n"
          << "  \"written_results\": " << stats.written.load() << ",\n"
          << "  \"duplicates_removed\": " << stats.duplicates.load() << ",\n"
          << "  \"elapsed_seconds\": " << std::fixed << std::setprecision(3) << elapsed << "\n"
          << "}\n";
        save_summary(args_.summary, s.str());
    }

    Args args_;
    fs::path temp_root_;
    CheckpointDir checkpoint_;
    bool legacy_url_fields_ = false;
    TaskProgress& progress_;
    std::map<uint64_t, SortedChunk> chunks_;
    std::mutex chunk_mutex_;
    std::mutex error_mutex_;
    std::atomic<uint64_t> next_id_{0};
    std::atomic<bool> fatal_{false};
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

#include "txt_split.h"

struct TaskResult {
    Stats stats;
    std::string error, log_path, summary_path;
    double elapsed = 0;
};

static bool run_operation(const Args& args, TaskResult& result, TaskProgress& progress) {
    if (args.interactive)
        std::cout << (args.mode == Mode::Split ? "输出目录: " : "输出文件: ") << display_path(args.output) << '\n';
    if (same_file(args.output, progress.summary_path()) || same_file(args.summary, progress.summary_path()))
        throw std::invalid_argument("请为输出或摘要选择其他文件，rgs-summary.log 用于任务汇总。");
    validate_destinations(args);
    if (args.mode == Mode::Split) {
        split_txt(args, result.stats, progress);
        return true;
    }
    if (args.mode == Mode::Dedupe)
        return DirectoryDeduper(args, progress).run(result.stats, &result.error);
    return Scanner(args, progress).run(result.stats, &result.error);
}

static bool execute_task(Args& args, TaskResult& result, TaskProgress::Sink sink = {}) {
    const auto start = std::chrono::steady_clock::now();
    TaskProgress progress;
    bool ok = false;
    try {
        if (result.error.empty()) resolve_output(args);
    } catch (const std::exception& error) {
        result.error = exception_text(error);
    }
    progress.start(args, std::move(sink));
    progress.phase(result.error.empty() ? "准备任务" : "检查参数");
    try {
        if (result.error.empty()) ok = run_operation(args, result, progress);
    } catch (const std::exception& error) {
        result.error = exception_text(error);
    }
    result.elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (!ok) {
        result.error = diagnostic_utf8(result.error);
        if (progress.has_output()) result.error = "结果已写入 " + display_path(args.output) + "，后续步骤失败。 " + result.error;
    }
    progress.finish(args, ok, result.error, result.stats, result.elapsed);
    result.log_path = progress.log_path();
    result.summary_path = path_utf8(progress.summary_path());
    return ok;
}

static int run_cli_task(Args args, std::string setup_error = {}) {
    TaskResult result;
    const bool invalid = !setup_error.empty();
    result.error = std::move(setup_error);
    const bool ok = execute_task(args, result);
    if (!ok) {
        std::cerr << "错误 / Error: " << result.error << "\n";
        return invalid ? 2 : 1;
    }
    if (args.quiet) return 0;
    if (args.mode == Mode::Split) {
        std::cout << "TXT 分割完成，处理 " << result.stats.files_scanned << " 个文件，共 "
                  << result.stats.parts << " 份，超长行 " << result.stats.oversized_lines
                  << " 条，写入 " << result.stats.output_bytes << " 字节";
    } else {
        std::cout << (args.mode == Mode::Dedupe ? "独立去重完成" : "检索完成")
                  << ": written=" << result.stats.written << " parsed=" << result.stats.parsed_triples
                  << " matched=" << result.stats.field_hits << " dup=" << result.stats.duplicates;
        if (args.mode == Mode::Dedupe)
            std::cout << " 跳过 " << result.stats.candidate_lines.load() - result.stats.parsed_triples.load() << " 行";
        else
            std::cout << " 读取 " << result.stats.lines_read << " 行，候选 " << result.stats.candidate_lines
                      << " 行，候选解析失败 " << result.stats.candidate_lines.load() - result.stats.parsed_triples.load()
                      << " 行，输出列 " << args.columns;
    }
    std::cout << " elapsed=" << elapsed_text(result.elapsed) << "\noutput=" << display_path(args.output) << '\n';
    if (!result.summary_path.empty()) std::cout << "汇总日志: " << result.summary_path << '\n';
    return 0;
}

static void print_help() {
    std::cout << "rgs-native " << APP_VERSION << R"HELP(

用法 / Usage:
  rgs                 # 选择检索、独立去重、浏览器 GUI 或 TXT 分割
  rgs --menu          # 显示启动菜单
  rgs --version       # 显示构建版本
  rgs --cli           # 直接进入检索交互式
  rgs --dedupe        # 直接进入独立去重交互式
  rgs split           # 直接进入 TXT 分割向导，等同于 --split
  rgs --gui           # 打开本地浏览器 GUI
  rgs scan -p DATA -k KEY --field B -o result.csv --glob "*.txt"
  rgs dedupe -p DATA -o deduped.txt --format txt --glob "*.txt"
  rgs split -p deduped.txt --size 500M --output-dir ./parts

TXT 分割 / Split a file or a directory of TXT files at line boundaries:
  rgs split -p input.txt --size 1G -o ./parts --prefix data
  rgs split -p ./data --size 500M --output-dir ./parts
  -s, --size SIZE             每份上限，默认 1G。支持 B、K、M、G、T，纯数字按字节
      --prefix NAME           文件名前缀，默认取源文件主名，如 data.part000001.txt
  -o, --output DIR            分割输出目录，默认输入旁的 <主名或目录名>_split
      --no-recursive          目录模式只处理当前层，默认包含子目录
  目录中只处理 .txt，每个文件单独编号，保留子目录。指定前缀时使用 前缀_原名.part000001.txt。
  按原顺序保留完整行，超长单行独占一份。已有同名前缀的分片时会提示更换目录或前缀。

独立目录去重 / Standalone directory de-duplication:
  rgs dedupe                       # 进入去重交互式向导
  rgs --dedupe                     # 同上
  rgs dedupe -p ./data -o deduped.txt --format txt --parse urlpath --glob "*.txt"
  rgs --dedupe-only -p ./data -o deduped.csv --format csv --memory 512M

极速固定字符串检索 / Fast fixed-string examples:
  rgs scan -p ./data -k alice --field B -o result.csv --format csv --glob "*.txt"
  rgs scan -p ./data -k example.com --field A -o a.csv --columns abc
  rgs scan -p ./data --keyword-file keys.txt --field ANY -o out.csv --threads 8

参数 / Options:
  -p, --path PATH             文件或目录，可重复
  -k, --keyword KEY           关键词，可重复
      --keyword-file FILE     一行一个关键词
  -o, --output FILE           检索、去重的输出文件，支持按 .csv/.txt/.jsonl 推断格式
      --output-dir DIR        所有任务通用，自动创建输出目录。检索或去重可另用 -o 指定文件名
      --field ANY|A|B|C       检索字段，默认 B
      --format csv|txt|jsonl  检索默认 csv，去重默认 txt，已知扩展名随格式调整
      --columns COLUMNS       检索可选 a/b/ab/abc/full，独立去重可选 abc/full
                              默认 abc。CSV、JSONL 的 full 另写 file,line,source_line,matches
                              检索字段与输出列独立，去重始终按完整 A、B、C 判断
      --parse urlpath|url|simple  默认 urlpath。前两种识别网址、端口和邮箱边界，simple 按前两个冒号拆分
      --regex                 使用正则；固定字符串最快
      --ignore-case           ASCII 忽略大小写
      --no-dedupe             不按 A/B/C 去重
      --keep-matches          full 列时填充 matches，速度略慢
      --glob PATTERN          包含 glob，如 "*.txt"，可重复
      --exclude PATTERN       排除 glob/目录片段，可重复
      --max-filesize SIZE     跳过大文件，如 200M, 1G
      --limit N               最多写出 N 条唯一结果
      --memory SIZE           独立去重的排序总预算，所有线程共享，默认 512M
      --resume                独立去重保存断点；中断后重跑相同命令继续
      --temp-dir DIR          dedupe 模式临时 chunk 目录
      --merge-fan-in N        dedupe 模式每轮最多合并 chunk 数，默认 256
      --threads N             线程数，scan 默认 CPU 核数，dedupe 默认 1
      --summary FILE          写 summary JSON
      --quiet                 隐藏进度和完成提示，仍写详细日志及 rgs-summary.log
      --dedupe-only           独立目录去重模式，不进入 CLI/GUI，不需要关键词
      --self-test             运行内置测试

说明:
  scan 模式：内存映射文件 -> 按行候选过滤 -> A/B/C 解析 -> 字段匹配 -> 分片内存 set 严格去重 -> 流式写出。
  dedupe 模式：读取目录全部文件 -> 分块排序落盘 -> 外部归并排序 -> 按 A -> B -> C 去重 -> 写出。不会把全部记录放进内存。
)HELP";
}

template<typename T>
static T parse_number(std::string_view text, std::string_view name) {
    T value{};
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end)
        throw std::invalid_argument(std::string(name) + " 需要非负整数: " + std::string(text));
    return value;
}

static void parse_args(int argc, char** argv, Args& args) {
    const std::string first = argc > 1 ? argv[1] : "--menu";
    int start = 2;
    if (first == "--help" || first == "-h" || first == "help") args.mode = Mode::Help;
    else if (first == "--version") args.mode = Mode::Version;
    else if (first == "--self-test") args.mode = Mode::SelfTest;
    else if (first == "--menu" || first == "menu") args.mode = Mode::Menu;
    else if (first == "--gui" || first == "gui") args.mode = Mode::Gui;
    else if (first == "--cli" || first == "interactive" || first == "cli") args.interactive = true;
    else if (first == "split" || first == "--split") {
        args.mode = Mode::Split;
        args.interactive = argc == 2;
    } else if (first == "dedupe" || first == "dedup" || first == "unique" || first == "--dedupe" ||
               first == "--dedupe-only" || first == "--dedupe-cli" || first == "dedupe-cli") {
        args.mode = Mode::Dedupe;
        args.interactive = argc == 2;
    } else if (first != "scan") {
        start = 1; // Legacy scan syntax without a subcommand.
    }
    if (args.interactive || (args.mode != Mode::Scan && args.mode != Mode::Dedupe && args.mode != Mode::Split)) return;

    const bool scan = args.mode == Mode::Scan, split = args.mode == Mode::Split;
    for (int i = start; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&]() -> std::string {
            if (i + 1 >= argc || !*argv[i + 1]) throw std::invalid_argument("Missing value for " + a);
            return argv[++i];
        };
        if (a == "-h" || a == "--help") { args.mode = Mode::Help; return; }
        if (a == "-p" || a == "--path") args.paths.push_back(native_path(need()));
        else if (a == "-o" || a == "--output") args.output = native_path(need());
        else if (a == "--output-dir") args.output_dir = native_path(need());
        else if (a == "--quiet") args.quiet = true;
        else if (a == "--summary") { args.summary = native_path(need()); args.no_summary = false; }
        else if (a == "--no-summary") { args.summary.clear(); args.no_summary = true; }
        else if (split && (a == "--size" || a == "-s" || a == "--part-size")) args.split_size = need();
        else if (split && a == "--prefix") args.split_prefix = native_path(need());
        else if (split && a == "--no-recursive") args.split_recursive = false;
        else if (split && !a.starts_with("-")) args.paths.push_back(native_path(a));
        else if (split) throw std::invalid_argument("Unknown split option: " + a);
        else if (a == "--format") args.format = need();
        else if (a == "--columns" || a == "--abc-columns") args.columns = need();
        else if (a == "--parse" || a == "--abc-parse") args.parse_mode = need();
        else if (a == "--glob") args.include_globs.push_back(need());
        else if (a == "--exclude") args.exclude_globs.push_back(need());
        else if (a == "--max-filesize") args.max_filesize = parse_size(need());
        else if (a == "--limit") args.limit = parse_number<size_t>(need(), a);
        else if (a == "--threads") args.threads = parse_number<unsigned>(need(), a);
        else if (!scan && (a == "--memory" || a == "--dedupe-memory" || a == "--chunk-size"))
            args.dedupe_chunk_bytes = parse_size(need(), 1U << 20);
        else if (!scan && a == "--resume") args.resume = true;
        else if (!scan && a == "--temp-dir") args.temp_dir = native_path(need());
        else if (!scan && a == "--merge-fan-in") args.merge_fan_in = parse_number<size_t>(need(), a);
        else if (!scan) throw std::invalid_argument("Unknown dedupe option: " + a);
        else if (a == "-k" || a == "--keyword" || a == "--keywords") args.keywords.push_back(need());
        else if (a == "--keyword-file") args.keyword_files.push_back(native_path(need()));
        else if (a == "--field") args.field = need();
        else if (a == "--regex") args.regex = true;
        else if (a == "--ignore-case" || a == "-i") args.ignore_case = true;
        else if (a == "--case-sensitive") args.ignore_case = false;
        else if (a == "--dedupe") args.dedupe = true;
        else if (a == "--no-dedupe" || a == "--dedupe-none") args.dedupe = false;
        else if (a == "--keep-matches" || a == "--abc-keep-matches") args.keep_matches = true;
        else if (a == "--debug") args.debug = true;
        else if (a == "--progress-every") args.progress_every = parse_number<size_t>(need(), a);
        else throw std::invalid_argument("Unknown option: " + a);
    }
    for (const auto& file : args.keyword_files) {
        auto keywords = load_keywords_from_file(file);
        args.keywords.insert(args.keywords.end(), keywords.begin(), keywords.end());
    }
}

static std::string prompt_line(const std::string& label, const std::string& def = "") {
    std::cout << label;
    if (!def.empty()) std::cout << " [" << def << "]";
    std::cout << ": " << std::flush;
    std::string s;
    if (!std::getline(std::cin, s)) return def;
    s = trim_copy(s);
    if (s.empty()) return def;
    return s;
}

static bool prompt_bool(const std::string& label, bool def) {
    std::string d = def ? "Y/n" : "y/N";
    std::string s = lower_ascii(prompt_line(label + " (" + d + ")"));
    if (s.empty()) return def;
    return s == "y" || s == "yes" || s == "1" || s == "true" || s == "是";
}

static std::vector<std::string> prompt_multiline_keywords() {
    std::cout << "请输入关键词，一行一个；输入空行结束。\n";
    std::vector<std::string> ks;
    while (true) {
        std::cout << "keyword> " << std::flush;
        std::string s;
        if (!std::getline(std::cin, s)) break;
        s = trim_copy(s);
        if (s.empty()) break;
        ks.push_back(s);
    }
    return ks;
}

static void prompt_result_file(Args& args) {
    const auto fallback = default_output(args.mode);
    const auto destination = wizard_path(prompt_line("输出目录，可自动创建，留空用当前目录，也可填写完整文件路径"));
    std::error_code ec;
    if (fs::is_regular_file(destination, ec) ||
        (!output_format(destination).empty() && !fs::is_directory(destination, ec))) {
        args.output = destination;
        auto format = output_format(destination);
        if (format.empty()) format = output_format(fallback);
        args.format = lower_ascii(prompt_line("输出格式 csv/txt/jsonl，扩展名随格式调整", format));
    } else {
        args.output_dir = destination;
        auto name = args.mode == Mode::Scan
            ? wizard_path(prompt_line("输出文件名，留空按输出列命名，也可只填 csv/txt/jsonl"))
            : wizard_path(prompt_line("输出文件名，或只填格式 csv/txt/jsonl 使用默认文件名", fallback));
        auto fmt = lower_ascii(name);
        if (fmt == "csv" || fmt == "txt" || fmt == "jsonl") args.format = fmt;
        else args.output = name;
    }
    args.columns = prompt_line(args.mode == Mode::Scan
        ? "输出列 a/b/ab/abc/full，完整列请用 CSV 或 JSONL"
        : "输出列 abc/full，完整列请用 CSV 或 JSONL", "abc");
    args.parse_mode = lower_ascii(prompt_line("解析模式 urlpath/url/simple，网址和端口建议用 urlpath", "urlpath"));
}

static void prompt_scan(Args& args) {
    std::cout << "\n=== rgs-native 交互式检索 ===\n";
    args.paths = split_list(prompt_line("检索路径，多个文件或目录用 ; 分隔"), ';');
    for (auto& path : args.paths) path = wizard_path(path);
    const auto mode = prompt_line("关键词输入方式，1=单个或逗号分隔，2=多行", "1");
    if (mode == "2") args.keywords = prompt_multiline_keywords();
    else args.keywords = split_list(prompt_line("关键词，多个用逗号分隔"), ',');
    args.field = prompt_line("检索字段 ANY/A/B/C", "B");
    prompt_result_file(args);
    args.include_globs = split_list(prompt_line("包含文件，多个用 ; 分隔，* 表示全部", "*.txt"), ';');
    args.ignore_case = prompt_bool("忽略大小写", false);
    args.regex = prompt_bool("使用正则表达式", false);
    args.dedupe = prompt_bool("按 A/B/C 去重", true);
    args.threads = parse_number<unsigned>(prompt_line("线程数，0=CPU 核数", "0"), "线程数");
    args.limit = parse_number<size_t>(prompt_line("最多写出条数，0=不限", "0"), "写出条数");
}

static void prompt_dedupe(Args& args) {
    std::cout << "\n=== rgs-native 独立去重 ===\n"
              << "按 A、B、C 排序并去重。续跑时请沿用原输入、输出路径及分块设置。\n";
    args.paths = split_list(prompt_line("去重路径，多个文件或目录用 ; 分隔"), ';');
    for (auto& path : args.paths) path = wizard_path(path);
    prompt_result_file(args);
    args.include_globs = split_list(prompt_line("包含文件，多个用 ; 分隔，* 表示全部", "*.txt"), ';');
    args.exclude_globs = split_list(prompt_line("排除文件或目录，多个用 ; 分隔，空=不排除"), ';');
    const auto max_size = prompt_line("跳过超过此大小的文件，例如 1G，空=不限");
    if (!max_size.empty()) args.max_filesize = parse_size(max_size);
    args.dedupe_chunk_bytes = parse_size(prompt_line("排序内存总预算，线程共享，例如 512M 或 1G", "512M"), 1U << 20);
    args.resume = prompt_bool("保存断点，中断后使用相同设置继续", true);
    args.temp_dir = wizard_path(prompt_line("临时目录，空=输出目录或系统临时目录"));
    args.merge_fan_in = parse_number<size_t>(prompt_line("每轮最多合并分块数", "256"), "合并分块数");
    args.threads = parse_number<unsigned>(prompt_line("线程数，0=单线程", "0"), "线程数");
    args.limit = parse_number<size_t>(prompt_line("最多写出条数，0=不限，仍会读取并完成去重", "0"), "写出条数");
    if (prompt_bool("另外写出 JSON 摘要", false)) {
        auto resolved = args;
        resolve_output(resolved);
        args.no_summary = false;
        args.summary = wizard_path(prompt_line("摘要文件", path_utf8(resolved.output) + ".summary.json"));
    }
    args.quiet = prompt_bool("是否静默输出", false);
}

static void prompt_split(Args& args) {
    std::cout << "\n=== rgs-native TXT 按行分割 ===\n"
              << "按原顺序保留每一行和换行符。超过大小上限的单行会独占一份。\n";
    const auto input = wizard_path(prompt_line("输入 TXT 文件或目录，可直接拖入"));
    if (input.empty()) throw std::invalid_argument("请选择一个 TXT 文件或目录。");
    args.paths = {input};
    args.split_size = prompt_line("每份大小，例如 500M、1.5G，纯数字按字节", "1G");
    const fs::path source(input);
    const bool directory = fs::is_directory(source);
    const auto folder = default_split_dir(source, directory);
    args.output_dir = wizard_path(prompt_line("输出目录，可自动创建", path_utf8(folder)));
    if (directory) {
        args.split_prefix = wizard_path(prompt_line("统一前缀，可留空。每个 TXT 按 前缀_原名.part000001.txt 独立编号"));
        args.split_recursive = prompt_bool("包含子目录并保留目录层级", true);
    } else {
        args.split_prefix = wizard_path(prompt_line("分片文件名前缀，留空使用 " + path_utf8(source.stem()) + "，自动添加 .part000001.txt"));
    }
}

static int run_interactive(Mode mode) {
    Args args;
    args.mode = mode;
    args.interactive = true;
    std::string setup_error;
    try {
        if (mode == Mode::Split) prompt_split(args);
        else if (mode == Mode::Dedupe) prompt_dedupe(args);
        else prompt_scan(args);
    } catch (const std::exception& error) {
        setup_error = exception_text(error);
    }
    const int status = run_cli_task(std::move(args), std::move(setup_error));
#ifdef _WIN32
    DWORD console_mode;
    if (status != 0 && GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &console_mode)) {
        std::cerr << "按 Enter 键退出。" << std::flush;
        std::string line;
        std::getline(std::cin, line);
    }
#endif
    return status;
}

static std::string url_decode(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == '+') out.push_back(' ');
        else if (c == '%' && i + 2 < in.size()) {
            auto hex = [](char x) -> int {
                if (x >= '0' && x <= '9') return x - '0';
                if (x >= 'a' && x <= 'f') return x - 'a' + 10;
                if (x >= 'A' && x <= 'F') return x - 'A' + 10;
                return -1;
            };
            int a = hex(in[i + 1]), b = hex(in[i + 2]);
            if (a >= 0 && b >= 0) { out.push_back(static_cast<char>((a << 4) | b)); i += 2; }
            else out.push_back(c);
        } else out.push_back(c);
    }
    return out;
}

static std::unordered_map<std::string, std::string> parse_form(std::string_view body) {
    std::unordered_map<std::string, std::string> m;
    size_t pos = 0;
    while (pos <= body.size()) {
        size_t amp = body.find('&', pos);
        std::string_view part = body.substr(pos, amp == std::string_view::npos ? body.size() - pos : amp - pos);
        size_t eq = part.find('=');
        if (eq != std::string_view::npos) {
            m[url_decode(part.substr(0, eq))] = url_decode(part.substr(eq + 1));
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    return m;
}

static std::string html_escape(std::string_view v) {
    std::string out;
    for (char ch : v) {
        switch (ch) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default: out.push_back(ch);
        }
    }
    return out;
}

#include "gui_page.h"

#ifdef _WIN32
using socket_t = SOCKET;
static void close_socket(socket_t s) { closesocket(s); }
#else
using socket_t = int;
static void close_socket(socket_t s) { close(s); }
#endif

static bool send_all(socket_t s, const std::string& data) {
    const char* p = data.data();
    size_t left = data.size();
    while (left > 0) {
#ifdef _WIN32
        int n = send(s, p, static_cast<int>(std::min<size_t>(left, 1 << 20)), 0);
#else
        ssize_t n = send(s, p, left, 0);
#endif
        if (n <= 0) return false;
        p += n;
        left -= static_cast<size_t>(n);
    }
    return true;
}

static void http_response(socket_t client, const std::string& body, const std::string& content_type = "text/html; charset=utf-8") {
    std::ostringstream os;
    os << "HTTP/1.1 200 OK\r\nContent-Type: " << content_type << "\r\nContent-Length: " << body.size()
       << "\r\nConnection: close\r\n\r\n" << body;
    send_all(client, os.str());
}

static void open_browser(int port) {
    std::string url = "http://127.0.0.1:" + std::to_string(port) + "/";
#ifdef _WIN32
    std::string cmd = "start \"\" \"" + url + "\"";
#elif __APPLE__
    std::string cmd = "open \"" + url + "\"";
#else
    std::string cmd = "xdg-open \"" + url + "\" >/dev/null 2>&1 &";
#endif
    int browser_rc = std::system(cmd.c_str());
    (void)browser_rc;
}

static void args_from_form(const std::unordered_map<std::string, std::string>& f, Args& a) {
    auto get = [&](const std::string& k, const std::string& d = "") -> std::string {
        auto it = f.find(k);
        if (it == f.end() || trim_copy(it->second).empty()) return d;
        return trim_copy(it->second);
    };
    const auto mode = get("task", "scan");
    if (mode == "split") a.mode = Mode::Split;
    else if (mode == "dedupe") a.mode = Mode::Dedupe;
    else if (mode != "scan") throw std::invalid_argument("请选择检索、独立去重或 TXT 分割。");
    a.quiet = true;
    a.output_dir = wizard_path(get("output_dir"));
    a.output = wizard_path(get("output"));
    if (a.mode == Mode::Split) {
        a.paths = {wizard_path(get("paths"))};
        a.split_prefix = wizard_path(get("prefix"));
        a.split_size = get("size", "1G");
        a.split_recursive = !f.contains("no_recursive");
        return;
    }
    a.paths = split_list(get("paths"), ';');
    for (auto& path : a.paths) path = wizard_path(path);
    a.keywords = split_list(get("keywords"), ',');
    a.field = get("field", "B");
    a.format = get("format");
    a.columns = get("columns", "abc");
    a.parse_mode = get("parse", "urlpath");
    a.include_globs = split_list(get("glob", "*.txt"), ';');
    a.ignore_case = f.count("ignore_case") > 0;
    a.regex = f.count("regex") > 0;
    a.dedupe = f.count("no_dedupe") == 0;
    a.threads = parse_number<unsigned>(get("threads", "0"), "线程数");
    a.limit = parse_number<size_t>(get("limit", "0"), "输出条数");
    if (a.mode == Mode::Dedupe) {
        a.resume = f.count("resume") > 0;
        a.temp_dir = wizard_path(get("temp_dir"));
        a.dedupe_chunk_bytes = parse_size(get("memory", "512M"), 1U << 20);
    }
}

static bool send_gui_event(socket_t client, const std::string& json) {
    std::ostringstream chunk;
    chunk << std::hex << json.size() + 1 << "\r\n" << json << "\n\r\n";
    return send_all(client, chunk.str());
}

static void run_gui_task(socket_t client, const std::unordered_map<std::string, std::string>& form) {
    const bool live = form.contains("live");
    TaskProgress::Sink sink;
    if (live) {
        // Closing the page or suspending the browser must not stop a long-running job.
#ifdef _WIN32
        DWORD timeout = 1000;
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
        timeval timeout{1, 0};
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#endif
        send_all(client, "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson; charset=utf-8\r\n"
                         "Transfer-Encoding: chunked\r\nCache-Control: no-store\r\n"
                         "X-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n");
        sink = [client](const std::string& line, uint64_t done, uint64_t total) {
            return send_gui_event(client, "{\"progress\":\"" + json_escape(line) + "\",\"done\":" +
                                  std::to_string(done) + ",\"total\":" + std::to_string(total) + "}");
        };
    }
    bool ok = false;
    std::ostringstream message;
    try {
        Args args;
        TaskResult result;
        try {
            args_from_form(form, args);
        } catch (const std::exception& error) {
            result.error = exception_text(error);
        }
        ok = execute_task(args, result, std::move(sink));
        const auto& stats = result.stats;
        if (!ok) {
            message << result.error;
        } else {
            message << "输出位置  " << display_path(args.output) << "\n";
            if (args.mode == Mode::Split)
                message << "处理文件  " << stats.files_scanned << "    分片数量  " << stats.parts
                        << "    超长行  " << stats.oversized_lines << "\n";
            else
                message << "扫描文件  " << stats.files_scanned << "    写出  " << stats.written
                        << " 行    去除重复  " << stats.duplicates << " 行\n";
            if (args.mode == Mode::Dedupe)
                message << "读取行数  " << stats.candidate_lines << "    跳过空行或无效行  "
                        << stats.candidate_lines.load() - stats.parsed_triples.load() << "\n";
            else if (args.mode == Mode::Scan)
                message << "读取行数  " << stats.lines_read << "    候选行  " << stats.candidate_lines
                        << "    候选解析失败  " << stats.candidate_lines.load() - stats.parsed_triples.load()
                        << "    输出列  " << args.columns << "\n";
            message << "写入字节  " << stats.output_bytes << "    耗时  " << elapsed_text(result.elapsed);
        }
        message << "\n任务日志  " << (result.log_path.empty() ? "写入失败" : result.log_path)
                << "\n汇总日志  " << (result.summary_path.empty() ? "写入失败" : result.summary_path);
    } catch (const std::exception& error) {
        ok = false;
        message << exception_text(error);
    }
    if (live) {
        send_gui_event(client, std::string("{\"ok\":") + (ok ? "true" : "false") +
                               ",\"message\":\"" + json_escape(message.str()) + "\"}");
        send_all(client, "0\r\n\r\n");
    } else {
        http_response(client, std::string("<meta charset='utf-8'><h1>") + (ok ? "完成" : "失败") +
                              "</h1><pre>" + html_escape(message.str()) + "</pre><a href='/'>返回</a>");
    }
}

static void process_request(socket_t client) {
    std::string req;
    char buf[8192];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 1024 * 1024) {
#ifdef _WIN32
        int n = recv(client, buf, sizeof(buf), 0);
#else
        ssize_t n = recv(client, buf, sizeof(buf), 0);
#endif
        if (n <= 0) return;
        req.append(buf, buf + n);
    }
    size_t header_end = req.find("\r\n\r\n");
    if (header_end == std::string::npos) return;
    std::string header = req.substr(0, header_end);
    std::string first_line = header.substr(0, header.find("\r\n"));
    size_t content_length = 0;
    std::istringstream hs(header);
    std::string line;
    while (std::getline(hs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string low = lower_ascii(line);
        if (starts_with(low, "content-length:")) {
            content_length = parse_number<size_t>(trim_view(line.substr(15)), "Content-Length");
            if (content_length > (1U << 20)) throw std::invalid_argument("表单过大。");
        }
    }
    std::string body = req.substr(header_end + 4);
    while (body.size() < content_length) {
#ifdef _WIN32
        int n = recv(client, buf, sizeof(buf), 0);
#else
        ssize_t n = recv(client, buf, sizeof(buf), 0);
#endif
        if (n <= 0) break;
        body.append(buf, buf + n);
    }
    if (body.size() < content_length) return;
    if (starts_with(first_line, "GET / ") || starts_with(first_line, "GET /HTTP")) {
        http_response(client, gui_home_html());
    } else if (starts_with(first_line, "POST /split-info ")) {
        const fs::path source = wizard_path(parse_form(body).at("source"));
        const bool directory = fs::is_directory(source);
        const auto output = default_split_dir(source, directory);
        http_response(client, std::string("{\"directory\":") + (directory ? "true" : "false") +
                      ",\"output\":\"" + json_escape(display_path(output)) + "\"}", "application/json; charset=utf-8");
    } else if (starts_with(first_line, "POST /run ")) {
        run_gui_task(client, parse_form(body));
    } else {
        http_response(client, "Not found", "text/plain; charset=utf-8");
    }
}

static void handle_client(socket_t client) {
    try {
        process_request(client);
    } catch (const std::exception& error) {
        http_response(client, "<meta charset='utf-8'><h1>失败</h1><pre>" + html_escape(exception_text(error)) +
                              "</pre><a href='/'>返回</a>");
    }
    close_socket(client);
}

static int run_gui_server() {
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    socket_t server_fd = socket(AF_INET, SOCK_STREAM, 0);
#ifdef _WIN32
    if (server_fd == INVALID_SOCKET) { std::cerr << "socket failed\n"; return 1; }
#else
    if (server_fd < 0) { std::cerr << "socket failed\n"; return 1; }
#endif
    int opt = 1;
#ifdef _WIN32
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
#else
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#endif
    int port = 17627;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (; port < 17700; ++port) {
        addr.sin_port = htons(static_cast<uint16_t>(port));
        if (bind(server_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) break;
    }
    if (port >= 17700) { std::cerr << "Cannot bind localhost port\n"; return 1; }
    if (listen(server_fd, 16) != 0) { std::cerr << "listen failed\n"; return 1; }
    std::cout << "GUI running at http://127.0.0.1:" << port << "/\n";
    std::cout << "Press Ctrl+C to stop.\n" << std::flush;
    open_browser(port);
    while (true) {
        sockaddr_in caddr{};
#ifdef _WIN32
        int clen = sizeof(caddr);
        socket_t client = accept(server_fd, reinterpret_cast<sockaddr*>(&caddr), &clen);
        if (client == INVALID_SOCKET) continue;
#else
        socklen_t clen = sizeof(caddr);
        socket_t client = accept(server_fd, reinterpret_cast<sockaddr*>(&caddr), &clen);
        if (client < 0) continue;
#endif
        std::thread(handle_client, client).detach();
    }
}

static int run_start_menu() {
    while (true) {
        std::cout << "\n=== rgs-native " << APP_VERSION << " ===\n"
                  << "1) CLI 交互式极速检索\n"
                  << "2) 独立交互式去重\n"
                  << "3) GUI 浏览器界面\n"
                  << "4) TXT 按行分割\n"
                  << "q) 退出\n"
                  << "请选择 [1]: " << std::flush;
        std::string s;
        if (!std::getline(std::cin, s)) return 0;
        s = trim_copy(lower_ascii(s));
        if (s.empty() || s == "1" || s == "cli" || s == "c") return run_interactive(Mode::Scan);
        if (s == "2" || s == "dedupe" || s == "dedup" || s == "unique" || s == "d") return run_interactive(Mode::Dedupe);
        if (s == "3" || s == "gui" || s == "g") return run_gui_server();
        if (s == "4" || s == "split" || s == "s") return run_interactive(Mode::Split);
        if (s == "q" || s == "quit" || s == "exit") return 0;
        std::cout << "无效输入，请输入 1、2、3、4 或 q。\n" << std::flush;
    }
}

static int self_test() {
    if (progress_time(59) != "59s" || progress_time(60) != "1m 00s" || progress_time(4176) != "69m 36s") {
        std::cerr << "progress time formatting failed\n";
        return 1;
    }
    if (normalize_field_for_output("  part  A ") != "part  A" ||
        normalize_field_for_output("\xEF\xBB\xBF\tpart\r\nA\xE2\x80\x8B") != "part A") {
        std::cerr << "field normalization failed\n";
        return 1;
    }
    struct Case { std::string line; std::string a,b,c; std::string mode; };
    std::vector<Case> cases = {
        {"example.test:8080:station:time:12", "example.test:8080", "station", "time:12", "urlpath"},
        {"example.test:8080:station:time:12", "example.test", "8080", "station:time:12", "simple"},
        {"example.test://sensor:reading", "example.test", "//sensor", "reading", "urlpath"},
        {"https://[::1]:8888/a:b:reports@example.test:12:30", "https://[::1]:8888/a:b", "reports@example.test", "12:30", "url"},
        {"https://example.test/path:user1:pass1", "https://example.test/path", "user1", "pass1", "urlpath"},
        {"https://example.test/path/:user2:pa:ss:2", "https://example.test/path/", "user2", "pa:ss:2", "urlpath"},
        {"https://example.test:8443/path:user3:pass3", "https://example.test:8443/path", "user3", "pass3", "urlpath"},
        {"https://www.kenhub.com/:Cloud Link - TG-ABC:def", "https://www.kenhub.com/", "Cloud Link - TG-ABC", "def", "urlpath"},
        {"plainA:plainB:plainC:tail", "plainA", "plainB", "plainC:tail", "simple"},
    };
    for (const auto& c : cases) {
        auto got = parse_triple(c.line, c.mode);
        if (!got || got->a != c.a || got->b != c.b || got->c != c.c) {
            std::cerr << "parse failed: " << c.line << "\n";
            return 1;
        }
    }
    fs::path tmp = fs::temp_directory_path() / ("rgs_native_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(tmp);
    fs::path sample = tmp / "sample.txt";
    {
        std::ofstream f(sample, std::ios::binary);
        f << "https://alpha.test/login:Alice:one\n";
        f << "https://alpha.test/login:Alice:one\n";
        f << "https://alpha.test/login:Bob:two\n";
        f << "https://beta.test:8443/path:Carol:three:tail\n";
        f << "not-a-triple\n";
    }
    Args a;
    a.paths.push_back(sample.string());
    a.keywords.push_back("Alice");
    a.field = "B";
    a.output = (tmp / "out.csv").string();
    a.format = "csv";
    a.columns = "abc";
    a.parse_mode = "urlpath";
    a.quiet = true;
    a.no_summary = true;
    Stats st;
    std::string err;
    TaskProgress progress;
    Scanner sc(a, progress);
    if (!sc.run(st, &err) || st.written.load() != 1 || st.duplicates.load() != 1) {
        std::cerr << "scan failed: " << err << " written=" << st.written.load() << " dup=" << st.duplicates.load() << "\n";
        return 1;
    }
    std::ifstream in(a.output, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(in)), {});
    if (content.find("https://alpha.test/login,Alice,one") == std::string::npos) {
        std::cerr << "output content failed\n";
        return 1;
    }

    // Strict de-dupe regression: fields may contain the old separator/control byte.
    // The key must remain exact and collision-free.
    fs::path tricky = tmp / "tricky.txt";
    {
        std::ofstream f(tricky, std::ios::binary);
        f << "plain" << char(0x1f) << "A:needle:one\n";
        f << "plain" << char(0x1f) << "A:needle:one\n";
        f << "plain:needle" << char(0x1f) << "A:one\n";
    }
    Args b;
    b.paths.push_back(tricky.string());
    b.keywords.push_back("needle");
    b.field = "B";
    b.output = (tmp / "tricky.csv").string();
    b.format = "csv";
    b.columns = "abc";
    b.parse_mode = "simple";
    b.quiet = true;
    b.no_summary = true;
    Stats st2;
    Scanner sc2(b, progress);
    if (!sc2.run(st2, &err) || st2.written.load() != 2 || st2.duplicates.load() != 1) {
        std::cerr << "strict dedupe failed: " << err << " written=" << st2.written.load()
                  << " dup=" << st2.duplicates.load() << "\n";
        return 1;
    }

    // Regression: output inside input directory must be skipped. Otherwise old
    // output lines can feed back into a new scan and create duplicates.
    fs::path sample2 = tmp / "sample2.txt";
    fs::path out2 = tmp / "results.txt";
    {
        std::ofstream f(sample2, std::ios::binary);
        f << "https://gamma.test/login:Alice:fresh\n";
    }
    {
        std::ofstream f(out2, std::ios::binary);
        for (int i = 0; i < 50; ++i) f << "https://gamma.test/login:Alice:old-output\n";
    }
    Args c;
    c.paths.push_back(tmp.string());
    c.keywords.push_back("Alice");
    c.field = "B";
    c.output = out2.string();
    c.format = "txt";
    c.columns = "abc";
    c.parse_mode = "urlpath";
    c.quiet = true;
    c.no_summary = true;
    Stats st3;
    std::string err3;
    Scanner sc3(c, progress);
    if (!sc3.run(st3, &err3) || st3.written.load() != 2 || st3.duplicates.load() != 1) {
        std::cerr << "output self-scan skip failed: " << err3 << " written=" << st3.written.load()
                  << " dup=" << st3.duplicates.load() << "\n";
        return 1;
    }

    // Standalone directory de-duplication: read all files first, then sort by
    // A -> B -> C and remove exact A/B/C duplicates.
    fs::path d1 = tmp / "dedupe_1.txt";
    fs::path d2 = tmp / "dedupe_2.txt";
    const std::string large_field((1U << 20) + 1, 'w');
    {
        std::ofstream f1(d1, std::ios::binary);
        f1 << "https://z.test/:bob:3\n";
        f1 << "https://a.test/:alice:1\n";
        f1 << "https://a.test/:alice:1\n";
        std::ofstream f2(d2, std::ios::binary);
        f2 << "https://a.test/:alice:2\n";
        f2 << "https://a.test/:alice:1\n";
        f2 << "https://c.test/:writer:" << large_field << '\n';
    }
    Args da;
    da.mode = Mode::Dedupe;
    da.paths.push_back(tmp.string());
    da.output = (tmp / "deduped.txt").string();
    da.format = "txt";
    da.columns = "abc";
    da.parse_mode = "urlpath";
    da.dedupe_chunk_bytes = 512;
    da.merge_fan_in = 2;
    da.quiet = true;
    da.no_summary = true;
    da.include_globs.push_back("dedupe_*.txt");
    Stats dst;
    std::string derr;
    DirectoryDeduper dd(da, progress);
    if (!dd.run(dst, &derr) || dst.written.load() != 4 || dst.duplicates.load() != 2) {
        std::cerr << "standalone dedupe failed: " << derr << " written=" << dst.written.load()
                  << " dup=" << dst.duplicates.load() << "\n";
        return 1;
    }
    std::ifstream din(da.output, std::ios::binary);
    std::string dcontent((std::istreambuf_iterator<char>(din)), {});
    std::string expected_order = "https://a.test/:alice:1\nhttps://a.test/:alice:2\nhttps://c.test/:writer:"
                               + large_field + "\nhttps://z.test/:bob:3\n";
    if (dcontent != expected_order) {
        std::cerr << "standalone dedupe order/content failed\n";
        return 1;
    }

    const std::string long_field(257, 'x');
    const std::vector<fs::path> parts{tmp / "left.bin", tmp / "right.bin"};
    for (size_t i = 0; i < parts.size(); ++i) {
        std::ofstream part(parts[i], std::ios::binary);
        for (const std::string key : {"a", "b", "c"}) {
            DedupeRecord row{key, long_field, "v", std::to_string(i), long_field + key, i + 1};
            if (!write_record_stream(part, row, true)) return 1;
        }
    }
    std::string keys;
    bool full_ok = true;
    uint64_t merged_bytes = 0;
    const auto distinct = merge_sorted_chunks(parts, true, 128, [&](const ChunkRow& row) {
        keys += row.a;
        full_ok &= row.b == long_field && row.c == "v" && row.file == "0" && row.line == 1 &&
                   row.source_line == long_field + std::string(row.a);
    }, [&](uint64_t bytes) { merged_bytes += bytes; });
    if (distinct != 3 || keys != "abc" || !full_ok ||
        merged_bytes != fs::file_size(parts[0]) + fs::file_size(parts[1])) {
        std::cerr << "cross-buffer merge failed\n";
        return 1;
    }

    std::error_code ec;
    fs::remove_all(tmp, ec);
    std::cout << "self-test ok\n";
    return 0;
}

int main(int argc, char** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
    std::ios::sync_with_stdio(false);
    std::cin.tie(&std::cout);
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;
    try {
#ifdef _WIN32
        // The narrow CRT argv can lose Chinese characters before the CLI parser sees them.
        auto wide = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (!wide) throw std::runtime_error("无法读取 Windows 命令行。");
        std::vector<std::string> utf8(argc);
        std::vector<char*> arguments(argc);
        for (int i = 0; i < argc; ++i) {
            utf8[i] = path_utf8(wide[i]);
            arguments[i] = utf8[i].data();
        }
        LocalFree(wide);
        argv = arguments.data();
#endif
        Args args;
        try {
            parse_args(argc, argv, args);
        } catch (const std::exception& error) {
            return run_cli_task(std::move(args), exception_text(error));
        }
        if (args.mode == Mode::Help) { print_help(); return 0; }
        if (args.mode == Mode::Version) { std::cout << "rgs-native " << APP_VERSION << '\n'; return 0; }
        if (args.mode == Mode::SelfTest) return self_test();
        if (args.mode == Mode::Menu) return run_start_menu();
        if (args.mode == Mode::Gui) return run_gui_server();
        if (args.interactive) return run_interactive(args.mode);
        return run_cli_task(std::move(args));
    } catch (const std::exception& error) {
        std::cerr << "错误 / Error: " << exception_text(error) << '\n';
        return 2;
    }
}
