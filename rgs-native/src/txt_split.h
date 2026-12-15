// Probe near each size limit. The copy stream stays sequential, even for a multi-GB line.
class LineBoundaries {
public:
    LineBoundaries(const fs::path& path, uint64_t size) : file_(path, std::ios::binary), size_(size) {
        if (!file_) throw std::runtime_error("无法读取输入文件: " + path_utf8(path));
        if (size < 2) return;
        const auto head = window(0);
        if (head.starts_with(std::string_view("\xff\xfe\0\0", 4))) width_ = 4;
        else if (head.starts_with(std::string_view("\0\0\xfe\xff", 4))) { width_ = 4; big_endian_ = true; }
        else if (head.starts_with("\xff\xfe")) width_ = 2;
        else if (head.starts_with("\xfe\xff")) { width_ = 2; big_endian_ = true; }
    }

    uint64_t next(uint64_t start, uint64_t limit) {
        if (size_ - start <= limit) return size_;
        const auto target = (start + limit) / width_ * width_;
        for (auto pos = target; pos > start; pos -= width_)
            if (line_ends_at(pos)) return pos;
        // The first line alone exceeds the limit. Keep it whole in its own part.
        for (auto pos = target + width_; pos < size_; pos += width_)
            if (line_ends_at(pos)) return pos;
        return size_;
    }

private:
    std::string_view window(uint64_t offset) {
        if (offset < base_ || offset - base_ >= length_) {
            base_ = offset / buffer_.size() * buffer_.size();
            length_ = std::min<uint64_t>(buffer_.size(), size_ - base_);
            file_.seekg(static_cast<std::streamoff>(base_));
            if (!file_.read(buffer_.data(), length_)) throw std::runtime_error("读取分割边界失败，输入文件可能已改变。");
        }
        return {buffer_.data() + (offset - base_), static_cast<size_t>(length_ - (offset - base_))};
    }

    char delimiter(uint64_t offset) {
        const auto bytes = window(offset);
        if (width_ == 1) return bytes.front();
        if (bytes.size() < width_) return 0;
        const unsigned low = big_endian_ ? width_ - 1 : 0;
        for (unsigned i = 0; i < width_; ++i)
            if (i != low && bytes[i] != 0) return 0;
        return bytes[low];
    }

    bool line_ends_at(uint64_t pos) {
        const char ch = delimiter(pos - width_);
        return ch == '\n' || (ch == '\r' && delimiter(pos) != '\n');
    }

    std::ifstream file_;
    std::array<char, 64 * 1024> buffer_;
    uint64_t size_, base_ = 0, length_ = 0;
    unsigned width_ = 1;
    bool big_endian_ = false;
};

static std::string split_filename(const std::string& prefix, uint64_t index, int digits) {
    std::ostringstream name;
    name << prefix << ".part" << std::setfill('0') << std::setw(digits) << index << ".txt";
    return name.str();
}

static std::string split_name_key(const fs::path& filename) {
#ifdef _WIN32
    return lower_ascii(path_utf8(filename));
#else
    return path_utf8(filename);
#endif
}

static bool is_split_part(const fs::path& name, const std::unordered_set<std::string>& prefixes) {
    const auto file = split_name_key(name);
    const auto pos = file.rfind(".part");
    return pos != file.npos && file.ends_with(".txt") && file.size() > pos + 9 &&
           file.find_first_not_of("0123456789", pos + 5) == file.size() - 4 &&
           prefixes.contains(file.substr(0, pos));
}

// Unlike a result file, a set of parts must never replace an earlier set.
static void publish_part(const fs::path& source, const fs::path& target) {
#ifdef _WIN32
    if (!MoveFileExW(source.c_str(), target.c_str(), 0))
        throw fs::filesystem_error("Cannot publish split file", source, target,
                                   std::error_code(GetLastError(), std::system_category()));
#else
    fs::create_hard_link(source, target);
#endif
}

struct SplitFile {
    fs::path source, folder;
    std::string prefix;
    uint64_t size;
    fs::file_time_type modified;
    int digits;
    uint64_t parts = 0, oversized = 0, published = 0;

