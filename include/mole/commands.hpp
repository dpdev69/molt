#pragma once

#include "mole/json.hpp"
#include "mole/types.hpp"
#include <string>
#include <vector>

namespace mole::commands {

// CLI entrypoints (return process exit code)
int cmd_clean(const CliOptions& opts);
int cmd_ai(const CliOptions& opts);
int cmd_analyze(const CliOptions& opts);
int cmd_purge(const CliOptions& opts);
int cmd_installer(const CliOptions& opts);
int cmd_uninstall(const CliOptions& opts);
int cmd_optimize(const CliOptions& opts);
int cmd_status(const CliOptions& opts);
int cmd_history(const CliOptions& opts);
int cmd_doctor(const CliOptions& opts);
int cmd_whitelist(const CliOptions& opts);
int cmd_config(const CliOptions& opts);
int cmd_schedule(const CliOptions& opts);
int cmd_completion(const CliOptions& opts);
int cmd_ui(const CliOptions& opts);
int run_main_menu();

// In-process JSON API helpers (used by both CLI --json and embedded `mo ui` HTTP server)
JsonValue api_clean_scan(const std::string& profile,
                         const std::vector<std::string>& categories,
                         const std::vector<std::string>& excludes);
JsonValue api_clean_run(const std::string& profile,
                        const std::vector<std::string>& categories,
                        const std::vector<std::string>& excludes,
                        bool use_trash,
                        bool dry_run);

JsonValue api_ai_scan(const std::vector<std::string>& includes);
JsonValue api_ai_run(const std::vector<std::string>& includes, bool use_trash, bool dry_run);

JsonValue api_analyze(const std::string& path, int max_depth, int top_n, bool with_diff);
JsonValue api_purge_scan(const std::vector<std::string>& paths, int min_age_days);
JsonValue api_purge_run(const std::vector<std::string>& selected_paths, bool use_trash, bool dry_run);
JsonValue api_installer_scan(int min_age_days);
JsonValue api_installer_run(const std::vector<std::string>& selected_paths, bool use_trash, bool dry_run);
JsonValue api_optimize_scan(bool safe_only);
JsonValue api_optimize_run(bool safe_only, bool dry_run);
JsonValue api_status_snapshot();
JsonValue api_doctor_report();
JsonValue api_schedule_status();

} // namespace mole::commands
