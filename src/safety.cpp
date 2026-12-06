#include "mole/safety.hpp"
#include "mole/config.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <queue>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mole::safety {

namespace {

std::string strip_trailing(std::string p) {
    while (p.size() > 1 && p.back() == '/') {
        p.pop_back();
    }
    return p;
}

std::string join_path(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (a == "/") return "/" + b;
    return a + "/" + b;
}

// Lexically normalize an absolute path (resolves "." and "..", collapses "//").
std::string lexical_normalize(const std::string& abs_path) {
    std::vector<std::string> stack;
    size_t i = 0;
    while (i < abs_path.size()) {
        while (i < abs_path.size() && abs_path[i] == '/') ++i;
        if (i >= abs_path.size()) break;
        size_t j = abs_path.find('/', i);
        std::string comp = (j == std::string::npos) ? abs_path.substr(i) : abs_path.substr(i, j - i);
        if (comp == ".") {
            // ignore
        } else if (comp == "..") {
            if (!stack.empty()) stack.pop_back();
        } else if (!comp.empty()) {
            stack.push_back(std::move(comp));
        }
        if (j == std::string::npos) break;
        i = j + 1;
    }
    if (stack.empty()) return "/";
    std::string out;
    for (const auto& c : stack) {
        out.push_back('/');
        out += c;
    }
    return out;
}

// Resolves existing prefix via realpath() and appends remaining components lexically.
std::string realpath_prefix(const std::string& abs_path) {
    std::string cur = lexical_normalize(abs_path);
    std::vector<std::string> tail;
    char resolved[PATH_MAX];

    while (true) {
        if (::realpath(cur.c_str(), resolved) != nullptr) {
            std::string base(resolved);
            for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
                base = join_path(base, *it);
            }
            return lexical_normalize(base);
        }
        if (cur == "/" || cur.empty()) {
            return lexical_normalize(abs_path);
        }
        size_t slash = cur.find_last_of('/');
        if (slash == std::string::npos) {
            return lexical_normalize(abs_path);
        }
        tail.push_back(cur.substr(slash + 1));
        cur = (slash == 0) ? "/" : cur.substr(0, slash);
    }
}

bool is_same_or_descendant(const std::string& path, const std::string& root) {
    if (path == root) return true;
    if (root == "/") return !path.empty() && path[0] == '/';
    if (path.size() > root.size() &&
        path.compare(0, root.size(), root) == 0 &&
        path[root.size()] == '/') {
        return true;
    }
    return false;
}

bool is_strict_ancestor(const std::string& candidate, const std::string& target) {
    if (candidate == "/") return target != "/";
    if (target.size() > candidate.size() &&
        target.compare(0, candidate.size(), candidate) == 0 &&
        target[candidate.size()] == '/') {
        return true;
    }
    return false;
}

struct ProtectedPolicy {
    std::string home;
    std::vector<std::string> exact_roots;
    std::vector<std::string> subtree_roots;
    std::vector<std::string> combined;
};

