#include "mole/fs_fast.hpp"
#include "mole/config.hpp"
#include "mole/safety.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>

namespace mole::fs_fast {

namespace {

struct linux_dirent64 {
    uint64_t       d_ino;
    int64_t        d_off;
    unsigned short d_reclen;
    unsigned char  d_type;
    char           d_name[1];
};

constexpr size_t kGetdentsBufSize = 65536;
constexpr size_t kHardlinkShards = 64;

struct DevIno {
    uint64_t dev;
    uint64_t ino;
    bool operator==(const DevIno& o) const noexcept {
        return dev == o.dev && ino == o.ino;
    }
};

struct DevInoHash {
    size_t operator()(const DevIno& k) const noexcept {
        uint64_t h = k.ino ^ (k.dev * 0x9e3779b97f4a7c15ULL);
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33;
        h *= 0xc4ceb9fe1a85ec53ULL;
        h ^= h >> 33;
        return static_cast<size_t>(h);
    }
};

class HardlinkTable {
public:
    // Returns true if this (dev, ino) was seen for the FIRST time.
    bool mark_if_new(dev_t dev, ino_t ino) {
        DevIno key{static_cast<uint64_t>(dev), static_cast<uint64_t>(ino)};
        size_t h = DevInoHash{}(key);
        Shard& shard = shards_[h & (kHardlinkShards - 1)];
        std::lock_guard<std::mutex> lock(shard.mu);
        return shard.seen.insert(key).second;
    }

private:
    struct Shard {
        std::mutex mu;
        std::unordered_set<DevIno, DevInoHash> seen;
    };
    Shard shards_[kHardlinkShards];
};

int resolve_thread_count(int requested) {
    if (requested > 0) {
        return std::clamp(requested, 1, 32);
    }
    unsigned hc = std::thread::hardware_concurrency();
    if (hc == 0) hc = 4;
    return std::clamp(static_cast<int>(hc), 4, 16);
}

bool is_virtual_fs_path(const std::string& p) {
    return p == "/proc" || p == "/sys" || p == "/dev" || p == "/run";
}

std::string strip_trailing_slash(std::string p) {
    while (p.size() > 1 && p.back() == '/') {
        p.pop_back();
    }
    return p;
}

std::string join_child(const std::string& parent, const char* name) {
    if (parent == "/") {
        return std::string("/") + name;
    }
    std::string out;
    out.reserve(parent.size() + 1 + std::strlen(name));
    out += parent;
    out.push_back('/');
    out += name;
    return out;
}

std::string path_basename(const std::string& p) {
    if (p == "/") return "/";
    size_t pos = p.find_last_of('/');
    if (pos == std::string::npos) return p;
    return p.substr(pos + 1);
}

uint64_t stat_alloc_bytes(const struct stat& st) {
    return st.st_blocks > 0 ? static_cast<uint64_t>(st.st_blocks) * 512ULL : 0ULL;
}

uint64_t stat_logical_bytes(const struct stat& st) {
    return st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0ULL;
}

std::string rfc3986_encode_path(const std::string& p) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(p.size() + 16);
    for (unsigned char c : p) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' ||
            c == '_' || c == '~' || c == '/') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

bool copy_file_raw(const std::string& src, const std::string& dst, mode_t mode, std::string& err) {
    int in_fd = ::open(src.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in_fd < 0) {
        err = std::strerror(errno);
        return false;
    }
    int out_fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode & 0777);
    if (out_fd < 0) {
        err = std::strerror(errno);
        ::close(in_fd);
        return false;
    }
    char buf[65536];
    bool ok = true;
    while (true) {
        ssize_t n = ::read(in_fd, buf, sizeof(buf));
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            err = std::strerror(errno);
            ok = false;
            break;
        }
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = ::write(out_fd, buf + off, static_cast<size_t>(n - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                err = std::strerror(errno);
                ok = false;
                break;
            }
            off += w;
        }
        if (!ok) break;
    }
    ::close(in_fd);
    if (::close(out_fd) != 0 && ok) {
        err = std::strerror(errno);
        ok = false;
    }
    return ok;
}

