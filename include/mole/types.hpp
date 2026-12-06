#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mole {

inline constexpr const char* kMoleVersion = "1.0.0";

struct CliOptions {
    std::string command;
    std::vector<std::string> positional;
    bool dry_run = false;
    bool yes = false;
    bool json = false;
    bool use_trash = false;
    bool no_tui = false;
    bool watch = false;
    bool diff = false;
    bool list_only = false;
    bool safe_only = false;
    bool verbose = false;
    bool show_paths = false;
    std::string profile = "safe"; // safe, weekly, deep
    std::vector<std::string> categories;
    std::vector<std::string> excludes;
    std::vector<std::string> includes;
    int top_n = 25;
    int max_depth = 3;
    int min_age_days = 7;
    int last_n = 20;
    std::string host = "127.0.0.1";
    int port = 8765;
};

struct SizeResult {
    uint64_t allocated_bytes = 0;
    uint64_t logical_bytes = 0;
    uint64_t file_count = 0;
    uint64_t dir_count = 0;
    int64_t newest_mtime = 0;
    bool incomplete = false;
};

struct CleanItem {
    std::string path;
    std::string label;
    std::string category;
    uint64_t bytes = 0;
    uint64_t files = 0;
    bool safe_default = true;
    bool review_only = false;
    bool is_command = false; // e.g., apt-get autoclean, journalctl, docker prune
    std::string command_desc;
    bool skipped = false;
    std::string skip_reason;
    bool cleaned = false;
    uint64_t freed_bytes = 0;
    std::string error;
};

struct CleanCategoryResult {
    std::string id;
    std::string name;
    std::string description;
    bool review_only = false;
    uint64_t total_bytes = 0;
    uint64_t freed_bytes = 0;
    uint64_t file_count = 0;
    std::vector<CleanItem> items;
};

struct AiItem {
    std::string tool;     // antigravity, claude, hermes, opencode, agent-browser, ollama, huggingface
    std::string label;
    std::string path;
    uint64_t bytes = 0;
    uint64_t files = 0;
    bool safe_to_clean = false; // false => manage_separately (review-only)
    std::string note;
    bool cleaned = false;
    uint64_t freed_bytes = 0;
    std::string error;
};

struct PurgeItem {
    std::string project_root;
    std::string path;
    std::string artifact_name;
    uint64_t bytes = 0;
    uint64_t files = 0;
    int age_days = 0;
    bool recent = false;      // modified within min_age_days
    bool review_only = false; // flagged for manual review rather than auto-selection
    bool protected_skip = false;
    std::string skip_reason;
    bool cleaned = false;
    uint64_t freed_bytes = 0;
    std::string error;
};

struct InstallerItem {
    std::string path;
    std::string name;
    std::string source; // Downloads, Desktop, Homebrew, APT
    uint64_t bytes = 0;
    int age_days = 0;
    bool selected_default = false;
    bool cleaned = false;
    std::string error;
};

struct UninstallCandidate {
    std::string name;
    std::string manager; // apt, brew, flatpak, snap, local-bin
    std::string version;
    uint64_t bytes = 0;
    bool essential_blocked = false;
    std::vector<std::string> leftovers;
    uint64_t leftover_bytes = 0;
};

struct OptimizeTask {
    std::string id;
    std::string name;
    std::string description;
    bool safe = true;
    bool available = true;
    bool ran = false;
    bool ok = true;
    std::string message;
};

struct DoctorCheck {
    std::string id;
    std::string name;
    std::string status; // ok, warn, error
    std::string detail;
    std::string fix_hint;
};

struct TreeNode {
    std::string name;
    std::string path;
    uint64_t bytes = 0;
    uint64_t files = 0;
    int64_t mtime = 0;
    bool is_dir = false;
    int parent = -1;
    std::vector<int> children;
};

struct TreeResult {
    std::string root;
    std::vector<TreeNode> nodes; // nodes[0] is root
    uint64_t total_bytes = 0;
    uint64_t total_files = 0;
    uint64_t total_dirs = 0;
    double elapsed_ms = 0.0;
    bool incomplete = false;
};

struct ProcessInfo {
    int pid = 0;
    std::string name;
    double cpu_pct = 0.0;
    uint64_t rss_bytes = 0;
};

struct FsUsage {
    std::string mount;
    std::string device;
    std::string fstype;
    uint64_t total_bytes = 0;
    uint64_t used_bytes = 0;
    uint64_t avail_bytes = 0;
    double used_pct = 0.0;
    double inode_pct = 0.0;
};

struct TempSensor {
    std::string label;
    double celsius = 0.0;
};

struct StatusSnapshot {
    std::string timestamp;
    std::string hostname;
    std::string os_name;
    std::string kernel;
    double uptime_sec = 0.0;
    double cpu_total_pct = 0.0;
    std::vector<double> cpu_cores_pct;
    double load_1 = 0.0;
    double load_5 = 0.0;
    double load_15 = 0.0;
    uint64_t mem_total = 0;
    uint64_t mem_used = 0;
    uint64_t mem_available = 0;
    uint64_t swap_total = 0;
    uint64_t swap_used = 0;
    double disk_read_mb_s = 0.0;
    double disk_write_mb_s = 0.0;
    double net_rx_kb_s = 0.0;
    double net_tx_kb_s = 0.0;
    std::vector<FsUsage> filesystems;
    std::vector<TempSensor> temps;
    std::vector<ProcessInfo> top_cpu;
    std::vector<ProcessInfo> top_mem;
    int docker_running = -1;
    int docker_total = -1;
    int failed_systemd_system = 0;
    int failed_systemd_user = 0;
    int health_score = 100;
    std::vector<std::string> alerts;
};

struct HistoryEntry {
    std::string timestamp;
    std::string command;
    std::string profile;
    bool dry_run = false;
    bool used_trash = false;
    uint64_t freed_bytes = 0;
    uint64_t items_cleaned = 0;
    uint64_t items_skipped = 0;
    double duration_ms = 0.0;
    std::string summary;
};

struct ScheduleStatus {
    bool unit_installed = false;
    bool timer_enabled = false;
    bool timer_active = false;
    std::string next_run;
    std::string last_run;
    std::string sidecar_path;
    bool sidecar_exists = false;
};

} // namespace mole