    fs::path target(uint64_t part) const {
        return folder / split_filename(prefix, part, digits);
    }
};

// Resolve every name and check existing sets before writing any part of the batch.
static std::vector<SplitFile> plan_split(const Args& args, uint64_t limit, TaskProgress& progress) {
    const fs::path root(args.paths.front()), output(args.output);
    const auto& prefix = args.split_prefix;
    if (prefix == "." || prefix == ".." || path_utf8(prefix).find_first_of("/\\:<>\"|?*") != std::string::npos)
        throw std::invalid_argument("分片前缀只填写文件名，目录请单独设置。");
    std::vector<SplitFile> files;
    std::map<fs::path, std::unordered_set<std::string>> destinations;
    auto add = [&](const fs::path& source) {
        if (same_file(source, args.summary))
            throw std::invalid_argument("摘要不能覆盖输入文件: " + path_utf8(source));
        auto folder = output;
        auto name = prefix;
        if (args.split_directory) {
            const auto relative = source.lexically_relative(root).parent_path();
            if (!relative.empty()) folder /= relative;
            if (!name.empty()) name += "_";
            name += source.stem().string();
        }
        if (!destinations[folder].insert(split_name_key(name)).second)
            throw std::invalid_argument("多个输入文件的分片名称冲突: " + path_utf8(source));
        const auto size = fs::file_size(source);
        // Two consecutive parts together exceed the limit. Pad enough digits to sort by name.
        const int digits = std::max(6, static_cast<int>(std::to_string(2 * (size / limit) + 1).size()));
        files.push_back({source, folder, name, size, fs::last_write_time(source), digits});
        progress.matched = files.size();
    };
    if (args.split_directory) {
        progress.phase("枚举输入文件");
        if (same_file(root, output))
            throw std::invalid_argument("输入目录和输出目录不能相同，请选择单独的输出目录。");
        for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
            const auto& path = it->path();
            if (it->is_symlink()) {
                it.disable_recursion_pending();
            } else if (it->is_directory()) {
                if (!args.split_recursive || skip_input_subdirectory(path) || same_file(path, output))
                    it.disable_recursion_pending();
            } else if (output_format(path) == "txt" && it->is_regular_file()) {
                add(path);
            }
        }
        if (files.empty()) throw std::runtime_error("输入目录中没有找到 TXT 文件: " + path_utf8(root));
        std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.source < b.source; });
    } else {
        if (!fs::is_regular_file(root)) throw std::runtime_error("请选择有效的 TXT 文件或目录: " + path_utf8(root));
        add(root);
    }
    for (const auto& [folder, prefixes] : destinations) {
        if (!args.summary.empty() && same_file(folder, fs::absolute(args.summary).parent_path()) &&
            is_split_part(fs::path(args.summary).filename(), prefixes))
            throw std::invalid_argument("摘要文件名与分片冲突。");
        if (!fs::exists(folder)) continue;
        for (const auto& entry : fs::directory_iterator(folder)) {
            if (is_split_part(entry.path().filename(), prefixes))
                throw std::runtime_error("已有同名前缀的分片，请更换目录或前缀: " + path_utf8(entry.path()));
        }
    }
    return files;
}

static void stage_split_file(SplitFile& file, uint64_t limit, const fs::path& staging, std::vector<char>& buffer,
                             Stats& stats, TaskProgress& progress) {
    std::ifstream input(file.source, std::ios::binary);
    if (!input) throw std::runtime_error("无法打开输入文件: " + path_utf8(file.source));
    std::optional<LineBoundaries> boundaries;
    if (file.size > limit) boundaries.emplace(file.source, file.size);
    const uint64_t base = stats.output_bytes;
    uint64_t pos = 0;
    while (pos < file.size) {
        const auto end = boundaries ? boundaries->next(pos, limit) : file.size;
        const auto bytes = end - pos;
        const auto temp = staging / std::to_string(stats.parts + 1);
        std::ofstream part(temp, std::ios::binary);
        if (!part) throw std::runtime_error("无法创建分片: " + path_utf8(temp));
        while (pos < end) {
            const auto n = std::min<uint64_t>(buffer.size(), end - pos);
            if (!input.read(buffer.data(), n)) throw std::runtime_error("读取输入文件失败: " + path_utf8(file.source));
            if (!part.write(buffer.data(), n)) throw std::runtime_error("写入分片失败: " + path_utf8(temp));
            pos += n;
            progress.done = base + pos;
        }
        part.close();
        if (!part) throw std::runtime_error("分片写入未完成: " + path_utf8(temp));
        if (bytes > limit) {
            ++file.oversized;
            ++stats.oversized_lines;
        }
        ++file.parts;
        progress.written = ++stats.parts;
        stats.output_bytes = base + pos;
        stats.bytes_scanned = stats.output_bytes;
        progress.output_bytes = stats.output_bytes;
    }
    progress.files = ++stats.files_scanned;
}

