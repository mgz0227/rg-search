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

static bool is_split_part(const fs::path& name, const std::string& prefix) {
    auto file = path_utf8(name);
    auto begin = path_utf8(prefix) + ".part";
#ifdef _WIN32
    file = lower_ascii(file);
    begin = lower_ascii(begin);
#endif
    if (!file.starts_with(begin) || !file.ends_with(".txt") || file.size() <= begin.size() + 4) return false;
    return file.find_first_not_of("0123456789", begin.size()) == file.size() - 4;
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

static void split_txt(const Args& args, Stats& stats, TaskProgress& progress) {
    if (args.paths.size() != 1 || args.paths.front().empty())
        throw std::invalid_argument("TXT 分割需要一个输入文件。");
    const fs::path source(args.paths.front()), dir(args.output);
    const auto& prefix = args.split_prefix;
    if (prefix.empty() || prefix == "." || prefix == ".." || path_utf8(prefix).find_first_of("/\\:<>\"|?*") != std::string::npos)
        throw std::invalid_argument("分片前缀只填写文件名，目录请单独设置。");
    const uint64_t limit = parse_size(args.split_size);
    if (!limit) throw std::invalid_argument("分片大小必须大于 0。");
    if (!fs::is_regular_file(source)) throw std::runtime_error("请选择有效的 TXT 文件: " + path_utf8(source));
    const auto modified = fs::last_write_time(source);
    const auto size = fs::file_size(source);
    std::ifstream input(source, std::ios::binary);
    if (!input) throw std::runtime_error("无法打开输入文件: " + path_utf8(source));
    LineBoundaries boundaries(source, size);
    fs::create_directories(dir);
    if (!args.summary.empty() && same_file(dir, fs::absolute(args.summary).parent_path()) &&
        is_split_part(fs::path(args.summary).filename(), prefix))
        throw std::invalid_argument("摘要文件名与分片冲突。");
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (is_split_part(entry.path().filename(), prefix))
            throw std::runtime_error("已有同名前缀的分片，请更换目录或前缀: " + path_utf8(entry.path()));
    }

    // Any two consecutive parts together exceed the limit. Pad enough digits to sort by name.
    const int digits = std::max(6, static_cast<int>(std::to_string(2 * (size / limit) + 1).size()));
    const auto staging = make_temp_output_path(dir / ".rgs-split");
    if (!fs::create_directory(staging)) throw std::runtime_error("无法创建临时目录: " + path_utf8(staging));
    auto staged = [&](uint64_t i) { return staging / split_filename(prefix, i, digits); };
    auto target = [&](uint64_t i) { return dir / split_filename(prefix, i, digits); };
    uint64_t published = 0;
    try {
        progress.phase("按行分割", size);
        std::vector<char> buffer(std::min<uint64_t>(4ULL << 20, size));
        uint64_t pos = 0;
        while (pos < size) {
            const auto end = boundaries.next(pos, limit);
            const auto bytes = end - pos;
            const auto temp = staged(stats.parts + 1);
            std::ofstream part(temp, std::ios::binary);
            if (!part) throw std::runtime_error("无法创建分片: " + path_utf8(temp));
            while (pos < end) {
                const auto n = std::min<uint64_t>(buffer.size(), end - pos);
                if (!input.read(buffer.data(), n)) throw std::runtime_error("读取输入文件失败: " + path_utf8(source));
                if (!part.write(buffer.data(), n)) throw std::runtime_error("写入分片失败: " + path_utf8(temp));
                pos += n;
                progress.done = pos;
            }
            part.close();
            if (!part) throw std::runtime_error("分片写入未完成: " + path_utf8(temp));
            if (bytes > limit) ++stats.oversized_lines;
            progress.written = ++stats.parts;
            progress.output_bytes = pos;
            stats.bytes_scanned = pos;
            stats.output_bytes = pos;
        }
        stats.files_scanned = 1;
        progress.phase("校验并提交分片");
        if (fs::file_size(source) != size || fs::last_write_time(source) != modified)
            throw std::runtime_error("分割过程中源文件已改变，已取消输出。");
        for (uint64_t i = 1; i <= stats.parts; ++i) {
            publish_part(staged(i), target(i));
            published = i;
        }
    } catch (...) {
        std::error_code ec;
        for (uint64_t i = 1; i <= published; ++i) fs::remove(target(i), ec);
        fs::remove_all(staging, ec);
        throw;
    }
    progress.published();
    fs::remove_all(staging);
    if (!args.no_summary && !args.summary.empty()) {
        progress.phase("写入摘要");
        std::ostringstream json;
        json << "{\n  \"version\": \"" << json_escape(APP_VERSION) << "\",\n"
             << "  \"mode\": \"split\",\n  \"input\": \"" << json_escape(path_utf8(source)) << "\",\n"
             << "  \"output\": \"" << json_escape(path_utf8(dir)) << "\",\n"
             << "  \"prefix\": \"" << json_escape(path_utf8(prefix)) << "\",\n"
             << "  \"part_size_bytes\": " << limit << ",\n  \"bytes_written\": " << stats.output_bytes
             << ",\n  \"parts\": " << stats.parts << ",\n  \"oversized_lines\": " << stats.oversized_lines << "\n}\n";
        save_summary(args.summary, json.str());
    }
    progress.phase("完成");
}
