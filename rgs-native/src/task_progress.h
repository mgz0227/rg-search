#ifndef _WIN32
#include <sys/ioctl.h>
#endif

static std::string progress_time(uint64_t seconds) {
    if (seconds < 60) return std::to_string(seconds) + "s";
    return std::to_string(seconds / 60) + "m " + (seconds % 60 < 10 ? "0" : "") +
           std::to_string(seconds % 60) + "s";
}

static std::string elapsed_text(double seconds) {
    if (seconds >= 60) return progress_time(static_cast<uint64_t>(seconds));
    std::ostringstream text;
    text << std::fixed << std::setprecision(3) << seconds << 's';
    return text.str();
}

static std::string result_counts(Mode mode, const Stats& stats) {
    std::ostringstream text;
    if (mode == Mode::Split) {
        text << "parts=" << stats.parts << " oversized_lines=" << stats.oversized_lines;
    } else {
        text << "written=" << stats.written << " parsed=" << stats.parsed_triples
             << " duplicates=" << stats.duplicates;
        if (mode == Mode::Scan)
            text << " matched=" << stats.field_hits << " lines=" << stats.lines_read
                 << " candidates=" << stats.candidate_lines << " skipped_candidates="
                 << stats.candidate_lines.load() - stats.parsed_triples.load();
        else text << " lines=" << stats.candidate_lines << " skipped_lines="
                  << stats.candidate_lines.load() - stats.parsed_triples.load();
    }
    text << " files=" << stats.files_scanned << " input_bytes=" << stats.bytes_scanned
         << " output_bytes=" << stats.output_bytes << " errors=" << stats.errors;
    return text.str();
}

static std::string log_line(std::string text) {
    for (char& ch : text)
        if (ch == '\r' || ch == '\n') ch = ' ';
    return text;
}

// Write each record with a single append, including when separate processes finish together.
static bool append_task_summary(const fs::path& path, const std::string& line) {
#ifdef _WIN32
    const auto file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr) && written == line.size();
    return CloseHandle(file) && ok;
#else
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (file < 0) return false;
    const auto written = ::write(file, line.data(), line.size());
    return ::close(file) == 0 && written == static_cast<ssize_t>(line.size());
#endif
}

// Phase changes and timed reports share a mutex. Workers update byte counters in batches.
class TaskProgress {
public:
    using Sink = std::function<bool(const std::string&, uint64_t, uint64_t)>;

    void start(const Args& args, Sink sink = {}) {
        sink_ = std::move(sink);
        quiet_ = args.quiet;
        mode_ = args.mode;
        if (mode_ == Mode::Scan) { task_ = "scan"; label_ = "检索"; }
        if (mode_ == Mode::Split) { task_ = "split"; label_ = "分割"; }
        std::error_code ec;
        const auto dir = executable_directory(ec);
        if (!dir.empty()) {
            summary_ = dir / "rgs-summary.log";
            auto stamp = now_iso();
            std::replace(stamp.begin(), stamp.end(), ':', '-');
            const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
            const auto path = dir / (task_ + "-" + stamp + "-" + std::to_string(current_process_id_number()) +
                                     "-" + std::to_string(tick) + ".log");
            log_path_ = path_utf8(path);
            log_.open(path, std::ios::binary | std::ios::app);
            if (!log_) ec.assign(errno, std::generic_category());
        }
        if (log_.is_open()) {
            log_event("START", "开始 pid=" + std::to_string(current_process_id_number()) +
                      " output=" + display_path(args.output) + " format=" + args.format +
                      " resume=" + (args.resume ? "yes" : "no"));
            if (!quiet_) std::cerr << label_ << "日志: " << log_path_ << '\n';
        } else {
            std::cerr << "警告: 无法在程序目录创建" << label_ << "日志 " << log_path_
                      << (ec ? " " + diagnostic_utf8(ec.message()) : "") << '\n';
            log_path_.clear();
            if (quiet_ && !sink_) return;
        }
        worker_ = std::jthread([this](std::stop_token stop) {
            std::unique_lock lock(mutex_);
            while (!stop.stop_requested()) {
                wake_.wait_for(lock, stop, std::chrono::seconds(5), [] { return false; });
                if (!stop.stop_requested() && !phase_.empty())
                    print(std::chrono::steady_clock::now() - last_log_ >= std::chrono::minutes(1));
            }
        });
    }

    const fs::path& summary_path() const { return summary_; }
    const std::string& log_path() const { return log_path_; }
    bool has_output() const { return published_; }

    void report() {
        std::lock_guard lock(mutex_);
        if (!quiet_ && !phase_.empty()) print(false);
    }

