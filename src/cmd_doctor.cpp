#include "mole/commands.hpp"
#include "mole/config.hpp"
#include "mole/json.hpp"
#include "mole/tui.hpp"
#include "mole/types.hpp"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace mole::commands {

namespace {

std::string read_os_pretty_name() {
    std::ifstream in("/etc/os-release");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("PRETTY_NAME=", 0) == 0) {
            std::string val = config::trim(line.substr(12));
            if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
                val = val.substr(1, val.size() - 2);
            }
            return val;
        }
    }
    return "Linux";
}

double read_uptime_hours() {
    std::ifstream in("/proc/uptime");
    double sec = 0.0;
    if (in >> sec) return sec / 3600.0;
    return 0.0;
}

std::vector<std::string> parse_failed_unit_names(const std::string& stdout_str) {
    std::vector<std::string> out;
    for (const auto& line : config::split(stdout_str, '\n')) {
        std::string t = config::trim(line);
        if (t.empty()) continue;
        size_t i = 0;
        while (i < t.size() && (static_cast<unsigned char>(t[i]) > 127 || t[i] == '*' || t[i] == ' ')) {
            ++i;
        }
        size_t start = i;
        while (i < t.size() && !std::isspace(static_cast<unsigned char>(t[i]))) ++i;
        if (i > start) out.push_back(t.substr(start, i - start));
    }
    return out;
}

bool path_in_env_path(const std::string& dir) {
    const char* env_p = std::getenv("PATH");
    if (!env_p) return false;
    for (const auto& tok : config::split(env_p, ':')) {
        if (tok == dir) return true;
    }
    return false;
}

bool is_path_writable_readonly_check(const std::string& file_path) {
    struct stat st {};
    if (::stat(file_path.c_str(), &st) == 0) {
        return ::access(file_path.c_str(), W_OK) == 0;
    }
    // Walk up until an existing parent directory is found (without creating anything!)
    std::string cur = file_path;
    while (true) {
        size_t slash = cur.rfind('/');
        if (slash == std::string::npos) break;
        cur = (slash == 0) ? "/" : cur.substr(0, slash);
        if (::stat(cur.c_str(), &st) == 0) {
            return S_ISDIR(st.st_mode) && ::access(cur.c_str(), W_OK | X_OK) == 0;
        }
        if (cur == "/") break;
    }
    return false;
}

} // namespace

