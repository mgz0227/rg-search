// The wizard, CLI and browser all resolve names before opening a writer or checkpoint.
static std::string output_format(const fs::path& path) {
    const auto ext = lower_ascii(path_utf8(path.extension()));
    if (ext == ".csv" || ext == ".txt" || ext == ".jsonl") return ext.substr(1);
    return {};
}

static std::string default_output(Mode mode) {
    return mode == Mode::Dedupe ? "rg_abc_deduped.txt" : "rg_abc_results.csv";
}

static fs::path checkpoint_path(const fs::path& output, const std::string& temp_dir) {
    const auto base = temp_dir.empty() ? output.parent_path() : fs::path(temp_dir);
    return base / (output.filename().string() + ".rgs-resume");
}

static bool same_file(const fs::path& a, const fs::path& b) {
    if (a.empty() || b.empty()) return false;
    std::error_code ec;
    return same_path_key(a, b) || fs::equivalent(a, b, ec);
}

static void resolve_output(Args& args) {
    fs::path path(args.output);
    if (args.mode == Mode::Split) {
        if (!args.output_dir.empty() && !path.empty())
            throw std::invalid_argument("分割时 -o 和 --output-dir 只需指定一个输出目录。");
        if (!args.output_dir.empty()) path = args.output_dir;
        if (!args.paths.empty()) {
            const fs::path source(args.paths.front());
            if (path.empty()) path = source.parent_path() / (source.stem().string() + "_split");
            if (args.split_prefix.empty()) args.split_prefix = source.stem().string();
            else if (output_format(args.split_prefix) == "txt") args.split_prefix.resize(args.split_prefix.size() - 4);
        }
        args.output = path.string();
        args.format = "txt";
        return;
    }

    const auto fallback = default_output(args.mode);
    std::error_code ec;
    if (!args.output_dir.empty()) {
        if (!path.empty() && (path != path.filename() || path == "." || path == ".."))
            throw std::invalid_argument("使用 --output-dir 时，-o 只填写文件名。");
        path = fs::path(args.output_dir) / (path.empty() ? fs::path(fallback) : path);
    } else if (path.empty()) {
        path = fallback;
    } else if (!path.has_filename() || ((args.interactive || output_format(path).empty()) && fs::is_directory(path, ec))) {
        path /= fallback;
    }

    const auto ext = output_format(path);
    const bool explicit_format = !args.format.empty();
    if (explicit_format) args.format = lower_ascii(args.format);
    else args.format = ext.empty() ? output_format(fallback) : ext;
    if (args.format != "csv" && args.format != "txt" && args.format != "jsonl")
        throw std::invalid_argument("输出格式必须是 csv、txt 或 jsonl。");

    const auto original = path;
    if ((!ext.empty() && ext != args.format) || (path.extension().empty() && !fs::exists(path, ec)))
        path.replace_extension(args.format);

    // Older versions could write CSV to the default .txt path (and vice versa).
    if (args.mode == Mode::Dedupe && args.resume) {
        const auto legacy = checkpoint_path(original, args.temp_dir) / "inputs";
        if ((path == original || !fs::exists(checkpoint_path(path, args.temp_dir) / "inputs", ec)) &&
            fs::exists(legacy, ec)) {
            path = original;
            if (!explicit_format) {
                std::ifstream in(legacy, std::ios::binary);
                std::string header, previous, columns, parse, format;
                if (std::getline(in, header) && header == "rgs-dedupe-checkpoint-v1" &&
                    (in >> std::quoted(previous) >> columns >> parse >> format) &&
                    (format == "csv" || format == "txt" || format == "jsonl")) args.format = format;
            }
        }
    }
    // An inferred extension must not silently replace a different, existing file.
    if (path != original && !args.output.empty() && fs::is_regular_file(path, ec) &&
        !(args.mode == Mode::Dedupe && args.resume && fs::exists(checkpoint_path(path, args.temp_dir) / "inputs", ec)))
        throw std::invalid_argument("调整扩展名后的文件已存在，请更换名称，或明确填写这个文件名以覆盖: " + path_utf8(path));
    args.output = path.string();
}

static void validate_destinations(const Args& args) {
    if (same_file(args.output, args.summary))
        throw std::runtime_error("Output and summary require different files.");
    auto protect = [&](const std::string& input) {
        std::error_code ec;
        if (!fs::is_regular_file(input, ec)) return;
        if (same_file(input, args.output) || same_file(input, args.summary))
            throw std::runtime_error("输出文件和摘要不能覆盖输入文件: " + path_utf8(input));
    };
    for (const auto& input : args.paths) protect(input);
    for (const auto& path : args.keyword_files) protect(path);
}

static void save_summary(const fs::path& path, const std::string& text) {
    const auto temp = make_temp_output_path(path);
    try {
        if (!path.parent_path().empty()) fs::create_directories(path.parent_path());
        std::ofstream file(temp, std::ios::binary);
        file.write(text.data(), static_cast<std::streamsize>(text.size()));
        file.close();
        if (!file) throw std::runtime_error("Cannot write summary");
        replace_file(temp, path);
    } catch (const std::exception& error) {
        std::error_code ec;
        fs::remove(temp, ec);
        throw std::runtime_error("Cannot write summary " + path_utf8(path) + ": " + exception_text(error));
    }
}
