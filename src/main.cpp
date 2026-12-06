#include "mole/commands.hpp"
#include "mole/config.hpp"
#include "mole/history.hpp"
#include "mole/tui.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <unistd.h>

namespace mole::commands {

namespace {

constexpr const char* kServiceUnit = "molt-weekly-cleanup.service";
constexpr const char* kTimerUnit = "molt-weekly-cleanup.timer";
constexpr const char* kLegacyTimerUnit = "mole-weekly-cleanup.timer";

std::string resolve_active_timer_unit() {
    std::string unit_dir = config::xdg_config_dir() + "/systemd/user/";
    if (::access((unit_dir + kTimerUnit).c_str(), F_OK) == 0) {
        return kTimerUnit;
    }
    if (::access((unit_dir + kLegacyTimerUnit).c_str(), F_OK) == 0) {
        return kLegacyTimerUnit;
    }
    return kTimerUnit;
}

void print_help(std::ostream& out) {
    using namespace tui::ansi;
    out << "\n" << Cyan << Bold << "mo (Molt for Linux) v" << kMoleVersion << Reset
        << " — Fast, safe native C++20 system cleaner, analyzer & monitor\n\n";
    out << Bold << "USAGE:\n" << Reset
        << "  mo [command] [options] [args...]   (alias: molt)\n\n";
    out << Bold << "COMMANDS:\n" << Reset
        << "  clean                 Scan and clean user/system caches (--profile safe|weekly|deep)\n"
        << "  ai                    Audit & clean AI agent caches (Antigravity, Claude, Hermes, Ollama, HF)\n"
        << "  analyze [path]        Interactive disk space analyzer (alias: analyse)\n"
        << "  purge [paths...]      Find & remove project build artifacts (node_modules, target, venv...)\n"
        << "  installer             Find & remove stale installers (.deb, .AppImage, archives)\n"
        << "  uninstall [pkg]       Uninstall packages and scan leftover files\n"
        << "  optimize              Safe system maintenance (journal vacuum, font/icon/desktop caches)\n"
        << "  status                Live system health, CPU/RAM/disk/net & top processes (--watch)\n"
        << "  history               Show cleanup run history (--last N)\n"
        << "  doctor                Run system diagnostics & safety checks\n"
        << "  whitelist [cmd]       Manage protected whitelist paths (list | add <path> | remove <path>)\n"
        << "  config                Display Molt configuration (~/.config/molt/config.json)\n"
        << "  schedule [cmd]        Manage weekly cleanup timer (status | install | uninstall | enable | disable)\n"
        << "  completion [shell]    Print shell completion script (bash | zsh)\n"
        << "  ui                    Start embedded local Web UI dashboard (--host, --port)\n\n";
    out << Bold << "COMMON OPTIONS:\n" << Reset
        << "  -n, --dry-run         Preview actions without deleting or modifying files\n"
        << "  -y, --yes             Skip confirmation prompts\n"
        << "      --json            Emit machine-readable JSON output\n"
        << "      --trash           Move removed files to Freedesktop Trash instead of permanent delete\n"
        << "      --no-tui          Disable interactive TUI\n"
        << "  -w, --watch           Live 1s dashboard mode (status)\n"
        << "      --diff            Compare against & update saved analyze snapshot\n"
        << "      --list            List candidates only\n"
        << "      --safe            Restrict to safe-only tasks (optimize)\n"
        << "      --verbose         Verbose output\n"
        << "      --paths           Show/configure purge search paths\n"
        << "      --profile <p>     Cleanup profile: safe | weekly | deep\n"
        << "      --category <c>    Filter categories (comma-separated or repeated)\n"
        << "      --exclude <g>     Exclude glob/category (comma-separated or repeated)\n"
        << "      --include <t>     Include AI tools (comma-separated or repeated)\n"
        << "      --top <n>         Max entries per level in analyze (default: 25)\n"
        << "      --depth <n>       Max scan depth in analyze (default: 3)\n"
        << "      --min-age <n>     Minimum age in days (purge/installer, default: 7)\n"
        << "      --last <n>        Number of history entries to display (default: 20)\n"
        << "      --host <h>        Web UI bind host (default: 127.0.0.1)\n"
        << "      --port <p>        Web UI bind port (default: 8765)\n"
        << "  -v, --version         Print version\n"
        << "  -h, --help            Show this help message\n\n";
}

void push_csv(std::vector<std::string>& dst, const std::string& raw) {
    for (const auto& part : config::split(raw, ',')) {
        std::string t = config::trim(part);
        if (!t.empty()) dst.push_back(std::move(t));
    }
}

bool parse_int_arg(const std::string& s, int& out) {
    try {
        size_t pos = 0;
        int v = std::stoi(s, &pos);
        if (pos != s.size()) return false;
        out = v;
        return true;
    } catch (...) {
        return false;
    }
}

std::string resolve_mo_binary() {
    char buf[PATH_MAX];
    ssize_t len = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) {
        buf[len] = '\0';
        std::string exe_path(buf);
        const std::string deleted_sfx = " (deleted)";
        if (exe_path.size() > deleted_sfx.size() &&
            exe_path.compare(exe_path.size() - deleted_sfx.size(), deleted_sfx.size(), deleted_sfx) == 0) {
            exe_path.resize(exe_path.size() - deleted_sfx.size());
        }
        if (!exe_path.empty() && ::access(exe_path.c_str(), X_OK) == 0) {
            return exe_path;
        }
    }
    return config::home_dir() + "/.local/bin/mo";
}

std::string quote_for_systemd_bash(const std::string& p) {
    bool needs_quote = false;
    for (unsigned char c : p) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '/' || c == '.' ||
              c == '_' || c == '-' || c == ':' || c == '@' || c == '+')) {
            needs_quote = true;
            break;
        }
    }
    if (!needs_quote && !p.empty()) return p;
    std::string out = "\"";
    for (char c : p) {
        if (c == '"' || c == '\\' || c == '$' || c == '`') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c == '\'') {
            out += "\\'";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

bool write_unit_file(const std::string& path, const std::string& content, std::string& err) {
    std::string tmp = path + ".tmp." + std::to_string(static_cast<long>(::getpid()));
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            err = "Failed to open " + path + " for writing: " + std::strerror(errno);
            return false;
        }
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!ofs.good()) {
            err = "Failed to write " + path + ": " + std::strerror(errno);
            std::remove(tmp.c_str());
            return false;
        }
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        err = "Failed to install " + path + ": " + std::strerror(errno);
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}

