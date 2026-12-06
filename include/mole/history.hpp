#pragma once

#include "mole/json.hpp"
#include "mole/types.hpp"
#include <string>
#include <vector>

namespace mole::history {

bool append_history(const HistoryEntry& entry);
std::vector<HistoryEntry> read_history(int limit = 50);
JsonValue history_to_json(const std::vector<HistoryEntry>& entries);

bool write_weekly_report(const std::string& json_str);
std::string read_weekly_report();

bool save_analyze_snapshot(const std::string& root_path, const JsonValue& snapshot);
bool load_analyze_snapshot(const std::string& root_path, JsonValue& out_snapshot);

} // namespace mole::history
