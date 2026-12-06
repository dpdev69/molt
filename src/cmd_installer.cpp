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
#include <cmath>
#include <cstring>
#include <dirent.h>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sys/stat.h>

namespace mole::commands {

namespace {

std::string to_lower_str(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool is_installer_extension(const std::string& filename) {
    std::string low = to_lower_str(filename);
    static const std::vector<std::string> kExts = {
        ".deb", ".appimage", ".rpm", ".iso", ".dmg", ".pkg",
        ".tar.gz", ".tar.xz", ".zip"
    };
    for (const auto& ext : kExts) {
        if (ends_with(low, ext)) return true;
    }
    return false;
}

std::string basename_of(const std::string& p) {
    if (p.empty()) return "";
    size_t end = p.size();
    while (end > 1 && p[end - 1] == '/') --end;
    size_t slash = p.rfind('/', end - 1);
    if (slash == std::string::npos) return p.substr(0, end);
    return p.substr(slash + 1, end - slash - 1);
}

bool is_excluded_inst(const std::string& path, const std::vector<std::string>& excludes) {
    std::string base = basename_of(path);
    for (const auto& raw : excludes) {
        if (raw.empty()) continue;
        std::string pat = config::expand_tilde(raw);
        if (path == pat) return true;
        if (config::glob_match(pat, path) || config::glob_match(raw, path) ||
            config::glob_match(raw, base)) {
            return true;
        }
    }
    return false;
}

void scan_dir_for_installers(const std::string& dir,
                             const std::string& source,
                             int max_depth,
                             int min_age_days,
                             int64_t now,
                             const std::vector<std::string>& whitelist,
                             const std::vector<std::string>& excludes,
                             std::vector<InstallerItem>& out) {
    if (max_depth < 0) return;
    DIR* d = ::opendir(dir.c_str());
    if (!d) return;
    while (struct dirent* ent = ::readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        std::string name = ent->d_name;
        std::string full = dir + "/" + name;
        struct stat st {};
        if (::lstat(full.c_str(), &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            if (max_depth > 0) {
                scan_dir_for_installers(full, source, max_depth - 1, min_age_days, now, whitelist, excludes, out);
            }
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;
        if (!is_installer_extension(name)) continue;
        if (safety::is_protected_path(full)) continue;
        if (safety::is_whitelisted(full, whitelist)) continue;
        if (is_excluded_inst(full, excludes)) continue;

        InstallerItem it;
        it.path = full;
        it.name = name;
        it.source = source;
        it.bytes = static_cast<uint64_t>(st.st_size);
        it.age_days = (now > static_cast<int64_t>(st.st_mtime))
            ? static_cast<int>((now - static_cast<int64_t>(st.st_mtime)) / 86400LL)
            : 0;
        it.selected_default = (it.age_days >= min_age_days);
        out.push_back(std::move(it));
    }
    ::closedir(d);
}

struct InstallerScanResult {
    int min_age_days = 14;
    double elapsed_ms = 0.0;
    uint64_t total_bytes = 0;
    uint64_t selected_bytes = 0;
    std::vector<InstallerItem> items;
};

InstallerScanResult scan_installers_internal(int min_age_days, const std::vector<std::string>& excludes) {
    auto t0 = std::chrono::steady_clock::now();
    InstallerScanResult res;
    MoleConfig cfg = config::load_config();
    res.min_age_days = (min_age_days >= 0) ? min_age_days : cfg.installer_min_age_days;

    std::string home = config::home_dir();
    std::vector<std::string> whitelist = config::load_whitelist();
    int64_t now = config::unix_now();

    scan_dir_for_installers(home + "/Downloads", "Downloads", 1, res.min_age_days, now, whitelist, excludes, res.items);
    scan_dir_for_installers(home + "/Desktop", "Desktop", 0, res.min_age_days, now, whitelist, excludes, res.items);
    scan_dir_for_installers(home + "/.cache/Homebrew", "Homebrew", 2, res.min_age_days, now, whitelist, excludes, res.items);
    scan_dir_for_installers("/var/cache/apt/archives", "APT", 0, res.min_age_days, now, whitelist, excludes, res.items);

    std::sort(res.items.begin(), res.items.end(), [](const InstallerItem& a, const InstallerItem& b) {
        return a.bytes > b.bytes;
    });

    for (const auto& it : res.items) {
        res.total_bytes += it.bytes;
        if (it.selected_default) res.selected_bytes += it.bytes;
    }

    auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return res;
}

JsonValue installer_item_to_json(const InstallerItem& it) {
    JsonValue o = JsonValue::object();
    o.set("path", it.path);
    o.set("name", it.name);
    o.set("source", it.source);
    o.set("bytes", it.bytes);
    o.set("age_days", it.age_days);
    o.set("selected_default", it.selected_default);
    o.set("cleaned", it.cleaned);
    o.set("error", it.error);
    return o;
}

JsonValue build_installer_scan_json(const InstallerScanResult& r) {
    JsonValue root = JsonValue::object();
    root.set("command", "installer");
    root.set("dry_run", true);
    root.set("min_age_days", r.min_age_days);
    root.set("elapsed_ms", std::round(r.elapsed_ms * 100.0) / 100.0);
    root.set("total_bytes", r.total_bytes);
    root.set("selected_bytes", r.selected_bytes);

    JsonValue arr = JsonValue::array();
    for (const auto& it : r.items) arr.push(installer_item_to_json(it));
    root.set("items", std::move(arr));
    return root;
}

void print_installer_table(const InstallerScanResult& r, bool verbose) {
    using namespace tui::ansi;
    std::cout << Bold << Cyan << "Molt Installer Cleaner" << Reset
              << "  min-age=" << r.min_age_days << "d"
              << "  found=" << r.items.size() << "\n\n";

    if (r.items.empty()) {
        std::cout << Green << "  No installer archives found." << Reset << "\n";
        return;
    }

    for (const auto& it : r.items) {
        std::cout << "  " << (it.selected_default ? (std::string(Green) + "[SEL] " + Reset) : (std::string(Dim) + "[NEW] " + Reset))
                  << std::left << std::setw(10) << it.source << " "
                  << std::right << std::setw(10) << config::human_bytes(it.bytes) << "  "
                  << std::right << std::setw(4) << it.age_days << "d  "
                  << tui::truncate(verbose ? it.path : it.name, verbose ? 100 : 52) << "\n";
    }

    std::cout << "\n" << Bold
              << "Total: " << config::human_bytes(r.total_bytes)
              << "  |  Older than " << r.min_age_days << "d (selected): " << Green
              << config::human_bytes(r.selected_bytes) << Reset << "\n";
}

} // namespace

JsonValue api_installer_scan(int min_age_days) {
    MoleConfig cfg = config::load_config();
    int age = (min_age_days >= 0) ? min_age_days : cfg.installer_min_age_days;
    auto res = scan_installers_internal(age, {});
    return build_installer_scan_json(res);
}

JsonValue api_installer_run(const std::vector<std::string>& selected_paths, bool use_trash, bool dry_run) {
    auto t0 = std::chrono::steady_clock::now();
    JsonValue root = JsonValue::object();
    root.set("command", "installer");
    root.set("dry_run", dry_run);

    std::unique_ptr<safety::LockGuard> lock;
    if (!dry_run) {
        lock = std::make_unique<safety::LockGuard>();
        if (!lock->acquired()) {
            root.set("error", "Another mole cleanup is already running (/tmp/mole-cleanup.lock)");
            root.set("freed_bytes", static_cast<uint64_t>(0));
            root.set("items", JsonValue::array());
            return root;
        }
    }

    std::vector<std::string> whitelist = config::load_whitelist();
    uint64_t total_bytes = 0;
    uint64_t freed_bytes = 0;
    uint64_t cleaned_count = 0;
    uint64_t skipped_count = 0;
    JsonValue items_arr = JsonValue::array();

    for (const auto& raw_path : selected_paths) {
        std::string p = config::expand_tilde(raw_path);
        InstallerItem it;
        it.path = p;
        it.name = basename_of(p);
        if (p.find("/Downloads") != std::string::npos) it.source = "Downloads";
        else if (p.find("/Desktop") != std::string::npos) it.source = "Desktop";
        else if (p.find("Homebrew") != std::string::npos) it.source = "Homebrew";
        else if (p.find("/var/cache/apt") != std::string::npos) it.source = "APT";

        struct stat st {};
        if (::lstat(p.c_str(), &st) != 0) {
            it.error = "File does not exist";
            ++skipped_count;
            items_arr.push(installer_item_to_json(it));
            continue;
        }
        it.bytes = static_cast<uint64_t>(st.st_size);
        total_bytes += it.bytes;

        if (safety::is_protected_path(p)) {
            it.error = "Protected path";
            ++skipped_count;
        } else if (safety::is_whitelisted(p, whitelist)) {
            it.error = "Whitelisted";
            ++skipped_count;
        } else if (!dry_run) {
            std::string err;
            uint64_t freed = 0;
            uint64_t fcnt = 0;
            if (fs_fast::remove_path(p, use_trash, false, err, &freed, &fcnt)) {
                it.cleaned = true;
                freed_bytes += (freed > 0 ? freed : it.bytes);
                ++cleaned_count;
            } else {
                if (it.source == "APT") {
                    it.error = err + " (use 'mo clean --category system-apt' or sudo)";
                } else {
                    it.error = err;
                }
                ++skipped_count;
            }
        }
        items_arr.push(installer_item_to_json(it));
    }

    auto t1 = std::chrono::steady_clock::now();
    double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    root.set("elapsed_ms", std::round(elapsed_ms * 100.0) / 100.0);
    root.set("total_bytes", total_bytes);
    root.set("freed_bytes", freed_bytes);
    root.set("items_cleaned", cleaned_count);
    root.set("items_skipped", skipped_count);
    root.set("items", std::move(items_arr));

    if (!dry_run) {
        HistoryEntry he;
        he.timestamp = config::iso8601_now();
        he.command = "installer";
        he.profile = "safe";
        he.dry_run = false;
        he.used_trash = use_trash;
        he.freed_bytes = freed_bytes;
        he.items_cleaned = cleaned_count;
        he.items_skipped = skipped_count;
        he.duration_ms = elapsed_ms;
        he.summary = "Removed " + std::to_string(cleaned_count) + " installer files (" +
                     config::human_bytes(freed_bytes) + ")";
        history::append_history(he);
    }
    return root;
}

int cmd_installer(const CliOptions& opts) {
    MoleConfig cfg = config::load_config();
    bool use_trash = opts.use_trash || cfg.trash_by_default;
    // CliOptions defaults min_age_days to 7 (for purge); use installer_min_age_days (14) as installer default
    int min_age = (opts.min_age_days == 7) ? cfg.installer_min_age_days : opts.min_age_days;

    auto scan = scan_installers_internal(min_age, opts.excludes);
    bool non_interactive_preview = opts.dry_run || (!tui::is_tty() && !opts.yes) || (opts.json && !opts.yes);

    if (non_interactive_preview) {
        JsonValue j = build_installer_scan_json(scan);
        if (opts.json) {
            std::cout << j.serialize(true) << "\n";
        } else {
            print_installer_table(scan, opts.verbose);
            std::cout << tui::ansi::Yellow << "Dry-run preview. Pass --yes to apply." << tui::ansi::Reset << "\n";
        }
        return 0;
    }

    std::vector<std::string> selected_paths;
    uint64_t selected_bytes = 0;

    if (tui::is_tty() && !opts.yes && !opts.json) {
        if (!opts.no_tui && !scan.items.empty()) {
            std::vector<std::string> labels;
            std::vector<bool> initial;
            for (const auto& it : scan.items) {
                labels.push_back("[" + it.source + "] " + config::human_bytes(it.bytes) +
                                 " (" + std::to_string(it.age_days) + "d) " + it.name);
                initial.push_back(it.selected_default);
            }
            auto chosen = tui::interactive_checklist("Molt Installer Cleaner — Select files to remove", labels, initial);
            if (chosen.empty()) {
                std::cout << "Cancelled.\n";
                return 0;
            }
            for (size_t i = 0; i < chosen.size() && i < scan.items.size(); ++i) {
                if (chosen[i]) {
                    selected_paths.push_back(scan.items[i].path);
                    selected_bytes += scan.items[i].bytes;
                }
            }
        } else {
            print_installer_table(scan, opts.verbose);
            for (const auto& it : scan.items) {
                if (it.selected_default) {
                    selected_paths.push_back(it.path);
                    selected_bytes += it.bytes;
                }
            }
        }

        if (selected_paths.empty()) {
            std::cout << tui::ansi::Green << "No installer files selected." << tui::ansi::Reset << "\n";
            return 0;
        }
        if (!tui::confirm_prompt("Remove " + std::to_string(selected_paths.size()) + " installer files (" +
                                     config::human_bytes(selected_bytes) + ")?",
                                 false)) {
            std::cout << "Cancelled.\n";
            return 0;
        }
    } else {
        for (const auto& it : scan.items) {
            if (it.selected_default) {
                selected_paths.push_back(it.path);
                selected_bytes += it.bytes;
            }
        }
    }

    JsonValue result = api_installer_run(selected_paths, use_trash, false);
    if (opts.json) {
        std::cout << result.serialize(true) << "\n";
    } else {
        if (result.has("error") && !result.get("error").as_string().empty()) {
            std::cerr << tui::ansi::Red << "Error: " << result.get("error").as_string() << tui::ansi::Reset << "\n";
            return 1;
        }
        std::cout << tui::ansi::Green << "Removed " << result.get("items_cleaned").as_int(0)
                  << " installer files, freed "
                  << config::human_bytes(static_cast<uint64_t>(result.get("freed_bytes").as_int(0)))
                  << "." << tui::ansi::Reset << "\n";
        for (const auto& it : result.get("items").as_array()) {
            if (!it.get("error").as_string().empty()) {
                std::cerr << tui::ansi::Red << "  [ERR] " << it.get("path").as_string()
                          << ": " << it.get("error").as_string() << tui::ansi::Reset << "\n";
            }
        }
    }
    return (result.has("error") && !result.get("error").as_string().empty()) ? 1 : 0;
}

} // namespace mole::commands