ScheduleStatus query_schedule_status() {
    ScheduleStatus st;
    std::string sidecar_molt =
        config::home_dir() + "/.gemini/config/sidecars/weekly-molt-cleanup/sidecar.json";
    std::string sidecar_legacy =
        config::home_dir() + "/.gemini/config/sidecars/weekly-mole-cleanup/sidecar.json";
    if (::access(sidecar_molt.c_str(), F_OK) == 0) {
        st.sidecar_exists = true;
        st.sidecar_path = sidecar_molt;
    } else if (::access(sidecar_legacy.c_str(), F_OK) == 0) {
        st.sidecar_exists = true;
        st.sidecar_path = sidecar_legacy;
    }

    std::string active_timer = resolve_active_timer_unit();
    std::string user_unit_path = config::xdg_config_dir() + "/systemd/user/" + active_timer;
    if (::access(user_unit_path.c_str(), F_OK) == 0) {
        st.unit_installed = true;
    }

    if (!config::binary_exists("systemctl")) {
        return st;
    }

    CmdOutput en = config::run_cmd_capture({"systemctl", "--user", "is-enabled", active_timer}, 2000);
    std::string en_str = config::trim(en.stdout_str);
    if (!en.timed_out) {
        if (en_str == "enabled" || en_str == "enabled-runtime") {
            st.unit_installed = true;
            st.timer_enabled = true;
        } else if (en_str == "disabled" || en_str == "static" || en_str == "masked") {
            st.unit_installed = true;
            st.timer_enabled = false;
        }
    }

    CmdOutput act = config::run_cmd_capture({"systemctl", "--user", "is-active", active_timer}, 2000);
    std::string act_str = config::trim(act.stdout_str);
    if (!act.timed_out && (act_str == "active" || act_str == "activating")) {
        st.unit_installed = true;
        st.timer_active = true;
    }

    // Query structured timestamps first via `systemctl --user show`
    CmdOutput show = config::run_cmd_capture(
        {"systemctl", "--user", "show", active_timer, "-p", "NextElapseUSecRealtime", "-p", "LastTriggerUSec", "--value"},
        2000);
    if (show.exit_code == 0 && !show.timed_out) {
        std::istringstream iss(show.stdout_str);
        std::string line1, line2;
        if (std::getline(iss, line1)) {
            line1 = config::trim(line1);
            if (!line1.empty() && line1 != "n/a") st.next_run = line1;
        }
        if (std::getline(iss, line2)) {
            line2 = config::trim(line2);
            if (!line2.empty() && line2 != "n/a") st.last_run = line2;
        }
    }

    // Fallback/verification via list-timers
    if (st.next_run.empty() || st.last_run.empty()) {
        CmdOutput lt = config::run_cmd_capture(
            {"systemctl", "--user", "list-timers", active_timer, "--no-pager", "--no-legend"}, 2000);
        if (lt.exit_code == 0 && !lt.timed_out) {
            std::string trimmed = config::trim(lt.stdout_str);
            if (!trimmed.empty()) {
                st.unit_installed = true;
                if (st.next_run.empty()) {
                    // list-timers columns typically start with "Day YYYY-MM-DD HH:MM:SS TZ ..."
                    size_t gap = trimmed.find("  ");
                    if (gap != std::string::npos) {
                        std::string first_col = config::trim(trimmed.substr(0, gap));
                        if (!first_col.empty() && first_col != "-") st.next_run = first_col;
                    }
                }
            }
        }
    }

    return st;
}

void pause_for_enter() {
    if (!tui::is_tty()) return;
    std::cout << tui::ansi::Dim << "\nPress Enter to return to menu..." << tui::ansi::Reset << std::flush;
    std::string dummy;
    std::getline(std::cin, dummy);
}

} // namespace

int cmd_history(const CliOptions& opts) {
    auto entries = history::read_history(std::max(1, opts.last_n));
    if (opts.json) {
        std::cout << history::history_to_json(entries).serialize(true) << "\n";
        return 0;
    }

    using namespace tui::ansi;
    std::cout << "\n" << Cyan << Bold << "◆ Molt Cleanup History" << Reset
              << Dim << " (last " << entries.size() << " runs)" << Reset << "\n\n";

    if (entries.empty()) {
        std::cout << "  " << Dim << "No history entries recorded yet." << Reset << "\n\n";
        return 0;
    }

    std::cout << "  " << Dim
              << std::left << std::setw(22) << "TIMESTAMP"
              << std::setw(11) << "COMMAND"
              << std::setw(9) << "MODE"
              << std::right << std::setw(11) << "FREED"
              << std::setw(8) << "ITEMS"
              << std::setw(10) << "TIME"
              << "  SUMMARY" << Reset << "\n";
    std::cout << "  " << Gray << std::string(88, '-') << Reset << "\n";

    uint64_t total_freed = 0;
    for (const auto& e : entries) {
        if (!e.dry_run) total_freed += e.freed_bytes;
        std::string mode = e.dry_run ? "dry-run" : (e.used_trash ? "trash" : "clean");
        const char* mode_col = e.dry_run ? Yellow : (e.used_trash ? Cyan : Green);

        std::ostringstream dur_ss;
        dur_ss << std::fixed << std::setprecision(0) << e.duration_ms << " ms";

        std::cout << "  " << Dim << std::left << std::setw(22) << tui::truncate(e.timestamp, 20) << Reset
                  << White << std::setw(11) << tui::truncate(e.command, 10) << Reset
                  << mode_col << std::setw(9) << mode << Reset
                  << std::right << std::setw(11) << config::human_bytes(e.freed_bytes)
                  << std::setw(8) << e.items_cleaned
                  << std::setw(10) << dur_ss.str() << "  "
                  << Dim << tui::truncate(e.summary, 36) << Reset << "\n";
    }
    std::cout << "\n  " << Bold << "Total reclaimed (non-dry-run): " << Green
              << config::human_bytes(total_freed) << Reset << "\n\n";
    return 0;
}

