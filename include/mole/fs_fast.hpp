#pragma once

#include "mole/types.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace mole::fs_fast {

struct ScanOptions {
    bool stay_on_dev = true;
    int num_threads = 0; // 0 = auto (hardware_concurrency clamped 4..16)
    bool skip_virtual_fs = true;
};

// Blazing-fast parallel hardlink-aware directory/file size scanner using getdents64 + fstatat.
SizeResult scan_size(const std::string& path, const ScanOptions& opts = {});

// Blazing-fast parallel directory tree builder for `mo analyze`.
TreeResult scan_tree(const std::string& root, int max_depth = 3, bool stay_on_dev = true);

// Safely removes a file or directory subtree using parallel unlinkat (never follows symlinks).
// Refuses any protected path. If use_trash is true, moves to Freedesktop Trash instead.
bool remove_path(const std::string& path,
                 bool use_trash,
                 bool dry_run,
                 std::string& err,
                 uint64_t* bytes_freed = nullptr,
                 uint64_t* files_removed = nullptr);

// Moves a path into Freedesktop Trash (~/.local/share/Trash/files + info/*.trashinfo).
bool trash_path(const std::string& path, std::string& err);

// Parallel finder for subdirectories whose basename is in target_names (for `mo purge`).
// Does not descend inside matched directories.
std::vector<std::string> find_subdirs_named(const std::vector<std::string>& roots,
                                            const std::vector<std::string>& target_names,
                                            int max_depth = 6,
                                            bool stay_on_dev = true);

} // namespace mole::fs_fast