bool copy_tree_recursive(const std::string& src, const std::string& dst, std::string& err) {
    struct stat st {};
    if (::lstat(src.c_str(), &st) != 0) {
        err = std::strerror(errno);
        return false;
    }
    if (S_ISLNK(st.st_mode)) {
        std::vector<char> linkbuf(static_cast<size_t>(st.st_size > 0 ? st.st_size + 1 : 4096));
        ssize_t len = ::readlink(src.c_str(), linkbuf.data(), linkbuf.size() - 1);
        if (len < 0) {
            err = std::strerror(errno);
            return false;
        }
        linkbuf[static_cast<size_t>(len)] = '\0';
        if (::symlink(linkbuf.data(), dst.c_str()) != 0) {
            err = std::strerror(errno);
            return false;
        }
        return true;
    }
    if (S_ISREG(st.st_mode)) {
        return copy_file_raw(src, dst, st.st_mode, err);
    }
    if (S_ISDIR(st.st_mode)) {
        if (::mkdir(dst.c_str(), (st.st_mode & 0777) | 0700) != 0) {
            err = std::strerror(errno);
            return false;
        }
        int dfd = ::open(src.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dfd < 0) {
            err = std::strerror(errno);
            return false;
        }
        std::vector<char> buf(kGetdentsBufSize);
        bool ok = true;
        while (ok) {
            long nread = ::syscall(SYS_getdents64, dfd, buf.data(), buf.size());
            if (nread <= 0) {
                if (nread < 0) {
                    err = std::strerror(errno);
                    ok = false;
                }
                break;
            }
            for (long pos = 0; pos < nread;) {
                auto* d = reinterpret_cast<const linux_dirent64*>(buf.data() + pos);
                pos += d->d_reclen;
                const char* name = d->d_name;
                if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                    continue;
                }
                if (!copy_tree_recursive(join_child(src, name), join_child(dst, name), err)) {
                    ok = false;
                    break;
                }
            }
        }
        ::close(dfd);
        if (ok) {
            ::chmod(dst.c_str(), st.st_mode & 0777);
        }
        return ok;
    }
    err = "unsupported file type for cross-device trash move";
    return false;
}

// Recursively unlinks children of a directory bottom-up, never following symlinks.
bool unlink_dir_contents_recursive(const std::string& dir_path,
                                   uint64_t& bytes_freed,
                                   uint64_t& files_removed,
                                   std::string& err) {
    if (safety::is_protected_path(dir_path)) {
        err = "Refusing to remove protected path: " + dir_path;
        return false;
    }

    int fd = ::open(dir_path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == EACCES || errno == EPERM) {
            ::chmod(dir_path.c_str(), 0700);
            fd = ::open(dir_path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        if (fd < 0) {
            err = std::strerror(errno);
            return false;
        }
    }

    std::vector<char> buf(kGetdentsBufSize);
    std::vector<std::string> subdirs;
    bool ok = true;

    while (ok) {
        long nread = ::syscall(SYS_getdents64, fd, buf.data(), buf.size());
        if (nread == 0) break;
        if (nread < 0) {
            if (errno == EINTR) continue;
            err = std::strerror(errno);
            ok = false;
            break;
        }
        for (long pos = 0; pos < nread;) {
            auto* d = reinterpret_cast<const linux_dirent64*>(buf.data() + pos);
            pos += d->d_reclen;
            const char* name = d->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                continue;
            }
            std::string child = join_child(dir_path, name);
            if (safety::is_protected_path(child)) {
                err = "Refusing to remove protected path: " + child;
                ok = false;
                break;
            }
            struct stat st {};
            if (::fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                if (errno == ENOENT) continue;
                err = std::strerror(errno);
                ok = false;
                break;
            }
            if (S_ISDIR(st.st_mode)) {
                subdirs.emplace_back(name);
            } else {
                if (::unlinkat(fd, name, 0) != 0) {
                    if (errno == EACCES || errno == EPERM) {
                        ::fchmod(fd, 0700);
                        if (::unlinkat(fd, name, 0) != 0 && errno != ENOENT) {
                            err = std::strerror(errno);
                            ok = false;
                            break;
                        }
                    } else if (errno != ENOENT) {
                        err = std::strerror(errno);
                        ok = false;
                        break;
                    }
                }
                bytes_freed += stat_alloc_bytes(st);
                ++files_removed;
            }
        }
    }

    if (ok) {
        for (const auto& sub : subdirs) {
            std::string child = join_child(dir_path, sub.c_str());
            if (!unlink_dir_contents_recursive(child, bytes_freed, files_removed, err)) {
                ok = false;
                break;
            }
            if (::unlinkat(fd, sub.c_str(), AT_REMOVEDIR) != 0) {
                if (errno == EACCES || errno == EPERM) {
                    ::fchmod(fd, 0700);
                    if (::unlinkat(fd, sub.c_str(), AT_REMOVEDIR) != 0 && errno != ENOENT) {
                        err = std::strerror(errno);
                        ok = false;
                        break;
                    }
                } else if (errno != ENOENT) {
                    err = std::strerror(errno);
                    ok = false;
                    break;
                }
            }
        }
    }

    ::close(fd);
    return ok;
}

} // namespace