int cmd_whitelist(const CliOptions& opts) {
    std::string sub = opts.positional.empty() ? "list" : opts.positional[0];

    if (sub == "list") {
        auto items = config::load_whitelist();
        if (opts.json) {
            JsonValue j = JsonValue::object();
            JsonValue arr = JsonValue::array();
            for (const auto& p : items) arr.push(p);
            j.set("whitelist", std::move(arr));
            std::cout << j.serialize(true) << "\n";
            return 0;
        }
        using namespace tui::ansi;
        std::cout << "\n" << Cyan << Bold << "◆ Molt Whitelist" << Reset
                  << Dim << " (" << items.size() << " paths)" << Reset << "\n\n";
        if (items.empty()) {
            std::cout << "  " << Dim << "(no whitelisted paths — use `mo whitelist add <path>`)" << Reset << "\n\n";
        } else {
            for (size_t i = 0; i < items.size(); ++i) {
                std::cout << "  " << Dim << std::setw(2) << (i + 1) << ". " << Reset << White << items[i] << Reset << "\n";
            }
            std::cout << "\n";
        }
        return 0;
    }

    if (sub == "add") {
        if (opts.positional.size() < 2) {
            std::cerr << "Usage: mo whitelist add <path>\n";
            return 1;
        }
        std::string p = config::expand_tilde(opts.positional[1]);
        bool ok = config::add_whitelist(p);
        if (opts.json) {
            JsonValue j = JsonValue::object();
            j.set("ok", ok);
            j.set("action", "add");
            j.set("path", p);
            std::cout << j.serialize(true) << "\n";
        } else if (ok) {
            std::cout << tui::ansi::Green << "✓ Added to whitelist: " << tui::ansi::Reset << p << "\n";
        } else {
            std::cerr << tui::ansi::Red << "✗ Failed to update whitelist." << tui::ansi::Reset << "\n";
        }
        return ok ? 0 : 1;
    }

    if (sub == "remove" || sub == "rm" || sub == "del") {
        if (opts.positional.size() < 2) {
            std::cerr << "Usage: mo whitelist remove <path>\n";
            return 1;
        }
        std::string p = config::expand_tilde(opts.positional[1]);
        bool ok = config::remove_whitelist(p);
        if (opts.json) {
            JsonValue j = JsonValue::object();
            j.set("ok", ok);
            j.set("action", "remove");
            j.set("path", p);
            std::cout << j.serialize(true) << "\n";
        } else if (ok) {
            std::cout << tui::ansi::Green << "✓ Removed from whitelist: " << tui::ansi::Reset << p << "\n";
        } else {
            std::cerr << tui::ansi::Yellow << "Path not found in whitelist: " << tui::ansi::Reset << p << "\n";
        }
        return ok ? 0 : 1;
    }

    std::cerr << "Unknown whitelist action: " << sub << " (expected list | add | remove)\n";
    return 1;
}

int cmd_config(const CliOptions& opts) {
    MoleConfig cfg = config::load_config();
    std::string cfg_path = config::mole_config_dir() + "/config.json";

    if (opts.json) {
        JsonValue j = JsonValue::object();
        j.set("config_path", cfg_path);
        j.set("trash_by_default", cfg.trash_by_default);
        j.set("journal_vacuum_mb", cfg.journal_vacuum_mb);
        j.set("journal_vacuum_days", cfg.journal_vacuum_days);
        j.set("trash_max_age_days", cfg.trash_max_age_days);
        j.set("purge_min_age_days", cfg.purge_min_age_days);
        j.set("installer_min_age_days", cfg.installer_min_age_days);
        JsonValue cats = JsonValue::array();
        for (const auto& c : cfg.weekly_categories) cats.push(c);
        j.set("weekly_categories", std::move(cats));
        std::cout << j.serialize(true) << "\n";
        return 0;
    }

    using namespace tui::ansi;
    std::cout << "\n" << Cyan << Bold << "◆ Molt Configuration" << Reset << "\n";
    std::cout << "  " << Dim << "File: " << Reset << cfg_path << "\n\n";
    std::cout << "  " << std::left << std::setw(26) << "trash_by_default" << (cfg.trash_by_default ? "true" : "false") << "\n";
    std::cout << "  " << std::left << std::setw(26) << "journal_vacuum_mb" << cfg.journal_vacuum_mb << " MB\n";
    std::cout << "  " << std::left << std::setw(26) << "journal_vacuum_days" << cfg.journal_vacuum_days << " days\n";
    std::cout << "  " << std::left << std::setw(26) << "trash_max_age_days" << cfg.trash_max_age_days << " days\n";
    std::cout << "  " << std::left << std::setw(26) << "purge_min_age_days" << cfg.purge_min_age_days << " days\n";
    std::cout << "  " << std::left << std::setw(26) << "installer_min_age_days" << cfg.installer_min_age_days << " days\n";
    std::cout << "  " << std::left << std::setw(26) << "weekly_categories";
    if (cfg.weekly_categories.empty()) {
        std::cout << Dim << "(default)" << Reset;
    } else {
        for (size_t i = 0; i < cfg.weekly_categories.size(); ++i) {
            if (i > 0) std::cout << ", ";
            std::cout << cfg.weekly_categories[i];
        }
    }
    std::cout << "\n\n";
    return 0;
}

