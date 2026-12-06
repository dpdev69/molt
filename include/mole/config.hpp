#pragma once

#include "mole/json.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace mole {

struct MoleConfig {
    bool trash_by_default = false;
    int journal_vacuum_mb = 100;
    int journal_vacuum_days = 14;
    int trash_max_age_days = 14;
    int purge_min_age_days = 7;
    int installer_min_age_days = 14;
    std::vector<std::string> weekly_categories;
};

struct CmdOutput {
    int exit_code = -1;
    std::string stdout_str;
    std::string stderr_str;
    bool timed_out = false;
};

namespace config {

std::string home_dir();
std::string xdg_config_dir();
std::string xdg_data_dir();
std::string mole_config_dir();
std::string mole_data_dir();
std::string expand_tilde(const std::string& p);

bool ensure_dir(const std::string& dir);

MoleConfig load_config();
bool save_config(const MoleConfig& cfg);

std::vector<std::string> load_whitelist();
bool save_whitelist(const std::vector<std::string>& items);
bool add_whitelist(const std::string& path);
bool remove_whitelist(const std::string& path);

std::vector<std::string> load_purge_paths();
bool save_purge_paths(const std::vector<std::string>& paths);
std::vector<std::string> default_purge_paths();

std::string human_bytes(uint64_t bytes);
std::string iso8601_now();
int64_t unix_now();
std::string trim(const std::string& s);
std::vector<std::string> split(const std::string& s, char delim);
bool glob_match(const std::string& pattern, const std::string& text);

// Safe subprocess execution (fork + execvp + poll timeout, no shell)
CmdOutput run_cmd_capture(const std::vector<std::string>& argv, int timeout_ms = 15000);
bool binary_exists(const std::string& name);

} // namespace config
} // namespace mole
