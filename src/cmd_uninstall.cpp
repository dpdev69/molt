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
#include <unordered_map>
#include <unordered_set>

namespace mole::commands {

namespace {

std::string to_lower_str(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool is_essential_name(const std::string& name) {
    static const std::unordered_set<std::string> kBlocked = {
        "systemd", "openssh-server", "openssh-client", "docker-ce", "docker-ce-cli",
        "containerd.io", "sudo", "apt", "dpkg", "bash", "libc6", "coreutils",
        "init", "base-files", "ubuntu-minimal", "ubuntu-standard", "systemd-sysv",
        "passwd", "login", "mount", "util-linux", "openssl", "ca-certificates",
        "gnupg", "network-manager", "netplan.io", "grub-common", "grub-pc",
        "grub-efi-amd64", "shim-signed", "udev", "dbus", "kmod", "procps", "mo"
    };
    std::string low = to_lower_str(name);
    if (kBlocked.count(low)) return true;
    if (low.rfind("linux-image-", 0) == 0 || low.rfind("linux-headers-", 0) == 0 ||
        low.rfind("linux-modules-", 0) == 0 || low.rfind("systemd-", 0) == 0) {
        return true;
    }
    return false;
}

void attach_leftovers(UninstallCandidate& cand, const std::vector<std::string>& whitelist) {
    std::string home = config::home_dir();
    std::string base = cand.name;
    // Strip flatpak reverse-DNS suffix/prefix nicely too
    std::vector<std::string> probe_names = {base};
    auto dot = base.rfind('.');
    if (dot != std::string::npos && dot + 1 < base.size()) {
        probe_names.push_back(to_lower_str(base.substr(dot + 1)));
    }

    std::unordered_set<std::string> seen;
    for (const auto& pn : probe_names) {
        if (pn.empty() || pn == "." || pn == "..") continue;
        std::vector<std::string> dirs = {
            home + "/.config/" + pn,
            home + "/.cache/" + pn,
            home + "/.local/share/" + pn
        };
        for (const auto& d : dirs) {
            if (!seen.insert(d).second) continue;
            struct stat st {};
            if (::lstat(d.c_str(), &st) != 0) continue;
            if (safety::is_protected_path(d)) continue;
            if (safety::is_whitelisted(d, whitelist)) continue;
            auto sz = fs_fast::scan_size(d);
            cand.leftovers.push_back(d);
            cand.leftover_bytes += sz.allocated_bytes;
        }
    }
}

std::vector<UninstallCandidate> discover_packages(const std::string& filter_query,
                                                  bool scan_leftovers,
                                                  const std::vector<std::string>& whitelist) {
    std::vector<UninstallCandidate> out;
    std::string qlow = to_lower_str(filter_query);

    auto matches_query = [&](const std::string& name) {
        if (qlow.empty()) return true;
        return to_lower_str(name).find(qlow) != std::string::npos;
    };

    // 1. APT manual packages
    if (config::binary_exists("apt-mark") && config::binary_exists("dpkg-query")) {
        auto manual_out = config::run_cmd_capture({"apt-mark", "showmanual"}, 8000);
        if (manual_out.exit_code == 0) {
            std::unordered_set<std::string> manual_set;
            for (const auto& line : config::split(manual_out.stdout_str, '\n')) {
                std::string pkg = config::trim(line);
                if (!pkg.empty()) manual_set.insert(pkg);
            }
            auto dq = config::run_cmd_capture(
                {"dpkg-query", "-W", "-f=${Package}\t${Version}\t${Installed-Size}\t${Essential}\t${Priority}\n"},
                10000);
            if (dq.exit_code == 0) {
                for (const auto& line : config::split(dq.stdout_str, '\n')) {
                    if (line.empty()) continue;
                    auto cols = config::split(line, '\t');
                    if (cols.size() < 5) continue;
                    const std::string& pkg = cols[0];
                    if (!manual_set.count(pkg)) continue;
                    if (!matches_query(pkg)) continue;

                    UninstallCandidate c;
                    c.name = pkg;
                    c.manager = "apt";
                    c.version = cols[1];
                    try {
                        c.bytes = static_cast<uint64_t>(std::stoull(cols[2])) * 1024ULL;
                    } catch (...) {
                        c.bytes = 0;
                    }
                    std::string ess = to_lower_str(config::trim(cols[3]));
                    std::string prio = to_lower_str(config::trim(cols[4]));
                    c.essential_blocked = is_essential_name(pkg) ||
                                          ess == "yes" ||
                                          prio == "required" ||
                                          prio == "important";
                    if (scan_leftovers) attach_leftovers(c, whitelist);
                    out.push_back(std::move(c));
                }
            }
        }
    }

    // 2. Homebrew formulae
    if (config::binary_exists("brew")) {
        auto brew_out = config::run_cmd_capture({"brew", "list", "--formula", "--versions"}, 10000);
        if (brew_out.exit_code == 0) {
            for (const auto& line : config::split(brew_out.stdout_str, '\n')) {
                std::string t = config::trim(line);
                if (t.empty()) continue;
                auto parts = config::split(t, ' ');
                if (parts.empty()) continue;
                std::string name = parts[0];
                if (!matches_query(name)) continue;
                UninstallCandidate c;
                c.name = name;
                c.manager = "brew";
                c.version = parts.size() > 1 ? parts[1] : "";
                c.essential_blocked = is_essential_name(name);
                if (scan_leftovers) attach_leftovers(c, whitelist);
                out.push_back(std::move(c));
            }
        }
    }

    // 3. Flatpak apps
    if (config::binary_exists("flatpak")) {
        auto fp_out = config::run_cmd_capture({"flatpak", "list", "--app", "--columns=application,version"}, 8000);
        if (fp_out.exit_code == 0) {
            for (const auto& line : config::split(fp_out.stdout_str, '\n')) {
                std::string t = config::trim(line);
                if (t.empty()) continue;
                auto cols = config::split(t, '\t');
                if (cols.empty()) continue;
                std::string name = config::trim(cols[0]);
                if (!matches_query(name)) continue;
                UninstallCandidate c;
                c.name = name;
                c.manager = "flatpak";
                c.version = cols.size() > 1 ? config::trim(cols[1]) : "";
                c.essential_blocked = is_essential_name(name);
                if (scan_leftovers) attach_leftovers(c, whitelist);
                out.push_back(std::move(c));
            }
        }
    }

    // 4. Snap packages
    if (config::binary_exists("snap")) {
        auto sn_out = config::run_cmd_capture({"snap", "list"}, 8000);
        if (sn_out.exit_code == 0) {
            auto lines = config::split(sn_out.stdout_str, '\n');
            for (size_t i = 1; i < lines.size(); ++i) {
                std::string t = config::trim(lines[i]);
                if (t.empty()) continue;
                // Split by whitespace
                std::vector<std::string> toks;
                std::string cur;
                for (char ch : t) {
                    if (std::isspace(static_cast<unsigned char>(ch))) {
                        if (!cur.empty()) { toks.push_back(cur); cur.clear(); }
                    } else {
                        cur.push_back(ch);
                    }
                }
                if (!cur.empty()) toks.push_back(cur);
                if (toks.empty()) continue;
                std::string name = toks[0];
                if (!matches_query(name)) continue;
                UninstallCandidate c;
                c.name = name;
                c.manager = "snap";
                c.version = toks.size() > 1 ? toks[1] : "";
                c.essential_blocked = is_essential_name(name) || name == "core" || name == "snapd" ||
                                      name.rfind("core", 0) == 0 || name == "bare";
                if (scan_leftovers) attach_leftovers(c, whitelist);
                out.push_back(std::move(c));
            }
        }
    }

    // 5. ~/.local/bin/*
    std::string local_bin = config::home_dir() + "/.local/bin";
    DIR* d = ::opendir(local_bin.c_str());
    if (d) {
        while (struct dirent* ent = ::readdir(d)) {
            if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
            std::string name = ent->d_name;
            if (!matches_query(name)) continue;
            std::string full = local_bin + "/" + name;
            struct stat st {};
            if (::lstat(full.c_str(), &st) != 0) continue;
            UninstallCandidate c;
            c.name = name;
            c.manager = "local-bin";
            c.version = S_ISLNK(st.st_mode) ? "symlink" : "binary";
            c.bytes = static_cast<uint64_t>(st.st_size);
            c.essential_blocked = is_essential_name(name);
            if (scan_leftovers) attach_leftovers(c, whitelist);
            out.push_back(std::move(c));
        }
        ::closedir(d);
    }

    std::sort(out.begin(), out.end(), [](const UninstallCandidate& a, const UninstallCandidate& b) {
        if (a.manager != b.manager) return a.manager < b.manager;
        return a.name < b.name;
    });
    return out;
}

JsonValue candidate_to_json(const UninstallCandidate& c) {
    JsonValue o = JsonValue::object();
    o.set("name", c.name);
    o.set("manager", c.manager);
    o.set("version", c.version);
    o.set("bytes", c.bytes);
    o.set("essential_blocked", c.essential_blocked);
    JsonValue lo = JsonValue::array();
    for (const auto& l : c.leftovers) lo.push(l);
    o.set("leftovers", std::move(lo));
    o.set("leftover_bytes", c.leftover_bytes);
    return o;
}

} // namespace

int cmd_uninstall(const CliOptions& opts) {
    auto t0 = std::chrono::steady_clock::now();
    MoleConfig cfg = config::load_config();
    bool use_trash = opts.use_trash || cfg.trash_by_default;
    std::vector<std::string> whitelist = config::load_whitelist();

    // Interactive searchable picker when invoked with no target in a TTY
    std::string interactive_target;
    if (opts.positional.empty() && !opts.list_only && !opts.json && !opts.no_tui && tui::is_tty()) {
        auto pkgs = discover_packages("", false, whitelist);
        if (pkgs.empty()) {
            std::cout << tui::ansi::Dim << "No removable packages found." << tui::ansi::Reset << "\n";
            return 0;
        }
        std::vector<tui::MenuItem> items;
        items.reserve(pkgs.size());
        for (const auto& p : pkgs) {
            std::string desc = p.version;
            if (p.bytes > 0) {
                if (!desc.empty()) desc += "  •  ";
                desc += config::human_bytes(p.bytes);
            }
            if (p.essential_blocked) {
                desc += "  [PROTECTED]";
            }
            items.push_back(tui::MenuItem{
                p.name,
                desc,
                "[" + p.manager + "]",
                false,
                p.essential_blocked
            });
        }
        int chosen = tui::interactive_filter_menu(
            "Molt Uninstall — Search & Select Package",
            "Type to filter • Enter to inspect leftovers • Esc to cancel",
            items);
        if (chosen < 0 || static_cast<size_t>(chosen) >= pkgs.size()) {
            return 0;
        }
        interactive_target = pkgs[static_cast<size_t>(chosen)].name;
    }

    // --list mode or no positional target (non-interactive / --no-tui / --json)
    if (interactive_target.empty() && (opts.list_only || opts.positional.empty())) {
        std::string query = opts.positional.empty() ? "" : opts.positional[0];
        auto pkgs = discover_packages(query, !query.empty(), whitelist);
        if (opts.json) {
            JsonValue root = JsonValue::object();
            root.set("command", "uninstall");
            root.set("mode", "list");
            root.set("count", pkgs.size());
            JsonValue arr = JsonValue::array();
            for (const auto& p : pkgs) arr.push(candidate_to_json(p));
            root.set("packages", std::move(arr));
            std::cout << root.serialize(true) << "\n";
        } else {
            using namespace tui::ansi;
            std::cout << Bold << Cyan << "Molt Uninstall — Installed Packages" << Reset
                      << " (" << pkgs.size() << ")\n\n";
            for (const auto& p : pkgs) {
                std::cout << "  " << std::left << std::setw(10) << ("[" + p.manager + "]")
                          << std::setw(32) << tui::truncate(p.name, 32)
                          << " " << Dim << std::setw(18) << tui::truncate(p.version, 18) << Reset;
                if (p.bytes > 0) {
                    std::cout << " " << std::right << std::setw(9) << config::human_bytes(p.bytes);
                }
                if (p.essential_blocked) {
                    std::cout << "  " << Red << "[ESSENTIAL/PROTECTED]" << Reset;
                }
                std::cout << "\n";
            }
            std::cout << "\n" << Dim << "Usage: mo uninstall <package> [--dry-run] [--yes]" << Reset << "\n";
        }
        return 0;
    }

    // Target uninstall mode
    std::string target = !interactive_target.empty() ? interactive_target : opts.positional[0];
    auto all_matches = discover_packages(target, true, whitelist);

    // Prefer exact matches; fall back to substring matches if no exact match
    std::vector<UninstallCandidate> exact;
    for (const auto& c : all_matches) {
        if (to_lower_str(c.name) == to_lower_str(target)) {
            exact.push_back(c);
        }
    }
    const auto& selected = exact.empty() ? all_matches : exact;

    if (selected.empty()) {
        if (opts.json) {
            JsonValue o = JsonValue::object();
            o.set("command", "uninstall");
            o.set("target", target);
            o.set("error", "Package not found across apt, brew, flatpak, snap, or ~/.local/bin");
            std::cout << o.serialize(true) << "\n";
        } else {
            std::cerr << tui::ansi::Yellow << "Package '" << target
                      << "' not found across apt, brew, flatpak, snap, or ~/.local/bin."
                      << tui::ansi::Reset << "\n";
        }
        return 1;
    }

    // Refuse if ambiguous substring match with >1 distinct package unless exact
    if (exact.empty() && selected.size() > 1) {
        if (opts.json) {
            JsonValue o = JsonValue::object();
            o.set("command", "uninstall");
            o.set("target", target);
            o.set("ambiguous", true);
            JsonValue arr = JsonValue::array();
            for (const auto& c : selected) arr.push(candidate_to_json(c));
            o.set("matches", std::move(arr));
            std::cout << o.serialize(true) << "\n";
        } else {
            std::cout << tui::ansi::Yellow << "Multiple packages match '" << target
                      << "'. Specify an exact package name:" << tui::ansi::Reset << "\n";
            for (const auto& c : selected) {
                std::cout << "  [" << c.manager << "] " << c.name << " (" << c.version << ")\n";
            }
        }
        return 1;
    }

    UninstallCandidate cand = selected[0];

    // Hard block essential/core system packages ALWAYS
    if (cand.essential_blocked) {
        if (opts.json) {
            JsonValue o = JsonValue::object();
            o.set("command", "uninstall");
            o.set("package", candidate_to_json(cand));
            o.set("blocked", true);
            o.set("error", "Refusing to uninstall essential/core system package: " + cand.name);
            std::cout << o.serialize(true) << "\n";
        } else {
            std::cerr << tui::ansi::Red << "BLOCKED: '" << cand.name
                      << "' is an essential/core system package and cannot be uninstalled by Molt."
                      << tui::ansi::Reset << "\n";
        }
        return 2;
    }

    bool non_interactive_preview = opts.dry_run || (!tui::is_tty() && !opts.yes) || (opts.json && !opts.yes);

    auto print_plan = [&]() {
        using namespace tui::ansi;
        std::cout << Bold << Cyan << "Molt Uninstall" << Reset << "\n"
                  << "  Package:  " << Bold << cand.name << Reset << " [" << cand.manager << "] "
                  << Dim << cand.version << Reset << "\n"
                  << "  Size:     " << config::human_bytes(cand.bytes) << "\n";
        if (!cand.leftovers.empty()) {
            std::cout << "  Leftovers (" << config::human_bytes(cand.leftover_bytes) << "):\n";
            for (const auto& l : cand.leftovers) {
                std::cout << "    - " << l << "\n";
            }
        } else {
            std::cout << "  Leftovers: none detected\n";
        }
    };

    if (non_interactive_preview) {
        if (opts.json) {
            JsonValue o = JsonValue::object();
            o.set("command", "uninstall");
            o.set("dry_run", true);
            o.set("package", candidate_to_json(cand));
            std::cout << o.serialize(true) << "\n";
        } else {
            print_plan();
            std::cout << tui::ansi::Yellow << "Dry-run preview. Pass --yes to apply." << tui::ansi::Reset << "\n";
        }
        return 0;
    }

    if (tui::is_tty() && !opts.yes && !opts.json) {
        print_plan();
        if (!tui::confirm_prompt("Uninstall '" + cand.name + "' (" + cand.manager + ") and its leftovers?", false)) {
            std::cout << "Cancelled.\n";
            return 0;
        }
    }

    safety::LockGuard lock;
    if (!lock.acquired()) {
        std::string err = "Another mole cleanup is already running (/tmp/mole-cleanup.lock)";
        if (opts.json) {
            JsonValue o = JsonValue::object();
            o.set("command", "uninstall");
            o.set("error", err);
            std::cout << o.serialize(true) << "\n";
        } else {
            std::cerr << tui::ansi::Red << "Error: " << err << tui::ansi::Reset << "\n";
        }
        return 1;
    }

    bool pkg_ok = false;
    std::string pkg_err;
    uint64_t freed_bytes = 0;
    uint64_t items_cleaned = 0;

    if (cand.manager == "apt") {
        auto out = config::run_cmd_capture({"sudo", "-n", "apt-get", "-y", "remove", cand.name}, 120000);
        pkg_ok = (out.exit_code == 0);
        if (!pkg_ok) pkg_err = "apt-get remove failed (requires passwordless sudo or run with sudo): " + config::trim(out.stderr_str);
    } else if (cand.manager == "brew") {
        auto out = config::run_cmd_capture({"brew", "uninstall", cand.name}, 120000);
        pkg_ok = (out.exit_code == 0);
        if (!pkg_ok) pkg_err = config::trim(out.stderr_str);
    } else if (cand.manager == "flatpak") {
        auto out = config::run_cmd_capture({"flatpak", "uninstall", "-y", cand.name}, 120000);
        pkg_ok = (out.exit_code == 0);
        if (!pkg_ok) pkg_err = config::trim(out.stderr_str);
    } else if (cand.manager == "snap") {
        auto out = config::run_cmd_capture({"sudo", "-n", "snap", "remove", cand.name}, 120000);
        pkg_ok = (out.exit_code == 0);
        if (!pkg_ok) pkg_err = config::trim(out.stderr_str);
    } else if (cand.manager == "local-bin") {
        std::string full = config::home_dir() + "/.local/bin/" + cand.name;
        uint64_t f = 0;
        pkg_ok = fs_fast::remove_path(full, use_trash, false, pkg_err, &f);
        if (pkg_ok) freed_bytes += (f > 0 ? f : cand.bytes);
    }

    if (pkg_ok) {
        if (cand.manager != "local-bin") freed_bytes += cand.bytes;
        ++items_cleaned;
    }

    JsonValue cleaned_leftovers = JsonValue::array();
    if (pkg_ok) {
        for (const auto& l : cand.leftovers) {
            if (safety::is_protected_path(l) || safety::is_whitelisted(l, whitelist)) continue;
            std::string lerr;
            uint64_t lf = 0;
            if (fs_fast::remove_path(l, use_trash, false, lerr, &lf)) {
                freed_bytes += lf;
                ++items_cleaned;
                cleaned_leftovers.push(l);
            }
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    HistoryEntry he;
    he.timestamp = config::iso8601_now();
    he.command = "uninstall";
    he.profile = cand.manager;
    he.dry_run = false;
    he.used_trash = use_trash;
    he.freed_bytes = freed_bytes;
    he.items_cleaned = items_cleaned;
    he.items_skipped = pkg_ok ? 0 : 1;
    he.duration_ms = elapsed_ms;
    he.summary = pkg_ok
        ? ("Uninstalled " + cand.name + " [" + cand.manager + "] (" + config::human_bytes(freed_bytes) + ")")
        : ("Failed to uninstall " + cand.name + ": " + pkg_err);
    history::append_history(he);

    if (opts.json) {
        JsonValue o = JsonValue::object();
        o.set("command", "uninstall");
        o.set("dry_run", false);
        o.set("ok", pkg_ok);
        o.set("package", candidate_to_json(cand));
        o.set("cleaned_leftovers", std::move(cleaned_leftovers));
        o.set("freed_bytes", freed_bytes);
        o.set("elapsed_ms", std::round(elapsed_ms * 100.0) / 100.0);
        if (!pkg_err.empty()) o.set("error", pkg_err);
        std::cout << o.serialize(true) << "\n";
    } else {
        if (pkg_ok) {
            std::cout << tui::ansi::Green << "Uninstalled " << cand.name << " [" << cand.manager << "], freed ~"
                      << config::human_bytes(freed_bytes) << "." << tui::ansi::Reset << "\n";
        } else {
            std::cerr << tui::ansi::Red << "Uninstall failed: " << pkg_err << tui::ansi::Reset << "\n";
        }
    }
    return pkg_ok ? 0 : 1;
}

} // namespace mole::commands