JsonValue api_schedule_status() {
    ScheduleStatus st = query_schedule_status();
    JsonValue j = JsonValue::object();
    j.set("unit_installed", st.unit_installed);
    j.set("timer_enabled", st.timer_enabled);
    j.set("timer_active", st.timer_active);
    j.set("next_run", st.next_run);
    j.set("last_run", st.last_run);
    j.set("sidecar_path", st.sidecar_path);
    j.set("sidecar_exists", st.sidecar_exists);
    return j;
}

int cmd_schedule(const CliOptions& opts) {
    std::string sub = opts.positional.empty() ? "status" : opts.positional[0];

    if (sub == "install") {
        std::string mo_bin = resolve_mo_binary();
        std::string unit_dir = config::xdg_config_dir() + "/systemd/user";
        std::string service_path = unit_dir + "/" + kServiceUnit;
        std::string timer_path = unit_dir + "/" + kTimerUnit;

        std::string qbin = quote_for_systemd_bash(mo_bin);
        std::string service_content =
            "[Unit]\n"
            "Description=Molt Weekly Safe System Cleanup & Optimization\n"
            "After=network-online.target\n"
            "\n"
            "[Service]\n"
            "Type=oneshot\n"
            "Nice=15\n"
            "IOSchedulingClass=idle\n"
            "ExecStart=/bin/bash -lc '" + qbin + " clean --profile weekly --yes --json && " +
            qbin + " optimize --safe --yes --json'\n"
            "StandardOutput=journal\n"
            "StandardError=journal\n";

        std::string timer_content =
            "[Unit]\n"
            "Description=Run Molt Weekly Safe System Cleanup every Sunday at 04:15\n"
            "\n"
            "[Timer]\n"
            "OnCalendar=Sun *-*-* 04:15:00\n"
            "Persistent=true\n"
            "RandomizedDelaySec=5m\n"
            "Unit=" + std::string(kServiceUnit) + "\n"
            "\n"
            "[Install]\n"
            "WantedBy=timers.target\n";

        bool ok = true;
        std::string msg;
        if (opts.dry_run) {
            msg = "[dry-run] Would write " + service_path + " and " + timer_path +
                  " (binary: " + mo_bin + ") and run: systemctl --user daemon-reload && "
                  "systemctl --user enable --now " + std::string(kTimerUnit);
        } else if (!config::binary_exists("systemctl")) {
            ok = false;
            msg = "systemctl is not available on this host.";
        } else if (!config::ensure_dir(unit_dir)) {
            ok = false;
            msg = "Failed to create systemd user unit directory: " + unit_dir;
        } else {
            std::string write_err;
            if (!write_unit_file(service_path, service_content, write_err) ||
                !write_unit_file(timer_path, timer_content, write_err)) {
                ok = false;
                msg = write_err;
            } else {
                CmdOutput rl = config::run_cmd_capture({"systemctl", "--user", "daemon-reload"}, 5000);
                if (rl.exit_code != 0 || rl.timed_out) {
                    ok = false;
                    msg = rl.timed_out ? "systemctl daemon-reload timed out."
                                       : ("systemctl daemon-reload failed: " + config::trim(rl.stderr_str));
                } else {
                    CmdOutput en = config::run_cmd_capture(
                        {"systemctl", "--user", "enable", "--now", kTimerUnit}, 5000);
                    if (en.exit_code != 0 || en.timed_out) {
                        ok = false;
                        msg = en.timed_out ? "systemctl enable timed out."
                                           : ("systemctl enable failed: " + config::trim(en.stderr_str));
                    } else {
                        msg = "Installed and enabled " + std::string(kTimerUnit) + " (binary: " + mo_bin + ").";
                    }
                }
            }
        }

        if (opts.json) {
            JsonValue j = api_schedule_status();
            j.set("ok", ok);
            j.set("action", "install");
            j.set("dry_run", opts.dry_run);
            j.set("binary_path", mo_bin);
            j.set("service_path", service_path);
            j.set("timer_path", timer_path);
            j.set("message", msg);
            std::cout << j.serialize(true) << "\n";
        } else {
            std::cout << (ok ? tui::ansi::Green : tui::ansi::Red) << (ok ? "✓ " : "✗ ") << tui::ansi::Reset
                      << msg << "\n";
        }
        return ok ? 0 : 1;
    }

    if (sub == "uninstall") {
        std::string unit_dir = config::xdg_config_dir() + "/systemd/user";
        std::string service_path = unit_dir + "/" + kServiceUnit;
        std::string timer_path = unit_dir + "/" + kTimerUnit;

        bool ok = true;
        std::string msg;
        if (opts.dry_run) {
            msg = "[dry-run] Would disable/stop " + std::string(kTimerUnit) +
                  ", remove " + service_path + " and " + timer_path +
                  ", and run: systemctl --user daemon-reload";
        } else {
            bool has_systemctl = config::binary_exists("systemctl");
            if (has_systemctl) {
                (void)config::run_cmd_capture({"systemctl", "--user", "disable", "--now", kTimerUnit}, 5000);
            }
            for (const std::string& p : {timer_path, service_path}) {
                if (::unlink(p.c_str()) != 0 && errno != ENOENT) {
                    ok = false;
                    msg = "Failed to remove " + p + ": " + std::strerror(errno);
                    break;
                }
            }
            if (ok && has_systemctl) {
                CmdOutput rl = config::run_cmd_capture({"systemctl", "--user", "daemon-reload"}, 5000);
                if (rl.exit_code != 0 || rl.timed_out) {
                    ok = false;
                    msg = rl.timed_out ? "systemctl daemon-reload timed out."
                                       : ("systemctl daemon-reload failed: " + config::trim(rl.stderr_str));
                }
            }
            if (ok) {
                msg = "Uninstalled " + std::string(kTimerUnit) + " and removed user unit files.";
            }
        }

        if (opts.json) {
            JsonValue j = api_schedule_status();
            j.set("ok", ok);
            j.set("action", "uninstall");
            j.set("dry_run", opts.dry_run);
            j.set("service_path", service_path);
            j.set("timer_path", timer_path);
            j.set("message", msg);
            std::cout << j.serialize(true) << "\n";
        } else {
            std::cout << (ok ? tui::ansi::Green : tui::ansi::Red) << (ok ? "✓ " : "✗ ") << tui::ansi::Reset
                      << msg << "\n";
        }
        return ok ? 0 : 1;
    }

    if (sub == "enable" || sub == "disable") {
        if (!config::binary_exists("systemctl")) {
            if (opts.json) {
                JsonValue j = api_schedule_status();
                j.set("ok", false);
                j.set("action", sub);
                j.set("message", "systemctl is not available on this host.");
                std::cout << j.serialize(true) << "\n";
            } else {
                std::cerr << "systemctl is not available on this host.\n";
            }
            return 1;
        }
        std::string active_timer = resolve_active_timer_unit();
        bool ok = true;
        std::string msg;
        if (opts.dry_run) {
            msg = std::string("[dry-run] Would run: systemctl --user ") + sub + " --now " + active_timer;
        } else {
            CmdOutput r = config::run_cmd_capture({"systemctl", "--user", sub, "--now", active_timer}, 5000);
            ok = (r.exit_code == 0 && !r.timed_out);
            msg = ok ? (std::string("Timer ") + sub + "d.") : config::trim(r.stderr_str);
        }
        if (opts.json) {
            JsonValue j = api_schedule_status();
            j.set("ok", ok);
            j.set("action", sub);
            j.set("message", msg);
            std::cout << j.serialize(true) << "\n";
        } else {
            std::cout << (ok ? tui::ansi::Green : tui::ansi::Red) << (ok ? "✓ " : "✗ ") << tui::ansi::Reset
                      << msg << "\n";
        }
        return ok ? 0 : 1;
    }

    if (sub != "status") {
        std::cerr << "Unknown schedule action: " << sub
                  << " (expected status | install | uninstall | enable | disable)\n";
        return 1;
    }

    if (opts.json) {
        std::cout << api_schedule_status().serialize(true) << "\n";
        return 0;
    }

    ScheduleStatus st = query_schedule_status();
    std::string active_timer = resolve_active_timer_unit();
    using namespace tui::ansi;
    std::cout << "\n" << Cyan << Bold << "◆ Molt Weekly Schedule" << Reset << "\n\n";
    std::cout << "  " << std::left << std::setw(20) << "Systemd Timer:" << active_timer << "\n";
    std::cout << "  " << std::left << std::setw(20) << "Unit Installed:"
              << (st.unit_installed ? Green : Yellow) << (st.unit_installed ? "yes" : "no") << Reset << "\n";
    std::cout << "  " << std::left << std::setw(20) << "Timer Enabled:"
              << (st.timer_enabled ? Green : Yellow) << (st.timer_enabled ? "enabled" : "disabled") << Reset << "\n";
    std::cout << "  " << std::left << std::setw(20) << "Timer Active:"
              << (st.timer_active ? Green : Yellow) << (st.timer_active ? "active" : "inactive") << Reset << "\n";
    std::cout << "  " << std::left << std::setw(20) << "Next Run:"
              << (st.next_run.empty() ? std::string(Dim) + "n/a" + Reset : st.next_run) << "\n";
    std::cout << "  " << std::left << std::setw(20) << "Last Run:"
              << (st.last_run.empty() ? std::string(Dim) + "n/a" + Reset : st.last_run) << "\n";
    if (st.sidecar_exists) {
        std::cout << "  " << std::left << std::setw(20) << "Sidecar Config:"
                  << Green << "present" << Reset
                  << Dim << " (" << st.sidecar_path << ")" << Reset << "\n";
    }
    std::cout << "\n";
    return 0;
}

