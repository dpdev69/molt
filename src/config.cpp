#include "mole/config.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fnmatch.h>
#include <fstream>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sstream>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace mole::config {

namespace {

std::string strip_trailing_slash(std::string p) {
    while (p.size() > 1 && p.back() == '/') {
        p.pop_back();
    }
    return p;
}

bool write_file_atomic(const std::string& path, const std::string& content) {
    auto slash = path.find_last_of('/');
    if (slash != std::string::npos && slash > 0) {
        if (!ensure_dir(path.substr(0, slash))) {
            return false;
        }
    }
    std::string tmp = path + ".tmp." + std::to_string(static_cast<long>(getpid()));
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

std::string read_file_all(const std::string& path, bool& ok) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        ok = false;
        return {};
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    ok = true;
    return oss.str();
}

} // namespace

std::string home_dir() {
    if (const char* h = std::getenv("HOME"); h != nullptr && h[0] != '\0') {
        return strip_trailing_slash(std::string(h));
    }
    struct passwd pwd {};
    struct passwd* result = nullptr;
    char buf[4096];
    if (getpwuid_r(getuid(), &pwd, buf, sizeof(buf), &result) == 0 && result && result->pw_dir) {
        return strip_trailing_slash(std::string(result->pw_dir));
    }
    return "/tmp";
}

std::string xdg_config_dir() {
    if (const char* p = std::getenv("XDG_CONFIG_HOME"); p != nullptr && p[0] != '\0') {
        return strip_trailing_slash(std::string(p));
    }
    return home_dir() + "/.config";
}

std::string xdg_data_dir() {
    if (const char* p = std::getenv("XDG_DATA_HOME"); p != nullptr && p[0] != '\0') {
        return strip_trailing_slash(std::string(p));
    }
    return home_dir() + "/.local/share";
}

std::string mole_config_dir() {
    return xdg_config_dir() + "/molt";
}

std::string mole_data_dir() {
    return xdg_data_dir() + "/molt";
}

std::string expand_tilde(const std::string& p) {
    if (p == "~") {
        return home_dir();
    }
    if (p.size() >= 2 && p[0] == '~' && p[1] == '/') {
        return home_dir() + p.substr(1);
    }
    return p;
}