SizeResult scan_size(const std::string& path, const ScanOptions& opts) {
    SizeResult res;
    if (path.empty()) {
        res.incomplete = true;
        return res;
    }

    std::string root = strip_trailing_slash(path);
    struct stat root_st {};
    if (::lstat(root.c_str(), &root_st) != 0) {
        res.incomplete = true;
        return res;
    }

    if (!S_ISDIR(root_st.st_mode)) {
        res.allocated_bytes = stat_alloc_bytes(root_st);
        res.logical_bytes = stat_logical_bytes(root_st);
        res.file_count = 1;
        res.newest_mtime = static_cast<int64_t>(root_st.st_mtime);
        return res;
    }

    if (opts.skip_virtual_fs && is_virtual_fs_path(root)) {
        return res;
    }

    dev_t root_dev = root_st.st_dev;
    HardlinkTable hardlinks;

    res.dir_count = 1;
    res.allocated_bytes = stat_alloc_bytes(root_st);
    res.newest_mtime = static_cast<int64_t>(root_st.st_mtime);

    // Scan root directory first on calling thread so small leaf directories avoid thread spawn overhead.
    std::vector<std::string> initial_subdirs;
    {
        int fd = ::openat(AT_FDCWD, root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            res.incomplete = true;
            return res;
        }
        std::vector<char> buf(kGetdentsBufSize);
        while (true) {
            long nread = ::syscall(SYS_getdents64, fd, buf.data(), buf.size());
            if (nread == 0) break;
            if (nread < 0) {
                if (errno == EINTR) continue;
                res.incomplete = true;
                break;
            }
            for (long pos = 0; pos < nread;) {
                auto* d = reinterpret_cast<const linux_dirent64*>(buf.data() + pos);
                pos += d->d_reclen;
                const char* name = d->d_name;
                if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                    continue;
                }
                struct stat st {};
                if (::fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                    res.incomplete = true;
                    continue;
                }
                if (static_cast<int64_t>(st.st_mtime) > res.newest_mtime) {
                    res.newest_mtime = static_cast<int64_t>(st.st_mtime);
                }
                if (S_ISDIR(st.st_mode)) {
                    if (opts.stay_on_dev && st.st_dev != root_dev) continue;
                    std::string child = join_child(root, name);
                    if (opts.skip_virtual_fs && is_virtual_fs_path(child)) continue;
                    res.dir_count += 1;
                    res.allocated_bytes += stat_alloc_bytes(st);
                    initial_subdirs.push_back(std::move(child));
                } else {
                    if (st.st_nlink > 1 && !hardlinks.mark_if_new(st.st_dev, st.st_ino)) {
                        continue;
                    }
                    res.allocated_bytes += stat_alloc_bytes(st);
                    res.logical_bytes += stat_logical_bytes(st);
                    res.file_count += 1;
                }
            }
        }
        ::close(fd);
    }

    if (initial_subdirs.empty()) {
        return res;
    }

    int num_threads = resolve_thread_count(opts.num_threads);
    std::mutex q_mu;
    std::condition_variable q_cv;
    std::deque<std::string> queue(initial_subdirs.begin(), initial_subdirs.end());
    int active = 0;
    bool done = false;

    std::vector<SizeResult> locals(static_cast<size_t>(num_threads));
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(num_threads));

    for (int t = 0; t < num_threads; ++t) {
        workers.emplace_back([&, t]() {
            SizeResult& loc = locals[static_cast<size_t>(t)];
            std::vector<char> buf(kGetdentsBufSize);
            std::vector<std::string> local_dirs;

            while (true) {
                std::string cur;
                {
                    std::unique_lock<std::mutex> lock(q_mu);
                    q_cv.wait(lock, [&]() { return !queue.empty() || done; });
                    if (done && queue.empty()) return;
                    cur = std::move(queue.front());
                    queue.pop_front();
                    ++active;
                }

                local_dirs.clear();
                int fd = ::openat(AT_FDCWD, cur.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (fd < 0) {
                    loc.incomplete = true;
                } else {
                    while (true) {
                        long nread = ::syscall(SYS_getdents64, fd, buf.data(), buf.size());
                        if (nread == 0) break;
                        if (nread < 0) {
                            if (errno == EINTR) continue;
                            loc.incomplete = true;
                            break;
                        }
                        for (long pos = 0; pos < nread;) {
                            auto* d = reinterpret_cast<const linux_dirent64*>(buf.data() + pos);
                            pos += d->d_reclen;
                            const char* name = d->d_name;
                            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                                continue;
                            }
                            struct stat st {};
                            if (::fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                                loc.incomplete = true;
                                continue;
                            }
                            if (static_cast<int64_t>(st.st_mtime) > loc.newest_mtime) {
                                loc.newest_mtime = static_cast<int64_t>(st.st_mtime);
                            }
                            if (S_ISDIR(st.st_mode)) {
                                if (opts.stay_on_dev && st.st_dev != root_dev) continue;
                                std::string child = join_child(cur, name);
                                if (opts.skip_virtual_fs && is_virtual_fs_path(child)) continue;
                                loc.dir_count += 1;
                                loc.allocated_bytes += stat_alloc_bytes(st);
                                local_dirs.push_back(std::move(child));
                            } else {
                                if (st.st_nlink > 1 && !hardlinks.mark_if_new(st.st_dev, st.st_ino)) {
                                    continue;
                                }
                                loc.allocated_bytes += stat_alloc_bytes(st);
                                loc.logical_bytes += stat_logical_bytes(st);
                                loc.file_count += 1;
                            }
                        }
                    }
                    ::close(fd);
                }

                {
                    std::lock_guard<std::mutex> lock(q_mu);
                    for (auto& dpath : local_dirs) {
                        queue.push_back(std::move(dpath));
                    }
                    --active;
                    if (queue.empty() && active == 0) {
                        done = true;
                        q_cv.notify_all();
                    } else if (!local_dirs.empty()) {
                        if (local_dirs.size() > 1) {
                            q_cv.notify_all();
                        } else {
                            q_cv.notify_one();
                        }
                    }
                }
            }
        });
    }

    for (auto& th : workers) {
        th.join();
    }

    for (const auto& loc : locals) {
        res.allocated_bytes += loc.allocated_bytes;
        res.logical_bytes += loc.logical_bytes;
        res.file_count += loc.file_count;
        res.dir_count += loc.dir_count;
        if (loc.newest_mtime > res.newest_mtime) {
            res.newest_mtime = loc.newest_mtime;
        }
        if (loc.incomplete) {
            res.incomplete = true;
        }
    }

    return res;
}

