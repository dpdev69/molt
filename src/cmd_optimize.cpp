#include "mole/commands.hpp"
#include "mole/config.hpp"
#include "mole/history.hpp"
#include "mole/json.hpp"
#include "mole/safety.hpp"
#include "mole/tui.hpp"
#include "mole/types.hpp"

#include <chrono>
#include <cmath>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <sys/stat.h>
#include <sys/statvfs.h>

namespace mole::commands {

namespace {

bool is_dir_exists(const std::string& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool is_file_exists(const std::string& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::vector<std::string> list_dir_names(const std::string& dir) {
    std::vector<std::string> out;
    DIR* d = ::opendir(dir.c_str());
    if (!d) return out;
    while (struct dirent* ent = ::readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        out.emplace_back(ent->d_name);
    }
    ::closedir(d);
    return out;
}

std::vector<std::string> find_firefox_sqlite_files() {
    std::vector<std::string> out;
    std::string ff = config::home_dir() + "/.mozilla/firefox";
    if (!is_dir_exists(ff)) return out;
    for (const auto& prof : list_dir_names(ff)) {
        std::string pdir = ff + "/" + prof;
        if (!is_dir_exists(pdir)) continue;
        for (const auto& fname : list_dir_names(pdir)) {
            if (fname.size() > 7 && fname.compare(fname.size() - 7, 7, ".sqlite") == 0) {
                std::string full = pdir + "/" + fname;
                if (is_file_exists(full)) out.push_back(full);
            }
        }
    }
    return out;
}

std::vector<std::string> find_user_icon_themes() {
    std::vector<std::string> out;
    std::string icons = config::home_dir() + "/.local/share/icons";
    if (!is_dir_exists(icons)) return out;
    for (const auto& theme : list_dir_names(icons)) {
        std::string tdir = icons + "/" + theme;
        if (is_dir_exists(tdir) && is_file_exists(tdir + "/index.theme")) {
            out.push_back(tdir);
        }
    }
    return out;
}

std::vector<std::string> parse_failed_units(const std::string& stdout_str) {
    std::vector<std::string> units;
    for (const auto& line : config::split(stdout_str, '\n')) {
        std::string t = config::trim(line);
        if (t.empty()) continue;
        // First whitespace-separated token (skip leading bullet if any)
        size_t i = 0;
        while (i < t.size() && (static_cast<unsigned char>(t[i]) > 127 || t[i] == '*' || t[i] == ' ')) {
            ++i;
        }
        size_t start = i;
        while (i < t.size() && !std::isspace(static_cast<unsigned char>(t[i]))) ++i;
        if (i > start) units.push_back(t.substr(start, i - start));
    }
    return units;
}

void read_swap_info(uint64_t& swap_total, uint64_t& swap_free) {
    swap_total = 0;
    swap_free = 0;
    std::ifstream in("/proc/meminfo");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("SwapTotal:", 0) == 0) {
            std::istringstream iss(line.substr(10));
            uint64_t kb = 0;
            iss >> kb;
            swap_total = kb * 1024ULL;
        } else if (line.rfind("SwapFree:", 0) == 0) {
            std::istringstream iss(line.substr(9));
            uint64_t kb = 0;
            iss >> kb;
            swap_free = kb * 1024ULL;
        }
    }
}

struct OptimizeRunInternal {
    bool safe_only = true;
    bool dry_run = true;
    double elapsed_ms = 0.0;
    std::vector<OptimizeTask> tasks;
    std::string lock_error;
};

OptimizeRunInternal execute_optimize_internal(bool safe_only, bool dry_run) {
    auto t0 = std::chrono::steady_clock::now();
    OptimizeRunInternal res;
    res.safe_only = safe_only;
    res.dry_run = dry_run;

    std::unique_ptr<safety::LockGuard> lock;
    if (!dry_run) {
        lock = std::make_unique<safety::LockGuard>();
        if (!lock->acquired()) {
            res.lock_error = "Another mole operation is already running (/tmp/mole-cleanup.lock)";
            auto t1 = std::chrono::steady_clock::now();
            res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            return res;
        }
    }

    std::string home = config::home_dir();

    // 1. font-cache
    {
        OptimizeTask t;
        t.id = "font-cache";
        t.name = "Font Cache Rebuild";
        t.description = "Rebuild fontconfig cache (fc-cache -f)";
        t.safe = true;
        t.available = config::binary_exists("fc-cache");
        if (!t.available) {
            t.message = "fc-cache not installed";
        } else if (!dry_run) {
            t.ran = true;
            auto out = config::run_cmd_capture({"fc-cache", "-f"}, 30000);
            t.ok = (out.exit_code == 0);
            t.message = t.ok ? "Font cache rebuilt" : ("fc-cache failed: " + config::trim(out.stderr_str));
        } else {
            t.message = "Ready to run fc-cache -f";
        }
        res.tasks.push_back(std::move(t));
    }

    // 2. desktop-db
    {
        OptimizeTask t;
        t.id = "desktop-db";
        t.name = "Desktop Application Database";
        t.description = "Update ~/.local/share/applications MIME database";
        t.safe = true;
        std::string app_dir = home + "/.local/share/applications";
        t.available = config::binary_exists("update-desktop-database") && is_dir_exists(app_dir);
        if (!t.available) {
            t.message = !config::binary_exists("update-desktop-database")
                ? "update-desktop-database not installed"
                : "~/.local/share/applications does not exist";
        } else if (!dry_run) {
            t.ran = true;
            auto out = config::run_cmd_capture({"update-desktop-database", app_dir}, 15000);
            t.ok = (out.exit_code == 0);
            t.message = t.ok ? "Desktop database updated" : ("Failed: " + config::trim(out.stderr_str));
        } else {
            t.message = "Ready to update " + app_dir;
        }
        res.tasks.push_back(std::move(t));
    }

    // 3. icon-cache
    {
        OptimizeTask t;
        t.id = "icon-cache";
        t.name = "GTK Icon Cache";
        t.description = "Refresh user GTK icon theme caches (gtk-update-icon-cache)";
        t.safe = true;
        auto themes = find_user_icon_themes();
        t.available = config::binary_exists("gtk-update-icon-cache");
        if (!t.available) {
            t.message = "gtk-update-icon-cache not installed";
        } else if (themes.empty()) {
            t.message = "No user icon themes with index.theme found";
            if (!dry_run) {
                t.ran = true;
                t.ok = true;
            }
        } else if (!dry_run) {
            t.ran = true;
            int ok_cnt = 0;
            int fail_cnt = 0;
            for (const auto& theme_dir : themes) {
                auto out = config::run_cmd_capture({"gtk-update-icon-cache", "-f", "-t", theme_dir}, 15000);
                if (out.exit_code == 0) ++ok_cnt;
                else ++fail_cnt;
            }
            t.ok = (fail_cnt == 0);
            t.message = "Updated " + std::to_string(ok_cnt) + "/" + std::to_string(themes.size()) + " icon theme caches";
        } else {
            t.message = "Ready to refresh " + std::to_string(themes.size()) + " user icon theme(s)";
        }
        res.tasks.push_back(std::move(t));
    }

    // 4. systemd-failed
    {
        OptimizeTask t;
        t.id = "systemd-failed";
        t.name = "Failed Systemd Units";
        t.description = "Inspect failed system/user systemd units" +
                        std::string(safe_only ? " (read-only diagnostic)" : " (resets failed user units)");
        t.safe = true;
        t.available = config::binary_exists("systemctl");
        if (!t.available) {
            t.message = "systemctl not available";
        } else {
            auto sys_out = config::run_cmd_capture({"systemctl", "--failed", "--no-legend", "--plain"}, 5000);
            auto usr_out = config::run_cmd_capture({"systemctl", "--user", "--failed", "--no-legend", "--plain"}, 5000);
            auto sys_units = (sys_out.exit_code == 0) ? parse_failed_units(sys_out.stdout_str) : std::vector<std::string>{};
            auto usr_units = (usr_out.exit_code == 0) ? parse_failed_units(usr_out.stdout_str) : std::vector<std::string>{};

            std::ostringstream oss;
            oss << "system=" << sys_units.size() << " failed, user=" << usr_units.size() << " failed";
            if (!sys_units.empty()) {
                oss << " [sys: " << sys_units[0] << (sys_units.size() > 1 ? ", ..." : "") << "]";
            }
            if (!usr_units.empty()) {
                oss << " [user: " << usr_units[0] << (usr_units.size() > 1 ? ", ..." : "") << "]";
            }

            if (!dry_run) {
                t.ran = true;
                if (!safe_only && !usr_units.empty()) {
                    auto rst = config::run_cmd_capture({"systemctl", "--user", "reset-failed"}, 5000);
                    if (rst.exit_code == 0) {
                        oss << " -> reset failed user units";
                    } else {
                        t.ok = false;
                        oss << " -> reset-failed error: " << config::trim(rst.stderr_str);
                    }
                }
            }
            t.message = oss.str();
        }
        res.tasks.push_back(std::move(t));
    }

    // 5. firefox-vacuum
    {
        OptimizeTask t;
        t.id = "firefox-vacuum";
        t.name = "Firefox SQLite Vacuum";
        t.description = "VACUUM Firefox profile .sqlite databases when Firefox is closed";
        t.safe = true;

        bool ff_running = safety::is_process_running("firefox");
        auto dbs = find_firefox_sqlite_files();
        bool has_py = config::binary_exists("python3");

        if (ff_running) {
            t.available = false;
            t.message = "Skipped: Firefox is currently running";
        } else if (!has_py) {
            t.available = false;
            t.message = "python3 not installed";
        } else if (dbs.empty()) {
            t.available = false;
            t.message = "No Firefox profile .sqlite files found";
        } else if (!dry_run) {
            t.ran = true;
            uint64_t before_bytes = 0;
            for (const auto& p : dbs) {
                struct stat st {};
                if (::stat(p.c_str(), &st) == 0) before_bytes += static_cast<uint64_t>(st.st_size);
            }
            std::vector<std::string> argv = {
                "python3", "-c",
                "import sqlite3, sys\n"
                "ok = 0\n"
                "for p in sys.argv[1:]:\n"
                "    try:\n"
                "        con = sqlite3.connect(p, timeout=5)\n"
                "        con.execute('VACUUM')\n"
                "        con.close()\n"
                "        ok += 1\n"
                "    except Exception:\n"
                "        pass\n"
                "print(ok)\n"
            };
            for (const auto& p : dbs) argv.push_back(p);
            auto out = config::run_cmd_capture(argv, 60000);
            uint64_t after_bytes = 0;
            for (const auto& p : dbs) {
                struct stat st {};
                if (::stat(p.c_str(), &st) == 0) after_bytes += static_cast<uint64_t>(st.st_size);
            }
            t.ok = (out.exit_code == 0);
            uint64_t saved = before_bytes > after_bytes ? (before_bytes - after_bytes) : 0;
            t.message = t.ok
                ? ("Vacuumed " + config::trim(out.stdout_str) + "/" + std::to_string(dbs.size()) +
                   " DBs (saved " + config::human_bytes(saved) + ")")
                : ("Vacuum error: " + config::trim(out.stderr_str));
        } else {
            t.message = "Ready to VACUUM " + std::to_string(dbs.size()) + " Firefox .sqlite database(s)";
        }
        res.tasks.push_back(std::move(t));
    }

    // 6. disk-health
    {
        OptimizeTask t;
        t.id = "disk-health";
        t.name = "Disk & Swap Health";
        t.description = "Check root NVMe free space %, inode %, and swap usage";
        t.safe = true;
        t.available = true;

        struct statvfs vfs {};
        if (::statvfs("/", &vfs) == 0 && vfs.f_blocks > 0) {
            uint64_t total = static_cast<uint64_t>(vfs.f_blocks) * static_cast<uint64_t>(vfs.f_frsize);
            uint64_t avail = static_cast<uint64_t>(vfs.f_bavail) * static_cast<uint64_t>(vfs.f_frsize);
            double free_pct = (total > 0) ? (100.0 * static_cast<double>(avail) / static_cast<double>(total)) : 0.0;
            double inode_used_pct = (vfs.f_files > 0)
                ? (100.0 * static_cast<double>(vfs.f_files - vfs.f_ffree) / static_cast<double>(vfs.f_files))
                : 0.0;

            uint64_t swap_total = 0;
            uint64_t swap_free = 0;
            read_swap_info(swap_total, swap_free);
            uint64_t swap_used = swap_total > swap_free ? (swap_total - swap_free) : 0;
            double swap_pct = (swap_total > 0) ? (100.0 * static_cast<double>(swap_used) / static_cast<double>(swap_total)) : 0.0;

            std::ostringstream oss;
            oss << std::fixed << std::setprecision(1)
                << "Root free: " << config::human_bytes(avail) << " (" << free_pct << "%), "
                << "inodes used: " << inode_used_pct << "%, "
                << "swap used: " << config::human_bytes(swap_used) << "/" << config::human_bytes(swap_total)
                << " (" << swap_pct << "%)";
            t.message = oss.str();
            t.ok = (free_pct >= 10.0 && inode_used_pct < 90.0);
            if (!dry_run) t.ran = true;
        } else {
            t.ok = false;
            t.message = "Failed to query statvfs('/')";
        }
        res.tasks.push_back(std::move(t));
    }

    auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return res;
}

JsonValue build_optimize_json(const OptimizeRunInternal& r) {
    JsonValue root = JsonValue::object();
    root.set("command", "optimize");
    root.set("safe_only", r.safe_only);
    root.set("dry_run", r.dry_run);
    root.set("elapsed_ms", std::round(r.elapsed_ms * 100.0) / 100.0);
    if (!r.lock_error.empty()) root.set("error", r.lock_error);

    JsonValue arr = JsonValue::array();
    for (const auto& t : r.tasks) {
        JsonValue o = JsonValue::object();
        o.set("id", t.id);
        o.set("name", t.name);
        o.set("description", t.description);
        o.set("safe", t.safe);
        o.set("available", t.available);
        o.set("ran", t.ran);
        o.set("ok", t.ok);
        o.set("message", t.message);
        arr.push(std::move(o));
    }
    root.set("tasks", std::move(arr));
    return root;
}

void print_optimize_report(const JsonValue& j) {
    using namespace tui::ansi;
    bool dry = j.get("dry_run").as_bool(true);
    std::cout << Bold << Cyan << "Molt Optimize" << Reset
              << "  mode=" << (dry ? (std::string(Yellow) + "dry-run" + Reset) : (std::string(Green) + "apply" + Reset))
              << "\n\n";

    if (j.has("error") && !j.get("error").as_string().empty()) {
        std::cerr << Red << "Error: " << j.get("error").as_string() << Reset << "\n";
        return;
    }

    for (const auto& t : j.get("tasks").as_array()) {
        bool avail = t.get("available").as_bool(false);
        bool ran = t.get("ran").as_bool(false);
        bool ok = t.get("ok").as_bool(true);
        std::cout << "  ";
        if (!avail) std::cout << Dim << "[SKIP] " << Reset;
        else if (ran && ok) std::cout << Green << "[OK]   " << Reset;
        else if (ran && !ok) std::cout << Red << "[ERR]  " << Reset;
        else if (!ok) std::cout << Yellow << "[WARN] " << Reset;
        else std::cout << Cyan << "[*]    " << Reset;

        std::cout << Bold << std::left << std::setw(28) << t.get("name").as_string() << Reset
                  << " " << t.get("message").as_string() << "\n";
    }
    std::cout << "\n";
}

} // namespace

JsonValue api_optimize_scan(bool safe_only) {
    auto res = execute_optimize_internal(safe_only, true);
    return build_optimize_json(res);
}

JsonValue api_optimize_run(bool safe_only, bool dry_run) {
    auto res = execute_optimize_internal(safe_only, dry_run);
    JsonValue j = build_optimize_json(res);

    if (!dry_run && res.lock_error.empty()) {
        uint64_t ran_cnt = 0;
        uint64_t skip_cnt = 0;
        for (const auto& t : res.tasks) {
            if (t.ran && t.ok) ++ran_cnt;
            else ++skip_cnt;
        }
        HistoryEntry he;
        he.timestamp = config::iso8601_now();
        he.command = "optimize";
        he.profile = safe_only ? "safe" : "full";
        he.dry_run = false;
        he.used_trash = false;
        he.freed_bytes = 0;
        he.items_cleaned = ran_cnt;
        he.items_skipped = skip_cnt;
        he.duration_ms = res.elapsed_ms;
        he.summary = "Executed " + std::to_string(ran_cnt) + " optimization tasks";
        history::append_history(he);
    }
    return j;
}

int cmd_optimize(const CliOptions& opts) {
    bool non_interactive_preview = opts.dry_run || (!tui::is_tty() && !opts.yes) || (opts.json && !opts.yes);

    if (non_interactive_preview) {
        JsonValue j = api_optimize_scan(opts.safe_only);
        if (opts.json) {
            std::cout << j.serialize(true) << "\n";
        } else {
            print_optimize_report(j);
            std::cout << tui::ansi::Yellow << "Dry-run preview. Pass --yes to apply." << tui::ansi::Reset << "\n";
        }
        return 0;
    }

    if (tui::is_tty() && !opts.yes && !opts.json) {
        JsonValue preview = api_optimize_scan(opts.safe_only);
        print_optimize_report(preview);
        if (!tui::confirm_prompt("Run available optimization tasks?", false)) {
            std::cout << "Cancelled.\n";
            return 0;
        }
    }

    JsonValue result = api_optimize_run(opts.safe_only, false);
    if (opts.json) {
        std::cout << result.serialize(true) << "\n";
    } else {
        print_optimize_report(result);
    }
    return (result.has("error") && !result.get("error").as_string().empty()) ? 1 : 0;
}

} // namespace mole::commands
