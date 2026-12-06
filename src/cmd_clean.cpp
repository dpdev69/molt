#include "mole/commands.hpp"
#include "mole/config.hpp"
#include "mole/fs_fast.hpp"
#include "mole/history.hpp"
#include "mole/json.hpp"
#include "mole/safety.hpp"
#include "mole/tui.hpp"
#include "mole/types.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace mole::commands {

namespace {

std::string basename_of(const std::string& p) {
    if (p.empty()) return "";
    size_t end = p.size();
    while (end > 1 && p[end - 1] == '/') --end;
    size_t slash = p.rfind('/', end - 1);
    if (slash == std::string::npos) return p.substr(0, end);
    return p.substr(slash + 1, end - slash - 1);
}

bool path_exists_lstat(const std::string& p, struct stat* out_st = nullptr) {
    struct stat st {};
    if (::lstat(p.c_str(), &st) != 0) return false;
    if (out_st) *out_st = st;
    return true;
}

bool is_dir_lstat(const std::string& p) {
    struct stat st {};
    return path_exists_lstat(p, &st) && S_ISDIR(st.st_mode);
}

bool is_excluded(const std::string& path, const std::vector<std::string>& excludes) {
    std::string base = basename_of(path);
    for (const auto& raw_pat : excludes) {
        if (raw_pat.empty()) continue;
        std::string pat = config::expand_tilde(raw_pat);
        if (path == pat) return true;
        if (!pat.empty() && path.size() > pat.size() &&
            path.compare(0, pat.size(), pat) == 0 && path[pat.size()] == '/') {
            return true;
        }
        if (config::glob_match(pat, path) || config::glob_match(raw_pat, path) ||
            config::glob_match(raw_pat, base)) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> list_dir_entries(const std::string& dir_path) {
    std::vector<std::string> out;
    DIR* d = ::opendir(dir_path.c_str());
    if (!d) return out;
    while (struct dirent* ent = ::readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        out.emplace_back(ent->d_name);
    }
    ::closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

uint64_t parse_size_string(const std::string& raw) {
    std::string s = config::trim(raw);
    if (s.empty()) return 0;
    size_t pos = 0;
    while (pos < s.size() && (std::isdigit(static_cast<unsigned char>(s[pos])) || s[pos] == '.')) {
        ++pos;
    }
    if (pos == 0) return 0;
    double val = 0.0;
    try {
        val = std::stod(s.substr(0, pos));
    } catch (...) {
        return 0;
    }
    while (pos < s.size() && s[pos] == ' ') ++pos;
    size_t ustart = pos;
    while (pos < s.size() && std::isalpha(static_cast<unsigned char>(s[pos]))) ++pos;
    std::string unit = to_lower(s.substr(ustart, pos - ustart));
    double mult = 1.0;
    if (unit == "b" || unit.empty()) mult = 1.0;
    else if (unit == "k" || unit == "kb") mult = 1000.0;
    else if (unit == "ki" || unit == "kib") mult = 1024.0;
    else if (unit == "m" || unit == "mb") mult = 1000.0 * 1000.0;
    else if (unit == "mi" || unit == "mib") mult = 1024.0 * 1024.0;
    else if (unit == "g" || unit == "gb") mult = 1000.0 * 1000.0 * 1000.0;
    else if (unit == "gi" || unit == "gib") mult = 1024.0 * 1024.0 * 1024.0;
    else if (unit == "t" || unit == "tb") mult = 1000.0 * 1000.0 * 1000.0 * 1000.0;
    else if (unit == "ti" || unit == "tib") mult = 1024.0 * 1024.0 * 1024.0 * 1024.0;
    if (val < 0.0) return 0;
    return static_cast<uint64_t>(val * mult);
}

uint64_t parse_docker_reclaimed(const std::string& stdout_str) {
    auto lines = config::split(stdout_str, '\n');
    for (const auto& line : lines) {
        auto pos = line.find("Total reclaimed space:");
        if (pos != std::string::npos) {
            return parse_size_string(line.substr(pos + std::strlen("Total reclaimed space:")));
        }
    }
    return 0;
}

std::vector<int> parse_semver(const std::string& name) {
    std::vector<int> nums;
    size_t i = 0;
    while (i < name.size()) {
        if (std::isdigit(static_cast<unsigned char>(name[i]))) {
            int val = 0;
            while (i < name.size() && std::isdigit(static_cast<unsigned char>(name[i]))) {
                val = val * 10 + (name[i] - '0');
                ++i;
            }
            nums.push_back(val);
        } else {
            ++i;
        }
    }
    return nums;
}

std::unordered_set<std::string> detect_active_claude_versions(const std::string& versions_dir) {
    std::unordered_set<std::string> active;
    std::string home = config::home_dir();

    // Check known claude symlinks
    std::vector<std::string> links = {
        home + "/.local/bin/claude",
        "/usr/local/bin/claude"
    };
    for (const auto& lnk : links) {
        char resolved[PATH_MAX];
        if (::realpath(lnk.c_str(), resolved)) {
            std::string res(resolved);
            if (res.find(versions_dir) != std::string::npos) {
                active.insert(res);
            }
        }
    }

    // Check running processes in /proc/*/exe and cmdline
    DIR* proc = ::opendir("/proc");
    if (proc) {
        while (struct dirent* ent = ::readdir(proc)) {
            if (!std::isdigit(static_cast<unsigned char>(ent->d_name[0]))) continue;
            std::string exe_link = std::string("/proc/") + ent->d_name + "/exe";
            char buf[PATH_MAX];
            ssize_t len = ::readlink(exe_link.c_str(), buf, sizeof(buf) - 1);
            if (len > 0) {
                buf[len] = '\0';
                std::string exe_path(buf);
                if (exe_path.find(versions_dir) != std::string::npos) {
                    active.insert(exe_path);
                }
            }
        }
        ::closedir(proc);
    }
    return active;
}

int64_t parse_trashinfo_deletion_time(const std::string& info_path) {
    std::ifstream in(info_path);
    if (!in) return 0;
    std::string line;
    while (std::getline(in, line)) {
        const std::string prefix = "DeletionDate=";
        if (line.rfind(prefix, 0) == 0) {
            std::string dt = config::trim(line.substr(prefix.size()));
            struct tm tm_val {};
            if (::strptime(dt.c_str(), "%Y-%m-%dT%H:%M:%S", &tm_val) != nullptr) {
                tm_val.tm_isdst = -1;
                time_t t = ::mktime(&tm_val);
                if (t > 0) return static_cast<int64_t>(t);
            }
        }
    }
    return 0;
}

uint64_t measure_apt_archives_bytes(uint64_t& file_count_out) {
    file_count_out = 0;
    uint64_t total = 0;
    const std::string dir = "/var/cache/apt/archives";
    for (const auto& name : list_dir_entries(dir)) {
        if (name.size() < 4 || name.compare(name.size() - 4, 4, ".deb") != 0) continue;
        struct stat st {};
        if (path_exists_lstat(dir + "/" + name, &st) && S_ISREG(st.st_mode)) {
            total += static_cast<uint64_t>(st.st_blocks) * 512ULL;
            ++file_count_out;
        }
    }
    return total;
}

uint64_t measure_journal_bytes(uint64_t& file_count_out) {
    file_count_out = 0;
    if (is_dir_lstat("/var/log/journal")) {
        auto sz = fs_fast::scan_size("/var/log/journal");
        file_count_out = sz.file_count;
        if (sz.allocated_bytes > 0) return sz.allocated_bytes;
    }
    if (config::binary_exists("journalctl")) {
        auto out = config::run_cmd_capture({"journalctl", "--disk-usage"}, 5000);
        if (out.exit_code == 0) {
            auto pos = out.stdout_str.find("take up ");
            if (pos != std::string::npos) {
                return parse_size_string(out.stdout_str.substr(pos + 8));
            }
        }
    }
    return 0;
}

void add_path_item(CleanCategoryResult& cat,
                   const std::string& path,
                   const std::string& label,
                   bool safe_default,
                   bool review_only,
                   const std::vector<std::string>& whitelist,
                   const std::vector<std::string>& excludes,
                   std::unordered_set<std::string>& seen_paths,
                   const std::string& running_process_check = "") {
    struct stat st {};
    if (!path_exists_lstat(path, &st)) return;
    std::string canon = safety::canonical_safe(path);
    if (seen_paths.count(canon)) return;

    CleanItem item;
    item.path = path;
    item.label = label;
    item.category = cat.id;
    item.safe_default = safe_default;
    item.review_only = review_only;

    if (safety::is_protected_path(path)) {
        item.skipped = true;
        item.skip_reason = "Protected system/user path";
    } else if (safety::is_whitelisted(path, whitelist)) {
        item.skipped = true;
        item.skip_reason = "Whitelisted";
    } else if (is_excluded(path, excludes)) {
        item.skipped = true;
        item.skip_reason = "Excluded by pattern";
    } else if (!running_process_check.empty() && safety::is_process_running(running_process_check)) {
        item.skipped = true;
        item.skip_reason = "Application running (" + running_process_check + ")";
    }

    if (S_ISDIR(st.st_mode)) {
        auto sz = fs_fast::scan_size(path);
        item.bytes = sz.allocated_bytes;
        item.files = sz.file_count;
        if (item.bytes == 0 && item.files == 0 && !item.skipped) return;
    } else {
        item.bytes = static_cast<uint64_t>(st.st_blocks) * 512ULL;
        if (item.bytes == 0) item.bytes = static_cast<uint64_t>(st.st_size);
        item.files = 1;
    }

    seen_paths.insert(canon);
    if (!item.skipped) {
        cat.total_bytes += item.bytes;
        cat.file_count += item.files;
    }
    cat.items.push_back(std::move(item));
}

JsonValue clean_item_to_json(const CleanItem& it) {
    JsonValue o = JsonValue::object();
    o.set("path", it.path);
    o.set("label", it.label);
    o.set("category", it.category);
    o.set("bytes", it.bytes);
    o.set("files", it.files);
    o.set("safe_default", it.safe_default);
    o.set("review_only", it.review_only);
    o.set("is_command", it.is_command);
    o.set("command_desc", it.command_desc);
    o.set("skipped", it.skipped);
    o.set("skip_reason", it.skip_reason);
    o.set("cleaned", it.cleaned);
    o.set("freed_bytes", it.freed_bytes);
    o.set("error", it.error);
    return o;
}

JsonValue clean_category_to_json(const CleanCategoryResult& cat) {
    JsonValue o = JsonValue::object();
    o.set("id", cat.id);
    o.set("name", cat.name);
    o.set("description", cat.description);
    o.set("review_only", cat.review_only);
    o.set("total_bytes", cat.total_bytes);
    o.set("freed_bytes", cat.freed_bytes);
    o.set("file_count", cat.file_count);
    JsonValue arr = JsonValue::array();
    for (const auto& it : cat.items) {
        arr.push(clean_item_to_json(it));
    }
    o.set("items", std::move(arr));
    return o;
}

struct CleanRunInternal {
    std::string profile;
    bool dry_run = true;
    double elapsed_ms = 0.0;
    uint64_t total_bytes = 0;
    uint64_t freed_bytes = 0;
    uint64_t total_files = 0;
    uint64_t items_cleaned = 0;
    uint64_t items_skipped = 0;
    std::vector<CleanCategoryResult> categories;
    std::string lock_error;
};

bool has_category(const std::vector<std::string>& cats, const std::string& id) {
    return std::find(cats.begin(), cats.end(), id) != cats.end();
}

std::vector<std::string> resolve_categories(const std::string& profile,
                                            const std::vector<std::string>& requested,
                                            const MoleConfig& cfg) {
    if (!requested.empty()) {
        return requested;
    }
    if (profile == "weekly" && !cfg.weekly_categories.empty()) {
        return cfg.weekly_categories;
    }
    std::vector<std::string> base = {
        "user-caches",
        "browser-caches",
        "brew-cache",
        "ai-caches",
        "claude-old-versions",
        "system-apt",
        "system-journal",
        "docker",
        "trash",
        "tmp"
    };
    if (profile == "deep") {
        base.insert(base.begin() + 2, "dev-caches");
    }
    return base;
}

CleanRunInternal execute_clean_internal(const std::string& raw_profile,
                                        const std::vector<std::string>& requested_categories,
                                        const std::vector<std::string>& excludes,
                                        bool use_trash,
                                        bool dry_run,
                                        bool verbose = false) {
    auto t0 = std::chrono::steady_clock::now();
    CleanRunInternal res;
    res.profile = raw_profile.empty() ? "safe" : raw_profile;
    res.dry_run = dry_run;

    MoleConfig cfg = config::load_config();
    std::vector<std::string> whitelist = config::load_whitelist();
    std::string home = config::home_dir();

    std::unique_ptr<safety::LockGuard> lock;
    if (!dry_run) {
        lock = std::make_unique<safety::LockGuard>();
        if (!lock->acquired()) {
            res.lock_error = "Another Molt cleanup is already running (/tmp/mole-cleanup.lock)";
            auto t1 = std::chrono::steady_clock::now();
            res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            return res;
        }
    }

    std::vector<std::string> active_cats = resolve_categories(res.profile, requested_categories, cfg);
    bool browser_caches_active = has_category(active_cats, "browser-caches");
    bool explicit_dev_caches = has_category(requested_categories, "dev-caches");
    bool explicit_trash = has_category(requested_categories, "trash");
    auto scan_category = [&](const std::string& cat_id) -> CleanCategoryResult {
        std::unordered_set<std::string> seen_paths;
        if (cat_id == "user-caches") {
            CleanCategoryResult cat;
            cat.id = "user-caches";
            cat.name = "User Caches";
            cat.description = "Desktop, thumbnail, shader, fontconfig, and user app caches";

            add_path_item(cat, home + "/.cache/thumbnails", "Thumbnail cache", true, false, whitelist, excludes, seen_paths);
            add_path_item(cat, home + "/.cache/mesa_shader_cache_db", "Mesa shader cache DB", true, false, whitelist, excludes, seen_paths);
            add_path_item(cat, home + "/.cache/gstreamer-1.0", "GStreamer cache", true, false, whitelist, excludes, seen_paths);
            add_path_item(cat, home + "/.cache/fontconfig", "Fontconfig cache", true, false, whitelist, excludes, seen_paths);
            add_path_item(cat, home + "/.cache/gnome-software", "GNOME Software cache", true, false, whitelist, excludes, seen_paths, "gnome-software");
            add_path_item(cat, home + "/.cache/tracker3", "Tracker3 cache", true, false, whitelist, excludes, seen_paths, "tracker-miner");
            add_path_item(cat, home + "/.cache/ibus", "IBus cache", true, false, whitelist, excludes, seen_paths, "ibus-daemon");
            if (!browser_caches_active) {
                add_path_item(cat, home + "/.cache/chromium", "Chromium cache", true, false, whitelist, excludes, seen_paths, "chromium");
                add_path_item(cat, home + "/.cache/google-chrome", "Google Chrome cache", true, false, whitelist, excludes, seen_paths, "chrome");
            }
            return cat;
        } else if (cat_id == "browser-caches") {
            CleanCategoryResult cat;
            cat.id = "browser-caches";
            cat.name = "Browser Caches";
            cat.description = "HTTP & code caches only (never profiles, cookies, or bookmarks)";

            // Firefox: ~/.cache/mozilla/firefox/*/cache2
            std::string ff_root = home + "/.cache/mozilla/firefox";
            if (is_dir_lstat(ff_root)) {
                for (const auto& prof : list_dir_entries(ff_root)) {
                    std::string c2 = ff_root + "/" + prof + "/cache2";
                    add_path_item(cat, c2, "Firefox cache2 (" + prof + ")", true, false, whitelist, excludes, seen_paths, "firefox");
                }
            }

            // Chromium family: ~/.cache/{chromium,google-chrome,BraveSoftware,microsoft-edge}/*/Cache*
            struct BrowserSpec {
                std::string rel;
                std::string label;
                std::string proc;
            };
            std::vector<BrowserSpec> specs = {
                {"/.cache/chromium", "Chromium", "chromium"},
                {"/.cache/google-chrome", "Google Chrome", "chrome"},
                {"/.cache/BraveSoftware/Brave-Browser", "Brave", "brave"},
                {"/.cache/BraveSoftware", "Brave", "brave"},
                {"/.cache/microsoft-edge", "Microsoft Edge", "msedge"}
            };
            for (const auto& sp : specs) {
                std::string broot = home + sp.rel;
                if (!is_dir_lstat(broot)) continue;
                for (const auto& prof : list_dir_entries(broot)) {
                    std::string pdir = broot + "/" + prof;
                    if (!is_dir_lstat(pdir)) continue;
                    for (const auto& sub : list_dir_entries(pdir)) {
                        if (sub.rfind("Cache", 0) == 0 || sub == "Code Cache" || sub == "GPUCache") {
                            add_path_item(cat, pdir + "/" + sub,
                                          sp.label + " " + sub + " (" + prof + ")",
                                          true, false, whitelist, excludes, seen_paths, sp.proc);
                        }
                    }
                }
            }
            return cat;
        } else if (cat_id == "dev-caches") {
            CleanCategoryResult cat;
            cat.id = "dev-caches";
            cat.name = "Developer Caches";
            cat.description = "Package manager and compiler build caches (npm, pip, uv, cargo, go, gradle)";
            bool is_review = (res.profile != "deep" && !explicit_dev_caches);
            cat.review_only = is_review;

            std::vector<std::pair<std::string, std::string>> dev_paths = {
                {home + "/.npm/_cacache", "npm cache"},
                {home + "/.npm/_npx", "npx cache"},
                {home + "/.npm/_logs", "npm logs"},
                {home + "/.cache/pip", "pip cache"},
                {home + "/.cache/uv", "uv cache"},
                {home + "/.cache/yarn", "yarn cache"},
                {home + "/.cache/pnpm", "pnpm cache"},
                {home + "/.cache/prisma", "Prisma cache"},
                {home + "/.cache/go-build", "Go build cache"},
                {home + "/.cargo/registry/cache", "Cargo registry cache"},
                {home + "/.gradle/caches", "Gradle caches"}
            };
            for (const auto& [p, lbl] : dev_paths) {
                add_path_item(cat, p, lbl, !is_review, is_review, whitelist, excludes, seen_paths);
            }
            return cat;
        } else if (cat_id == "brew-cache") {
            CleanCategoryResult cat;
            cat.id = "brew-cache";
            cat.name = "Homebrew Cache";
            cat.description = "Downloaded Homebrew bottles and source tarballs";

            std::string brew_cache = home + "/.cache/Homebrew";
            add_path_item(cat, brew_cache, "Homebrew cache (~/.cache/Homebrew)", true, false, whitelist, excludes, seen_paths);
            if (config::binary_exists("brew")) {
                CleanItem cmd_it;
                cmd_it.path = brew_cache;
                cmd_it.label = "brew cleanup --prune=7";
                cmd_it.category = cat.id;
                cmd_it.is_command = true;
                cmd_it.command_desc = "brew cleanup --prune=7";
                cmd_it.safe_default = true;
                if (is_excluded("brew-cache", excludes)) {
                    cmd_it.skipped = true;
                    cmd_it.skip_reason = "Excluded by pattern";
                }
                cat.items.push_back(std::move(cmd_it));
            }
            return cat;
        } else if (cat_id == "ai-caches") {
            CleanCategoryResult cat;
            cat.id = "ai-caches";
            cat.name = "AI Tool Caches";
            cat.description = "Safe caches, crash dumps, and rotated logs only (preserves DBs, auth, memory, brain)";

            std::vector<std::pair<std::string, std::string>> ai_dirs = {
                {home + "/.gemini/antigravity/cache", "Antigravity cache"},
                {home + "/.gemini/antigravity/crashes", "Antigravity crash dumps"},
                {home + "/.cache/claude-cli-nodejs", "Claude CLI NodeJS cache"},
                {home + "/.claude/cache", "Claude cache"},
                {home + "/.cache/opencode", "OpenCode cache"},
                {home + "/.hermes/cache", "Hermes cache"},
                {home + "/.hermes/audio_cache", "Hermes audio cache"},
                {home + "/.hermes/image_cache", "Hermes image cache"}
            };
            for (const auto& [p, lbl] : ai_dirs) {
                add_path_item(cat, p, lbl, true, false, whitelist, excludes, seen_paths);
            }

            // Rotated ~/.hermes/logs/*.log.[1-9]* ONLY
            std::string hermes_logs = home + "/.hermes/logs";
            if (is_dir_lstat(hermes_logs)) {
                for (const auto& fname : list_dir_entries(hermes_logs)) {
                    auto pos = fname.find(".log.");
                    if (pos != std::string::npos && pos + 5 < fname.size() &&
                        fname[pos + 5] >= '1' && fname[pos + 5] <= '9') {
                        add_path_item(cat, hermes_logs + "/" + fname,
                                      "Hermes rotated log (" + fname + ")",
                                      true, false, whitelist, excludes, seen_paths);
                    }
                }
            }
            return cat;
        } else if (cat_id == "claude-old-versions") {
            CleanCategoryResult cat;
            cat.id = "claude-old-versions";
            cat.name = "Old Claude Code Binaries";
            cat.description = "Superseded binaries in ~/.local/share/claude/versions (keeps newest & active)";

            std::string vdir = home + "/.local/share/claude/versions";
            if (is_dir_lstat(vdir)) {
                struct VerEntry {
                    std::string name;
                    std::string path;
                    std::vector<int> semver;
                    int64_t mtime = 0;
                };
                std::vector<VerEntry> entries;
                for (const auto& name : list_dir_entries(vdir)) {
                    std::string full = vdir + "/" + name;
                    struct stat st {};
                    if (!path_exists_lstat(full, &st)) continue;
                    VerEntry ve;
                    ve.name = name;
                    ve.path = full;
                    ve.semver = parse_semver(name);
                    ve.mtime = static_cast<int64_t>(st.st_mtime);
                    entries.push_back(std::move(ve));
                }
                std::sort(entries.begin(), entries.end(), [](const VerEntry& a, const VerEntry& b) {
                    if (a.semver != b.semver) return a.semver > b.semver;
                    return a.mtime > b.mtime;
                });
                auto active = detect_active_claude_versions(vdir);
                for (size_t i = 0; i < entries.size(); ++i) {
                    const auto& ve = entries[i];
                    char resolved[PATH_MAX];
                    std::string canon = ::realpath(ve.path.c_str(), resolved) ? std::string(resolved) : ve.path;
                    if (i == 0 || active.count(canon) || active.count(ve.path)) {
                        continue; // Keep newest and any active/running version
                    }
                    add_path_item(cat, ve.path, "Claude old version " + ve.name,
                                  true, false, whitelist, excludes, seen_paths);
                }
            }
            return cat;
        } else if (cat_id == "system-apt") {
            CleanCategoryResult cat;
            cat.id = "system-apt";
            cat.name = "APT Package Cache";
            cat.description = "Cached .deb packages in /var/cache/apt/archives";

            uint64_t deb_files = 0;
            uint64_t deb_bytes = measure_apt_archives_bytes(deb_files);

            // Check apt-get -s autoremove only under --verbose (avoids ~700ms-4.5s APT resolver on default scans)
            int autoremove_count = 0;
            if (verbose && config::binary_exists("apt-get")) {
                auto sim = config::run_cmd_capture({"apt-get", "-s", "autoremove"}, 5000);
                if (sim.exit_code == 0) {
                    for (const auto& line : config::split(sim.stdout_str, '\n')) {
                        if (line.rfind("Remv ", 0) == 0) ++autoremove_count;
                    }
                }
            }
            if (autoremove_count > 0) {
                cat.description += " (" + std::to_string(autoremove_count) + " autoremovable packages available)";
            }

            if (config::binary_exists("apt-get") && (deb_bytes > 0 || deb_files > 0)) {
                CleanItem it;
                it.path = "/var/cache/apt/archives";
                bool is_deep = (res.profile == "deep");
                it.label = std::string(is_deep ? "APT clean" : "APT autoclean") +
                           " (" + std::to_string(deb_files) + " .deb files" +
                           (autoremove_count > 0 ? ", " + std::to_string(autoremove_count) + " autoremovable" : "") + ")";
                it.category = cat.id;
                it.bytes = deb_bytes;
                it.files = deb_files;
                it.is_command = true;
                it.command_desc = is_deep ? "sudo -n apt-get -y clean" : "sudo -n apt-get -y autoclean";
                if (is_excluded("/var/cache/apt/archives", excludes)) {
                    it.skipped = true;
                    it.skip_reason = "Excluded by pattern";
                } else {
                    cat.total_bytes += it.bytes;
                    cat.file_count += it.files;
                }
                cat.items.push_back(std::move(it));
            }
            return cat;
        } else if (cat_id == "system-journal") {
            CleanCategoryResult cat;
            cat.id = "system-journal";
            cat.name = "Systemd Journal Logs";
            cat.description = "Trim /var/log/journal to " + std::to_string(cfg.journal_vacuum_mb) +
                              "MB / " + std::to_string(cfg.journal_vacuum_days) + "d budget";

            uint64_t jfiles = 0;
            uint64_t jbytes = measure_journal_bytes(jfiles);
            uint64_t budget = static_cast<uint64_t>(std::max(10, cfg.journal_vacuum_mb)) * 1024ULL * 1024ULL;
            uint64_t reclaimable = jbytes > budget ? (jbytes - budget) : 0;

            if (config::binary_exists("journalctl") && reclaimable > 0) {
                CleanItem it;
                it.path = "/var/log/journal";
                it.label = "Journal vacuum (current " + config::human_bytes(jbytes) +
                           ", budget " + std::to_string(cfg.journal_vacuum_mb) + "MB)";
                it.category = cat.id;
                it.bytes = reclaimable;
                it.files = jfiles;
                it.is_command = true;
                it.command_desc = "sudo -n journalctl --vacuum-size=" + std::to_string(cfg.journal_vacuum_mb) +
                                  "M --vacuum-time=" + std::to_string(cfg.journal_vacuum_days) + "d";
                if (is_excluded("/var/log/journal", excludes)) {
                    it.skipped = true;
                    it.skip_reason = "Excluded by pattern";
                } else {
                    cat.total_bytes += it.bytes;
                    cat.file_count += it.files;
                }
                cat.items.push_back(std::move(it));
            }
            return cat;
        } else if (cat_id == "docker") {
            CleanCategoryResult cat;
            cat.id = "docker";
            cat.name = "Docker Dangling Images & Build Cache";
            cat.description = "Prunes dangling images and stale build cache only (never active containers/images/volumes)";

            if (config::binary_exists("docker")) {
                auto df = config::run_cmd_capture({"docker", "system", "df", "--format", "{{json .}}"}, 5000);
                if (df.exit_code != 0) {
                    CleanItem it;
                    it.path = "docker";
                    it.label = "Docker daemon";
                    it.category = cat.id;
                    it.is_command = true;
                    it.skipped = true;
                    it.skip_reason = "Docker daemon unavailable";
                    cat.items.push_back(std::move(it));
                } else {
                    // Dangling images
                    auto dang = config::run_cmd_capture({"docker", "images", "-f", "dangling=true", "--format", "{{.Size}}"}, 5000);
                    uint64_t dang_bytes = 0;
                    uint64_t dang_count = 0;
                    if (dang.exit_code == 0) {
                        for (const auto& line : config::split(dang.stdout_str, '\n')) {
                            std::string t = config::trim(line);
                            if (t.empty()) continue;
                            dang_bytes += parse_size_string(t);
                            ++dang_count;
                        }
                    }
                    if (dang_count > 0 || dang_bytes > 0) {
                        CleanItem it;
                        it.path = "docker:images:dangling";
                        it.label = "Docker dangling images (" + std::to_string(dang_count) + ")";
                        it.category = cat.id;
                        it.bytes = dang_bytes;
                        it.files = dang_count;
                        it.is_command = true;
                        it.command_desc = "docker image prune -f";
                        if (is_excluded("docker", excludes)) {
                            it.skipped = true;
                            it.skip_reason = "Excluded by pattern";
                        } else {
                            cat.total_bytes += it.bytes;
                            cat.file_count += it.files;
                        }
                        cat.items.push_back(std::move(it));
                    }

                    // Build cache from docker system df
                    uint64_t bc_bytes = 0;
                    for (const auto& line : config::split(df.stdout_str, '\n')) {
                        std::string t = config::trim(line);
                        if (t.empty()) continue;
                        JsonValue obj;
                        std::string perr;
                        if (JsonValue::parse(t, obj, perr) && obj.is_object()) {
                            if (obj.get("Type").as_string() == "Build Cache") {
                                bc_bytes = parse_size_string(obj.get("Reclaimable").as_string());
                            }
                        }
                    }
                    if (bc_bytes > 0) {
                        CleanItem it;
                        it.path = "docker:build-cache";
                        it.label = "Docker build cache (>7d)";
                        it.category = cat.id;
                        it.bytes = bc_bytes;
                        it.files = 1;
                        it.is_command = true;
                        it.command_desc = "docker builder prune -f --filter until=168h";
                        if (is_excluded("docker", excludes)) {
                            it.skipped = true;
                            it.skip_reason = "Excluded by pattern";
                        } else {
                            cat.total_bytes += it.bytes;
                            cat.file_count += it.files;
                        }
                        cat.items.push_back(std::move(it));
                    }
                }
            }
            return cat;
        } else if (cat_id == "trash") {
            CleanCategoryResult cat;
            cat.id = "trash";
            cat.name = "User Trash";
            bool clean_all = (res.profile == "deep" || explicit_trash);
            cat.description = clean_all
                ? "All items in ~/.local/share/Trash/files"
                : "Trash items older than " + std::to_string(cfg.trash_max_age_days) + " days";

            std::string trash_files = home + "/.local/share/Trash/files";
            std::string trash_info = home + "/.local/share/Trash/info";
            int64_t now = config::unix_now();
            int64_t max_age_sec = static_cast<int64_t>(cfg.trash_max_age_days) * 86400LL;

            if (is_dir_lstat(trash_files)) {
                for (const auto& name : list_dir_entries(trash_files)) {
                    std::string fpath = trash_files + "/" + name;
                    struct stat st {};
                    if (!path_exists_lstat(fpath, &st)) continue;
                    int64_t del_time = parse_trashinfo_deletion_time(trash_info + "/" + name + ".trashinfo");
                    if (del_time <= 0) del_time = static_cast<int64_t>(st.st_mtime);
                    int64_t age_sec = now - del_time;
                    if (!clean_all && age_sec < max_age_sec) continue;
                    int age_days = static_cast<int>(std::max<int64_t>(0, age_sec / 86400LL));
                    add_path_item(cat, fpath,
                                  "Trash: " + name + " (" + std::to_string(age_days) + "d old)",
                                  true, false, whitelist, excludes, seen_paths);
                }
            }
            return cat;
        } else if (cat_id == "tmp") {
            CleanCategoryResult cat;
            cat.id = "tmp";
            cat.name = "Temporary Files (/tmp)";
            cat.description = "User-owned /tmp entries older than 24h (skips sockets, locks, protected and PATH dirs)";

            for (const auto& name : list_dir_entries("/tmp")) {
                std::string full = "/tmp/" + name;
                struct stat st {};
                if (!path_exists_lstat(full, &st)) continue;
                if (!safety::is_safe_tmp_entry(full, st, 24)) continue;
                add_path_item(cat, full, "/tmp/" + name, true, false, whitelist, excludes, seen_paths);
            }
            return cat;
        } else if (cat_id == "orphans") {
            CleanCategoryResult cat;
            cat.id = "orphans";
            cat.name = "Potential App Remnants (Review Only)";
            cat.description = "Read-only inspection of stale ~/.cache and ~/.local/share entries";
            cat.review_only = true;

            static const std::unordered_set<std::string> kKnownSafeNames = {
                "applications", "icons", "Trash", "fonts", "gvfs-metadata", "keyrings",
                "systemd", "mime", "dbus-1", "flatpak", "snap", "molt", "mole", "claude",
                "opencode", "pip", "uv", "npm", "yarn", "pnpm", "go-build", "prisma",
                "mesa_shader_cache", "mesa_shader_cache_db", "thumbnails", "fontconfig",
                "gstreamer-1.0", "tracker3", "ibus", "mozilla", "chromium", "google-chrome",
                "Homebrew", "nvim", "vim", "zsh", "bash", "fish", "xorg", "wayland",
                "pulse", "pipewire", "wireplumber", "cargo", "rustup", "huggingface",
                "ollama", "Code", "JetBrains", "antigravity", "hermes", "agent-browser",
                "claude-cli-nodejs", "gnome-software", "gnome-shell", "gtk-3.0", "gtk-4.0",
                "dconf", "gsettings-data-convert", "recently-used.xbel", "sounds",
                "vulkan", "nvidia", "radv_builtin_shaders", "fontconfig", "man", "info",
                "virtualenv", "node-gyp", "typescript", "ms-playwright", "puppeteer",
                "python", "pipx", "poetry", "ruff", "mypy", "pytest", "torch", "triton",
                "xdg-desktop-portal", "evolution", "webkitgtk", "gdm", "sddm", "plasma"
            };
            int64_t now = config::unix_now();
            std::vector<std::string> roots = {home + "/.cache", home + "/.local/share"};
            for (const auto& root : roots) {
                if (!is_dir_lstat(root)) continue;
                for (const auto& name : list_dir_entries(root)) {
                    if (name.empty() || name[0] == '.') continue;
                    if (kKnownSafeNames.count(name)) continue;
                    std::string full = root + "/" + name;
                    struct stat st {};
                    if (!path_exists_lstat(full, &st) || !S_ISDIR(st.st_mode)) continue;
                    if (config::binary_exists(name)) continue;
                    auto sz = fs_fast::scan_size(full);
                    int64_t age_days = (now - (sz.newest_mtime > 0 ? sz.newest_mtime : st.st_mtime)) / 86400LL;
                    if (sz.allocated_bytes < 1024ULL * 1024ULL || age_days < 60) continue;

                    CleanItem it;
                    it.path = full;
                    it.label = "Possible remnant: " + name + " (" + std::to_string(age_days) + "d idle)";
                    it.category = cat.id;
                    it.bytes = sz.allocated_bytes;
                    it.files = sz.file_count;
                    it.safe_default = false;
                    it.review_only = true;
                    it.skipped = true;
                    it.skip_reason = "Review only (orphans are never auto-deleted)";
                    cat.total_bytes += it.bytes;
                    cat.file_count += it.files;
                    cat.items.push_back(std::move(it));
                }
            }
            return cat;
        }
        CleanCategoryResult empty_cat;
        empty_cat.id = cat_id;
        return empty_cat;
    };

    std::vector<std::future<CleanCategoryResult>> futs;
    futs.reserve(active_cats.size());
    for (const auto& cat_id : active_cats) {
        futs.push_back(std::async(std::launch::async, scan_category, cat_id));
    }

    std::unordered_set<std::string> global_seen;
    res.categories.reserve(active_cats.size());
    for (auto& fut : futs) {
        CleanCategoryResult cat = fut.get();
        if (cat.name.empty() && cat.items.empty()) continue;
        std::vector<CleanItem> deduped;
        deduped.reserve(cat.items.size());
        uint64_t new_bytes = 0;
        uint64_t new_files = 0;
        for (auto& it : cat.items) {
            if (!it.is_command && !it.path.empty()) {
                std::string canon = safety::canonical_safe(it.path);
                if (!global_seen.insert(canon).second) {
                    continue;
                }
            }
            if (!it.skipped) {
                new_bytes += it.bytes;
                new_files += it.files;
            }
            deduped.push_back(std::move(it));
        }
        cat.items = std::move(deduped);
        cat.total_bytes = new_bytes;
        cat.file_count = new_files;
        res.categories.push_back(std::move(cat));
    }

    // Execute cleaning when !dry_run
    for (auto& cat : res.categories) {
        for (auto& it : cat.items) {
            if (it.skipped) {
                ++res.items_skipped;
                continue;
            }
            if (it.review_only || cat.review_only) {
                it.skipped = true;
                it.skip_reason = "Review only";
                ++res.items_skipped;
                continue;
            }
            if (dry_run) continue;

            if (it.is_command) {
                if (cat.id == "system-apt") {
                    uint64_t before_files = 0;
                    uint64_t before_bytes = measure_apt_archives_bytes(before_files);
                    std::vector<std::string> argv = (res.profile == "deep")
                        ? std::vector<std::string>{"sudo", "-n", "apt-get", "-y", "clean"}
                        : std::vector<std::string>{"sudo", "-n", "apt-get", "-y", "autoclean"};
                    auto out = config::run_cmd_capture(argv, 60000);
                    if (out.exit_code == 0) {
                        uint64_t after_files = 0;
                        uint64_t after_bytes = measure_apt_archives_bytes(after_files);
                        it.cleaned = true;
                        it.freed_bytes = before_bytes > after_bytes ? (before_bytes - after_bytes) : 0;
                        cat.freed_bytes += it.freed_bytes;
                        ++res.items_cleaned;
                    } else {
                        it.error = "Requires passwordless sudo or run with sudo (" + config::trim(out.stderr_str) + ")";
                        ++res.items_skipped;
                    }
                } else if (cat.id == "system-journal") {
                    uint64_t before_files = 0;
                    uint64_t before_bytes = measure_journal_bytes(before_files);
                    std::vector<std::string> argv = {
                        "sudo", "-n", "journalctl",
                        "--vacuum-size=" + std::to_string(cfg.journal_vacuum_mb) + "M",
                        "--vacuum-time=" + std::to_string(cfg.journal_vacuum_days) + "d"
                    };
                    auto out = config::run_cmd_capture(argv, 30000);
                    if (out.exit_code == 0) {
                        uint64_t after_files = 0;
                        uint64_t after_bytes = measure_journal_bytes(after_files);
                        it.cleaned = true;
                        it.freed_bytes = before_bytes > after_bytes ? (before_bytes - after_bytes) : 0;
                        cat.freed_bytes += it.freed_bytes;
                        ++res.items_cleaned;
                    } else {
                        it.error = "Requires passwordless sudo or run with sudo (" + config::trim(out.stderr_str) + ")";
                        ++res.items_skipped;
                    }
                } else if (cat.id == "docker") {
                    std::vector<std::string> argv;
                    if (it.path == "docker:images:dangling") {
                        argv = {"docker", "image", "prune", "-f"};
                    } else if (it.path == "docker:build-cache") {
                        argv = {"docker", "builder", "prune", "-f", "--filter", "until=168h"};
                    }
                    if (!argv.empty()) {
                        auto out = config::run_cmd_capture(argv, 60000);
                        if (out.exit_code == 0) {
                            it.cleaned = true;
                            it.freed_bytes = parse_docker_reclaimed(out.stdout_str);
                            cat.freed_bytes += it.freed_bytes;
                            ++res.items_cleaned;
                        } else {
                            it.error = config::trim(out.stderr_str);
                            if (it.error.empty()) it.error = "docker prune failed";
                            ++res.items_skipped;
                        }
                    }
                } else if (cat.id == "brew-cache") {
                    auto out = config::run_cmd_capture({"brew", "cleanup", "--prune=7"}, 60000);
                    if (out.exit_code == 0) {
                        it.cleaned = true;
                        ++res.items_cleaned;
                    } else {
                        it.error = config::trim(out.stderr_str);
                        ++res.items_skipped;
                    }
                }
            } else {
                // Filesystem removal
                bool item_use_trash = (cat.id == "trash") ? false : use_trash;
                std::string err;
                uint64_t freed = 0;
                uint64_t removed_files = 0;
                if (fs_fast::remove_path(it.path, item_use_trash, false, err, &freed, &removed_files)) {
                    it.cleaned = true;
                    it.freed_bytes = freed > 0 ? freed : it.bytes;
                    cat.freed_bytes += it.freed_bytes;
                    ++res.items_cleaned;

                    // Also remove matching .trashinfo for Trash items
                    if (cat.id == "trash") {
                        std::string info_file = home + "/.local/share/Trash/info/" + basename_of(it.path) + ".trashinfo";
                        if (path_exists_lstat(info_file)) {
                            std::string dummy_err;
                            fs_fast::remove_path(info_file, false, false, dummy_err);
                        }
                    }
                } else {
                    it.error = err;
                    ++res.items_skipped;
                }
            }
        }
        res.total_bytes += cat.total_bytes;
        res.freed_bytes += cat.freed_bytes;
        res.total_files += cat.file_count;
    }

    auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return res;
}

JsonValue build_clean_json(const CleanRunInternal& r) {
    JsonValue root = JsonValue::object();
    root.set("command", "clean");
    root.set("profile", r.profile);
    root.set("dry_run", r.dry_run);
    root.set("elapsed_ms", std::round(r.elapsed_ms * 100.0) / 100.0);
    root.set("total_bytes", r.total_bytes);
    root.set("freed_bytes", r.freed_bytes);
    root.set("total_files", r.total_files);
    if (!r.lock_error.empty()) {
        root.set("error", r.lock_error);
    }
    JsonValue cats = JsonValue::array();
    for (const auto& c : r.categories) {
        cats.push(clean_category_to_json(c));
    }
    root.set("categories", std::move(cats));
    return root;
}

void print_clean_summary(const JsonValue& j, bool verbose) {
    using namespace tui::ansi;
    bool dry = j.get("dry_run").as_bool(true);
    std::string profile = j.get("profile").as_string();
    uint64_t total_bytes = static_cast<uint64_t>(j.get("total_bytes").as_int(0));
    uint64_t freed_bytes = static_cast<uint64_t>(j.get("freed_bytes").as_int(0));
    uint64_t total_files = static_cast<uint64_t>(j.get("total_files").as_int(0));

    std::cout << Bold << Cyan << "Molt Clean" << Reset
              << "  profile=" << Bold << profile << Reset
              << "  mode=" << (dry ? (std::string(Yellow) + "dry-run" + Reset) : (std::string(Green) + "apply" + Reset))
              << "\n\n";

    if (j.has("error") && !j.get("error").as_string().empty()) {
        std::cerr << Red << "Error: " << j.get("error").as_string() << Reset << "\n";
        return;
    }

    const auto& cats = j.get("categories").as_array();
    for (const auto& cat : cats) {
        const auto& items = cat.get("items").as_array();
        uint64_t cbytes = static_cast<uint64_t>(cat.get("total_bytes").as_int(0));
        uint64_t cfreed = static_cast<uint64_t>(cat.get("freed_bytes").as_int(0));
        bool rev = cat.get("review_only").as_bool(false);

        if (items.empty() && !verbose) continue;

        std::cout << Bold << "  " << cat.get("name").as_string() << Reset
                  << Dim << " [" << cat.get("id").as_string() << "]" << Reset;
        if (rev) std::cout << Yellow << " (review-only)" << Reset;
        std::cout << "  " << (dry ? config::human_bytes(cbytes) : config::human_bytes(cfreed)) << "\n";

        for (const auto& it : items) {
            bool skipped = it.get("skipped").as_bool(false);
            bool cleaned = it.get("cleaned").as_bool(false);
            std::string err = it.get("error").as_string();
            uint64_t ibytes = static_cast<uint64_t>(it.get("bytes").as_int(0));
            uint64_t ifreed = static_cast<uint64_t>(it.get("freed_bytes").as_int(0));

            if (skipped && !verbose && !it.get("review_only").as_bool(false)) continue;

            std::cout << "    ";
            if (!err.empty()) {
                std::cout << Red << "[ERR] " << Reset;
            } else if (cleaned) {
                std::cout << Green << "[OK]  " << Reset;
            } else if (skipped) {
                std::cout << Dim << "[SKIP]" << Reset << " ";
            } else {
                std::cout << Cyan << "[*]   " << Reset;
            }
            std::cout << std::left << std::setw(42) << tui::truncate(it.get("label").as_string(), 42)
                      << " " << std::right << std::setw(10)
                      << config::human_bytes(cleaned ? ifreed : ibytes);
            if (!err.empty()) {
                std::cout << "  " << Red << err << Reset;
            } else if (skipped && !it.get("skip_reason").as_string().empty()) {
                std::cout << "  " << Dim << "(" << it.get("skip_reason").as_string() << ")" << Reset;
            } else if (verbose && !it.get("path").as_string().empty()) {
                std::cout << "  " << Dim << it.get("path").as_string() << Reset;
            }
            std::cout << "\n";
        }
    }

    std::cout << "\n" << Bold;
    if (dry) {
        std::cout << "Reclaimable: " << Green << config::human_bytes(total_bytes) << Reset
                  << Dim << " (" << total_files << " files, "
                  << std::fixed << std::setprecision(1) << j.get("elapsed_ms").as_double(0.0) << " ms)" << Reset << "\n";
    } else {
        std::cout << "Freed: " << Green << config::human_bytes(freed_bytes) << Reset
                  << Dim << " / " << config::human_bytes(total_bytes)
                  << " (" << std::fixed << std::setprecision(1) << j.get("elapsed_ms").as_double(0.0) << " ms)" << Reset << "\n";
    }
}

} // namespace

JsonValue api_clean_scan(const std::string& profile,
                         const std::vector<std::string>& categories,
                         const std::vector<std::string>& excludes) {
    auto res = execute_clean_internal(profile, categories, excludes, false, true);
    return build_clean_json(res);
}

JsonValue api_clean_run(const std::string& profile,
                        const std::vector<std::string>& categories,
                        const std::vector<std::string>& excludes,
                        bool use_trash,
                        bool dry_run) {
    auto res = execute_clean_internal(profile, categories, excludes, use_trash, dry_run);
    JsonValue j = build_clean_json(res);

    if (!dry_run && res.lock_error.empty()) {
        HistoryEntry he;
        he.timestamp = config::iso8601_now();
        he.command = "clean";
        he.profile = res.profile;
        he.dry_run = false;
        he.used_trash = use_trash;
        he.freed_bytes = res.freed_bytes;
        he.items_cleaned = res.items_cleaned;
        he.items_skipped = res.items_skipped;
        he.duration_ms = res.elapsed_ms;
        he.summary = "Cleaned " + std::to_string(res.items_cleaned) + " items (" +
                     config::human_bytes(res.freed_bytes) + ") [" + res.profile + "]";
        history::append_history(he);

        if (res.profile == "weekly") {
            history::write_weekly_report(j.serialize(true));
        }
    }
    return j;
}

int cmd_clean(const CliOptions& opts) {
    MoleConfig cfg = config::load_config();
    bool use_trash = opts.use_trash || cfg.trash_by_default;
    bool non_interactive_preview = opts.dry_run || (!tui::is_tty() && !opts.yes) || (opts.json && !opts.yes);

    if (non_interactive_preview) {
        auto scan_res = execute_clean_internal(opts.profile, opts.categories, opts.excludes, false, true, opts.verbose);
        JsonValue j = build_clean_json(scan_res);
        if (opts.json) {
            std::cout << j.serialize(true) << "\n";
        } else {
            print_clean_summary(j, opts.verbose);
            std::cout << tui::ansi::Yellow << "Dry-run preview. Pass --yes to apply." << tui::ansi::Reset << "\n";
        }
        return 0;
    }

    std::vector<std::string> run_categories = opts.categories;

    // Interactive TTY without --yes: let user pick categories (when --category not set) and confirm
    if (tui::is_tty() && !opts.yes && !opts.json) {
        auto scan_res = execute_clean_internal(opts.profile, run_categories, opts.excludes, false, true, opts.verbose);
        JsonValue preview = build_clean_json(scan_res);
        uint64_t total_bytes = scan_res.total_bytes;

        if (!opts.no_tui && run_categories.empty()) {
            std::vector<std::string> labels;
            std::vector<std::string> cat_ids;
            std::vector<uint64_t> cat_bytes;
            std::vector<bool> initial;
            for (const auto& cat : scan_res.categories) {
                if (cat.review_only || cat.total_bytes == 0) continue;
                labels.push_back(cat.name + " [" + cat.id + "] — " +
                                 config::human_bytes(cat.total_bytes) + " (" +
                                 std::to_string(cat.file_count) + " files)");
                cat_ids.push_back(cat.id);
                cat_bytes.push_back(cat.total_bytes);
                initial.push_back(true);
            }
            if (cat_ids.empty()) {
                print_clean_summary(preview, opts.verbose);
                std::cout << tui::ansi::Green << "Nothing to clean." << tui::ansi::Reset << "\n";
                return 0;
            }
            auto chosen = tui::interactive_checklist(
                "Molt Clean (" + opts.profile + ") — Select categories", labels, initial);
            if (chosen.empty()) {
                std::cout << "Cancelled.\n";
                return 0;
            }
            uint64_t chosen_bytes = 0;
            for (size_t i = 0; i < chosen.size() && i < cat_ids.size(); ++i) {
                if (chosen[i]) {
                    run_categories.push_back(cat_ids[i]);
                    chosen_bytes += cat_bytes[i];
                }
            }
            if (run_categories.empty()) {
                std::cout << "No categories selected. Cancelled.\n";
                return 0;
            }
            print_clean_summary(preview, opts.verbose);
            std::string action_verb = use_trash ? "Move to Trash" : "Proceed with cleanup";
            if (!tui::confirm_prompt(action_verb + " (" + config::human_bytes(chosen_bytes) + ", " +
                                     std::to_string(run_categories.size()) + " categories)?", false)) {
                std::cout << "Cancelled.\n";
                return 0;
            }
        } else {
            print_clean_summary(preview, opts.verbose);
            if (total_bytes == 0) {
                std::cout << tui::ansi::Green << "Nothing to clean." << tui::ansi::Reset << "\n";
                return 0;
            }
            if (!tui::confirm_prompt("Proceed with cleanup (" + config::human_bytes(total_bytes) + ")?", false)) {
                std::cout << "Cancelled.\n";
                return 0;
            }
        }
    }

    JsonValue result = api_clean_run(opts.profile, run_categories, opts.excludes, use_trash, false);
    if (opts.json) {
        std::cout << result.serialize(true) << "\n";
    } else {
        print_clean_summary(result, opts.verbose);
    }
    return (result.has("error") && !result.get("error").as_string().empty()) ? 1 : 0;
}

} // namespace mole::commands