TreeResult scan_tree(const std::string& root_in, int max_depth, bool stay_on_dev) {
    auto t0 = std::chrono::steady_clock::now();
    TreeResult res;
    if (root_in.empty()) {
        res.incomplete = true;
        return res;
    }

    std::string root = strip_trailing_slash(root_in);
    res.root = root;

    struct stat root_st {};
    if (::lstat(root.c_str(), &root_st) != 0) {
        res.incomplete = true;
        return res;
    }

    TreeNode root_node;
    root_node.name = path_basename(root);
    root_node.path = root;
    root_node.bytes = stat_alloc_bytes(root_st);
    root_node.files = S_ISDIR(root_st.st_mode) ? 0 : 1;
    root_node.mtime = static_cast<int64_t>(root_st.st_mtime);
    root_node.is_dir = S_ISDIR(root_st.st_mode);
    root_node.parent = -1;
    res.nodes.push_back(std::move(root_node));

    if (!S_ISDIR(root_st.st_mode)) {
        res.total_bytes = res.nodes[0].bytes;
        res.total_files = 1;
        res.total_dirs = 0;
        res.elapsed_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
        return res;
    }

    if (max_depth < 0) max_depth = 0;
    dev_t root_dev = root_st.st_dev;
    HardlinkTable hardlinks;

    struct Task {
        std::string dir_path;
        int depth;
        int owner_idx;
    };

    struct PendingChild {
        std::string name;
        std::string path;
        uint64_t bytes;
        uint64_t files;
        int64_t mtime;
        bool is_dir;
    };

    std::mutex q_mu;
    std::condition_variable q_cv;
    std::deque<Task> queue;
    queue.push_back(Task{root, 0, 0});
    int active = 0;
    bool done = false;

    std::mutex tree_mu;
    std::atomic<uint64_t> total_dirs{1};
    std::atomic<bool> incomplete{false};

    int num_threads = resolve_thread_count(0);
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(num_threads));

    for (int t = 0; t < num_threads; ++t) {
        workers.emplace_back([&]() {
            std::vector<char> buf(kGetdentsBufSize);
            std::vector<PendingChild> pending_children;
            std::vector<Task> next_tasks;

            while (true) {
                Task task;
                {
                    std::unique_lock<std::mutex> lock(q_mu);
                    q_cv.wait(lock, [&]() { return !queue.empty() || done; });
                    if (done && queue.empty()) return;
                    task = std::move(queue.front());
                    queue.pop_front();
                    ++active;
                }

                pending_children.clear();
                next_tasks.clear();
                uint64_t extra_bytes = 0;
                uint64_t extra_files = 0;
                uint64_t local_dirs = 0;
                int64_t max_mtime = 0;

                int fd = ::openat(AT_FDCWD, task.dir_path.c_str(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (fd < 0) {
                    incomplete.store(true, std::memory_order_relaxed);
                } else {
                    bool create_nodes = (task.depth < max_depth);
                    while (true) {
                        long nread = ::syscall(SYS_getdents64, fd, buf.data(), buf.size());
                        if (nread == 0) break;
                        if (nread < 0) {
                            if (errno == EINTR) continue;
                            incomplete.store(true, std::memory_order_relaxed);
                            break;
                        }
                        for (long pos = 0; pos < nread;) {
                            auto* d = reinterpret_cast<const linux_dirent64*>(buf.data() + pos);
                            pos += d->d_reclen;
                            const char* name = d->d_name;
                            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                                continue;
                            }
                            struct stat st {};
                            if (::fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                                incomplete.store(true, std::memory_order_relaxed);
                                continue;
                            }
                            int64_t mt = static_cast<int64_t>(st.st_mtime);
                            if (mt > max_mtime) max_mtime = mt;

                            if (S_ISDIR(st.st_mode)) {
                                if (stay_on_dev && st.st_dev != root_dev) continue;
                                std::string child_path = join_child(task.dir_path, name);
                                if (is_virtual_fs_path(child_path)) continue;
                                ++local_dirs;
                                uint64_t dir_bytes = stat_alloc_bytes(st);
                                if (create_nodes) {
                                    pending_children.push_back(PendingChild{
                                        std::string(name), std::move(child_path),
                                        dir_bytes, 0, mt, true});
                                } else {
                                    extra_bytes += dir_bytes;
                                    next_tasks.push_back(Task{
                                        std::move(child_path), task.depth + 1, task.owner_idx});
                                }
                            } else {
                                if (st.st_nlink > 1 && !hardlinks.mark_if_new(st.st_dev, st.st_ino)) {
                                    continue;
                                }
                                uint64_t b = stat_alloc_bytes(st);
                                if (create_nodes) {
                                    pending_children.push_back(PendingChild{
                                        std::string(name), join_child(task.dir_path, name),
                                        b, 1, mt, false});
                                } else {
                                    extra_bytes += b;
                                    extra_files += 1;
                                }
                            }
                        }
                    }
                    ::close(fd);
                }

                if (local_dirs > 0) {
                    total_dirs.fetch_add(local_dirs, std::memory_order_relaxed);
                }

                if (!pending_children.empty() || extra_bytes > 0 || extra_files > 0 || max_mtime > 0) {
                    std::lock_guard<std::mutex> tlock(tree_mu);
                    if (extra_bytes > 0 || extra_files > 0) {
                        res.nodes[static_cast<size_t>(task.owner_idx)].bytes += extra_bytes;
                        res.nodes[static_cast<size_t>(task.owner_idx)].files += extra_files;
                    }
                    if (max_mtime > res.nodes[static_cast<size_t>(task.owner_idx)].mtime) {
                        res.nodes[static_cast<size_t>(task.owner_idx)].mtime = max_mtime;
                    }
                    if (!pending_children.empty()) {
                        size_t base_idx = res.nodes.size();
                        res.nodes.reserve(base_idx + pending_children.size());
                        for (auto& pc : pending_children) {
                            int idx = static_cast<int>(res.nodes.size());
                            TreeNode node;
                            node.name = std::move(pc.name);
                            node.path = std::move(pc.path);
                            node.bytes = pc.bytes;
                            node.files = pc.files;
                            node.mtime = pc.mtime;
                            node.is_dir = pc.is_dir;
                            node.parent = task.owner_idx;
                            bool is_dir = node.is_dir;
                            std::string dir_for_task = is_dir ? node.path : std::string();
                            res.nodes.push_back(std::move(node));
                            res.nodes[static_cast<size_t>(task.owner_idx)].children.push_back(idx);
                            if (is_dir) {
                                next_tasks.push_back(Task{std::move(dir_for_task), task.depth + 1, idx});
                            }
                        }
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(q_mu);
                    for (auto& nt : next_tasks) {
                        queue.push_back(std::move(nt));
                    }
                    --active;
                    if (queue.empty() && active == 0) {
                        done = true;
                        q_cv.notify_all();
                    } else if (!next_tasks.empty()) {
                        if (next_tasks.size() > 1) {
                            q_cv.notify_all();
                        } else {
                            q_cv.notify_one();
                        }
                    }
                }
            }
        });
    }

    for (auto& th : workers) {
        th.join();
    }

    // Iterative post-order rollup of bytes, files, mtime and sorting children descending by bytes.
    std::vector<int> order;
    order.reserve(res.nodes.size());
    std::vector<int> stack;
    stack.push_back(0);
    while (!stack.empty()) {
        int u = stack.back();
        stack.pop_back();
        order.push_back(u);
        for (int c : res.nodes[static_cast<size_t>(u)].children) {
            stack.push_back(c);
        }
    }
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        int u = *it;
        TreeNode& node = res.nodes[static_cast<size_t>(u)];
        for (int c : node.children) {
            const TreeNode& ch = res.nodes[static_cast<size_t>(c)];
            node.bytes += ch.bytes;
            node.files += ch.files;
            if (ch.mtime > node.mtime) {
                node.mtime = ch.mtime;
            }
        }
        std::sort(node.children.begin(), node.children.end(), [&](int a, int b) {
            uint64_t ba = res.nodes[static_cast<size_t>(a)].bytes;
            uint64_t bb = res.nodes[static_cast<size_t>(b)].bytes;
            if (ba != bb) return ba > bb;
            return res.nodes[static_cast<size_t>(a)].name < res.nodes[static_cast<size_t>(b)].name;
        });
    }

    res.total_bytes = res.nodes[0].bytes;
    res.total_files = res.nodes[0].files;
    res.total_dirs = total_dirs.load(std::memory_order_relaxed);
    res.incomplete = incomplete.load(std::memory_order_relaxed);
    res.elapsed_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t0)
                         .count();
    return res;
}