ProtectedPolicy build_policy(const std::string& home_raw, const std::string& config_dir) {
    ProtectedPolicy pol;
    pol.home = canonical_safe(home_raw);

    auto add_exact = [&](const std::string& p) {
        std::string cp = canonical_safe(p);
        if (cp.empty()) return;
        pol.exact_roots.push_back(cp);
        std::string sp = strip_trailing(p);
        if (cp != sp && !sp.empty()) pol.exact_roots.push_back(sp);
    };
    auto add_subtree = [&](const std::string& p) {
        std::string cp = canonical_safe(p);
        if (cp.empty()) return;
        pol.subtree_roots.push_back(cp);
        std::string sp = strip_trailing(p);
        if (cp != sp && !sp.empty()) pol.subtree_roots.push_back(sp);
    };

    // Exact system roots (some subpaths may be valid targets, e.g. ~/.cache, /var/cache)
    for (const char* r : {"/", "/media", "/mnt", "/opt", "/run", "/srv", "/var", "/home"}) {
        add_exact(r);
    }

    // Immutable OS roots (exact AND any descendant)
    for (const char* r : {
             "/bin", "/boot", "/dev", "/etc", "/lib", "/lib32", "/lib64", "/libx32",
             "/proc", "/root", "/sbin", "/sys", "/usr"}) {
        add_subtree(r);
    }

    // Exact user roots
    const std::string& H = pol.home;
    for (const std::string& r : {
             H,
             H + "/Desktop",
             H + "/Documents",
             H + "/Downloads",
             H + "/Pictures",
             H + "/Music",
             H + "/Videos",
             H + "/.config",
             H + "/.local",
             H + "/.local/bin",
             H + "/.local/share"}) {
        add_exact(r);
    }

    // Subtree-protected user and AI-agent critical paths (exact OR any descendant)
    const std::vector<std::string> subtrees = {
        H + "/.ssh",
        H + "/.gnupg",
        H + "/.pki",
        H + "/.gemini/config",
        H + "/.gemini/jetski-standalone-oauth-token",
        H + "/.gemini/antigravity/conversations",
        H + "/.gemini/antigravity/brain",
        H + "/.gemini/antigravity/daemon",
        H + "/.gemini/antigravity/antigravity_state.pbtxt",
        H + "/.gemini/antigravity/conversation_summaries.db",
        H + "/.gemini/antigravity/conversation_summaries.db-shm",
        H + "/.gemini/antigravity/conversation_summaries.db-wal",
        H + "/.gemini/antigravity/builtin",
        H + "/.claude.json",
        H + "/.claude/settings.json",
        H + "/.claude/settings.local.json",
        H + "/.hermes/auth.json",
        H + "/.hermes/config.yaml",
        H + "/.hermes/state.db",
        H + "/.hermes/state.db-shm",
        H + "/.hermes/state.db-wal",
        H + "/.hermes/kanban.db",
        H + "/.hermes/kanban.db-shm",
        H + "/.hermes/kanban.db-wal",
        H + "/.hermes/memories",
        H + "/.hermes/skills",
        H + "/.hermes/cron",
        H + "/.hermes/hooks",
        H + "/.hermes/hermes-agent",
        H + "/.hermes/tools",
        H + "/.hermes/installs",
        H + "/.hermes/sessions",
    };

    for (const auto& s : subtrees) {
        add_subtree(s);
    }

    // User-configured hard-protected paths (~/.config/molt/protected.txt + legacy ~/.config/mole/protected.txt)
    auto load_protected_file = [&](const std::string& pfile) {
        std::ifstream ifs(pfile);
        if (!ifs) return;
        std::string line;
        while (std::getline(ifs, line)) {
            std::string t = config::trim(line);
            if (t.empty() || t[0] == '#') continue;
            std::string expanded = config::expand_tilde(t);
            if (!expanded.empty()) {
                add_subtree(expanded);
            }
        }
    };
    if (!config_dir.empty()) {
        load_protected_file(config_dir + "/protected.txt");
    }
    std::string legacy_dir = config::xdg_config_dir() + "/mole";
    if (!legacy_dir.empty() && legacy_dir != config_dir) {
        load_protected_file(legacy_dir + "/protected.txt");
    }

    // Deduplicate lists
    auto dedup = [](std::vector<std::string>& v) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    };
    dedup(pol.exact_roots);
    dedup(pol.subtree_roots);

    pol.combined = pol.exact_roots;
    pol.combined.insert(pol.combined.end(), pol.subtree_roots.begin(), pol.subtree_roots.end());
    dedup(pol.combined);
    return pol;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool ends_with_ci(const std::string& str, const std::string& suffix) {
    if (str.size() < suffix.size()) return false;
    size_t off = str.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(str[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

struct ProtectedFileStamp {
    bool exists = false;
    time_t mtime_sec = 0;
    long mtime_nsec = 0;
    off_t size = 0;
    ino_t ino = 0;

    bool operator==(const ProtectedFileStamp& o) const {
        return exists == o.exists &&
               mtime_sec == o.mtime_sec &&
               mtime_nsec == o.mtime_nsec &&
               size == o.size &&
               ino == o.ino;
    }
};

ProtectedFileStamp stat_protected_file(const std::string& pfile) {
    ProtectedFileStamp s;
    struct stat st {};
    if (::stat(pfile.c_str(), &st) == 0) {
        s.exists = true;
        s.mtime_sec = st.st_mtim.tv_sec;
        s.mtime_nsec = st.st_mtim.tv_nsec;
        s.size = st.st_size;
        s.ino = st.st_ino;
    }
    return s;
}

struct ProtectedCacheKey {
    std::string home;
    std::string config_dir;
    std::string legacy_dir;
    ProtectedFileStamp primary;
    ProtectedFileStamp legacy;

    bool operator==(const ProtectedCacheKey& o) const {
        return home == o.home &&
               config_dir == o.config_dir &&
               legacy_dir == o.legacy_dir &&
               primary == o.primary &&
               legacy == o.legacy;
    }
    bool operator!=(const ProtectedCacheKey& o) const {
        return !(*this == o);
    }
};

ProtectedCacheKey current_policy_key() {
    ProtectedCacheKey k;
    k.home = config::home_dir();
    k.config_dir = config::mole_config_dir();
    k.legacy_dir = config::xdg_config_dir() + "/mole";
    k.primary = stat_protected_file(k.config_dir + "/protected.txt");
    if (k.legacy_dir != k.config_dir) {
        k.legacy = stat_protected_file(k.legacy_dir + "/protected.txt");
    }
    return k;
}

} // namespace

std::string canonical_safe(const std::string& path) {
    std::string p = config::expand_tilde(path);
    if (p.empty()) return {};

    // Make absolute if relative
    if (p[0] != '/') {
        char cwd[PATH_MAX];
        if (::getcwd(cwd, sizeof(cwd)) != nullptr) {
            p = join_path(std::string(cwd), p);
        } else {
            p = "/" + p;
        }
    }

    p = strip_trailing(p);
    if (p == "/") return "/";

    // Find last component
    size_t slash = p.find_last_of('/');
    std::string parent = (slash == 0) ? "/" : p.substr(0, slash);
    std::string base = p.substr(slash + 1);

    if (base.empty() || base == ".") {
        return realpath_prefix(parent);
    }
    if (base == "..") {
        std::string rp = realpath_prefix(parent);
        if (rp == "/") return "/";
        size_t s = rp.find_last_of('/');
        return (s == 0 || s == std::string::npos) ? "/" : rp.substr(0, s);
    }

    // Canonicalize parent directory via realpath() (or realpath_prefix if parent doesn't exist),
    // WITHOUT resolving the final component (base) so symlinks are not followed.
    std::string resolved_parent = realpath_prefix(parent);
    return join_path(resolved_parent, base);
}

const std::vector<std::string>& protected_roots() {
    static const ProtectedPolicy kDefaultPolicy =
        build_policy(config::home_dir(), config::mole_config_dir());
    return kDefaultPolicy.combined;
}

bool is_protected_path(const std::string& path) {
    if (path.empty()) return true;
    std::string canon = canonical_safe(path);
    if (canon.empty() || canon == "/") return true;

    static std::mutex mu;
    static bool initialized = false;
    static ProtectedCacheKey cached_key;
    static ProtectedPolicy cached_policy;

    ProtectedCacheKey cur_key = current_policy_key();
    ProtectedPolicy pol;
    {
        std::lock_guard<std::mutex> lock(mu);
        if (!initialized || cached_key != cur_key) {
            cached_policy = build_policy(cur_key.home, cur_key.config_dir);
            cached_key = cur_key;
            initialized = true;
        }
        pol = cached_policy;
    }

    // 1. Check exact-protected roots (exact match OR strict ancestor of an exact root)
    for (const auto& r : pol.exact_roots) {
        if (canon == r || is_strict_ancestor(canon, r)) {
            return true;
        }
    }

    // 2. Check subtree-protected roots (exact, descendant, OR strict ancestor so deleting parent can't destroy protected subtree)
    for (const auto& r : pol.subtree_roots) {
        if (is_same_or_descendant(canon, r) || is_strict_ancestor(canon, r)) {
            return true;
        }
    }

    return false;
}

bool is_whitelisted(const std::string& path, const std::vector<std::string>& whitelist) {
    if (path.empty() || whitelist.empty()) return false;
    std::string raw_exp = config::expand_tilde(path);
    std::string canon = canonical_safe(path);

    for (const auto& entry : whitelist) {
        std::string w = config::trim(entry);
        if (w.empty() || w[0] == '#') continue;
        std::string ew = config::expand_tilde(w);
        bool has_glob = (ew.find('*') != std::string::npos ||
                         ew.find('?') != std::string::npos ||
                         ew.find('[') != std::string::npos);
        if (has_glob) {
            if (config::glob_match(ew, canon) || config::glob_match(ew, raw_exp)) {
                return true;
            }
        } else {
            std::string cw = canonical_safe(ew);
            if (is_same_or_descendant(canon, cw) || is_same_or_descendant(raw_exp, ew)) {
                return true;
            }
        }
    }
    return false;
}

bool is_safe_tmp_entry(const std::string& path, const struct stat& st, int min_age_hours) {
    std::string canon = canonical_safe(path);
    if (canon.size() <= 5 || canon.compare(0, 5, "/tmp/") != 0) {
        return false;
    }
    // Must be a direct entry inside /tmp
    if (canon.find('/', 5) != std::string::npos) {
        return false;
    }
    std::string name = canon.substr(5);
    if (name.empty()) return false;

    if (is_protected_path(canon)) {
        return false;
    }

    // Must be owned by current effective user
    if (st.st_uid != ::geteuid()) {
        return false;
    }

    // Never touch sockets, FIFOs, or device nodes
    if (S_ISSOCK(st.st_mode) || S_ISFIFO(st.st_mode) ||
        S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) {
        return false;
    }

    // Age check (mtime)
    int64_t now = config::unix_now();
    int64_t age_sec = now - static_cast<int64_t>(st.st_mtime);
    if (age_sec < static_cast<int64_t>(min_age_hours) * 3600LL) {
        return false;
    }

    // Blocked names and prefixes
    if (name == "molt-cleanup.lock" || name == "mole-cleanup.lock") {
        return false;
    }
    if (name[0] == '.') {
        return false;
    }
    static constexpr const char* kBlockedPrefixes[] = {
        "systemd-private-",
        "ssh-",
        "tmux-",
        "molt-",
        "mole-",
    };
    for (const char* pfx : kBlockedPrefixes) {
        if (name.rfind(pfx, 0) == 0) {
            return false;
        }
    }

    // Never touch anything that matches or contains a directory in $PATH
    if (const char* path_env = std::getenv("PATH"); path_env != nullptr) {
        for (const auto& dir : config::split(std::string(path_env), ':')) {
            if (dir.empty()) continue;
            std::string cdir = canonical_safe(dir);
            if (cdir == canon || is_same_or_descendant(cdir, canon)) {
                return false;
            }
            char resolved[PATH_MAX];
            if (::realpath(dir.c_str(), resolved) != nullptr) {
                std::string rdir(resolved);
                if (rdir == canon || is_same_or_descendant(rdir, canon)) {
                    return false;
                }
            }
        }
    }

    return true;
}

bool is_process_running(const std::string& name) {
    if (name.empty()) return false;
    std::string needle = to_lower_ascii(name);
    pid_t self_pid = ::getpid();

    DIR* proc = ::opendir("/proc");
    if (!proc) return false;

    bool found = false;
    struct dirent* ent = nullptr;
    while ((ent = ::readdir(proc)) != nullptr) {
        const char* dname = ent->d_name;
        if (dname[0] < '0' || dname[0] > '9') continue;
        bool all_digits = true;
        for (const char* p = dname; *p; ++p) {
            if (*p < '0' || *p > '9') {
                all_digits = false;
                break;
            }
        }
        if (!all_digits) continue;
        pid_t pid = static_cast<pid_t>(std::atoi(dname));
        if (pid == self_pid) continue;

        std::string base = std::string("/proc/") + dname;

        // Check comm
        {
            std::ifstream ifs(base + "/comm");
            if (ifs) {
                std::string comm;
                std::getline(ifs, comm);
                if (to_lower_ascii(comm).find(needle) != std::string::npos) {
                    found = true;
                    break;
                }
            }
        }

        // Check cmdline
        {
            std::ifstream ifs(base + "/cmdline", std::ios::binary);
            if (ifs) {
                std::string cmd((std::istreambuf_iterator<char>(ifs)),
                                std::istreambuf_iterator<char>());
                for (char& c : cmd) {
                    if (c == '\0') c = ' ';
                }
                if (to_lower_ascii(cmd).find(needle) != std::string::npos) {
                    found = true;
                    break;
                }
            }
        }
    }

    ::closedir(proc);
    return found;
}

bool has_git_or_keys(const std::string& dir_path, int max_depth) {
    if (dir_path.empty() || max_depth < 0) return false;
    std::queue<std::pair<std::string, int>> q;
    q.emplace(dir_path, 0);

    while (!q.empty()) {
        auto [cur, depth] = std::move(q.front());
        q.pop();

        int fd = ::open(cur.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) continue;
        DIR* d = ::fdopendir(fd);
        if (!d) {
            ::close(fd);
            continue;
        }

        struct dirent* ent = nullptr;
        while ((ent = ::readdir(d)) != nullptr) {
            const char* name = ent->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                continue;
            }
            std::string sname(name);
            struct stat st {};
            if (::fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                continue;
            }
            if (S_ISDIR(st.st_mode)) {
                if (sname == ".git") {
                    ::closedir(d);
                    return true;
                }
                if (depth < max_depth) {
                    q.emplace(join_path(cur, sname), depth + 1);
                }
            } else if (S_ISREG(st.st_mode)) {
                if (sname == "id_rsa" || sname == "id_ed25519" ||
                    sname == "id_ecdsa" || sname == "id_dsa" ||
                    ends_with_ci(sname, ".pem") || ends_with_ci(sname, ".key")) {
                    ::closedir(d);
                    return true;
                }
            }
        }
        ::closedir(d);
    }
    return false;
}

LockGuard::LockGuard() {
    int fd = ::open("/tmp/mole-cleanup.lock", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return;
    }
    fd_ = fd;
    if (::ftruncate(fd_, 0) == 0) {
        std::string pid_str = std::to_string(static_cast<long>(::getpid())) + "\n";
        ssize_t written = ::write(fd_, pid_str.data(), pid_str.size());
        (void)written;
    }
}

LockGuard::~LockGuard() {
    if (fd_ >= 0) {
        ::flock(fd_, LOCK_UN);
        ::close(fd_);
        fd_ = -1;
    }
}

} // namespace mole::safety
