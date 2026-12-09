// Phase changes and timed reports share a mutex. Workers update byte counters in batches.
class DedupeProgress {
public:
    void start() {
        worker_ = std::jthread([this](std::stop_token stop) {
            std::unique_lock lock(mutex_);
            while (!stop.stop_requested()) {
                wake_.wait_for(lock, stop, std::chrono::seconds(5), [] { return false; });
                if (!stop.stop_requested() && !phase_.empty()) print();
            }
        });
    }

    void phase(std::string name, uint64_t total = 0, uint64_t already_done = 0) {
        if (!worker_.joinable()) return;
        std::lock_guard lock(mutex_);
        if (!phase_.empty()) print();
        phase_ = std::move(name);
        total_ = total;
        initial_ = done = already_done;
        started_ = std::chrono::steady_clock::now();
        print();
    }

    std::atomic<uint64_t> done{0}, files{0}, chunks{0}, sorting{0}, spilling{0}, written{0}, output_bytes{0};
    std::atomic<uint64_t> matched{0};
private:
    void print() const {
        auto secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
        uint64_t bytes = done.load();
        double speed = secs > 0 ? (bytes - initial_) / secs : 0;
        std::ostringstream s;
        s << "[去重] " << phase_ << std::fixed << std::setprecision(1);
        if (total_) {
            s << ' ' << 100.0 * bytes / total_ << "% (" << bytes / 1048576.0 << '/'
              << total_ / 1048576.0 << " MiB) " << speed / 1048576.0 << " MiB/s";
            if (speed > 0 && bytes < total_) s << " ETA " << uint64_t((total_ - bytes) / speed) << 's';
        }
        if (phase_ == "枚举输入文件") s << " 已匹配 " << matched << " 个文件";
        else if (phase_ == "扫描") {
            s << " 文件 " << files << '/' << matched << " 分块 " << chunks
              << " 排序中 " << sorting << " 落盘中 " << spilling;
        } else if (phase_ == "最终回写") {
            const double mib = output_bytes.load() / 1048576.0;
            s << " 已写 " << written << " 行 / " << mib << " MiB"
              << " 写速 " << (secs > 0 ? mib / secs : 0) << " MiB/s";
        }
        s << " 用时 " << uint64_t(secs) << "s\n";
        std::cerr << s.str();
    }

    mutable std::mutex mutex_;
    std::condition_variable_any wake_;
    std::string phase_;
    uint64_t total_ = 0, initial_ = 0;
    std::chrono::steady_clock::time_point started_{};
    std::jthread worker_; // Joins before the condition variable and counters are destroyed.
};