int cmd_completion(const CliOptions& opts) {
    std::string shell = opts.positional.empty() ? "bash" : opts.positional[0];
    if (shell == "zsh") {
        std::cout << R"(#compdef mo molt

_mo() {
  local -a commands
  commands=(
    'clean:Scan and clean system & user caches'
    'ai:Audit and clean AI agent caches'
    'analyze:Interactive disk space analyzer'
    'purge:Find and clean project build artifacts'
    'installer:Find and remove stale installers'
    'uninstall:Uninstall packages and clean leftovers'
    'optimize:Safe system maintenance tasks'
    'status:System health and live telemetry'
    'history:View cleanup history'
    'doctor:Run diagnostics and safety checks'
    'whitelist:Manage protected whitelist paths'
    'config:Show Molt configuration'
    'schedule:Manage weekly cleanup timer'
    'completion:Generate shell completion'
    'ui:Launch embedded local Web UI'
  )

  _arguments -C \
    '(-h --help)'{-h,--help}'[Show help]' \
    '(-v --version)'{-v,--version}'[Show version]' \
    '(-n --dry-run)'{-n,--dry-run}'[Dry run without deleting]' \
    '(-y --yes)'{-y,--yes}'[Skip confirmations]' \
    '--json[Output JSON]' \
    '--trash[Move to Trash instead of deleting]' \
    '--no-tui[Disable interactive TUI]' \
    '(-w --watch)'{-w,--watch}'[Live status dashboard]' \
    '--diff[Compare/save analyze snapshot]' \
    '--list[List candidates only]' \
    '--safe[Safe tasks only]' \
    '--verbose[Verbose output]' \
    '--paths[Show purge paths]' \
    '--profile[Cleanup profile]:profile:(safe weekly deep)' \
    '*--category[Filter category]:category:' \
    '*--exclude[Exclude glob]:glob:' \
    '*--include[Include AI tool]:tool:' \
    '--top[Top entries]:count:' \
    '--depth[Max scan depth]:depth:' \
    '--min-age[Minimum age in days]:days:' \
    '--last[History entries]:count:' \
    '--host[Web UI host]:host:' \
    '--port[Web UI port]:port:' \
    '1: :->cmds' \
    '*::arg:->args'

  case "$state" in
    cmds)
      _describe 'command' commands
      ;;
    args)
      case "$words[1]" in
        whitelist) _values 'action' list add remove ;;
        schedule) _values 'action' status install uninstall enable disable ;;
        completion) _values 'shell' bash zsh ;;
        analyze|analyse|purge) _files -/ ;;
      esac
      ;;
  esac
}