JsonValue api_doctor_report() {
    std::vector<DoctorCheck> checks;
    std::string home = config::home_dir();

    // 1. OS & Kernel
    {
        DoctorCheck c;
        c.id = "os-kernel";
        c.name = "OS & Kernel";
        c.status = "ok";
        struct utsname u {};
        std::string kern = (::uname(&u) == 0)
            ? (std::string(u.sysname) + " " + u.release + " (" + u.machine + ")")
            : "unknown";
        std::ostringstream oss;
        oss << read_os_pretty_name() << " | " << kern
            << " | uptime " << std::fixed << std::setprecision(1) << read_uptime_hours() << "h";
        c.detail = oss.str();
        checks.push_back(std::move(c));
    }

    // 2. NVMe / Root Disk Space & Inodes
    {
        DoctorCheck c;
        c.id = "disk-space";
        c.name = "Root Disk & Inodes";
        struct statvfs vfs {};
        if (::statvfs("/", &vfs) == 0 && vfs.f_blocks > 0) {
            uint64_t total = static_cast<uint64_t>(vfs.f_blocks) * static_cast<uint64_t>(vfs.f_frsize);
            uint64_t avail = static_cast<uint64_t>(vfs.f_bavail) * static_cast<uint64_t>(vfs.f_frsize);
            double free_pct = (total > 0) ? (100.0 * static_cast<double>(avail) / static_cast<double>(total)) : 0.0;
            double inode_used_pct = (vfs.f_files > 0)
                ? (100.0 * static_cast<double>(vfs.f_files - vfs.f_ffree) / static_cast<double>(vfs.f_files))
                : 0.0;

            std::ostringstream oss;
            oss << std::fixed << std::setprecision(1)
                << config::human_bytes(avail) << " free / " << config::human_bytes(total)
                << " (" << free_pct << "% free) | inodes used: " << inode_used_pct << "%";
            c.detail = oss.str();

            if (free_pct < 5.0 || inode_used_pct > 95.0) {
                c.status = "error";
                c.fix_hint = "Disk critically low. Run 'mo analyze /' and 'mo clean --profile deep'.";
            } else if (free_pct < 15.0 || inode_used_pct > 85.0) {
                c.status = "warn";
                c.fix_hint = "Run 'mo clean --profile safe' or 'mo purge' to reclaim space.";
            } else {
                c.status = "ok";
            }
        } else {
            c.status = "error";
            c.detail = "Unable to inspect / via statvfs";
        }
        checks.push_back(std::move(c));
    }

    // 3. RAM & Swap Pressure
    {
        DoctorCheck c;
        c.id = "memory-swap";
        c.name = "RAM & Swap Pressure";
        uint64_t mem_total = 0, mem_avail = 0, swap_total = 0, swap_free = 0;
        std::ifstream in("/proc/meminfo");
        std::string line;
        while (std::getline(in, line)) {
            auto parse_kb = [&](const char* key, uint64_t& dst) {
                size_t len = std::strlen(key);
                if (line.rfind(key, 0) == 0) {
                    std::istringstream iss(line.substr(len));
                    uint64_t kb = 0;
                    iss >> kb;
                    dst = kb * 1024ULL;
                }
            };
            parse_kb("MemTotal:", mem_total);
            parse_kb("MemAvailable:", mem_avail);
            parse_kb("SwapTotal:", swap_total);
            parse_kb("SwapFree:", swap_free);
        }
        uint64_t swap_used = swap_total > swap_free ? (swap_total - swap_free) : 0;
        double avail_pct = (mem_total > 0) ? (100.0 * static_cast<double>(mem_avail) / static_cast<double>(mem_total)) : 0.0;
        double swap_pct = (swap_total > 0) ? (100.0 * static_cast<double>(swap_used) / static_cast<double>(swap_total)) : 0.0;

        std::ostringstream oss;
        oss << std::fixed << std::setprecision(1)
            << "RAM avail: " << config::human_bytes(mem_avail) << "/" << config::human_bytes(mem_total)
            << " (" << avail_pct << "%) | Swap used: " << config::human_bytes(swap_used)
            << "/" << config::human_bytes(swap_total) << " (" << swap_pct << "%)";
        c.detail = oss.str();

        if (mem_total == 0) {
            c.status = "error";
        } else if (avail_pct < 5.0) {
            c.status = "error";
            c.fix_hint = "Very low available RAM. Inspect top memory processes with 'mo status'.";
        } else if (avail_pct < 15.0 || swap_pct > 75.0) {
            c.status = "warn";
            c.fix_hint = "Elevated memory/swap pressure. Check 'mo status'.";
        } else {
            c.status = "ok";
        }
        checks.push_back(std::move(c));
    }

    // 4. Failed Systemd Units
    {
        DoctorCheck c;
        c.id = "systemd-failed";
        c.name = "Systemd Failed Units";
        if (!config::binary_exists("systemctl")) {
            c.status = "warn";
            c.detail = "systemctl not available";
        } else {
            auto sys_out = config::run_cmd_capture({"systemctl", "--failed", "--no-legend", "--plain"}, 5000);
            auto usr_out = config::run_cmd_capture({"systemctl", "--user", "--failed", "--no-legend", "--plain"}, 5000);
            auto sys_units = (sys_out.exit_code == 0) ? parse_failed_unit_names(sys_out.stdout_str) : std::vector<std::string>{};
            auto usr_units = (usr_out.exit_code == 0) ? parse_failed_unit_names(usr_out.stdout_str) : std::vector<std::string>{};

            if (sys_units.empty() && usr_units.empty()) {
                c.status = "ok";
                c.detail = "0 failed system units, 0 failed user units";
            } else {
                c.status = "warn";
                std::ostringstream oss;
                oss << sys_units.size() << " system failed, " << usr_units.size() << " user failed";
                if (!sys_units.empty()) oss << " (sys: " << sys_units[0] << ")";
                if (!usr_units.empty()) oss << " (user: " << usr_units[0] << ")";
                c.detail = oss.str();
                c.fix_hint = "Inspect with 'systemctl --failed' and 'systemctl --user --failed'.";
            }
        }
        checks.push_back(std::move(c));
    }

    // 5. Docker Daemon Reachability
    {
        DoctorCheck c;
        c.id = "docker-daemon";
        c.name = "Docker Daemon";
        if (!config::binary_exists("docker")) {
            c.status = "ok";
            c.detail = "Docker CLI not installed (skipped)";
        } else {
            auto out = config::run_cmd_capture({"docker", "info", "--format", "{{.ServerVersion}}"}, 4000);
            if (out.exit_code == 0) {
                c.status = "ok";
                c.detail = "Reachable (Server " + config::trim(out.stdout_str) + ")";
            } else {
                c.status = "warn";
                c.detail = "Docker daemon unreachable (" + config::trim(out.stderr_str) + ")";
                c.fix_hint = "Ensure dockerd is running and your user is in the 'docker' group.";
            }
        }
        checks.push_back(std::move(c));
    }

    // 6. ~/.local/bin/mo Installation
    {
        DoctorCheck c;
        c.id = "mo-install";
        c.name = "Molt CLI Installation";
        std::string bin_dir = home + "/.local/bin";
        std::string bin_path = bin_dir + "/mo";
        bool exec_ok = (::access(bin_path.c_str(), X_OK) == 0);
        bool in_path = path_in_env_path(bin_dir);
        if (exec_ok && in_path) {
            c.status = "ok";
            c.detail = bin_path + " installed and executable (in PATH)";
        } else if (exec_ok && !in_path) {
            c.status = "warn";
            c.detail = bin_path + " exists, but " + bin_dir + " is not in PATH";
            c.fix_hint = "Add 'export PATH=\"$HOME/.local/bin:$PATH\"' to your shell rc.";
        } else {
            c.status = "warn";
            c.detail = bin_path + " not found or not executable";
            c.fix_hint = "Install the compiled 'mo' binary to " + bin_path + ".";
        }
        checks.push_back(std::move(c));
    }

    // 7. Weekly Systemd User Timer (checks molt-weekly-cleanup.timer, falls back to legacy mole-weekly-cleanup.timer)
    {
        DoctorCheck c;
        c.id = "weekly-timer";
        c.name = "Weekly Cleanup Timer";
        std::string unit_name = "molt-weekly-cleanup.timer";
        std::string unit_path = config::xdg_config_dir() + "/systemd/user/" + unit_name;
        struct stat st {};
        bool unit_exists = (::stat(unit_path.c_str(), &st) == 0);
        if (!unit_exists) {
            std::string legacy_path = config::xdg_config_dir() + "/systemd/user/mole-weekly-cleanup.timer";
            if (::stat(legacy_path.c_str(), &st) == 0) {
                unit_name = "mole-weekly-cleanup.timer";
                unit_path = legacy_path;
                unit_exists = true;
            }
        }
        bool enabled = false;
        bool active = false;
        if (config::binary_exists("systemctl")) {
            auto en = config::run_cmd_capture({"systemctl", "--user", "is-enabled", unit_name}, 4000);
            enabled = (en.exit_code == 0 && config::trim(en.stdout_str) == "enabled");
            auto ac = config::run_cmd_capture({"systemctl", "--user", "is-active", unit_name}, 4000);
            active = (ac.exit_code == 0 && config::trim(ac.stdout_str) == "active");
        }
        if (unit_exists && enabled && active) {
            c.status = "ok";
            c.detail = unit_name + " installed, enabled, and active";
        } else if (unit_exists) {
            c.status = "warn";
            c.detail = std::string("Unit present (enabled=") + (enabled ? "yes" : "no") +
                       ", active=" + (active ? "yes" : "no") + ")";
            c.fix_hint = "Run 'mo schedule install' or 'systemctl --user enable --now " + unit_name + "'.";
        } else {
            c.status = "warn";
            c.detail = "molt-weekly-cleanup.timer not installed";
            c.fix_hint = "Run 'mo schedule install' to enable automated weekly safe cleanup.";
        }
        checks.push_back(std::move(c));
    }

    // 8. History Log Writability
    {
        DoctorCheck c;
        c.id = "history-log";
        c.name = "History Log Writability";
        std::string hist_path = config::mole_data_dir() + "/history.jsonl";
        if (is_path_writable_readonly_check(hist_path)) {
            c.status = "ok";
            c.detail = hist_path + " is writable";
        } else {
            c.status = "error";
            c.detail = hist_path + " is not writable";
            c.fix_hint = "Check ownership and permissions on " + config::mole_data_dir() + ".";
        }
        checks.push_back(std::move(c));
    }

    int ok_cnt = 0, warn_cnt = 0, err_cnt = 0;
    JsonValue arr = JsonValue::array();
    for (const auto& c : checks) {
        if (c.status == "ok") ++ok_cnt;
        else if (c.status == "warn") ++warn_cnt;
        else ++err_cnt;

        JsonValue o = JsonValue::object();
        o.set("id", c.id);
        o.set("name", c.name);
        o.set("status", c.status);
        o.set("detail", c.detail);
        o.set("fix_hint", c.fix_hint);
        arr.push(std::move(o));
    }

    std::string overall = (err_cnt > 0) ? "error" : (warn_cnt > 0 ? "warn" : "ok");

    JsonValue root = JsonValue::object();
    root.set("command", "doctor");
    root.set("timestamp", config::iso8601_now());
    root.set("overall_status", overall);
    root.set("ok_count", ok_cnt);
    root.set("warn_count", warn_cnt);
    root.set("error_count", err_cnt);
    root.set("checks", std::move(arr));
    return root;
}