    void phase(std::string name, uint64_t total = 0, uint64_t already_done = 0) {
        if (!worker_.joinable()) return;
        std::lock_guard lock(mutex_);
        if (!phase_.empty() && (total_ || phase_ == "枚举输入文件"))
            print(true, !live_);
        phase_ = std::move(name);
        total_ = total;
        initial_ = done = already_done;
        started_ = std::chrono::steady_clock::now();
        print(true);
    }

    void resumed(size_t count) {
        std::lock_guard lock(mutex_);
        log_event("RESUMED", "恢复断点 chunks=" + std::to_string(count));
        if (quiet_) return;
        end_line();
        std::cerr << "Resuming dedupe: sorted chunks=" << count << '\n';
    }

    void published() {
        std::lock_guard lock(mutex_);
        published_ = true;
        log_event("PUBLISHED", std::string("结果文件已提交 ") + (mode_ == Mode::Split ? "parts=" : "written=") +
                  std::to_string(written.load()) +
                  " bytes=" + std::to_string(output_bytes.load()));
    }

    void finish(const Args& args, bool ok, const std::string& error, const Stats& stats, double elapsed) {
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        end_line();
        const std::string event = ok ? "COMPLETED" : "FAILED";
        std::string detail = label_ + (ok ? "已完成 " : "失败 ");
        if (!ok) detail += "phase=" + phase_ + " published=" + (published_ ? "yes " : "no ");
        detail += result_counts(mode_, stats) + " elapsed=" + elapsed_text(elapsed);
        if (mode_ == Mode::Scan && ok) detail += " columns=" + args.columns;
        if (!ok) detail += " error=" + error;
        log_event(event, detail);
        if (summary_.empty()) return;
        auto line = "rgs-native " + now_iso() + " " + event + " task=" + task_ + " " + detail +
                    " format=" + args.format + " output=" + display_path(args.output);
        if (args.paths.size() == 1) line += " input=" + display_path(args.paths.front());
        else line += " input_paths=" + std::to_string(args.paths.size());
        if (mode_ == Mode::Split) line += " prefix=" + path_utf8(args.split_prefix) + " size=" + args.split_size;
        if (!args.summary.empty()) line += " summary=" + display_path(args.summary);
        if (!log_path_.empty()) line += " log=" + log_path_;
        std::error_code ec;
        if ((fs::exists(summary_, ec) && (!fs::is_regular_file(summary_, ec) ||
             (fs::file_size(summary_, ec) && !is_task_log(summary_)))) ||
            !append_task_summary(summary_, log_line(line) + '\n')) {
            std::cerr << "警告: 无法追加任务汇总日志 " << path_utf8(summary_) << '\n';
            summary_.clear();
        }
    }

    std::atomic<uint64_t> done{0}, files{0}, chunks{0}, sorting{0}, spilling{0}, written{0}, output_bytes{0};
    std::atomic<uint64_t> matched{0};
private:
    void log_event(std::string_view event, std::string_view detail) {
        if (!log_.is_open()) return;
        log_ << now_iso() << ' ' << event << ' ' << log_line(std::string(detail)) << std::endl;
        if (!log_) {
            log_.close();
            end_line();
            std::cerr << "警告: 日志写入失败 " << log_path_ << '\n';
            log_path_.clear();
        }
    }