bool trash_path(const std::string& path, std::string& err) {
    if (safety::is_protected_path(path)) {
        err = "Refusing to trash protected path: " + path;
        return false;
    }

    std::string canon = safety::canonical_safe(path);
    if (safety::is_protected_path(canon)) {
        err = "Refusing to trash protected path: " + canon;
        return false;
    }

    struct stat st {};
    if (::lstat(canon.c_str(), &st) != 0) {
        err = std::strerror(errno);
        return false;
    }

    std::string trash_root = config::xdg_data_dir() + "/Trash";
    std::string files_dir = trash_root + "/files";
    std::string info_dir = trash_root + "/info";
    if (!config::ensure_dir(files_dir) || !config::ensure_dir(info_dir)) {
        err = "failed to create Freedesktop Trash directories";
        return false;
    }

    std::string base = path_basename(canon);
    if (base.empty() || base == "/" || base == "." || base == "..") {
        err = "invalid path for trash: " + canon;
        return false;
    }

    std::time_t now = std::time(nullptr);
    struct tm local_tm {};
    localtime_r(&now, &local_tm);
    char date_buf[32];
    std::strftime(date_buf, sizeof(date_buf), "%Y-%m-%dT%H:%M:%S", &local_tm);

    std::string info_content =
        "[Trash Info]\nPath=" + rfc3986_encode_path(canon) +
        "\nDeletionDate=" + std::string(date_buf) + "\n";

    std::string unique_name;
    std::string info_file;
    std::string dest_file;
    int info_fd = -1;

    for (int attempt = 0; attempt < 10000; ++attempt) {
        unique_name = (attempt == 0)
                          ? base
                          : (base + "." + std::to_string(static_cast<long long>(now)) +
                             "." + std::to_string(attempt));
        info_file = info_dir + "/" + unique_name + ".trashinfo";
        dest_file = files_dir + "/" + unique_name;

        struct stat exists_st {};
        if (::lstat(dest_file.c_str(), &exists_st) == 0) {
            continue;
        }
        info_fd = ::open(info_file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (info_fd >= 0) {
            break;
        }
        if (errno != EEXIST) {
            err = std::strerror(errno);
            return false;
        }
    }

    if (info_fd < 0) {
        err = "could not allocate unique trash filename";
        return false;
    }

    ssize_t written = ::write(info_fd, info_content.data(), info_content.size());
    bool write_ok = (written == static_cast<ssize_t>(info_content.size()));
    ::close(info_fd);
    if (!write_ok) {
        ::unlink(info_file.c_str());
        err = "failed to write .trashinfo file";
        return false;
    }

    if (::rename(canon.c_str(), dest_file.c_str()) == 0) {
        return true;
    }

    if (errno == EXDEV) {
        // Cross-filesystem fallback: copy + unlink original
        std::string copy_err;
        if (!copy_tree_recursive(canon, dest_file, copy_err)) {
            uint64_t dummy_b = 0, dummy_f = 0;
            std::string dummy_e;
            remove_path(dest_file, false, false, dummy_e, &dummy_b, &dummy_f);
            ::unlink(info_file.c_str());
            err = "cross-device trash copy failed: " + copy_err;
            return false;
        }
        uint64_t dummy_b = 0, dummy_f = 0;
        std::string rm_err;
        if (!remove_path(canon, false, false, rm_err, &dummy_b, &dummy_f)) {
            err = "cross-device trash unlink failed: " + rm_err;
            return false;
        }
        return true;
    }

    err = std::strerror(errno);
    ::unlink(info_file.c_str());
    return false;
}

bool remove_path(const std::string& path,
                 bool use_trash,
                 bool dry_run,
                 std::string& err,
                 uint64_t* bytes_freed,
                 uint64_t* files_removed) {
    if (bytes_freed) *bytes_freed = 0;
    if (files_removed) *files_removed = 0;
    err.clear();

    if (safety::is_protected_path(path)) {
        err = "Refusing to remove protected path: " + path;
        return false;
    }

    std::string canon = safety::canonical_safe(path);
    if (safety::is_protected_path(canon)) {
        err = "Refusing to remove protected path: " + canon;
        return false;
    }

    struct stat st {};
    if (::lstat(canon.c_str(), &st) != 0) {
        err = std::strerror(errno);
        return false;
    }

    if (dry_run) {
        if (S_ISDIR(st.st_mode)) {
            SizeResult sr = scan_size(canon);
            if (bytes_freed) *bytes_freed = sr.allocated_bytes;
            if (files_removed) *files_removed = sr.file_count;
        } else {
            if (bytes_freed) *bytes_freed = stat_alloc_bytes(st);
            if (files_removed) *files_removed = 1;
        }
        return true;
    }

    if (use_trash) {
        uint64_t est_bytes = 0;
        uint64_t est_files = 0;
        if (S_ISDIR(st.st_mode)) {
            SizeResult sr = scan_size(canon);
            est_bytes = sr.allocated_bytes;
            est_files = sr.file_count;
        } else {
            est_bytes = stat_alloc_bytes(st);
            est_files = 1;
        }
        if (!trash_path(canon, err)) {
            return false;
        }
        if (bytes_freed) *bytes_freed = est_bytes;
        if (files_removed) *files_removed = est_files;
        return true;
    }

    if (!S_ISDIR(st.st_mode)) {
        if (::unlink(canon.c_str()) != 0) {
            err = std::strerror(errno);
            return false;
        }
        if (bytes_freed) *bytes_freed = stat_alloc_bytes(st);
        if (files_removed) *files_removed = 1;
        return true;
    }

    uint64_t freed = stat_alloc_bytes(st);
    uint64_t removed = 0;
    if (!unlink_dir_contents_recursive(canon, freed, removed, err)) {
        if (bytes_freed) *bytes_freed = freed;
        if (files_removed) *files_removed = removed;
        return false;
    }

    if (::rmdir(canon.c_str()) != 0 && errno != ENOENT) {
        err = std::strerror(errno);
        if (bytes_freed) *bytes_freed = freed;
        if (files_removed) *files_removed = removed;
        return false;
    }

    if (bytes_freed) *bytes_freed = freed;
    if (files_removed) *files_removed = removed;
    return true;
}

std::vector<std::string> find_subdirs_named(const std::vector<std::string>& roots,
                                            const std::vector<std::string>& target_names,
                                            int max_depth,
                                            bool stay_on_dev) {
    std::vector<std::string> results;
    if (roots.empty() || target_names.empty() || max_depth < 0) {
        return results;
    }

    std::unordered_set<std::string> targets(target_names.begin(), target_names.end());

    struct Task {
        std::string dir_path;
        int depth;
        dev_t root_dev;
    };

    std::deque<Task> queue;
    for (const auto& r : roots) {
        std::string clean_r = strip_trailing_slash(config::expand_tilde(r));
        if (clean_r.empty() || is_virtual_fs_path(clean_r)) continue;
        struct stat st {};
        if (::lstat(clean_r.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
            continue;
        }
        queue.push_back(Task{std::move(clean_r), 0, st.st_dev});
    }

    if (queue.empty()) return results;

    std::mutex q_mu;
    std::condition_variable q_cv;
    std::mutex res_mu;
    int active = 0;
    bool done = false;

    int num_threads = resolve_thread_count(0);
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(num_threads));

    for (int t = 0; t < num_threads; ++t) {
        workers.emplace_back([&]() {
            std::vector<char> buf(kGetdentsBufSize);
            std::vector<Task> local_tasks;
            std::vector<std::string> local_hits;

            while (true) {
                Task task;
                {
                    std::unique_lock<std::mutex> lock(q_mu);
                    q_cv.wait(lock, [&]() { return !queue.empty() || done; });
                    if (done && queue.empty()) return;
                    task = std::move(queue.front());
                    queue.pop_front();
                    ++active;
                }

                local_tasks.clear();
                local_hits.clear();

                if (task.depth < max_depth) {
                    int fd = ::openat(AT_FDCWD, task.dir_path.c_str(),
                                      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                    if (fd >= 0) {
                        while (true) {
                            long nread = ::syscall(SYS_getdents64, fd, buf.data(), buf.size());
                            if (nread <= 0) {
                                if (nread < 0 && errno == EINTR) continue;
                                break;
                            }
                            for (long pos = 0; pos < nread;) {
                                auto* d = reinterpret_cast<const linux_dirent64*>(buf.data() + pos);
                                pos += d->d_reclen;
                                const char* name = d->d_name;
                                if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                                    continue;
                                }
                                if (d->d_type != DT_DIR && d->d_type != DT_UNKNOWN) {
                                    continue;
                                }
                                struct stat st {};
                                if (::fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                                    continue;
                                }
                                if (!S_ISDIR(st.st_mode)) continue;
                                if (stay_on_dev && st.st_dev != task.root_dev) continue;

                                std::string child = join_child(task.dir_path, name);
                                if (is_virtual_fs_path(child)) continue;

                                if (targets.find(name) != targets.end()) {
                                    local_hits.push_back(std::move(child));
                                    // Do not descend inside matched directories
                                } else if (task.depth + 1 < max_depth) {
                                    // Skip descending into .git internals
                                    if (std::strcmp(name, ".git") == 0) continue;
                                    local_tasks.push_back(Task{
                                        std::move(child), task.depth + 1, task.root_dev});
                                }
                            }
                        }
                        ::close(fd);
                    }
                }

                if (!local_hits.empty()) {
                    std::lock_guard<std::mutex> rlock(res_mu);
                    for (auto& h : local_hits) {
                        results.push_back(std::move(h));
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(q_mu);
                    for (auto& lt : local_tasks) {
                        queue.push_back(std::move(lt));
                    }
                    --active;
                    if (queue.empty() && active == 0) {
                        done = true;
                        q_cv.notify_all();
                    } else if (!local_tasks.empty()) {
                        if (local_tasks.size() > 1) {
                            q_cv.notify_all();
                        } else {
                            q_cv.notify_one();
                        }
                    }
                }
            }
        });
    }

    for (auto& th : workers) {
        th.join();
    }

    std::sort(results.begin(), results.end());
    results.erase(std::unique(results.begin(), results.end()), results.end());
    return results;
}

} // namespace mole::fs_fast