compdef _mo mo molt
)";
        return 0;
    }

    // Default: bash
    std::cout << R"(# bash completion for mo / molt (Molt for Linux)
_mo_completions() {
  local cur prev words cword
  cur="${COMP_WORDS[COMP_CWORD]}"
  prev="${COMP_WORDS[COMP_CWORD-1]}"

  local cmds="clean ai analyze analyse purge installer uninstall optimize status history doctor whitelist config schedule completion ui"
  local flags="-n --dry-run -y --yes --json --trash --no-tui -w --watch --diff --list --safe --verbose --paths --profile --category --exclude --include --top --depth --min-age --last --host --port -h --help -v --version"

  if [[ $COMP_CWORD -eq 1 ]]; then
    COMPREPLY=( $(compgen -W "$cmds $flags" -- "$cur") )
    return 0
  fi

  case "$prev" in
    --profile)
      COMPREPLY=( $(compgen -W "safe weekly deep" -- "$cur") )
      return 0 ;;
    whitelist)
      COMPREPLY=( $(compgen -W "list add remove" -- "$cur") )
      return 0 ;;
    schedule)
      COMPREPLY=( $(compgen -W "status install uninstall enable disable" -- "$cur") )
      return 0 ;;
    completion)
      COMPREPLY=( $(compgen -W "bash zsh" -- "$cur") )
      return 0 ;;
  esac

  if [[ "$cur" == -* ]]; then
    COMPREPLY=( $(compgen -W "$flags" -- "$cur") )
  else
    COMPREPLY=( $(compgen -f -- "$cur") )
  fi
}
complete -F _mo_completions mo molt
)";
    return 0;
}

namespace {

void run_clean_menu(bool& session_trash) {
    int sel = 0;
    while (true) {
        std::vector<tui::MenuItem> items = {
            {"Safe Clean (Pick Categories)", "Scan safe caches and choose categories with Space/Enter", "[safe]"},
            {"Safe Clean (Dry-Run Preview)", "Preview reclaimable space without deleting anything", "[preview]"},
            {"Weekly Clean (Pick Categories)", "Standard weekly cache profile with category checklist", "[weekly]"},
            {"Deep Clean (Pick Categories)", "Includes apt, journal, and docker/build caches", "[deep]"},
            {"Session Trash Mode", session_trash ? "Move removed files to Freedesktop Trash (currently ON)"
                                                 : "Permanent delete unless enabled (currently OFF)",
                                   session_trash ? "[ON]" : "[OFF]"},
            {"← Back", "Return to Molt main menu"},
        };
        int c = tui::interactive_menu_rich(
            "Clean Caches",
            std::string("Choose a profile or preview safely  •  Trash: ") + (session_trash ? "ON" : "OFF"),
            items, {}, sel, true);
        if (c < 0 || c == 5) return;
        sel = c;

        if (c == 4) {
            session_trash = !session_trash;
            continue;
        }

        CliOptions opts;
        opts.command = "clean";
        opts.use_trash = session_trash;
        if (c == 0) {
            opts.profile = "safe";
        } else if (c == 1) {
            opts.profile = "safe";
            opts.dry_run = true;
        } else if (c == 2) {
            opts.profile = "weekly";
        } else if (c == 3) {
            opts.profile = "deep";
        }
        cmd_clean(opts);
        pause_for_enter();
    }
}

void run_ai_menu(bool session_trash) {
    int sel = 0;
    while (true) {
        std::vector<tui::MenuItem> items = {
            {"Audit Only (Dry-Run)", "Inspect Antigravity, Claude, Hermes, Ollama & HF caches safely", "[preview]"},
            {"Audit & Clean Safe Caches", "Preview safe AI caches and confirm before cleaning", ""},
            {"← Back", "Return to Molt main menu"},
        };
        int c = tui::interactive_menu_rich(
            "AI Tool Caches",
            "Preserves auth tokens, configs, sessions, and active state",
            items, {}, sel, true);
        if (c < 0 || c == 2) return;
        sel = c;

        CliOptions opts;
        opts.command = "ai";
        opts.use_trash = session_trash;
        opts.dry_run = (c == 0);
        cmd_ai(opts);
        pause_for_enter();
    }
}

void run_optimize_menu() {
    int sel = 0;
    while (true) {
        std::vector<tui::MenuItem> items = {
            {"Preview Safe Tasks (Dry-Run)", "Inspect journal vacuum & cache refresh tasks without modifying", "[preview]"},
            {"Run Safe Maintenance", "Execute safe maintenance tasks with confirmation", "[safe]"},
            {"Run Full Maintenance", "Run all available host optimization tasks with confirmation", "[full]"},
            {"← Back", "Return to Molt main menu"},
        };
        int c = tui::interactive_menu_rich(
            "Optimize System",
            "Systemd journal vacuum, font/icon/desktop cache refresh",
            items, {}, sel, true);
        if (c < 0 || c == 3) return;
        sel = c;

        CliOptions opts;
        opts.command = "optimize";
        if (c == 0) {
            opts.safe_only = true;
            opts.dry_run = true;
        } else if (c == 1) {
            opts.safe_only = true;
        }
        cmd_optimize(opts);
        pause_for_enter();
    }
}

void run_analyze_menu() {
    int sel = 0;
    while (true) {
        std::vector<tui::MenuItem> items = {
            {"Home Directory", "Explore disk usage under ~ (" + config::home_dir() + ")", "[~]"},
            {"Current Directory", "Explore disk usage in the current working directory", "[.]"},
            {"Root Filesystem", "Explore top-level disk usage under /", "[/]"},
            {"Custom Path...", "Enter any directory path to inspect", ""},
            {"← Back", "Return to Molt main menu"},
        };
        int c = tui::interactive_menu_rich(
            "Analyze Disk Space",
            "Parallel hardlink-deduped explorer — arrow/hjkl drill-down",
            items, {}, sel, true);
        if (c < 0 || c == 4) return;
        sel = c;

        CliOptions opts;
        opts.command = "analyze";
        if (c == 0) {
            opts.positional.push_back(config::home_dir());
        } else if (c == 1) {
            opts.positional.push_back(".");
        } else if (c == 2) {
            opts.positional.push_back("/");
        } else if (c == 3) {
            std::string p = tui::prompt_line("Directory path to analyze", config::home_dir());
            if (p.empty()) continue;
            opts.positional.push_back(config::expand_tilde(p));
        }
        cmd_analyze(opts);
    }
}

void run_settings_menu(bool& session_trash) {
    int sel = 0;
    while (true) {
        MoleConfig cfg = config::load_config();
        std::vector<tui::MenuItem> items = {
            {"Weekly Timer Status", "Check systemd user weekly cleanup schedule", ""},
            {"Install & Enable Weekly Timer", "Schedule safe weekly cleanup (Sun 04:15)", ""},
            {"Disable Weekly Timer", "Pause the scheduled weekly timer", ""},
            {"Uninstall Weekly Timer", "Disable and remove user timer unit files", ""},
            {"Cleanup History", "Inspect past cleanup runs & reclaimed space", ""},
            {"View Whitelist", "Show paths excluded from cleanup scans", ""},
            {"View Configuration", "Show ~/.config/molt/config.json settings", ""},
            {"Trash by Default (Saved)", cfg.trash_by_default ? "Saved default is ON — click to switch OFF"
                                                              : "Saved default is OFF — click to switch ON",
                                         cfg.trash_by_default ? "[ON]" : "[OFF]"},
            {"← Back", "Return to Molt main menu"},
        };
        int c = tui::interactive_menu_rich(
            "Schedule & Settings",
            "Automation, history, whitelist, and saved preferences",
            items, {}, sel, true);
        if (c < 0 || c == 8) return;
        sel = c;

        if (c == 7) {
            cfg.trash_by_default = !cfg.trash_by_default;
            config::save_config(cfg);
            session_trash = cfg.trash_by_default;
            continue;
        }

        CliOptions opts;
        if (c == 0) {
            opts.command = "schedule";
            opts.positional.push_back("status");
            cmd_schedule(opts);
        } else if (c == 1) {
            opts.command = "schedule";
            opts.positional.push_back("install");
            cmd_schedule(opts);
        } else if (c == 2) {
            opts.command = "schedule";
            opts.positional.push_back("disable");
            cmd_schedule(opts);
        } else if (c == 3) {
            opts.command = "schedule";
            opts.positional.push_back("uninstall");
            cmd_schedule(opts);
        } else if (c == 4) {
            opts.command = "history";
            cmd_history(opts);
        } else if (c == 5) {
            opts.command = "whitelist";
            opts.positional.push_back("list");
            cmd_whitelist(opts);
        } else if (c == 6) {
            opts.command = "config";
            cmd_config(opts);
        }
        pause_for_enter();
    }
}

} // namespace

