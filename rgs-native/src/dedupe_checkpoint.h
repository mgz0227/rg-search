// Each commit describes one closed chunk. A merge commit supersedes its input
// chunks, so recovery can replay metadata without rereading sorted records.
struct ScanCursor {
    size_t file = 0;
    uint64_t offset = 0, line = 0;
    uint64_t lines = 0, parsed = 0, files = 0, bytes = 0;
    uint64_t sequence = 0;
};

struct SortedChunk {
    uint64_t bytes;
    size_t depth;
};

static void publish_metadata(const fs::path& path, const std::string& data) {
    fs::path part = path;
    part += ".part";
    std::ofstream out(part, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.close();
    if (!out) throw std::runtime_error("Cannot write checkpoint: " + part.string());
    replace_file(part, path);
}

// Never mix rows parsed with different field boundaries in one merge.
static bool legacy_url_checkpoint(const fs::path& root, const std::string& mode) {
    if (mode == "simple") return false;
    std::ifstream in(root / "inputs", std::ios::binary);
    std::string header, path, columns, parser;
    return std::getline(in, header) && header == "rgs-dedupe-checkpoint-v1" &&
           (in >> std::quoted(path) >> columns >> parser) && parser == mode;
}

static std::string input_snapshot(const Args& args, const std::vector<fs::path>& files, bool legacy_url_fields) {
    std::ostringstream s;
    s << "rgs-dedupe-checkpoint-v1\n" << std::quoted(normalized_path_key(args.output)) << '\n'
      << args.columns << ' ' << args.parse_mode << (args.parse_mode == "simple" || legacy_url_fields ? "" : "-v2")
      << ' ' << args.format << ' ' << args.limit << ' '
      << args.threads << ' ' << args.merge_fan_in << ' ' << args.dedupe_chunk_bytes << '\n';
    for (const auto& p : files) {
        const auto mtime = fs::last_write_time(p).time_since_epoch();
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(mtime);
        s << std::quoted(normalized_path_key(p)) << ' ' << std::quoted(p.generic_string()) << ' '
          << fs::file_size(p) << ' ' << seconds.count() << ' '
          << static_cast<int64_t>((mtime - seconds).count()) << '\n';
    }
    return s.str();
}

static fs::path chunk_path(const fs::path& root, uint64_t id) {
    return root / ("chunk_" + std::to_string(id) + ".bin");
}

static fs::path commit_path(const fs::path& root, uint64_t id) {
    return root / ("commit_" + std::to_string(id));
}

static uint64_t restore_checkpoint(const fs::path& root, const std::string& snapshot,
                                   const std::vector<fs::path>& files, std::vector<ScanCursor>& cursors,
                                   std::map<uint64_t, SortedChunk>& active) {
    const fs::path inputs = root / "inputs";
    std::vector<uint64_t> commits;
    for (const auto& entry : fs::directory_iterator(root)) {
        std::string name = entry.path().filename().string();
        if (name.starts_with("commit_") && !name.ends_with(".part"))
            commits.push_back(std::stoull(name.substr(7)));
    }
    if (fs::exists(inputs)) {
        std::ifstream in(inputs, std::ios::binary);
        if (!in) throw std::runtime_error("Cannot open checkpoint inventory: " + inputs.string());
        std::string saved(std::istreambuf_iterator<char>(in), {});
        if (saved != snapshot) {
            std::istringstream old(std::move(saved)), current(snapshot);
            std::string old_version, version, old_path, path, old_options, options;
            if (!std::getline(old, old_version) || !std::getline(current, version) || old_version != version ||
                !(old >> std::quoted(old_path)) || !(current >> std::quoted(path)))
                throw std::runtime_error("Invalid checkpoint inventory: " + inputs.string());
            if (old_path != path)
                throw std::runtime_error("Checkpoint output path changed.\n原输出: " + old_path +
                    "\n本次输出: " + path + "\n续跑时请在输出文件一栏填入原输出的完整路径 (-o)。");
            std::getline(old >> std::ws, old_options);
            std::getline(current >> std::ws, options);
            if (old_options != options)
                throw std::runtime_error("Checkpoint options changed (columns parse format limit threads merge-fan-in memory-bytes)."
                    "\n原设置: " + old_options + "\n本次设置: " + options);
            throw std::runtime_error("Checkpoint input files changed (path, size or modification time): " + inputs.string());
        }
    } else {
        if (!commits.empty()) throw std::runtime_error("Missing checkpoint input inventory");
        publish_metadata(inputs, snapshot);
    }
    std::sort(commits.begin(), commits.end());
    for (const auto id : commits) {
        const auto path = commit_path(root, id);
        auto invalid = [&] { return std::runtime_error("Invalid checkpoint: " + path.string()); };
        std::ifstream in(path, std::ios::binary);
        char kind;
        uint64_t size;
        if (!(in >> kind >> size)) throw invalid();
        size_t depth = 0;
        if (kind == 'S') {
            size_t lane;
            ScanCursor progress;
            if (!(in >> lane >> progress.sequence >> progress.file >> progress.offset >> progress.line
                     >> progress.lines >> progress.parsed >> progress.files >> progress.bytes)
                || lane >= cursors.size()) throw invalid();
            const auto& previous = cursors[lane];
            if (progress.sequence != previous.sequence + 1
                || progress.file % cursors.size() != lane || progress.file < previous.file
                || (progress.file == previous.file && progress.offset < previous.offset)
                || progress.file >= files.size() + cursors.size()
                || progress.lines < previous.lines || progress.parsed < previous.parsed
                || progress.parsed > progress.lines
                || (progress.file >= files.size() && (progress.offset || progress.line))
                || (progress.offset && progress.offset > fs::file_size(files.at(progress.file))))
                throw invalid();
            cursors[lane] = progress;
        } else if (kind == 'M') {
            size_t count;
            if (!size || !(in >> count) || count < 2 || count > active.size()) throw invalid();
            for (size_t i = 0; i < count; ++i) {
                uint64_t old;
                if (!(in >> old) || !active.count(old)) throw invalid();
                depth = std::max(depth, active.at(old).depth + 1);
                active.erase(old);
            }
        } else throw invalid();
        if ((in >> std::ws).peek() != EOF) throw invalid();
        if (size) active.emplace(id, SortedChunk{size, depth});
    }
    for (auto [id, chunk] : active) {
        auto path = chunk_path(root, id);
        if (fs::file_size(path) != chunk.bytes)
            throw std::runtime_error("Checkpoint chunk size mismatch: " + path.string());
    }
    // A stopped process can leave an unpublished chunk or superseded inputs.
    for (const auto& entry : fs::directory_iterator(root)) {
        const auto name = entry.path().filename().string();
        if (name.starts_with("chunk_") && !active.count(std::stoull(name.substr(6))))
            fs::remove(entry.path());
    }
    return commits.empty() ? 0 : commits.back() + 1;
}
