#pragma once

#include <string>
#include <sys/stat.h>
#include <vector>

namespace mole::safety {

// Canonicalizes parent directory without following final symlink component.
std::string canonical_safe(const std::string& path);

// Returns list of immutable protected paths (exact or subtree).
const std::vector<std::string>& protected_roots();

// Returns true if path MUST NEVER be deleted or trashed under any circumstance.
bool is_protected_path(const std::string& path);

// Returns true if path matches any entry in user whitelist.
bool is_whitelisted(const std::string& path, const std::vector<std::string>& whitelist);

// Returns true ONLY if /tmp/<entry> is safe to clean (user-owned, >24h old, not socket/lock/protected/PATH).
bool is_safe_tmp_entry(const std::string& path, const struct stat& st, int min_age_hours = 24);

// Checks /proc/[pid]/comm and cmdline for a running process matching name (case-insensitive substring).
bool is_process_running(const std::string& name);

// Returns true if directory contains a nested .git directory or sensitive keypair files (.pem, .key, id_rsa, id_ed25519).
bool has_git_or_keys(const std::string& dir_path, int max_depth = 3);

// Advisory flock on /tmp/mole-cleanup.lock to prevent overlapping cleanup runs.
class LockGuard {
public:
    LockGuard();
    ~LockGuard();
    LockGuard(const LockGuard&) = delete;
    LockGuard& operator=(const LockGuard&) = delete;
    bool acquired() const { return fd_ >= 0; }

private:
    int fd_ = -1;
};

} // namespace mole::safety