int run_main_menu() {
    static const std::vector<std::string> kBanner = {
        "  __  __  ___  _   _____ ",
        " |  \\/  |/ _ \\| | |_   _|",
        " | |\\/| | | | | |   | |  ",
        " |_|  |_|\\___/|_|___|_|  ",
    };

    bool session_trash = config::load_config().trash_by_default;
    int sel = 1; // First selectable item (after section header)

    while (true) {
        std::vector<tui::MenuItem> items = {
            {"CLEAN & OPTIMIZE", "", "", true, false},                             // 0 (header)
            {"Clean Caches", "Profile & category picker (safe / weekly / deep)"},  // 1
            {"AI Tool Caches", "Audit & clean Antigravity, Claude, Ollama, HF"},   // 2
            {"Purge Projects", "Interactive checklist for node_modules, target, venv"}, // 3
            {"Stale Installers", "Find & remove old .deb, .AppImage & archives"},  // 4
            {"Uninstall Apps", "Searchable package picker & leftover cleaner"},    // 5
            {"Optimize System", "Journal vacuum & system cache maintenance"},      // 6
            {"INSPECT & MONITOR", "", "", true, false},                            // 7 (header)
            {"Analyze Disk", "Parallel hardlink-deduped disk space explorer"},     // 8
            {"System Status", "Live CPU, RAM, disk, thermal & process monitor"},   // 9
            {"System Doctor", "Run host diagnostics & safety guardrails"},         // 10
            {"Web Dashboard", "Launch offline local Web UI (127.0.0.1:8765)"},     // 11
            {"SCHEDULE & SETTINGS", "", "", true, false},                          // 12 (header)
            {"Schedule & Settings", "Weekly timer, history, whitelist & defaults"},// 13
            {"Quit", "Exit Molt"},                                                 // 14
        };

        std::string subtitle = std::string("Shed system cruft — Linux C++20 toolkit  •  Trash: ") +
                               (session_trash ? "ON" : "OFF");
        int choice = tui::interactive_menu_rich(
            std::string("Molt (mo) v") + kMoleVersion,
            subtitle,
            items,
            kBanner,
            sel,
            false);
        if (choice < 0 || choice == 14) return 0;
        sel = choice;

        CliOptions opts;
        switch (choice) {
            case 1:
                run_clean_menu(session_trash);
                break;
            case 2:
                run_ai_menu(session_trash);
                break;
            case 3:
                opts.command = "purge";
                opts.use_trash = session_trash;
                cmd_purge(opts);
                pause_for_enter();
                break;
            case 4:
                opts.command = "installer";
                opts.use_trash = session_trash;
                cmd_installer(opts);
                pause_for_enter();
                break;
            case 5:
                opts.command = "uninstall";
                opts.use_trash = session_trash;
                cmd_uninstall(opts);
                pause_for_enter();
                break;
            case 6:
                run_optimize_menu();
                break;
            case 8:
                run_analyze_menu();
                break;
            case 9:
                opts.command = "status";
                opts.watch = true;
                cmd_status(opts);
                break;
            case 10:
                opts.command = "doctor";
                cmd_doctor(opts);
                pause_for_enter();
                break;
            case 11:
                opts.command = "ui";
                cmd_ui(opts);
                pause_for_enter();
                break;
            case 13:
                run_settings_menu(session_trash);
                break;
            default:
                return 0;
        }
    }
}

} // namespace mole::commands