static void split_txt(const Args& args, Stats& stats, TaskProgress& progress) {
    const uint64_t limit = parse_size(args.split_size);
    if (!limit) throw std::invalid_argument("分片大小必须大于 0。");
    auto files = plan_split(args, limit, progress);
    uint64_t total = 0;
    for (const auto& file : files) {
        if (file.size > UINT64_MAX - total) throw std::runtime_error("输入总大小超出范围。");
        total += file.size;
    }

    const fs::path dir(args.output);
    fs::create_directories(dir);
    const auto staging = make_temp_output_path(dir / ".rgs-split");
    if (!fs::create_directory(staging)) throw std::runtime_error("无法创建临时目录: " + path_utf8(staging));
    try {
        progress.phase("按行分割", total);
        std::vector<char> buffer(std::min<uint64_t>(4ULL << 20, total));
        for (auto& file : files) stage_split_file(file, limit, staging, buffer, stats, progress);

        progress.phase("校验并提交分片");
        for (const auto& file : files) {
            if (fs::file_size(file.source) != file.size || fs::last_write_time(file.source) != file.modified)
                throw std::runtime_error("分割过程中源文件已改变，已取消输出: " + path_utf8(file.source));
        }
        uint64_t index = 0;
        for (auto& file : files) {
            if (!file.parts) continue;
            if (file.folder != dir) fs::create_directories(file.folder);
            for (uint64_t i = 1; i <= file.parts; ++i) {
                publish_part(staging / std::to_string(++index), file.target(i));
                file.published = i;
            }
        }
    } catch (...) {
        std::error_code ec;
        for (const auto& file : files)
            for (uint64_t i = 1; i <= file.published; ++i) fs::remove(file.target(i), ec);
        fs::remove_all(staging, ec);
        throw;
    }
    progress.published();
    fs::remove_all(staging);
    if (!args.no_summary && !args.summary.empty()) {
        progress.phase("写入摘要");
        std::ostringstream json;
        json << "{\n  \"version\": \"" << json_escape(APP_VERSION) << "\",\n"
             << "  \"mode\": \"split\",\n  \"input\": \"" << json_escape(path_utf8(args.paths.front())) << "\",\n"
             << "  \"output\": \"" << json_escape(path_utf8(dir)) << "\",\n"
             << "  \"prefix\": \"" << json_escape(path_utf8(args.split_prefix)) << "\",\n"
             << "  \"part_size_bytes\": " << limit << ",\n  \"bytes_written\": " << stats.output_bytes
             << ",\n  \"files_scanned\": " << stats.files_scanned << ",\n  \"parts\": " << stats.parts
             << ",\n  \"oversized_lines\": " << stats.oversized_lines;
        if (args.split_directory) {
            json << ",\n  \"files\": [";
            bool first = true;
            for (const auto& file : files) {
                json << (first ? "\n" : ",\n") << "    {\"input\":\"" << json_escape(path_utf8(file.source))
                     << "\",\"output\":\"" << json_escape(path_utf8(file.folder))
                     << "\",\"prefix\":\"" << json_escape(path_utf8(file.prefix))
                     << "\",\"bytes_written\":" << file.size << ",\"parts\":" << file.parts
                     << ",\"oversized_lines\":" << file.oversized << "}";
                first = false;
            }
            json << "\n  ]";
        }
        json << "\n}\n";
        save_summary(args.summary, json.str());
    }
    progress.phase("完成");
}