int cmd_doctor(const CliOptions& opts) {
    JsonValue j = api_doctor_report();
    if (opts.json) {
        std::cout << j.serialize(true) << "\n";
        return (j.get("error_count").as_int(0) > 0) ? 1 : 0;
    }

    using namespace tui::ansi;
    std::cout << Bold << Cyan << "Molt Doctor" << Reset
              << "  " << Dim << j.get("timestamp").as_string() << Reset << "\n\n";

    for (const auto& c : j.get("checks").as_array()) {
        std::string st = c.get("status").as_string();
        std::cout << "  ";
        if (st == "ok") std::cout << Green << "[OK]   " << Reset;
        else if (st == "warn") std::cout << Yellow << "[WARN] " << Reset;
        else std::cout << Red << "[ERR]  " << Reset;

        std::cout << Bold << std::left << std::setw(26) << c.get("name").as_string() << Reset
                  << " " << c.get("detail").as_string() << "\n";
        std::string hint = c.get("fix_hint").as_string();
        if (!hint.empty()) {
            std::cout << "         " << Dim << "Hint: " << hint << Reset << "\n";
        }
    }

    std::string overall = j.get("overall_status").as_string();
    std::cout << "\n" << Bold << "Overall: "
              << (overall == "ok" ? Green : (overall == "warn" ? Yellow : Red))
              << overall << Reset
              << "  (" << j.get("ok_count").as_int(0) << " ok, "
              << j.get("warn_count").as_int(0) << " warn, "
              << j.get("error_count").as_int(0) << " error)\n";

    return (j.get("error_count").as_int(0) > 0) ? 1 : 0;
}

} // namespace mole::commands