int main(int argc, char* argv[]) {
    using namespace mole;
    using namespace mole::commands;

    CliOptions opts;
    bool show_help = false;
    bool show_version = false;
    bool end_of_flags = false;

    auto require_value = [&](int& idx, const std::string& flag, std::string& val) -> bool {
        size_t eq = flag.find('=');
        if (eq != std::string::npos) {
            val = flag.substr(eq + 1);
            return true;
        }
        if (idx + 1 >= argc) {
            std::cerr << "Missing value for option: " << flag << "\n";
            return false;
        }
        val = argv[++idx];
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (!end_of_flags && arg == "--") {
            end_of_flags = true;
            continue;
        }
        if (!end_of_flags && !arg.empty() && arg[0] == '-') {
            std::string key = arg;
            size_t eq = arg.find('=');
            if (eq != std::string::npos) key = arg.substr(0, eq);

            if (key == "-h" || key == "--help") { show_help = true; continue; }
            if (key == "-v" || key == "--version") { show_version = true; continue; }
            if (key == "-n" || key == "--dry-run") { opts.dry_run = true; continue; }
            if (key == "-y" || key == "--yes") { opts.yes = true; continue; }
            if (key == "--json") { opts.json = true; continue; }
            if (key == "--trash") { opts.use_trash = true; continue; }
            if (key == "--no-tui") { opts.no_tui = true; continue; }
            if (key == "-w" || key == "--watch") { opts.watch = true; continue; }
            if (key == "--diff") { opts.diff = true; continue; }
            if (key == "--list") { opts.list_only = true; continue; }
            if (key == "--safe") { opts.safe_only = true; continue; }
            if (key == "--verbose") { opts.verbose = true; continue; }
            if (key == "--paths") { opts.show_paths = true; continue; }

            std::string val;
            if (key == "--profile") {
                if (!require_value(i, arg, val)) return 2;
                opts.profile = val;
            } else if (key == "--category") {
                if (!require_value(i, arg, val)) return 2;
                push_csv(opts.categories, val);
            } else if (key == "--exclude") {
                if (!require_value(i, arg, val)) return 2;
                push_csv(opts.excludes, val);
            } else if (key == "--include") {
                if (!require_value(i, arg, val)) return 2;
                push_csv(opts.includes, val);
            } else if (key == "--top") {
                if (!require_value(i, arg, val) || !parse_int_arg(val, opts.top_n)) {
                    std::cerr << "Invalid integer for --top: " << val << "\n";
                    return 2;
                }
            } else if (key == "--depth") {
                if (!require_value(i, arg, val) || !parse_int_arg(val, opts.max_depth)) {
                    std::cerr << "Invalid integer for --depth: " << val << "\n";
                    return 2;
                }
            } else if (key == "--min-age") {
                if (!require_value(i, arg, val) || !parse_int_arg(val, opts.min_age_days)) {
                    std::cerr << "Invalid integer for --min-age: " << val << "\n";
                    return 2;
                }
            } else if (key == "--last") {
                if (!require_value(i, arg, val) || !parse_int_arg(val, opts.last_n)) {
                    std::cerr << "Invalid integer for --last: " << val << "\n";
                    return 2;
                }
            } else if (key == "--host") {
                if (!require_value(i, arg, val)) return 2;
                opts.host = val;
            } else if (key == "--port") {
                if (!require_value(i, arg, val) || !parse_int_arg(val, opts.port)) {
                    std::cerr << "Invalid integer for --port: " << val << "\n";
                    return 2;
                }
            } else {
                std::cerr << "Unknown option: " << arg << "\nRun `mo --help` for usage.\n";
                return 2;
            }
            continue;
        }

        if (opts.command.empty()) {
            opts.command = arg;
        } else {
            opts.positional.push_back(arg);
        }
    }

    if (show_version) {
        if (opts.json) {
            JsonValue j = JsonValue::object();
            j.set("name", "mo");
            j.set("version", kMoleVersion);
            std::cout << j.serialize(true) << "\n";
        } else {
            std::cout << "mo (Molt for Linux) " << kMoleVersion << "\n";
        }
        return 0;
    }

    if (show_help || opts.command == "help") {
        print_help(std::cout);
        return 0;
    }

    if (opts.command.empty()) {
        if (tui::is_tty() && !opts.no_tui && !opts.json) {
            return run_main_menu();
        }
        print_help(std::cout);
        return 0;
    }

    if (opts.command == "analyse") opts.command = "analyze";

    if (opts.command == "clean")      return cmd_clean(opts);
    if (opts.command == "ai")         return cmd_ai(opts);
    if (opts.command == "analyze")    return cmd_analyze(opts);
    if (opts.command == "purge")      return cmd_purge(opts);
    if (opts.command == "installer")  return cmd_installer(opts);
    if (opts.command == "uninstall")  return cmd_uninstall(opts);
    if (opts.command == "optimize")   return cmd_optimize(opts);
    if (opts.command == "status")     return cmd_status(opts);
    if (opts.command == "history")    return cmd_history(opts);
    if (opts.command == "doctor")     return cmd_doctor(opts);
    if (opts.command == "whitelist")  return cmd_whitelist(opts);
    if (opts.command == "config")     return cmd_config(opts);
    if (opts.command == "schedule")   return cmd_schedule(opts);
    if (opts.command == "completion") return cmd_completion(opts);
    if (opts.command == "ui")         return cmd_ui(opts);

    std::cerr << "Unknown command: " << opts.command << "\nRun `mo --help` for usage.\n";
    return 2;
}
