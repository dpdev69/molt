#include "mole/history.hpp"
#include "mole/config.hpp"
#include "mole/safety.hpp"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <unistd.h>

namespace mole::history {

namespace {

JsonValue entry_to_json(const HistoryEntry& e) {
    JsonValue obj = JsonValue::object();
    obj.set("timestamp", e.timestamp);
    obj.set("command", e.command);
    obj.set("profile", e.profile);
    obj.set("dry_run", e.dry_run);
    obj.set("used_trash", e.used_trash);
    obj.set("freed_bytes", e.freed_bytes);
    obj.set("items_cleaned", e.items_cleaned);
    obj.set("items_skipped", e.items_skipped);
    obj.set("duration_ms", e.duration_ms);
    obj.set("summary", e.summary);
    return obj;
}

bool json_to_entry(const JsonValue& obj, HistoryEntry& out) {
    if (!obj.is_object()) return false;
    out.timestamp = obj.get("timestamp").as_string_or("");
    out.command = obj.get("command").as_string_or("");
    out.profile = obj.get("profile").as_string_or("");
    out.dry_run = obj.get("dry_run").as_bool(false);
    out.used_trash = obj.get("used_trash").as_bool(false);
    out.freed_bytes = static_cast<uint64_t>(std::max<int64_t>(0, obj.get("freed_bytes").as_int(0)));
    out.items_cleaned = static_cast<uint64_t>(std::max<int64_t>(0, obj.get("items_cleaned").as_int(0)));
    out.items_skipped = static_cast<uint64_t>(std::max<int64_t>(0, obj.get("items_skipped").as_int(0)));
    out.duration_ms = obj.get("duration_ms").as_double(0.0);
    out.summary = obj.get("summary").as_string_or("");
    return true;
}

std::string fnv1a_hex(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return std::string(buf);
}

bool write_atomic(const std::string& dir, const std::string& path, const std::string& content) {
    if (!config::ensure_dir(dir)) return false;
    std::string tmp = path + ".tmp." + std::to_string(static_cast<long>(::getpid()));
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!ofs.good()) {
            std::remove(tmp.c_str());
            return false;
        }
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}

std::string snapshot_path_for(const std::string& root_path) {
    std::string canon = safety::canonical_safe(root_path);
    if (canon.empty()) canon = root_path;
    return config::mole_data_dir() + "/snapshots/" + fnv1a_hex(canon) + ".json";
}

} // namespace

bool append_history(const HistoryEntry& entry) {
    std::string dir = config::mole_data_dir();
    if (!config::ensure_dir(dir)) return false;
    std::ofstream ofs(dir + "/history.jsonl", std::ios::binary | std::ios::app);
    if (!ofs) return false;
    ofs << entry_to_json(entry).serialize(false) << "\n";
    return ofs.good();
}

std::vector<HistoryEntry> read_history(int limit) {
    std::vector<HistoryEntry> all;
    std::ifstream ifs(config::mole_data_dir() + "/history.jsonl", std::ios::binary);
    if (!ifs) return all;

    std::string line;
    while (std::getline(ifs, line)) {
        std::string trimmed = config::trim(line);
        if (trimmed.empty()) continue;
        JsonValue val;
        std::string err;
        if (!JsonValue::parse(trimmed, val, err)) continue;
        HistoryEntry entry;
        if (json_to_entry(val, entry)) {
            all.push_back(std::move(entry));
        }
    }

    if (limit > 0 && all.size() > static_cast<size_t>(limit)) {
        return std::vector<HistoryEntry>(
            all.end() - static_cast<std::ptrdiff_t>(limit), all.end());
    }
    return all;
}

JsonValue history_to_json(const std::vector<HistoryEntry>& entries) {
    JsonValue arr = JsonValue::array();
    for (const auto& e : entries) {
        arr.push(entry_to_json(e));
    }
    return arr;
}

bool write_weekly_report(const std::string& json_str) {
    std::string dir = config::mole_data_dir() + "/reports";
    return write_atomic(dir, dir + "/latest-weekly.json", json_str);
}

std::string read_weekly_report() {
    std::ifstream ifs(config::mole_data_dir() + "/reports/latest-weekly.json", std::ios::binary);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

bool save_analyze_snapshot(const std::string& root_path, const JsonValue& snapshot) {
    std::string dir = config::mole_data_dir() + "/snapshots";
    return write_atomic(dir, snapshot_path_for(root_path), snapshot.serialize(false) + "\n");
}

bool load_analyze_snapshot(const std::string& root_path, JsonValue& out_snapshot) {
    std::ifstream ifs(snapshot_path_for(root_path), std::ios::binary);
    if (!ifs) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string err;
    return JsonValue::parse(oss.str(), out_snapshot, err);
}

} // namespace mole::history