bool ensure_dir(const std::string& dir) {
    if (dir.empty()) return false;
    std::string target = strip_trailing_slash(expand_tilde(dir));
    if (target.empty()) return false;

    struct stat st {};
    if (::stat(target.c_str(), &st) == 0) {
        return S_ISDIR(st.st_mode);
    }

    size_t pos = (target[0] == '/') ? 1 : 0;
    while (pos <= target.size()) {
        size_t next = target.find('/', pos);
        std::string sub = (next == std::string::npos) ? target : target.substr(0, next);
        if (!sub.empty()) {
            if (::mkdir(sub.c_str(), 0755) != 0) {
                if (errno != EEXIST) {
                    return false;
                }
                if (::stat(sub.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
                    return false;
                }
            }
        }
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    return true;
}

MoleConfig load_config() {
    MoleConfig cfg;
    bool ok = false;
    std::string content = read_file_all(mole_config_dir() + "/config.json", ok);
    if (!ok || content.empty()) {
        content = read_file_all(xdg_config_dir() + "/mole/config.json", ok);
    }
    if (!ok || content.empty()) {
        return cfg;
    }
    JsonValue root;
    std::string err;
    if (!JsonValue::parse(content, root, err) || !root.is_object()) {
        return cfg;
    }
    if (root.has("trash_by_default")) {
        cfg.trash_by_default = root.get("trash_by_default").as_bool(cfg.trash_by_default);
    }
    if (root.has("journal_vacuum_mb")) {
        cfg.journal_vacuum_mb = static_cast<int>(root.get("journal_vacuum_mb").as_int(cfg.journal_vacuum_mb));
    }
    if (root.has("journal_vacuum_days")) {
        cfg.journal_vacuum_days = static_cast<int>(root.get("journal_vacuum_days").as_int(cfg.journal_vacuum_days));
    }
    if (root.has("trash_max_age_days")) {
        cfg.trash_max_age_days = static_cast<int>(root.get("trash_max_age_days").as_int(cfg.trash_max_age_days));
    }
    if (root.has("purge_min_age_days")) {
        cfg.purge_min_age_days = static_cast<int>(root.get("purge_min_age_days").as_int(cfg.purge_min_age_days));
    }
    if (root.has("installer_min_age_days")) {
        cfg.installer_min_age_days = static_cast<int>(root.get("installer_min_age_days").as_int(cfg.installer_min_age_days));
    }
    if (root.has("weekly_categories") && root.get("weekly_categories").is_array()) {
        cfg.weekly_categories.clear();
        for (const auto& elem : root.get("weekly_categories").as_array()) {
            if (elem.is_string()) {
                cfg.weekly_categories.push_back(elem.as_string());
            }
        }
    }
    return cfg;
}

bool save_config(const MoleConfig& cfg) {
    JsonValue root = JsonValue::object();
    root.set("trash_by_default", cfg.trash_by_default);
    root.set("journal_vacuum_mb", cfg.journal_vacuum_mb);
    root.set("journal_vacuum_days", cfg.journal_vacuum_days);
    root.set("trash_max_age_days", cfg.trash_max_age_days);
    root.set("purge_min_age_days", cfg.purge_min_age_days);
    root.set("installer_min_age_days", cfg.installer_min_age_days);
    JsonValue cats = JsonValue::array();
    for (const auto& c : cfg.weekly_categories) {
        cats.push(JsonValue(c));
    }
    root.set("weekly_categories", std::move(cats));
    return write_file_atomic(mole_config_dir() + "/config.json", root.serialize(true) + "\n");
}

std::vector<std::string> load_whitelist() {
    std::vector<std::string> items;
    std::ifstream ifs(mole_config_dir() + "/whitelist.txt");
    if (!ifs) {
        ifs.open(xdg_config_dir() + "/mole/whitelist.txt");
    }
    if (!ifs) return items;
    std::string line;
    while (std::getline(ifs, line)) {
        std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        items.push_back(t);
    }
    return items;
}

bool save_whitelist(const std::vector<std::string>& items) {
    std::ostringstream oss;
    oss << "# Molt whitelist (one path or glob pattern per line)\n";
    for (const auto& item : items) {
        std::string t = trim(item);
        if (!t.empty()) {
            oss << t << "\n";
        }
    }
    return write_file_atomic(mole_config_dir() + "/whitelist.txt", oss.str());
}

bool add_whitelist(const std::string& path) {
    std::string entry = trim(path);
    if (entry.empty()) return false;
    std::string expanded = expand_tilde(entry);
    auto items = load_whitelist();
    for (const auto& existing : items) {
        if (existing == entry || expand_tilde(existing) == expanded) {
            return true;
        }
    }
    items.push_back(expanded);
    return save_whitelist(items);
}

bool remove_whitelist(const std::string& path) {
    std::string entry = trim(path);
    if (entry.empty()) return false;
    std::string expanded = expand_tilde(entry);
    auto items = load_whitelist();
    auto old_size = items.size();
    items.erase(
        std::remove_if(items.begin(), items.end(), [&](const std::string& s) {
            return s == entry || expand_tilde(s) == expanded;
        }),
        items.end());
    if (items.size() == old_size) {
        return false;
    }
    return save_whitelist(items);
}

std::vector<std::string> default_purge_paths() {
    return {
        expand_tilde("~/Projects"),
        expand_tilde("~/projects"),
        expand_tilde("~/src"),
        expand_tilde("~/dev"),
        expand_tilde("~/code"),
        expand_tilde("~/GitHub"),
        expand_tilde("~/workspace"),
    };
}

std::vector<std::string> load_purge_paths() {
    std::ifstream ifs(mole_config_dir() + "/purge_paths.txt");
    if (!ifs) {
        ifs.open(xdg_config_dir() + "/mole/purge_paths.txt");
    }
    if (!ifs) {
        return default_purge_paths();
    }
    std::vector<std::string> paths;
    std::string line;
    while (std::getline(ifs, line)) {
        std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        paths.push_back(expand_tilde(t));
    }
    if (paths.empty()) {
        return default_purge_paths();
    }
    return paths;
}

bool save_purge_paths(const std::vector<std::string>& paths) {
    std::ostringstream oss;
    oss << "# Molt purge project search roots (one directory per line)\n";
    for (const auto& p : paths) {
        std::string t = trim(p);
        if (!t.empty()) {
            oss << t << "\n";
        }
    }
    return write_file_atomic(mole_config_dir() + "/purge_paths.txt", oss.str());
}

std::string human_bytes(uint64_t bytes) {
    static constexpr const char* kUnits[] = {"B", "KB", "MB", "GB", "TB", "PB"};
    if (bytes < 1024ULL) {
        return std::to_string(bytes) + " B";
    }
    double val = static_cast<double>(bytes);
    int unit = 0;
    while (val >= 1024.0 && unit < 5) {
        val /= 1024.0;
        ++unit;
    }
    char buf[64];
    if (val >= 100.0) {
        std::snprintf(buf, sizeof(buf), "%.0f %s", val, kUnits[unit]);
    } else if (val >= 10.0) {
        std::snprintf(buf, sizeof(buf), "%.1f %s", val, kUnits[unit]);
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f %s", val, kUnits[unit]);
    }
    return std::string(buf);
}

std::string iso8601_now() {
    std::time_t now = std::time(nullptr);
    struct tm utc {};
    gmtime_r(&now, &utc);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(buf);
}

int64_t unix_now() {
    return static_cast<int64_t>(std::time(nullptr));
}

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

std::vector<std::string> split(const std::string& s, char delim) {
    std::vector<std::string> parts;
    if (s.empty()) return parts;
    size_t start = 0;
    while (start <= s.size()) {
        size_t pos = s.find(delim, start);
        if (pos == std::string::npos) {
            parts.push_back(s.substr(start));
            break;
        }
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

bool glob_match(const std::string& pattern, const std::string& text) {
    return ::fnmatch(pattern.c_str(), text.c_str(), 0) == 0;
}

bool binary_exists(const std::string& name) {
    if (name.empty()) return false;
    auto is_exec_file = [](const std::string& p) {
        struct stat st {};
        if (::stat(p.c_str(), &st) != 0) return false;
        if (!S_ISREG(st.st_mode)) return false;
        return ::access(p.c_str(), X_OK) == 0;
    };
    if (name.find('/') != std::string::npos) {
        return is_exec_file(name);
    }
    const char* path_env = std::getenv("PATH");
    if (!path_env) return false;
    for (const auto& dir : split(std::string(path_env), ':')) {
        if (dir.empty()) continue;
        std::string full = dir;
        if (full.back() != '/') full.push_back('/');
        full += name;
        if (is_exec_file(full)) return true;
    }
    return false;
}

CmdOutput run_cmd_capture(const std::vector<std::string>& argv, int timeout_ms) {
    CmdOutput out;
    if (argv.empty() || argv[0].empty()) {
        out.stderr_str = "empty command";
        return out;
    }

    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe2(out_pipe, O_CLOEXEC) != 0) {
        out.stderr_str = std::strerror(errno);
        return out;
    }
    if (::pipe2(err_pipe, O_CLOEXEC) != 0) {
        out.stderr_str = std::strerror(errno);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        return out;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        out.stderr_str = std::strerror(errno);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        return out;
    }

    if (pid == 0) {
        // Child process
        int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);

        std::vector<char*> cargv;
        cargv.reserve(argv.size() + 1);
        for (const auto& arg : argv) {
            cargv.push_back(const_cast<char*>(arg.c_str()));
        }
        cargv.push_back(nullptr);

        ::execvp(cargv[0], cargv.data());
        _exit(127);
    }

    // Parent process
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);

    auto set_nonblock = [](int fd) {
        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
    };
    set_nonblock(out_pipe[0]);
    set_nonblock(err_pipe[0]);

    constexpr size_t kMaxCapture = 16ULL * 1024ULL * 1024ULL;
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 15000);

    bool out_open = true;
    bool err_open = true;
    char buf[8192];

    while (out_open || err_open) {
        auto now = std::chrono::steady_clock::now();
        int remaining_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        if (remaining_ms <= 0) {
            out.timed_out = true;
            break;
        }

        struct pollfd fds[2];
        int nfds = 0;
        int out_idx = -1;
        int err_idx = -1;
        if (out_open) {
            out_idx = nfds;
            fds[nfds].fd = out_pipe[0];
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            ++nfds;
        }
        if (err_open) {
            err_idx = nfds;
            fds[nfds].fd = err_pipe[0];
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            ++nfds;
        }

        int rc = ::poll(fds, static_cast<nfds_t>(nfds), remaining_ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) {
            out.timed_out = true;
            break;
        }

        auto drain = [&](int fd, std::string& dst, bool& is_open) {
            while (true) {
                ssize_t n = ::read(fd, buf, sizeof(buf));
                if (n > 0) {
                    if (dst.size() < kMaxCapture) {
                        size_t take = std::min(static_cast<size_t>(n), kMaxCapture - dst.size());
                        dst.append(buf, take);
                    }
                } else if (n == 0) {
                    is_open = false;
                    break;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    if (errno == EINTR) continue;
                    is_open = false;
                    break;
                }
            }
        };

        if (out_idx >= 0 && (fds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            drain(out_pipe[0], out.stdout_str, out_open);
        }
        if (err_idx >= 0 && (fds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            drain(err_pipe[0], out.stderr_str, err_open);
        }
    }

    ::close(out_pipe[0]);
    ::close(err_pipe[0]);

    int status = 0;
    if (out.timed_out) {
        ::kill(pid, SIGTERM);
        bool reaped = false;
        for (int i = 0; i < 20; ++i) {
            pid_t w = ::waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                reaped = true;
                break;
            }
            usleep(10000);
        }
        if (!reaped) {
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        }
        out.exit_code = -1;
    } else {
        while (true) {
            pid_t w = ::waitpid(pid, &status, 0);
            if (w == pid) break;
            if (w < 0 && errno == EINTR) continue;
            break;
        }
        if (WIFEXITED(status)) {
            out.exit_code = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            out.exit_code = 128 + WTERMSIG(status);
        } else {
            out.exit_code = -1;
        }
    }

    return out;
}

} // namespace mole::config