    static int terminal_width() {
#ifdef _WIN32
        CONSOLE_SCREEN_BUFFER_INFO info;
        if (GetConsoleScreenBufferInfo(GetStdHandle(STD_ERROR_HANDLE), &info))
            return info.srWindow.Right - info.srWindow.Left + 1;
#else
        if (isatty(STDERR_FILENO)) {
            struct winsize size{};
            return ioctl(STDERR_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col ? size.ws_col : 80;
        }
#endif
        return 0;
    }

    // Our status labels are ASCII or full-width Chinese. Keep entire UTF-8 characters.
    static size_t fit(std::string_view text, size_t limit, size_t& cells) {
        size_t i = 0;
        cells = 0;
        while (i < text.size()) {
            const size_t width = static_cast<unsigned char>(text[i]) < 128 ? 1 : 2;
            if (cells + width > limit) break;
            cells += width;
            do { ++i; } while (i < text.size() && (static_cast<unsigned char>(text[i]) & 0xc0) == 0x80);
        }
        return i;
    }

    void end_line() {
        if (live_) std::cerr << '\n';
        live_ = false;
        previous_cells_ = 0;
    }

    void print(bool log_now, bool console = true) {
        if (!log_now && quiet_ && !sink_) return;
        auto secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
        uint64_t bytes = done.load();
        double speed = secs > 0 ? (bytes - initial_) / secs : 0;
        const auto elapsed = progress_time(static_cast<uint64_t>(secs));
        const auto eta = speed > 0 && bytes < total_ ? progress_time(static_cast<uint64_t>((total_ - bytes) / speed)) : "";
        std::ostringstream s;
        const bool input_phase = phase_ == "扫描" || mode_ == Mode::Split;
        s << '[' << label_ << "] " << phase_ << std::fixed << std::setprecision(1);
        if (total_) {
            s << ' ' << 100.0 * bytes / total_ << (input_phase ? "% 输入已读 " : "% 分块已读 ")
              << bytes / 1048576.0 << '/'
              << total_ / 1048576.0 << " MiB " << speed / 1048576.0 << " MiB/s";
            if (!eta.empty()) s << " ETA " << eta;
        }
        if (phase_ == "枚举输入文件") s << " 已匹配 " << matched << " 个文件";
        else if (mode_ == Mode::Split) {
            if (matched > 1) s << " 文件 " << files << '/' << matched;
            s << " 已分 " << written << " 份";
        }
        else if (mode_ == Mode::Scan) s << " 文件 " << files << '/' << matched << " 已写 " << written << " 行";
        else if (phase_ == "扫描") {
            s << " 文件 " << files << '/' << matched << " 分块 " << chunks
              << " 排序中 " << sorting << " 落盘中 " << spilling;
        } else if (phase_ == "最终回写") {
            const double mib = output_bytes.load() / 1048576.0;
            s << " 已写 " << written << " 行 / " << mib << " MiB"
              << " 写速 " << (secs > 0 ? mib / secs : 0) << " MiB/s";
        }
        s << " 用时 " << elapsed;
        std::string line = s.str();
        if (log_now) {
            log_event("PROGRESS", line);
            last_log_ = std::chrono::steady_clock::now();
        }
        if (sink_ && !sink_(line, bytes, total_)) sink_ = {};
        if (quiet_ || !console) return;
        const int columns = terminal_width();
        if (columns <= 0) {
            std::cerr << line << '\n';
            return;
        }
        const size_t limit = static_cast<size_t>(columns - 1); // Writing in the last cell can wrap.
        size_t cells;
        if (fit(line, limit, cells) < line.size()) {
            line = phase_.substr(0, fit(phase_, limit, cells));
            auto field = [&](const auto&... parts) {
                std::ostringstream out;
                out << std::fixed << std::setprecision(1) << ' ';
                (out << ... << parts);
                const auto value = out.str();
                size_t width;
                if (fit(value, limit - cells, width) == value.size()) {
                    line += value;
                    cells += width;
                }
            };
            if (total_) field(100.0 * bytes / total_, '%');
            const bool gib = total_ >= (1ULL << 30);
            const double unit = gib ? 1073741824.0 : 1048576.0;
            const char* suffix = gib ? "GiB" : "MiB";
            if (phase_ == "最终回写") {
                field("已写", output_bytes.load() / unit, suffix);
                field("写速", secs > 0 ? output_bytes.load() / 1048576.0 / secs : 0, "MiB/s");
            }
            if (!eta.empty()) field("剩", eta);
            field("用时", elapsed);
            if (total_) field(input_phase ? "输入" : "分块", bytes / unit, '/', total_ / unit, suffix);
            if (phase_ == "枚举输入文件") field("文件", matched.load());
            if (mode_ == Mode::Split) {
                if (matched > 1 && phase_ != "枚举输入文件") field("文件", files.load(), '/', matched.load());
                field("已分", written.load(), "份");
            }
            else if (mode_ == Mode::Scan) field("已写", written.load(), "行");
            else if (phase_ == "扫描") {
                field("文件", files.load(), '/', matched.load());
                field("分块", chunks.load());
                field("排序", sorting.load());
                field("落盘", spilling.load());
            } else if (phase_ == "最终回写") {
                field(written.load(), "行");
            }
            if (total_) field("读", speed / 1048576.0, "MiB/s");
        }
        std::string frame(1, '\r');
        frame += line;
        const size_t erase_to = std::min(previous_cells_, limit);
        if (erase_to > cells) frame.append(erase_to - cells, ' ');
        frame += '\r';
        std::cerr << frame;
        previous_cells_ = cells;
        live_ = true;
    }

    mutable std::mutex mutex_;
    std::condition_variable_any wake_;
    Sink sink_;
    std::string phase_;
    Mode mode_ = Mode::Dedupe;
    std::string task_ = "dedupe", label_ = "去重";
    fs::path summary_;
    std::ofstream log_;
    std::string log_path_;
    bool quiet_ = false, published_ = false;
    std::chrono::steady_clock::time_point last_log_{};
    size_t previous_cells_ = 0;
    bool live_ = false;
    uint64_t total_ = 0, initial_ = 0;
    std::chrono::steady_clock::time_point started_{};
    std::jthread worker_; // Joins before the condition variable and counters are destroyed.
};
