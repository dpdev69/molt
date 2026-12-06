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
#include <cstring>
#include <dirent.h>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace mole::commands {

namespace {

std::string to_lower_str(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool exists_lstat(const std::string& p, struct stat* out_st = nullptr) {
    struct stat st {};
    if (::lstat(p.c_str(), &st) != 0) return false;
    if (out_st) *out_st = st;
    return true;
}

bool is_dir_path(const std::string& p) {
    struct stat st {};
    return exists_lstat(p, &st) && S_ISDIR(st.st_mode);
}

std::vector<std::string> list_entries(const std::string& dir) {
    std::vector<std::string> out;
    DIR* d = ::opendir(dir.c_str());
    if (!d) return out;
    while (struct dirent* ent = ::readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        out.emplace_back(ent->d_name);
    }
    ::closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<int> parse_ver_nums(const std::string& s) {
    std::vector<int> nums;
    size_t i = 0;
    while (i < s.size()) {
        if (std::isdigit(static_cast<unsigned char>(s[i]))) {
            int v = 0;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
                v = v * 10 + (s[i] - '0');
                ++i;
            }
            nums.push_back(v);
        } else {
            ++i;
        }
    }
    return nums;
}

std::unordered_set<std::string> find_active_claude_bins(const std::string& vdir) {
    std::unordered_set<std::string> active;
    std::string home = config::home_dir();
    for (const auto& lnk : {home + "/.local/bin/claude", std::string("/usr/local/bin/claude")}) {
        char buf[PATH_MAX];
        if (::realpath(lnk.c_str(), buf)) {
            std::string r(buf);
            if (r.find(vdir) != std::string::npos) active.insert(r);
        }
    }
    DIR* proc = ::opendir("/proc");
    if (proc) {
        while (struct dirent* ent = ::readdir(proc)) {
            if (!std::isdigit(static_cast<unsigned char>(ent->d_name[0]))) continue;
            std::string link = std::string("/proc/") + ent->d_name + "/exe";
            char buf[PATH_MAX];
            ssize_t n = ::readlink(link.c_str(), buf, sizeof(buf) - 1);
            if (n > 0) {
                buf[n] = '\0';
                std::string s(buf);
                if (s.find(vdir) != std::string::npos) active.insert(s);
            }
        }
        ::closedir(proc);
    }
    return active;
}

bool tool_included(const std::string& tool, const std::vector<std::string>& includes) {
    if (includes.empty()) return true;
    std::string tlow = to_lower_str(tool);
    for (const auto& inc : includes) {
        if (to_lower_str(inc) == tlow) return true;
    }
    return false;
}

bool is_excluded_ai(const std::string& path, const std::vector<std::string>& excludes) {
    for (const auto& raw : excludes) {
        if (raw.empty()) continue;
        std::string pat = config::expand_tilde(raw);
        if (path == pat) return true;
        if (config::glob_match(pat, path) || config::glob_match(raw, path)) return true;
    }
    return false;
}

void push_ai_item(std::vector<AiItem>& items,
                  const std::string& tool,
                  const std::string& label,
                  const std::string& path,
                  bool safe_to_clean,
                  const std::string& note,
                  const std::vector<std::string>& whitelist,
                  const std::vector<std::string>& excludes) {
    struct stat st {};
    if (!exists_lstat(path, &st)) return;

    AiItem it;
    it.tool = tool;
    it.label = label;
    it.path = path;
    it.safe_to_clean = safe_to_clean;
    it.note = note;

    if (S_ISDIR(st.st_mode)) {
        auto sz = fs_fast::scan_size(path);
        it.bytes = sz.allocated_bytes;
        it.files = sz.file_count;
    } else {
        it.bytes = static_cast<uint64_t>(st.st_blocks) * 512ULL;
        if (it.bytes == 0) it.bytes = static_cast<uint64_t>(st.st_size);
        it.files = 1;
    }
    if (it.bytes == 0 && it.files == 0) return;

    if (it.safe_to_clean) {
        if (safety::is_protected_path(path)) {
            it.safe_to_clean = false;
            it.note = "Protected path (cannot clean)";
        } else if (safety::is_whitelisted(path, whitelist)) {
            it.safe_to_clean = false;
            it.note = "Whitelisted by user";
        } else if (is_excluded_ai(path, excludes)) {
            it.safe_to_clean = false;
            it.note = "Excluded by pattern";
        }
    }

    items.push_back(std::move(it));
}

struct AiRunResult {
    bool dry_run = true;
    double elapsed_ms = 0.0;
    uint64_t total_bytes = 0;
    uint64_t safe_bytes = 0;
    uint64_t review_bytes = 0;
    uint64_t freed_bytes = 0;
    uint64_t items_cleaned = 0;
    uint64_t items_skipped = 0;
    std::vector<AiItem> items;
    std::string lock_error;
};

AiRunResult execute_ai_internal(const std::vector<std::string>& includes,
                                const std::vector<std::string>& excludes,
                                bool use_trash,
                                bool dry_run) {
    auto t0 = std::chrono::steady_clock::now();
    AiRunResult res;
    res.dry_run = dry_run;

    std::unique_ptr<safety::LockGuard> lock;
    if (!dry_run) {
        lock = std::make_unique<safety::LockGuard>();
        if (!lock->acquired()) {
            res.lock_error = "Another mole cleanup is already running (/tmp/mole-cleanup.lock)";
            auto t1 = std::chrono::steady_clock::now();
            res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            return res;
        }
    }

    std::string home = config::home_dir();
    std::vector<std::string> whitelist = config::load_whitelist();

    // 1. Antigravity
    if (tool_included("antigravity", includes)) {
        push_ai_item(res.items, "antigravity", "Antigravity cache",
                     home + "/.gemini/antigravity/cache", true, "Safe regenerable cache", whitelist, excludes);
        push_ai_item(res.items, "antigravity", "Antigravity crashes",
                     home + "/.gemini/antigravity/crashes", true, "Crash dump files", whitelist, excludes);
        push_ai_item(res.items, "antigravity", "Antigravity brain",
                     home + "/.gemini/antigravity/brain", false, "Manage separately: conversation artifacts & scratch", whitelist, excludes);
        push_ai_item(res.items, "antigravity", "Antigravity conversations",
                     home + "/.gemini/antigravity/conversations", false, "Manage separately: conversation transcripts", whitelist, excludes);
        push_ai_item(res.items, "antigravity", "Antigravity code_tracker",
                     home + "/.gemini/antigravity/code_tracker", false, "Manage separately: code tracking metadata", whitelist, excludes);
        push_ai_item(res.items, "antigravity", "Antigravity browser_recordings",
                     home + "/.gemini/antigravity/browser_recordings", false, "Manage separately: browser recordings", whitelist, excludes);
    }

    // 2. Claude Code
    if (tool_included("claude", includes)) {
        push_ai_item(res.items, "claude", "Claude CLI NodeJS cache",
                     home + "/.cache/claude-cli-nodejs", true, "Safe CLI cache", whitelist, excludes);
        push_ai_item(res.items, "claude", "Claude cache",
                     home + "/.claude/cache", true, "Safe cache", whitelist, excludes);

        std::string vdir = home + "/.local/share/claude/versions";
        if (is_dir_path(vdir)) {
            struct Ver {
                std::string name;
                std::string path;
                std::vector<int> semver;
                int64_t mtime = 0;
            };
            std::vector<Ver> vers;
            for (const auto& name : list_entries(vdir)) {
                std::string full = vdir + "/" + name;
                struct stat st {};
                if (!exists_lstat(full, &st)) continue;
                vers.push_back({name, full, parse_ver_nums(name), static_cast<int64_t>(st.st_mtime)});
            }
            std::sort(vers.begin(), vers.end(), [](const Ver& a, const Ver& b) {
                if (a.semver != b.semver) return a.semver > b.semver;
                return a.mtime > b.mtime;
            });
            auto active = find_active_claude_bins(vdir);
            for (size_t i = 0; i < vers.size(); ++i) {
                char buf[PATH_MAX];
                std::string canon = ::realpath(vers[i].path.c_str(), buf) ? std::string(buf) : vers[i].path;
                bool keep = (i == 0 || active.count(canon) || active.count(vers[i].path));
                push_ai_item(res.items, "claude",
                             keep ? ("Claude active/newest binary " + vers[i].name)
                                  : ("Claude superseded binary " + vers[i].name),
                             vers[i].path, !keep,
                             keep ? "Active/newest version (kept)" : "Superseded binary (safe to remove)",
                             whitelist, excludes);
            }
        }

        push_ai_item(res.items, "claude", "Claude projects",
                     home + "/.claude/projects", false, "Manage separately: project session transcripts", whitelist, excludes);
        push_ai_item(res.items, "claude", "Claude file-history",
                     home + "/.claude/file-history", false, "Manage separately: file edit checkpoints", whitelist, excludes);
        push_ai_item(res.items, "claude", "Claude backups",
                     home + "/.claude/backups", false, "Manage separately: config backups", whitelist, excludes);
    }

    // 3. Hermes
    if (tool_included("hermes", includes)) {
        push_ai_item(res.items, "hermes", "Hermes cache",
                     home + "/.hermes/cache", true, "Safe cache", whitelist, excludes);
        push_ai_item(res.items, "hermes", "Hermes audio_cache",
                     home + "/.hermes/audio_cache", true, "Safe audio cache", whitelist, excludes);
        push_ai_item(res.items, "hermes", "Hermes image_cache",
                     home + "/.hermes/image_cache", true, "Safe image cache", whitelist, excludes);

        std::string hlogs = home + "/.hermes/logs";
        if (is_dir_path(hlogs)) {
            uint64_t active_log_bytes = 0;
            uint64_t active_log_files = 0;
            for (const auto& fname : list_entries(hlogs)) {
                std::string full = hlogs + "/" + fname;
                auto pos = fname.find(".log.");
                if (pos != std::string::npos && pos + 5 < fname.size() &&
                    fname[pos + 5] >= '1' && fname[pos + 5] <= '9') {
                    push_ai_item(res.items, "hermes", "Hermes rotated log (" + fname + ")",
                                 full, true, "Rotated log archive (safe)", whitelist, excludes);
                } else {
                    struct stat st {};
                    if (exists_lstat(full, &st) && S_ISREG(st.st_mode)) {
                        active_log_bytes += static_cast<uint64_t>(st.st_blocks) * 512ULL;
                        ++active_log_files;
                    }
                }
            }
            if (active_log_bytes > 0) {
                AiItem active_logs;
                active_logs.tool = "hermes";
                active_logs.label = "Hermes active logs";
                active_logs.path = hlogs;
                active_logs.bytes = active_log_bytes;
                active_logs.files = active_log_files;
                active_logs.safe_to_clean = false;
                active_logs.note = "Manage separately: active logs (never auto-cleaned)";
                res.items.push_back(std::move(active_logs));
            }
        }

        push_ai_item(res.items, "hermes", "Hermes tools",
                     home + "/.hermes/tools", false, "Manage separately: installed tool binaries", whitelist, excludes);
        push_ai_item(res.items, "hermes", "Hermes installs",
                     home + "/.hermes/installs", false, "Manage separately: runtime installations", whitelist, excludes);
        push_ai_item(res.items, "hermes", "Hermes sessions",
                     home + "/.hermes/sessions", false, "Manage separately: active/archived sessions", whitelist, excludes);
        push_ai_item(res.items, "hermes", "Hermes memories",
                     home + "/.hermes/memories", false, "Protected: agent memories", whitelist, excludes);
    }

    // 4. OpenCode
    if (tool_included("opencode", includes)) {
        push_ai_item(res.items, "opencode", "OpenCode cache",
                     home + "/.cache/opencode", true, "Safe regenerable cache", whitelist, excludes);
        push_ai_item(res.items, "opencode", "OpenCode data",
                     home + "/.local/share/opencode", false, "Manage separately: OpenCode sessions & data", whitelist, excludes);
    }

    // 5. Agent Browser
    if (tool_included("agent-browser", includes)) {
        push_ai_item(res.items, "agent-browser", "Agent Browser cache",
                     home + "/.agent-browser/cache", true, "Safe cache", whitelist, excludes);
        push_ai_item(res.items, "agent-browser", "Agent Browser browsers",
                     home + "/.agent-browser/browsers", false, "Manage separately: downloaded browser engines", whitelist, excludes);
    }

    // 6. Ollama
    if (tool_included("ollama", includes)) {
        push_ai_item(res.items, "ollama", "Ollama models (user)",
                     home + "/.ollama/models", false, "Manage separately via 'ollama rm <model>'", whitelist, excludes);
        push_ai_item(res.items, "ollama", "Ollama models (system)",
                     "/usr/share/ollama/.ollama/models", false, "Manage separately via 'ollama rm <model>'", whitelist, excludes);
    }

    // 7. HuggingFace
    if (tool_included("huggingface", includes)) {
        push_ai_item(res.items, "huggingface", "HuggingFace cache",
                     home + "/.cache/huggingface", false, "Manage separately via 'huggingface-cli delete-cache'", whitelist, excludes);
    }

    // Totals & execution
    for (auto& it : res.items) {
        res.total_bytes += it.bytes;
        if (it.safe_to_clean) {
            res.safe_bytes += it.bytes;
            if (!dry_run) {
                std::string err;
                uint64_t freed = 0;
                uint64_t files_rm = 0;
                if (fs_fast::remove_path(it.path, use_trash, false, err, &freed, &files_rm)) {
                    it.cleaned = true;
                    it.freed_bytes = freed > 0 ? freed : it.bytes;
                    res.freed_bytes += it.freed_bytes;
                    ++res.items_cleaned;
                } else {
                    it.error = err;
                    ++res.items_skipped;
                }
            }
        } else {
            res.review_bytes += it.bytes;
            if (!dry_run) ++res.items_skipped;
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return res;
}

JsonValue build_ai_json(const AiRunResult& r) {
    JsonValue root = JsonValue::object();
    root.set("command", "ai");
    root.set("dry_run", r.dry_run);
    root.set("elapsed_ms", std::round(r.elapsed_ms * 100.0) / 100.0);
    root.set("total_bytes", r.total_bytes);
    root.set("safe_bytes", r.safe_bytes);
    root.set("review_bytes", r.review_bytes);
    root.set("freed_bytes", r.freed_bytes);
    if (!r.lock_error.empty()) {
        root.set("error", r.lock_error);
    }

    struct ToolAgg {
        uint64_t safe_bytes = 0;
        uint64_t review_bytes = 0;
        uint64_t freed_bytes = 0;
    };
    std::map<std::string, ToolAgg> by_tool;

    JsonValue items_arr = JsonValue::array();
    for (const auto& it : r.items) {
        JsonValue o = JsonValue::object();
        o.set("tool", it.tool);
        o.set("label", it.label);
        o.set("path", it.path);
        o.set("bytes", it.bytes);
        o.set("files", it.files);
        o.set("safe_to_clean", it.safe_to_clean);
        o.set("manage_separately", !it.safe_to_clean);
        o.set("note", it.note);
        o.set("cleaned", it.cleaned);
        o.set("freed_bytes", it.freed_bytes);
        o.set("error", it.error);
        items_arr.push(std::move(o));

        auto& agg = by_tool[it.tool];
        if (it.safe_to_clean) agg.safe_bytes += it.bytes;
        else agg.review_bytes += it.bytes;
        agg.freed_bytes += it.freed_bytes;
    }
    root.set("items", std::move(items_arr));

    JsonValue summary = JsonValue::array();
    for (const auto& [tool, agg] : by_tool) {
        JsonValue t = JsonValue::object();
        t.set("tool", tool);
        t.set("safe_bytes", agg.safe_bytes);
        t.set("review_bytes", agg.review_bytes);
        t.set("total_bytes", agg.safe_bytes + agg.review_bytes);
        t.set("freed_bytes", agg.freed_bytes);
        summary.push(std::move(t));
    }
    root.set("summary_by_tool", std::move(summary));
    return root;
}

void print_ai_report(const JsonValue& j, bool verbose) {
    using namespace tui::ansi;
    bool dry = j.get("dry_run").as_bool(true);
    std::cout << Bold << Cyan << "Molt AI Care" << Reset
              << "  mode=" << (dry ? (std::string(Yellow) + "audit / dry-run" + Reset) : (std::string(Green) + "apply" + Reset))
              << "\n\n";

    if (j.has("error") && !j.get("error").as_string().empty()) {
        std::cerr << Red << "Error: " << j.get("error").as_string() << Reset << "\n";
        return;
    }

    const auto& items = j.get("items").as_array();

    std::cout << Bold << Green << "  Safe to Clean (caches, crashes, rotated logs, superseded binaries):" << Reset << "\n";
    int safe_shown = 0;
    for (const auto& it : items) {
        if (!it.get("safe_to_clean").as_bool(false)) continue;
        ++safe_shown;
        bool cleaned = it.get("cleaned").as_bool(false);
        std::string err = it.get("error").as_string();
        std::cout << "    ";
        if (!err.empty()) std::cout << Red << "[ERR] " << Reset;
        else if (cleaned) std::cout << Green << "[OK]  " << Reset;
        else std::cout << Cyan << "[*]   " << Reset;
        std::cout << std::left << std::setw(14) << it.get("tool").as_string()
                  << std::setw(36) << tui::truncate(it.get("label").as_string(), 36)
                  << " " << std::right << std::setw(10)
                  << config::human_bytes(static_cast<uint64_t>(it.get(cleaned ? "freed_bytes" : "bytes").as_int(0)));
        if (!err.empty()) std::cout << "  " << Red << err << Reset;
        else if (verbose) std::cout << "  " << Dim << it.get("path").as_string() << Reset;
        std::cout << "\n";
    }
    if (safe_shown == 0) {
        std::cout << Dim << "    (none found)\n" << Reset;
    }

    std::cout << "\n" << Bold << Yellow << "  Manage Separately (review-only, never auto-deleted):" << Reset << "\n";
    int rev_shown = 0;
    for (const auto& it : items) {
        if (it.get("safe_to_clean").as_bool(false)) continue;
        ++rev_shown;
        std::cout << "    " << Dim << "[REV] " << Reset
                  << std::left << std::setw(14) << it.get("tool").as_string()
                  << std::setw(36) << tui::truncate(it.get("label").as_string(), 36)
                  << " " << std::right << std::setw(10)
                  << config::human_bytes(static_cast<uint64_t>(it.get("bytes").as_int(0)))
                  << "  " << Dim << it.get("note").as_string() << Reset << "\n";
    }
    if (rev_shown == 0) {
        std::cout << Dim << "    (none found)\n" << Reset;
    }

    uint64_t safe_bytes = static_cast<uint64_t>(j.get("safe_bytes").as_int(0));
    uint64_t rev_bytes = static_cast<uint64_t>(j.get("review_bytes").as_int(0));
    uint64_t freed = static_cast<uint64_t>(j.get("freed_bytes").as_int(0));

    std::cout << "\n" << Bold;
    if (dry) {
        std::cout << "Safe reclaimable: " << Green << config::human_bytes(safe_bytes) << Reset
                  << "  |  Review-only footprint: " << Yellow << config::human_bytes(rev_bytes) << Reset << "\n";
    } else {
        std::cout << "Freed: " << Green << config::human_bytes(freed) << Reset
                  << "  |  Review-only preserved: " << Yellow << config::human_bytes(rev_bytes) << Reset << "\n";
    }
}

} // namespace

JsonValue api_ai_scan(const std::vector<std::string>& includes) {
    auto res = execute_ai_internal(includes, {}, false, true);
    return build_ai_json(res);
}

JsonValue api_ai_run(const std::vector<std::string>& includes, bool use_trash, bool dry_run) {
    auto res = execute_ai_internal(includes, {}, use_trash, dry_run);
    JsonValue j = build_ai_json(res);

    if (!dry_run && res.lock_error.empty()) {
        HistoryEntry he;
        he.timestamp = config::iso8601_now();
        he.command = "ai";
        he.profile = "safe";
        he.dry_run = false;
        he.used_trash = use_trash;
        he.freed_bytes = res.freed_bytes;
        he.items_cleaned = res.items_cleaned;
        he.items_skipped = res.items_skipped;
        he.duration_ms = res.elapsed_ms;
        he.summary = "AI care cleaned " + std::to_string(res.items_cleaned) + " safe items (" +
                     config::human_bytes(res.freed_bytes) + ")";
        history::append_history(he);
    }
    return j;
}

int cmd_ai(const CliOptions& opts) {
    MoleConfig cfg = config::load_config();
    bool use_trash = opts.use_trash || cfg.trash_by_default;
    std::vector<std::string> includes = opts.includes;
    if (includes.empty() && !opts.positional.empty()) {
        includes = opts.positional;
    }

    bool non_interactive_preview = opts.dry_run || (!tui::is_tty() && !opts.yes) || (opts.json && !opts.yes);

    if (non_interactive_preview) {
        auto res = execute_ai_internal(includes, opts.excludes, false, true);
        JsonValue j = build_ai_json(res);
        if (opts.json) {
            std::cout << j.serialize(true) << "\n";
        } else {
            print_ai_report(j, opts.verbose);
            std::cout << tui::ansi::Yellow << "Dry-run preview. Pass --yes to apply." << tui::ansi::Reset << "\n";
        }
        return 0;
    }

    if (tui::is_tty() && !opts.yes && !opts.json) {
        auto prev_res = execute_ai_internal(includes, opts.excludes, false, true);
        JsonValue preview = build_ai_json(prev_res);
        print_ai_report(preview, opts.verbose);
        if (prev_res.safe_bytes == 0) {
            std::cout << tui::ansi::Green << "Nothing safe to clean." << tui::ansi::Reset << "\n";
            return 0;
        }
        if (!tui::confirm_prompt("Clean safe AI caches (" + config::human_bytes(prev_res.safe_bytes) + ")?", false)) {
            std::cout << "Cancelled.\n";
            return 0;
        }
    }

    auto res = execute_ai_internal(includes, opts.excludes, use_trash, false);
    JsonValue j = build_ai_json(res);
    if (res.lock_error.empty()) {
        HistoryEntry he;
        he.timestamp = config::iso8601_now();
        he.command = "ai";
        he.profile = "safe";
        he.dry_run = false;
        he.used_trash = use_trash;
        he.freed_bytes = res.freed_bytes;
        he.items_cleaned = res.items_cleaned;
        he.items_skipped = res.items_skipped;
        he.duration_ms = res.elapsed_ms;
        he.summary = "AI care cleaned " + std::to_string(res.items_cleaned) + " safe items (" +
                     config::human_bytes(res.freed_bytes) + ")";
        history::append_history(he);
    }

    if (opts.json) {
        std::cout << j.serialize(true) << "\n";
    } else {
        print_ai_report(j, opts.verbose);
    }
    return res.lock_error.empty() ? 0 : 1;
}

} // namespace mole::commands
