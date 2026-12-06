#include "mole/commands.hpp"
#include "mole/config.hpp"
#include "mole/fs_fast.hpp"
#include "mole/history.hpp"
#include "mole/json.hpp"
#include "mole/safety.hpp"
#include "mole/tui.hpp"
#include "mole/types.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sys/stat.h>
#include <unordered_set>

namespace mole::commands {

namespace {

const std::vector<std::string>& purge_target_names() {
    static const std::vector<std::string> kTargets = {
        "node_modules", "target", "dist", "build", ".next", ".nuxt",
        "__pycache__", ".pytest_cache", ".mypy_cache", ".ruff_cache",
        ".turbo", "coverage", ".gradle", "venv", ".venv"
    };
    return kTargets;
}

std::string basename_of(const std::string& p) {
    if (p.empty()) return "";
    size_t end = p.size();
    while (end > 1 && p[end - 1] == '/') --end;
    size_t slash = p.rfind('/', end - 1);
    if (slash == std::string::npos) return p.substr(0, end);
    return p.substr(slash + 1, end - slash - 1);
}

std::string dirname_of(const std::string& p) {
    if (p.empty()) return "";
    size_t end = p.size();
    while (end > 1 && p[end - 1] == '/') --end;
    size_t slash = p.rfind('/', end - 1);
    if (slash == std::string::npos) return ".";
    if (slash == 0) return "/";
    return p.substr(0, slash);
}

bool is_excluded_purge(const std::string& path, const std::vector<std::string>& excludes) {
    std::string base = basename_of(path);
    for (const auto& raw : excludes) {
        if (raw.empty()) continue;
        std::string pat = config::expand_tilde(raw);
        if (path == pat) return true;
        if (!pat.empty() && path.size() > pat.size() &&
            path.compare(0, pat.size(), pat) == 0 && path[pat.size()] == '/') {
            return true;
        }
        if (config::glob_match(pat, path) || config::glob_match(raw, path) ||
            config::glob_match(raw, base)) {
            return true;
        }
    }
    return false;
}

struct PurgeScanResult {
    std::vector<std::string> roots;
    int min_age_days = 7;
    double elapsed_ms = 0.0;
    uint64_t total_bytes = 0;
    uint64_t selectable_bytes = 0;
    std::vector<PurgeItem> items;
};

PurgeScanResult scan_purge_internal(const std::vector<std::string>& raw_roots,
                                    int min_age_days,
                                    const std::vector<std::string>& excludes) {
    auto t0 = std::chrono::steady_clock::now();
    PurgeScanResult res;
    MoleConfig cfg = config::load_config();
    res.min_age_days = (min_age_days >= 0) ? min_age_days : cfg.purge_min_age_days;

    std::vector<std::string> source_roots = raw_roots.empty() ? config::load_purge_paths() : raw_roots;
    for (const auto& r : source_roots) {
        std::string exp = config::expand_tilde(config::trim(r));
        if (exp.empty()) continue;
        struct stat st {};
        if (::stat(exp.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            res.roots.push_back(exp);
        }
    }

    std::vector<std::string> whitelist = config::load_whitelist();
    int64_t now = config::unix_now();

    auto found = fs_fast::find_subdirs_named(res.roots, purge_target_names(), 6, true);
    std::unordered_set<std::string> seen;

    for (const auto& p : found) {
        std::string canon = safety::canonical_safe(p);
        if (!seen.insert(canon).second) continue;

        if (is_excluded_purge(p, excludes)) continue;

        PurgeItem it;
        it.path = p;
        it.project_root = dirname_of(p);
        it.artifact_name = basename_of(p);

        auto sz = fs_fast::scan_size(p);
        it.bytes = sz.allocated_bytes;
        it.files = sz.file_count;

        int64_t mtime = sz.newest_mtime;
        if (mtime <= 0) {
            struct stat st {};
            if (::lstat(p.c_str(), &st) == 0) mtime = static_cast<int64_t>(st.st_mtime);
        }
        it.age_days = (mtime > 0 && now > mtime) ? static_cast<int>((now - mtime) / 86400LL) : 0;
        it.recent = (it.age_days < res.min_age_days);
        it.review_only = false;

        if (safety::is_protected_path(p)) {
            it.protected_skip = true;
            it.skip_reason = "Protected system/user path";
        } else if (safety::is_whitelisted(p, whitelist)) {
            it.protected_skip = true;
            it.skip_reason = "Whitelisted";
        } else if (safety::has_git_or_keys(p)) {
            it.protected_skip = true;
            it.skip_reason = "Contains nested .git or sensitive key files";
        }

        res.total_bytes += it.bytes;
        if (!it.protected_skip && !it.review_only && !it.recent) {
            res.selectable_bytes += it.bytes;
        }
        res.items.push_back(std::move(it));
    }

    std::sort(res.items.begin(), res.items.end(), [](const PurgeItem& a, const PurgeItem& b) {
        return a.bytes > b.bytes;
    });

    auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return res;
}

JsonValue purge_item_to_json(const PurgeItem& it) {
    JsonValue o = JsonValue::object();
    o.set("project_root", it.project_root);
    o.set("path", it.path);
    o.set("artifact_name", it.artifact_name);
    o.set("bytes", it.bytes);
    o.set("files", it.files);
    o.set("age_days", it.age_days);
    o.set("recent", it.recent);
    o.set("review_only", it.review_only);
    o.set("protected_skip", it.protected_skip);
    o.set("skip_reason", it.skip_reason);
    o.set("cleaned", it.cleaned);
    o.set("freed_bytes", it.freed_bytes);
    o.set("error", it.error);
    return o;
}

JsonValue build_purge_scan_json(const PurgeScanResult& r) {
    JsonValue root = JsonValue::object();
    root.set("command", "purge");
    root.set("dry_run", true);
    root.set("min_age_days", r.min_age_days);
    root.set("elapsed_ms", std::round(r.elapsed_ms * 100.0) / 100.0);
    root.set("total_bytes", r.total_bytes);
    root.set("selectable_bytes", r.selectable_bytes);

    JsonValue roots_arr = JsonValue::array();
    for (const auto& rt : r.roots) roots_arr.push(rt);
    root.set("roots", std::move(roots_arr));

    JsonValue arr = JsonValue::array();
    for (const auto& it : r.items) arr.push(purge_item_to_json(it));
    root.set("items", std::move(arr));
    return root;
}

void print_purge_table(const PurgeScanResult& r, bool verbose) {
    using namespace tui::ansi;
    std::cout << Bold << Cyan << "Molt Purge" << Reset
              << "  min-age=" << r.min_age_days << "d"
              << "  found=" << r.items.size() << "\n";
    if (!r.roots.empty()) {
        std::cout << Dim << "  Roots: ";
        for (size_t i = 0; i < r.roots.size(); ++i) {
            if (i > 0) std::cout << ", ";
            std::cout << r.roots[i];
        }
        std::cout << Reset << "\n\n";
    }

    if (r.items.empty()) {
        std::cout << Green << "  No build artifacts found." << Reset << "\n";
        return;
    }

    for (const auto& it : r.items) {
        std::cout << "  ";
        if (it.protected_skip) std::cout << Red << "[PROT] " << Reset;
        else if (it.review_only) std::cout << Yellow << "[REV]  " << Reset;
        else if (it.recent) std::cout << Dim << "[NEW]  " << Reset;
        else std::cout << Green << "[SEL]  " << Reset;

        std::cout << std::right << std::setw(10) << config::human_bytes(it.bytes) << "  "
                  << std::right << std::setw(4) << it.age_days << "d  "
                  << std::left << tui::truncate(it.path, verbose ? 120 : 64);
        if (it.protected_skip) {
            std::cout << "  " << Red << "(" << it.skip_reason << ")" << Reset;
        } else if (it.review_only) {
            std::cout << "  " << Yellow << "(review-only)" << Reset;
        } else if (it.recent) {
            std::cout << "  " << Dim << "(recent <" << r.min_age_days << "d)" << Reset;
        }
        std::cout << "\n";
    }

    std::cout << "\n" << Bold
              << "Total artifacts: " << config::human_bytes(r.total_bytes)
              << "  |  Default selectable: " << Green << config::human_bytes(r.selectable_bytes) << Reset
              << Dim << " (" << std::fixed << std::setprecision(1) << r.elapsed_ms << " ms)" << Reset << "\n";
}

} // namespace

JsonValue api_purge_scan(const std::vector<std::string>& paths, int min_age_days) {
    auto res = scan_purge_internal(paths, min_age_days, {});
    return build_purge_scan_json(res);
}

JsonValue api_purge_run(const std::vector<std::string>& selected_paths, bool use_trash, bool dry_run) {
    auto t0 = std::chrono::steady_clock::now();
    JsonValue root = JsonValue::object();
    root.set("command", "purge");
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
        PurgeItem it;
        it.path = p;
        it.project_root = dirname_of(p);
        it.artifact_name = basename_of(p);

        struct stat st {};
        if (::lstat(p.c_str(), &st) != 0) {
            it.error = "Path does not exist";
            ++skipped_count;
            items_arr.push(purge_item_to_json(it));
            continue;
        }

        auto sz = fs_fast::scan_size(p);
        it.bytes = sz.allocated_bytes;
        it.files = sz.file_count;
        it.review_only = false;
        total_bytes += it.bytes;

        if (safety::is_protected_path(p)) {
            it.protected_skip = true;
            it.skip_reason = "Protected system/user path";
            ++skipped_count;
        } else if (safety::is_whitelisted(p, whitelist)) {
            it.protected_skip = true;
            it.skip_reason = "Whitelisted";
            ++skipped_count;
        } else if (safety::has_git_or_keys(p)) {
            it.protected_skip = true;
            it.skip_reason = "Contains nested .git or sensitive key files";
            ++skipped_count;
        } else if (!dry_run) {
            std::string err;
            uint64_t freed = 0;
            uint64_t fcnt = 0;
            if (fs_fast::remove_path(p, use_trash, false, err, &freed, &fcnt)) {
                it.cleaned = true;
                it.freed_bytes = freed > 0 ? freed : it.bytes;
                freed_bytes += it.freed_bytes;
                ++cleaned_count;
            } else {
                it.error = err;
                ++skipped_count;
            }
        }
        items_arr.push(purge_item_to_json(it));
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
        he.command = "purge";
        he.profile = "custom";
        he.dry_run = false;
        he.used_trash = use_trash;
        he.freed_bytes = freed_bytes;
        he.items_cleaned = cleaned_count;
        he.items_skipped = skipped_count;
        he.duration_ms = elapsed_ms;
        he.summary = "Purged " + std::to_string(cleaned_count) + " build artifact dirs (" +
                     config::human_bytes(freed_bytes) + ")";
        history::append_history(he);
    }

