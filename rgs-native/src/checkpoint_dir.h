#pragma once

#ifndef _WIN32
#include <sys/file.h>
#endif

static void replace_file(const fs::path& from, const fs::path& to) {
#ifdef _WIN32
    if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const auto ec = std::error_code(GetLastError(), std::system_category());
        throw fs::filesystem_error("Cannot replace file", from, to, ec);
    }
#else
    fs::rename(from, to);
#endif
}

class CheckpointDir {
public:
    CheckpointDir() = default;
    CheckpointDir(const CheckpointDir&) = delete;
    CheckpointDir& operator=(const CheckpointDir&) = delete;
    ~CheckpointDir() { unlock(); }

    void open(const fs::path& root) {
        root_ = root;
        if (!root.parent_path().empty()) fs::create_directories(root.parent_path());
#ifdef _WIN32
        bool created = fs::create_directory(root);
        DWORD attrs = GetFileAttributesW(root.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
            (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) throw std::runtime_error("Invalid checkpoint directory");
        // Denying shared DELETE gives each directory a single owner until its handle closes.
        lock_ = CreateFileW(root.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (lock_ == INVALID_HANDLE_VALUE) {
            const auto ec = std::error_code(GetLastError(), std::system_category());
            throw fs::filesystem_error("Checkpoint busy or inaccessible", root, ec);
        }
#else
        bool created = ::mkdir(root.c_str(), 0700) == 0;
        if (!created && errno != EEXIST) {
            throw fs::filesystem_error("Cannot create checkpoint directory", root, std::error_code(errno, std::generic_category()));
        }
        lock_ = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (lock_ < 0 || ::flock(lock_, LOCK_EX | LOCK_NB) != 0) {
            throw fs::filesystem_error("Checkpoint busy or inaccessible", root, std::error_code(errno, std::generic_category()));
        }
        struct stat held{}, current{};
        if (::fstat(lock_, &held) || ::lstat(root.c_str(), &current) ||
            held.st_dev != current.st_dev || held.st_ino != current.st_ino) {
            throw std::runtime_error("Checkpoint directory changed while opening: " + root.string());
        }
#endif
        if (fs::is_empty(root)) {
            // An existing empty directory belongs to its caller and should survive cleanup.
            marker_ = created ? ".rgs-owner" : ".rgs-owner-keep";
            create_marker(marker_);
        } else if (fs::exists(root / ".rgs-owner")) {
            marker_ = ".rgs-owner";
        } else if (fs::exists(root / ".rgs-owner-keep")) {
            marker_ = ".rgs-owner-keep";
        } else {
            throw std::runtime_error("Unrecognized checkpoint directory: " + root.string());
        }
        const auto data = validate_entries();
        if (fs::exists(root_ / ".rgs-finishing")) clear_data(data);
    }

    void finish() {
        const auto data = validate_entries();
        // A kill during cleanup must not leave a live journal pointing at deleted chunks.
        create_marker(".rgs-finishing");
        clear_data(data);
        fs::remove(root_ / marker_);
        if (marker_ == ".rgs-owner") {
#ifdef _WIN32
            FILE_DISPOSITION_INFO disposition{TRUE};
            if (!SetFileInformationByHandle(lock_, FileDispositionInfo, &disposition, sizeof(disposition))) {
                const auto ec = std::error_code(GetLastError(), std::system_category());
                throw fs::filesystem_error("Cannot remove checkpoint directory", root_, ec);
            }
#else
            fs::remove(root_);
#endif
        }
        unlock();
    }

private:
    static bool numbered(std::string_view name, std::string_view prefix, std::string_view suffix) {
        if (!name.starts_with(prefix) || !name.ends_with(suffix) || name.size() <= prefix.size() + suffix.size()) return false;
        auto digits = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
        return digits.find_first_not_of("0123456789") == std::string_view::npos;
    }

    std::vector<fs::path> validate_entries() const {
        std::vector<fs::path> paths;
        for (const auto& entry : fs::directory_iterator(root_)) {
            const auto name = entry.path().filename().string();
            bool marker = name == marker_ || name == ".rgs-finishing";
            bool data = name == "inputs" || name == "inputs.part" || name == "result.part" || numbered(name, "chunk_", ".bin") ||
                        numbered(name, "commit_", "") || numbered(name, "commit_", ".part");
            if ((!marker && !data) || !fs::is_regular_file(entry.symlink_status()) ||
                fs::hard_link_count(entry.path()) != 1 || (marker && entry.file_size() != 0)) {
                throw std::runtime_error("Unexpected checkpoint entry: " + entry.path().string());
            }
            if (data) paths.push_back(entry.path());
        }
        return paths;
    }

    void create_marker(const std::string& name) const {
        std::ofstream file(root_ / name, std::ios::binary);
        file.close();
        if (!file) throw std::runtime_error("Cannot write checkpoint marker: " + (root_ / name).string());
    }

    void clear_data(const std::vector<fs::path>& paths) const {
        for (const auto& path : paths) fs::remove(path);
        fs::remove(root_ / ".rgs-finishing");
    }

    void unlock() {
#ifdef _WIN32
        if (lock_ != INVALID_HANDLE_VALUE) CloseHandle(lock_);
        lock_ = INVALID_HANDLE_VALUE;
#else
        if (lock_ >= 0) ::close(lock_);
        lock_ = -1;
#endif
    }

    fs::path root_;
    std::string marker_;
#ifdef _WIN32
    HANDLE lock_ = INVALID_HANDLE_VALUE;
#else
    int lock_ = -1;
#endif
};