    return root;
}

int cmd_purge(const CliOptions& opts) {
    // Handle `mo purge --paths`
    if (opts.show_paths) {
        std::string cfg_file = config::mole_config_dir() + "/purge_paths.txt";
        if (!opts.positional.empty()) {
            if (!config::save_purge_paths(opts.positional)) {
                std::cerr << tui::ansi::Red << "Failed to save purge paths to " << cfg_file << tui::ansi::Reset << "\n";
                return 1;
            }
        }
        auto paths = config::load_purge_paths();
        if (opts.json) {
            JsonValue o = JsonValue::object();
            o.set("command", "purge");
            o.set("config_file", cfg_file);
            JsonValue arr = JsonValue::array();
            for (const auto& p : paths) arr.push(p);
            o.set("paths", std::move(arr));
            std::cout << o.serialize(true) << "\n";
        } else {
            std::cout << tui::ansi::Bold << "Purge scan roots" << tui::ansi::Reset
                      << tui::ansi::Dim << " (" << cfg_file << ")" << tui::ansi::Reset << ":\n";
            for (const auto& p : paths) {
                std::cout << "  - " << p << "\n";
            }
        }
        return 0;
    }

    MoleConfig cfg = config::load_config();
    bool use_trash = opts.use_trash || cfg.trash_by_default;
    int min_age = (opts.min_age_days >= 0) ? opts.min_age_days : cfg.purge_min_age_days;

    auto scan = scan_purge_internal(opts.positional, min_age, opts.excludes);
    bool non_interactive_preview = opts.dry_run || (!tui::is_tty() && !opts.yes) || (opts.json && !opts.yes);

    if (non_interactive_preview) {
        JsonValue j = build_purge_scan_json(scan);
        if (opts.json) {
            std::cout << j.serialize(true) << "\n";
        } else {
            print_purge_table(scan, opts.verbose);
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
            std::vector<size_t> idx_map;
            for (size_t i = 0; i < scan.items.size(); ++i) {
                const auto& it = scan.items[i];
                if (it.protected_skip) continue;
                std::string tag = it.review_only ? "[REV] " : (it.recent ? "[NEW] " : "[SEL] ");
                labels.push_back(tag + config::human_bytes(it.bytes) + " (" + std::to_string(it.age_days) + "d) " + it.path);
                initial.push_back(!it.recent && !it.review_only);
                idx_map.push_back(i);
            }
            if (labels.empty()) {
                print_purge_table(scan, opts.verbose);
                std::cout << tui::ansi::Green << "No purgeable artifacts found." << tui::ansi::Reset << "\n";
                return 0;
            }
            auto chosen = tui::interactive_checklist("Molt Purge — Select artifacts to remove", labels, initial);
            if (chosen.empty()) {
                std::cout << "Cancelled.\n";
                return 0;
            }
            for (size_t i = 0; i < chosen.size() && i < idx_map.size(); ++i) {
                if (chosen[i]) {
                    selected_paths.push_back(scan.items[idx_map[i]].path);
                    selected_bytes += scan.items[idx_map[i]].bytes;
                }
            }
        } else {
            print_purge_table(scan, opts.verbose);
            for (const auto& it : scan.items) {
                if (!it.protected_skip && !it.review_only && !it.recent) {
                    selected_paths.push_back(it.path);
                    selected_bytes += it.bytes;
                }
            }
        }

        if (selected_paths.empty()) {
            std::cout << tui::ansi::Green << "No items selected for purge." << tui::ansi::Reset << "\n";
            return 0;
        }
        if (!tui::confirm_prompt("Purge " + std::to_string(selected_paths.size()) + " artifact directories (" +
                                     config::human_bytes(selected_bytes) + ")?",
                                 false)) {
            std::cout << "Cancelled.\n";
            return 0;
        }
    } else {
        // --yes mode: purge only default-selectable (non-protected, non-review-only, >= min_age)
        for (const auto& it : scan.items) {
            if (!it.protected_skip && !it.review_only && !it.recent) {
                selected_paths.push_back(it.path);
                selected_bytes += it.bytes;
            }
        }
    }

    JsonValue result = api_purge_run(selected_paths, use_trash, false);
    if (opts.json) {
        std::cout << result.serialize(true) << "\n";
    } else {
        if (result.has("error") && !result.get("error").as_string().empty()) {
            std::cerr << tui::ansi::Red << "Error: " << result.get("error").as_string() << tui::ansi::Reset << "\n";
            return 1;
        }
        std::cout << tui::ansi::Green << "Purged " << result.get("items_cleaned").as_int(0)
                  << " directories, freed "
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
