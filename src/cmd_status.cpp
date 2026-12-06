#include "mole/commands.hpp"
#include "mole/config.hpp"
#include "mole/tui.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <dirent.h>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace mole::commands {

namespace {

struct CpuJiffies {
    uint64_t idle = 0;
    uint64_t total = 0;
};

struct RawProcSample {
    std::chrono::steady_clock::time_point ts;
    CpuJiffies cpu_total{};
    std::vector<CpuJiffies> cpu_cores;
    uint64_t disk_read_sectors = 0;
    uint64_t disk_write_sectors = 0;
    uint64_t net_rx_bytes = 0;
    uint64_t net_tx_bytes = 0;
    std::unordered_map<int, uint64_t> pid_ticks;
    std::unordered_map<int, std::string> pid_names;
    std::unordered_map<int, uint64_t> pid_rss;
};

double round2(double v) {
    return std::round(v * 100.0) / 100.0;
}

bool parse_cpu_line(const std::string& line, CpuJiffies& out) {
    std::istringstream iss(line);
    std::string label;
    uint64_t user = 0, nice = 0, sys = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
    if (!(iss >> label >> user >> nice >> sys >> idle)) return false;
    iss >> iowait >> irq >> softirq >> steal;
    out.idle = idle + iowait;
    out.total = user + nice + sys + idle + iowait + irq + softirq + steal;
    return true;
}

void read_proc_stat(CpuJiffies& total_out, std::vector<CpuJiffies>& cores_out) {
    cores_out.clear();
    std::ifstream f("/proc/stat");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("cpu ", 0) == 0) {
            parse_cpu_line(line, total_out);
        } else if (line.rfind("cpu", 0) == 0 && line.size() > 3 &&
                   std::isdigit(static_cast<unsigned char>(line[3]))) {
            CpuJiffies c{};
            if (parse_cpu_line(line, c)) cores_out.push_back(c);
        } else if (!cores_out.empty()) {
            break;
        }
    }
}

bool is_whole_disk_name(const std::string& dev) {
    // nvme0n1 (yes), nvme0n1p1 (no)
    if (dev.rfind("nvme", 0) == 0) {
        size_t npos = dev.find('n', 4);
        if (npos == std::string::npos) return false;
        return dev.find('p', npos + 1) == std::string::npos;
    }
    // sd[a-z]+, vd[a-z]+, hd[a-z]+, xvd[a-z]+
    auto match_alpha_disk = [&](const char* prefix) {
        size_t plen = std::char_traits<char>::length(prefix);
        if (dev.size() <= plen || dev.rfind(prefix, 0) != 0) return false;
        for (size_t i = plen; i < dev.size(); ++i) {
            if (!std::isalpha(static_cast<unsigned char>(dev[i]))) return false;
        }
        return true;
    };
    if (match_alpha_disk("sd") || match_alpha_disk("vd") ||
        match_alpha_disk("hd") || match_alpha_disk("xvd")) {
        return true;
    }
    // mmcblk0 (yes), mmcblk0p1 (no)
    if (dev.rfind("mmcblk", 0) == 0) {
        return dev.find('p', 6) == std::string::npos;
    }
    return false;
}

void read_diskstats(uint64_t& rd_sectors, uint64_t& wr_sectors) {
    rd_sectors = 0;
    wr_sectors = 0;
    uint64_t fb_rd = 0;
    uint64_t fb_wr = 0;
    bool found_whole = false;

    std::ifstream f("/proc/diskstats");
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream iss(line);
        int major = 0, minor = 0;
        std::string name;
        uint64_t rd_ios = 0, rd_merges = 0, rd_sec = 0, rd_ticks = 0;
        uint64_t wr_ios = 0, wr_merges = 0, wr_sec = 0;
        if (!(iss >> major >> minor >> name >> rd_ios >> rd_merges >> rd_sec >> rd_ticks >> wr_ios >> wr_merges >> wr_sec)) {
            continue;
        }
        if (is_whole_disk_name(name)) {
            found_whole = true;
            rd_sectors += rd_sec;
            wr_sectors += wr_sec;
        } else if (name.rfind("loop", 0) != 0 && name.rfind("ram", 0) != 0 && name.rfind("sr", 0) != 0) {
            fb_rd += rd_sec;
            fb_wr += wr_sec;
        }
    }
    if (!found_whole) {
        rd_sectors = fb_rd;
        wr_sectors = fb_wr;
    }
}

void read_net_dev(uint64_t& rx_bytes, uint64_t& tx_bytes) {
    rx_bytes = 0;
    tx_bytes = 0;
    uint64_t fb_rx = 0;
    uint64_t fb_tx = 0;
    bool found_primary = false;

    std::ifstream f("/proc/net/dev");
    std::string line;
    int lineno = 0;
    while (std::getline(f, line)) {
        if (++lineno <= 2) continue;
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string iface = config::trim(line.substr(0, colon));
        if (iface == "lo") continue;

        std::istringstream iss(line.substr(colon + 1));
        uint64_t rxb = 0, dummy = 0, txb = 0;
        if (!(iss >> rxb)) continue;
        for (int i = 0; i < 7; ++i) iss >> dummy;
        if (!(iss >> txb)) continue;

        bool is_virtual = (iface.rfind("veth", 0) == 0 || iface.rfind("br-", 0) == 0 ||
                           iface.rfind("docker", 0) == 0 || iface.rfind("virbr", 0) == 0);
        if (!is_virtual) {
            found_primary = true;
            rx_bytes += rxb;
            tx_bytes += txb;
        } else {
            fb_rx += rxb;
            fb_tx += txb;
        }
    }
    if (!found_primary) {
        rx_bytes = fb_rx;
        tx_bytes = fb_tx;
    }
}

void read_processes(std::unordered_map<int, uint64_t>& ticks_out,
                    std::unordered_map<int, std::string>& names_out,
                    std::unordered_map<int, uint64_t>& rss_out) {
    ticks_out.clear();
    names_out.clear();
    rss_out.clear();

    DIR* dir = ::opendir("/proc");
    if (!dir) return;

    struct dirent* ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        const char* dname = ent->d_name;
        if (!dname[0] || !std::isdigit(static_cast<unsigned char>(dname[0]))) continue;
        int pid = std::atoi(dname);
        if (pid <= 0) continue;

        std::string base = "/proc/" + std::string(dname);
        std::ifstream sf(base + "/stat");
        std::string sline;
        if (!std::getline(sf, sline)) continue;

        size_t lp = sline.find('(');
        size_t rp = sline.rfind(')');
        if (lp == std::string::npos || rp == std::string::npos || rp <= lp + 1) continue;
        std::string comm = sline.substr(lp + 1, rp - lp - 1);

        std::istringstream iss(sline.substr(rp + 2));
        std::string state;
        uint64_t dummy = 0, utime = 0, stime = 0;
        if (!(iss >> state)) continue;
        for (int i = 0; i < 10; ++i) iss >> dummy;
        if (!(iss >> utime >> stime)) continue;

        ticks_out[pid] = utime + stime;
        names_out[pid] = comm;

        std::ifstream stf(base + "/status");
        std::string line;
        while (std::getline(stf, line)) {
            if (line.rfind("VmRSS:", 0) == 0) {
                std::istringstream rss_ss(line.substr(6));
                uint64_t kb = 0;
                if (rss_ss >> kb) {
                    rss_out[pid] = kb * 1024ULL;
                }
                break;
            }
        }
    }
    ::closedir(dir);
}

RawProcSample take_raw_sample() {
    RawProcSample s;
    s.ts = std::chrono::steady_clock::now();
    read_proc_stat(s.cpu_total, s.cpu_cores);
    read_diskstats(s.disk_read_sectors, s.disk_write_sectors);
    read_net_dev(s.net_rx_bytes, s.net_tx_bytes);
    read_processes(s.pid_ticks, s.pid_names, s.pid_rss);
    return s;
}

std::string read_os_name() {
    std::ifstream f("/etc/os-release");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("PRETTY_NAME=", 0) == 0) {
            std::string v = line.substr(12);
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
                v = v.substr(1, v.size() - 2);
            }
            return v;
        }
    }
    return "Linux";
}

void read_meminfo(StatusSnapshot& snap) {
    std::ifstream f("/proc/meminfo");
    std::string line;
    uint64_t mem_total_kb = 0, mem_avail_kb = 0, mem_free_kb = 0, buffers_kb = 0, cached_kb = 0;
    uint64_t swap_total_kb = 0, swap_free_kb = 0;
    bool has_avail = false;

    while (std::getline(f, line)) {
        std::istringstream iss(line);
        std::string key;
        uint64_t val = 0;
        if (!(iss >> key >> val)) continue;
        if (key == "MemTotal:") mem_total_kb = val;
        else if (key == "MemAvailable:") { mem_avail_kb = val; has_avail = true; }
        else if (key == "MemFree:") mem_free_kb = val;
        else if (key == "Buffers:") buffers_kb = val;
        else if (key == "Cached:") cached_kb = val;
        else if (key == "SwapTotal:") swap_total_kb = val;
        else if (key == "SwapFree:") swap_free_kb = val;
    }

    if (!has_avail) mem_avail_kb = mem_free_kb + buffers_kb + cached_kb;
    snap.mem_total = mem_total_kb * 1024ULL;
    snap.mem_available = mem_avail_kb * 1024ULL;
    snap.mem_used = (snap.mem_total > snap.mem_available) ? (snap.mem_total - snap.mem_available) : 0;
    snap.swap_total = swap_total_kb * 1024ULL;
    snap.swap_used = (swap_total_kb > swap_free_kb) ? ((swap_total_kb - swap_free_kb) * 1024ULL) : 0;
}

std::vector<FsUsage> read_filesystems() {
    static const std::set<std::string> kRealFs = {
        "ext4", "ext3", "ext2", "xfs", "btrfs", "zfs", "f2fs", "vfat", "exfat", "ntfs", "ntfs3", "reiserfs", "jfs"
    };
    static const std::set<std::string> kSkipFs = {
        "proc", "sysfs", "devtmpfs", "devpts", "tmpfs", "cgroup", "cgroup2", "pstore", "bpf",
        "tracefs", "debugfs", "securityfs", "configfs", "fusectl", "hugetlbfs", "mqueue", "autofs",
        "overlay", "squashfs", "nsfs", "efivarfs", "ramfs", "rpc_pipefs", "binfmt_misc", "selinuxfs",
        "fuse.portal", "fuse.gvfsd-fuse"
    };

    struct Candidate {
        std::string device;
        std::string mount;
        std::string fstype;
    };
    std::vector<Candidate> cands;

    std::ifstream f("/proc/mounts");
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream iss(line);
        std::string dev, mnt, fstype;
        if (!(iss >> dev >> mnt >> fstype)) continue;
        if (kSkipFs.count(fstype)) continue;
        if (dev.rfind("/dev/", 0) != 0 && !kRealFs.count(fstype)) continue;
        if (mnt.rfind("/snap/", 0) == 0 || mnt.rfind("/run/", 0) == 0 ||
            mnt.rfind("/sys/", 0) == 0 || mnt.rfind("/proc/", 0) == 0 ||
            mnt.rfind("/dev/", 0) == 0 || mnt.rfind("/var/lib/docker/", 0) == 0 ||
            mnt.rfind("/var/lib/containers/", 0) == 0) {
            continue;
        }
        cands.push_back({dev, mnt, fstype});
    }

    // Prefer shorter mount paths first so bind mounts deduplicate to the primary mount.
    std::sort(cands.begin(), cands.end(), [](const Candidate& a, const Candidate& b) {
        if (a.mount.size() != b.mount.size()) return a.mount.size() < b.mount.size();
        return a.mount < b.mount;
    });

    std::set<std::string> seen_devs;
    std::set<std::pair<unsigned long, uint64_t>> seen_fsids;
    std::vector<FsUsage> out;

    for (const auto& c : cands) {
        if (seen_devs.count(c.device)) continue;
        struct statvfs sv{};
        if (::statvfs(c.mount.c_str(), &sv) != 0) continue;
        uint64_t frsize = sv.f_frsize ? sv.f_frsize : sv.f_bsize;
        uint64_t total = static_cast<uint64_t>(sv.f_blocks) * frsize;
        if (total == 0) continue;

        auto fsid_key = std::make_pair(sv.f_fsid, total);
        if (sv.f_fsid != 0 && seen_fsids.count(fsid_key)) continue;

        seen_devs.insert(c.device);
        if (sv.f_fsid != 0) seen_fsids.insert(fsid_key);

        uint64_t avail = static_cast<uint64_t>(sv.f_bavail) * frsize;
        uint64_t bfree = static_cast<uint64_t>(sv.f_bfree) * frsize;
        uint64_t used = (total > bfree) ? (total - bfree) : 0;

        FsUsage u;
        u.mount = c.mount;
        u.device = c.device;
        u.fstype = c.fstype;
        u.total_bytes = total;
        u.used_bytes = used;
        u.avail_bytes = avail;
        u.used_pct = round2(100.0 * static_cast<double>(used) / static_cast<double>(total));
        if (sv.f_files > 0) {
            uint64_t inodes_used = (sv.f_files > sv.f_ffree) ? (sv.f_files - sv.f_ffree) : 0;
            u.inode_pct = round2(100.0 * static_cast<double>(inodes_used) / static_cast<double>(sv.f_files));
        }
        out.push_back(std::move(u));
    }

    return out;
}

std::string read_small_file(const std::string& path) {
    std::ifstream f(path);
    std::string line;
    if (!std::getline(f, line)) return "";
    return config::trim(line);
}

std::vector<TempSensor> read_temps() {
    std::vector<TempSensor> out;
    std::set<std::string> seen_labels;
    auto is_excluded_temp_chip = [](const std::string& name) {
        return name == "dell_smm" || name.rfind("iwlwifi", 0) == 0;
    };

    // 1. /sys/class/hwmon/hwmon*/temp*_input
    if (DIR* d = ::opendir("/sys/class/hwmon")) {
        struct dirent* ent = nullptr;
        while ((ent = ::readdir(d)) != nullptr) {
            if (ent->d_name[0] == '.') continue;
            std::string hdir = "/sys/class/hwmon/" + std::string(ent->d_name);
            std::string chip = read_small_file(hdir + "/name");
            if (chip.empty()) chip = ent->d_name;
            if (is_excluded_temp_chip(chip)) continue;

            DIR* hd = ::opendir(hdir.c_str());
            if (!hd) continue;
            struct dirent* hent = nullptr;
            while ((hent = ::readdir(hd)) != nullptr) {
                std::string fn = hent->d_name;
                if (fn.rfind("temp", 0) == 0 && fn.size() > 10 &&
                    fn.compare(fn.size() - 6, 6, "_input") == 0) {
                    std::string val_s = read_small_file(hdir + "/" + fn);
                    if (val_s.empty()) continue;
                    try {
                        double c = std::stod(val_s) / 1000.0;
                        if (c <= -40.0 || c > 150.0) continue;
                        std::string prefix = fn.substr(0, fn.size() - 6);
                        std::string lbl = read_small_file(hdir + "/" + prefix + "_label");
                        std::string full_lbl = lbl.empty() ? (chip + "/" + prefix) : (chip + ": " + lbl);
                        if (seen_labels.insert(full_lbl).second) {
                            out.push_back(TempSensor{full_lbl, round2(c)});
                        }
                    } catch (...) {
                    }
                }
            }
            ::closedir(hd);
        }
        ::closedir(d);
    }

    // 2. /sys/class/thermal/thermal_zone*/temp (fallback / supplemental)
    if (DIR* d = ::opendir("/sys/class/thermal")) {
        struct dirent* ent = nullptr;
        while ((ent = ::readdir(d)) != nullptr) {
            std::string dn = ent->d_name;
            if (dn.rfind("thermal_zone", 0) != 0) continue;
            std::string zdir = "/sys/class/thermal/" + dn;
            std::string val_s = read_small_file(zdir + "/temp");
            if (val_s.empty()) continue;
            try {
                double c = std::stod(val_s) / 1000.0;
                if (c <= -40.0 || c > 150.0) continue;
                std::string ztype = read_small_file(zdir + "/type");
                if (is_excluded_temp_chip(ztype)) continue;
                std::string lbl = ztype.empty() ? dn : ztype;
                if (seen_labels.insert(lbl).second) {
                    out.push_back(TempSensor{lbl, round2(c)});
                }
            } catch (...) {
            }
        }
        ::closedir(d);
    }

    std::sort(out.begin(), out.end(), [](const TempSensor& a, const TempSensor& b) {
        return a.celsius > b.celsius;
    });
    if (out.size() > 12) out.resize(12);
    return out;
}

void read_docker_and_systemd(StatusSnapshot& snap) {
    snap.docker_running = -1;
    snap.docker_total = -1;
    snap.failed_systemd_system = 0;
    snap.failed_systemd_user = 0;

    bool has_docker = config::binary_exists("docker");
    bool has_systemctl = config::binary_exists("systemctl");

    std::future<CmdOutput> docker_fut;
    std::future<CmdOutput> sys_fut;
    std::future<CmdOutput> usr_fut;

    if (has_docker) {
        docker_fut = std::async(std::launch::async, []() {
            return config::run_cmd_capture({"docker", "ps", "-a", "--format", "{{.State}}"}, 2000);
        });
    }
    if (has_systemctl) {
        sys_fut = std::async(std::launch::async, []() {
            return config::run_cmd_capture({"systemctl", "--failed", "--no-legend", "--plain"}, 2000);
        });
        usr_fut = std::async(std::launch::async, []() {
            return config::run_cmd_capture({"systemctl", "--user", "--failed", "--no-legend", "--plain"}, 2000);
        });
    }

    if (has_docker) {
        CmdOutput r = docker_fut.get();
        if (r.exit_code == 0 && !r.timed_out) {
            int running = 0, total = 0;
            std::istringstream iss(r.stdout_str);
            std::string line;
            while (std::getline(iss, line)) {
                std::string s = config::trim(line);
                if (s.empty()) continue;
                ++total;
                if (s == "running") ++running;
            }
            snap.docker_running = running;
            snap.docker_total = total;
        }
    }

    if (has_systemctl) {
        auto count_lines = [](const std::string& text) {
            int cnt = 0;
            std::istringstream iss(text);
            std::string line;
            while (std::getline(iss, line)) {
                if (!config::trim(line).empty()) ++cnt;
            }
            return cnt;
        };
        CmdOutput sys = sys_fut.get();
        if (sys.exit_code == 0 && !sys.timed_out) {
            snap.failed_systemd_system = count_lines(sys.stdout_str);
        }
        CmdOutput usr = usr_fut.get();
        if (usr.exit_code == 0 && !usr.timed_out) {
            snap.failed_systemd_user = count_lines(usr.stdout_str);
        }
    }
}

void compute_health_and_alerts(StatusSnapshot& snap) {
    int score = 100;
    snap.alerts.clear();

    for (const auto& fs : snap.filesystems) {
        if (fs.used_pct >= 95.0) {
            score -= 25;
            std::ostringstream ss;
            ss << "Critical disk usage on " << fs.mount << " (" << std::fixed << std::setprecision(1) << fs.used_pct << "%)";
            snap.alerts.push_back(ss.str());
        } else if (fs.used_pct >= 85.0) {
            score -= 12;
            std::ostringstream ss;
            ss << "High disk usage on " << fs.mount << " (" << std::fixed << std::setprecision(1) << fs.used_pct << "%)";
            snap.alerts.push_back(ss.str());
        }
        if (fs.inode_pct >= 90.0) {
            score -= 10;
            std::ostringstream ss;
            ss << "High inode usage on " << fs.mount << " (" << std::fixed << std::setprecision(1) << fs.inode_pct << "%)";
            snap.alerts.push_back(ss.str());
        }
    }

    if (snap.mem_total > 0) {
        double mem_pct = 100.0 * static_cast<double>(snap.mem_used) / static_cast<double>(snap.mem_total);
        if (mem_pct >= 95.0) {
            score -= 20;
            std::ostringstream ss;
            ss << "Critical RAM usage (" << std::fixed << std::setprecision(1) << mem_pct << "%)";
            snap.alerts.push_back(ss.str());
        } else if (mem_pct >= 90.0) {
            score -= 10;
            std::ostringstream ss;
            ss << "High RAM usage (" << std::fixed << std::setprecision(1) << mem_pct << "%)";
            snap.alerts.push_back(ss.str());
        }
    }

    if (snap.cpu_total_pct >= 90.0) {
        score -= 10;
        std::ostringstream ss;
        ss << "High CPU utilization (" << std::fixed << std::setprecision(1) << snap.cpu_total_pct << "%)";
        snap.alerts.push_back(ss.str());
    }

    double max_temp = 0.0;
    std::string hot_label;
    for (const auto& t : snap.temps) {
        if (t.celsius > max_temp) {
            max_temp = t.celsius;
            hot_label = t.label;
        }
    }
    if (max_temp >= 90.0) {
        score -= 20;
        std::ostringstream ss;
        ss << "Critical temperature on " << hot_label << " (" << std::fixed << std::setprecision(1) << max_temp << "°C)";
        snap.alerts.push_back(ss.str());
    } else if (max_temp >= 85.0) {
        score -= 10;
        std::ostringstream ss;
        ss << "High temperature on " << hot_label << " (" << std::fixed << std::setprecision(1) << max_temp << "°C)";
        snap.alerts.push_back(ss.str());
    }

    if (snap.failed_systemd_system > 0) {
        score -= std::min(20, snap.failed_systemd_system * 5);
        snap.alerts.push_back(std::to_string(snap.failed_systemd_system) + " failed system systemd unit(s)");
    }
    if (snap.failed_systemd_user > 0) {
        score -= std::min(15, snap.failed_systemd_user * 5);
        snap.alerts.push_back(std::to_string(snap.failed_systemd_user) + " failed user systemd unit(s)");
    }

    snap.health_score = std::clamp(score, 0, 100);
}

StatusSnapshot build_snapshot_from_samples(const RawProcSample& s1,
                                           const RawProcSample& s2,
                                           bool query_external,
                                           const StatusSnapshot* prev_external = nullptr) {
    StatusSnapshot snap;
    snap.timestamp = config::iso8601_now();

    char hostbuf[256] = {};
    if (::gethostname(hostbuf, sizeof(hostbuf) - 1) == 0) {
        snap.hostname = hostbuf;
    } else {
        snap.hostname = "localhost";
    }
    snap.os_name = read_os_name();

    struct utsname un{};
    if (::uname(&un) == 0) {
        snap.kernel = std::string(un.sysname) + " " + un.release;
    }

    {
        std::ifstream f("/proc/uptime");
        f >> snap.uptime_sec;
    }
    {
        std::ifstream f("/proc/loadavg");
        f >> snap.load_1 >> snap.load_5 >> snap.load_15;
    }

    double dt = std::chrono::duration<double>(s2.ts - s1.ts).count();
    if (dt < 0.001) dt = 0.15;

    auto calc_cpu = [](const CpuJiffies& a, const CpuJiffies& b) -> double {
        uint64_t dtotal = (b.total > a.total) ? (b.total - a.total) : 0;
        uint64_t didle = (b.idle > a.idle) ? (b.idle - a.idle) : 0;
        if (dtotal == 0) return 0.0;
        uint64_t busy = (dtotal > didle) ? (dtotal - didle) : 0;
        return round2(100.0 * static_cast<double>(busy) / static_cast<double>(dtotal));
    };

    snap.cpu_total_pct = calc_cpu(s1.cpu_total, s2.cpu_total);
    size_t ncores = std::min(s1.cpu_cores.size(), s2.cpu_cores.size());
    snap.cpu_cores_pct.reserve(ncores);
    for (size_t i = 0; i < ncores; ++i) {
        snap.cpu_cores_pct.push_back(calc_cpu(s1.cpu_cores[i], s2.cpu_cores[i]));
    }

    read_meminfo(snap);

    uint64_t d_rd = (s2.disk_read_sectors >= s1.disk_read_sectors) ? (s2.disk_read_sectors - s1.disk_read_sectors) : 0;
    uint64_t d_wr = (s2.disk_write_sectors >= s1.disk_write_sectors) ? (s2.disk_write_sectors - s1.disk_write_sectors) : 0;
    snap.disk_read_mb_s = round2((static_cast<double>(d_rd) * 512.0) / (1024.0 * 1024.0) / dt);
    snap.disk_write_mb_s = round2((static_cast<double>(d_wr) * 512.0) / (1024.0 * 1024.0) / dt);

    uint64_t d_rx = (s2.net_rx_bytes >= s1.net_rx_bytes) ? (s2.net_rx_bytes - s1.net_rx_bytes) : 0;
    uint64_t d_tx = (s2.net_tx_bytes >= s1.net_tx_bytes) ? (s2.net_tx_bytes - s1.net_tx_bytes) : 0;
    snap.net_rx_kb_s = round2((static_cast<double>(d_rx) / 1024.0) / dt);
    snap.net_tx_kb_s = round2((static_cast<double>(d_tx) / 1024.0) / dt);

    snap.filesystems = read_filesystems();
    snap.temps = read_temps();

    long clk_tck = ::sysconf(_SC_CLK_TCK);
    if (clk_tck <= 0) clk_tck = 100;
    double max_proc_cpu = 100.0 * static_cast<double>(std::max<size_t>(1, ncores));

    std::vector<ProcessInfo> procs;
    procs.reserve(s2.pid_names.size());
    for (const auto& kv : s2.pid_names) {
        int pid = kv.first;
        ProcessInfo pi;
        pi.pid = pid;
        pi.name = kv.second;
        auto rit = s2.pid_rss.find(pid);
        if (rit != s2.pid_rss.end()) pi.rss_bytes = rit->second;

        auto it1 = s1.pid_ticks.find(pid);
        auto it2 = s2.pid_ticks.find(pid);
        if (it1 != s1.pid_ticks.end() && it2 != s2.pid_ticks.end() && it2->second >= it1->second) {
            double dp = static_cast<double>(it2->second - it1->second);
            pi.cpu_pct = round2(std::clamp(100.0 * dp / (dt * static_cast<double>(clk_tck)), 0.0, max_proc_cpu));
        }
        procs.push_back(std::move(pi));
    }

    auto by_cpu = procs;
    std::sort(by_cpu.begin(), by_cpu.end(), [](const ProcessInfo& a, const ProcessInfo& b) {
        if (a.cpu_pct != b.cpu_pct) return a.cpu_pct > b.cpu_pct;
        return a.rss_bytes > b.rss_bytes;
    });
    if (by_cpu.size() > 10) by_cpu.resize(10);
    snap.top_cpu = std::move(by_cpu);

    auto by_mem = std::move(procs);
    std::sort(by_mem.begin(), by_mem.end(), [](const ProcessInfo& a, const ProcessInfo& b) {
        if (a.rss_bytes != b.rss_bytes) return a.rss_bytes > b.rss_bytes;
        return a.cpu_pct > b.cpu_pct;
    });
    if (by_mem.size() > 10) by_mem.resize(10);
    snap.top_mem = std::move(by_mem);

    if (query_external) {
        read_docker_and_systemd(snap);
    } else if (prev_external) {
        snap.docker_running = prev_external->docker_running;
        snap.docker_total = prev_external->docker_total;
        snap.failed_systemd_system = prev_external->failed_systemd_system;
        snap.failed_systemd_user = prev_external->failed_systemd_user;
    }

    compute_health_and_alerts(snap);
    return snap;
}

StatusSnapshot collect_single_snapshot() {
    auto ext_fut = std::async(std::launch::async, []() {
        StatusSnapshot ext;
        read_docker_and_systemd(ext);
        return ext;
    });
    RawProcSample s1 = take_raw_sample();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    RawProcSample s2 = take_raw_sample();
    StatusSnapshot ext = ext_fut.get();
    return build_snapshot_from_samples(s1, s2, false, &ext);
}

JsonValue snapshot_to_json(const StatusSnapshot& s) {
    JsonValue j = JsonValue::object();
    j.set("timestamp", s.timestamp);
    j.set("hostname", s.hostname);
    j.set("os_name", s.os_name);
    j.set("kernel", s.kernel);
    j.set("uptime_sec", round2(s.uptime_sec));
    j.set("cpu_total_pct", s.cpu_total_pct);

    JsonValue cores = JsonValue::array();
    for (double c : s.cpu_cores_pct) cores.push(c);
    j.set("cpu_cores_pct", std::move(cores));

    j.set("load_1", s.load_1);
    j.set("load_5", s.load_5);
    j.set("load_15", s.load_15);
    j.set("mem_total", s.mem_total);
    j.set("mem_used", s.mem_used);
    j.set("mem_available", s.mem_available);
    j.set("swap_total", s.swap_total);
    j.set("swap_used", s.swap_used);
    j.set("disk_read_mb_s", s.disk_read_mb_s);
    j.set("disk_write_mb_s", s.disk_write_mb_s);
    j.set("net_rx_kb_s", s.net_rx_kb_s);
    j.set("net_tx_kb_s", s.net_tx_kb_s);

    JsonValue fss = JsonValue::array();
    for (const auto& fs : s.filesystems) {
        JsonValue f = JsonValue::object();
        f.set("mount", fs.mount);
        f.set("device", fs.device);
        f.set("fstype", fs.fstype);
        f.set("total_bytes", fs.total_bytes);
        f.set("used_bytes", fs.used_bytes);
        f.set("avail_bytes", fs.avail_bytes);
        f.set("used_pct", fs.used_pct);
        f.set("inode_pct", fs.inode_pct);
        fss.push(std::move(f));
    }
    j.set("filesystems", std::move(fss));

    JsonValue temps = JsonValue::array();
    for (const auto& t : s.temps) {
        JsonValue tj = JsonValue::object();
        tj.set("label", t.label);
        tj.set("celsius", t.celsius);
        temps.push(std::move(tj));
    }
    j.set("temps", std::move(temps));

    auto procs_to_json = [](const std::vector<ProcessInfo>& list) {
        JsonValue arr = JsonValue::array();
        for (const auto& p : list) {
            JsonValue pj = JsonValue::object();
            pj.set("pid", p.pid);
            pj.set("name", p.name);
            pj.set("cpu_pct", p.cpu_pct);
            pj.set("rss_bytes", p.rss_bytes);
            arr.push(std::move(pj));
        }
        return arr;
    };
    j.set("top_cpu", procs_to_json(s.top_cpu));
    j.set("top_mem", procs_to_json(s.top_mem));

    j.set("docker_running", s.docker_running);
    j.set("docker_total", s.docker_total);
    j.set("failed_systemd_system", s.failed_systemd_system);
    j.set("failed_systemd_user", s.failed_systemd_user);
    j.set("health_score", s.health_score);

    JsonValue alerts = JsonValue::array();
    for (const auto& a : s.alerts) alerts.push(a);
    j.set("alerts", std::move(alerts));

    return j;
}

std::string format_uptime(double sec) {
    uint64_t total = static_cast<uint64_t>(std::max(0.0, sec));
    uint64_t days = total / 86400;
    uint64_t hours = (total % 86400) / 3600;
    uint64_t mins = (total % 3600) / 60;
    std::ostringstream ss;
    if (days > 0) ss << days << "d ";
    ss << hours << "h " << mins << "m";
    return ss.str();
}

const char* level_color(double pct) {
    if (pct >= 85.0) return tui::ansi::Red;
    if (pct >= 65.0) return tui::ansi::Yellow;
    return tui::ansi::Green;
}

const char* health_color(int score) {
    if (score >= 85) return tui::ansi::Green;
    if (score >= 60) return tui::ansi::Yellow;
    return tui::ansi::Red;
}

void render_status(std::ostream& out,
                   const StatusSnapshot& s,
                   const std::vector<double>* cpu_hist,
                   const std::vector<double>* mem_hist,
                   const std::vector<double>* disk_hist,
                   const std::vector<double>* net_hist,
                   bool watch_mode) {
    using namespace tui::ansi;
    tui::TermSize ts = tui::term_size();
    int rule_len = std::clamp(ts.cols - 4, 40, 100);

    if (watch_mode) out << Clear;
    out << "\n  " << Cyan << Bold << "◆ Molt System Status" << Reset
        << "  " << White << Bold << s.hostname << Reset
        << Dim << "  •  " << s.os_name << "  •  " << s.kernel << Reset << "\n";
    out << "  " << Dim << "Uptime: " << Reset << format_uptime(s.uptime_sec)
        << "   " << Dim << "Load: " << Reset << std::fixed << std::setprecision(2)
        << s.load_1 << " " << s.load_5 << " " << s.load_15
        << "   " << Dim << "Health: " << Reset
        << health_color(s.health_score) << Bold << s.health_score << "/100" << Reset << "\n";

    out << "  " << Gray;
    for (int i = 0; i < rule_len; ++i) out << "─";
    out << Reset << "\n";

    // CPU & Memory
    double mem_pct = (s.mem_total > 0) ? (100.0 * static_cast<double>(s.mem_used) / static_cast<double>(s.mem_total)) : 0.0;
    out << "  " << Bold << "CPU  " << Reset
        << level_color(s.cpu_total_pct) << tui::bar(s.cpu_total_pct / 100.0, 24) << Reset << " "
        << std::setw(5) << std::fixed << std::setprecision(1) << s.cpu_total_pct << "%";
    if (cpu_hist && !cpu_hist->empty()) {
        out << "  " << Cyan << tui::sparkline(*cpu_hist, 100.0) << Reset;
    } else if (!s.cpu_cores_pct.empty()) {
        out << "  " << Dim << "(" << s.cpu_cores_pct.size() << " cores)" << Reset;
    }
    out << "\n";

    out << "  " << Bold << "RAM  " << Reset
        << level_color(mem_pct) << tui::bar(mem_pct / 100.0, 24) << Reset << " "
        << std::setw(5) << std::fixed << std::setprecision(1) << mem_pct << "%  "
        << Dim << config::human_bytes(s.mem_used) << " / " << config::human_bytes(s.mem_total) << Reset;
    if (mem_hist && !mem_hist->empty()) {
        out << "  " << Magenta << tui::sparkline(*mem_hist, 100.0) << Reset;
    }
    out << "\n";

    if (s.swap_total > 0) {
        double swap_pct = 100.0 * static_cast<double>(s.swap_used) / static_cast<double>(s.swap_total);
        out << "  " << Bold << "SWAP " << Reset
            << level_color(swap_pct) << tui::bar(swap_pct / 100.0, 24) << Reset << " "
            << std::setw(5) << std::fixed << std::setprecision(1) << swap_pct << "%  "
            << Dim << config::human_bytes(s.swap_used) << " / " << config::human_bytes(s.swap_total) << Reset << "\n";
    }

    // I/O & Net
    out << "  " << Bold << "DISK " << Reset
        << Green << "R " << std::fixed << std::setprecision(2) << s.disk_read_mb_s << " MB/s" << Reset
        << "  " << Yellow << "W " << s.disk_write_mb_s << " MB/s" << Reset;
    if (disk_hist && !disk_hist->empty()) {
        out << "   " << Yellow << tui::sparkline(*disk_hist, 0.0) << Reset;
    }
    out << "\n";

    out << "  " << Bold << "NET  " << Reset
        << Cyan << "↓ " << std::fixed << std::setprecision(1) << s.net_rx_kb_s << " KB/s" << Reset
        << "  " << Blue << "↑ " << s.net_tx_kb_s << " KB/s" << Reset;
    if (net_hist && !net_hist->empty()) {
        out << "   " << Blue << tui::sparkline(*net_hist, 0.0) << Reset;
    }
    out << "\n";

    // Services & Temps
    out << "  " << Bold << "SYS  " << Reset;
    if (s.docker_total >= 0) {
        out << "Docker: " << Cyan << s.docker_running << "/" << s.docker_total << " running" << Reset << "   ";
    } else {
        out << Dim << "Docker: unavailable" << Reset << "   ";
    }
    out << "Failed units: "
        << ((s.failed_systemd_system + s.failed_systemd_user) > 0 ? Red : Green)
        << "sys=" << s.failed_systemd_system << " user=" << s.failed_systemd_user << Reset;
    if (!s.temps.empty()) {
        out << "   Peak temp: "
            << (s.temps[0].celsius >= 85.0 ? Red : (s.temps[0].celsius >= 70.0 ? Yellow : Green))
            << std::fixed << std::setprecision(1) << s.temps[0].celsius << "°C" << Reset
            << Dim << " (" << tui::truncate(s.temps[0].label, 20) << ")" << Reset;
    }
    out << "\n\n";

    // Filesystems
    if (!s.filesystems.empty()) {
        out << "  " << Bold << "FILESYSTEMS" << Reset << "\n";
        size_t max_fs = watch_mode ? 5 : s.filesystems.size();
        for (size_t i = 0; i < std::min(s.filesystems.size(), max_fs); ++i) {
            const auto& fs = s.filesystems[i];
            out << "  " << std::left << std::setw(18) << tui::truncate(fs.mount, 17)
                << level_color(fs.used_pct) << tui::bar(fs.used_pct / 100.0, 18) << Reset << " "
                << std::right << std::setw(5) << std::fixed << std::setprecision(1) << fs.used_pct << "%  "
                << std::setw(9) << config::human_bytes(fs.used_bytes) << " / "
                << std::left << std::setw(9) << config::human_bytes(fs.total_bytes)
                << Dim << " (" << fs.fstype << ", inodes " << std::fixed << std::setprecision(0) << fs.inode_pct << "%)" << Reset << "\n";
        }
        out << "\n";
    }

    // Top processes side-by-side
    size_t proc_rows = watch_mode ? 5 : 6;
    out << "  " << Bold << std::left << std::setw(42) << "TOP CPU PROCESSES" << "TOP MEMORY PROCESSES" << Reset << "\n";
    for (size_t i = 0; i < proc_rows; ++i) {
        std::ostringstream left, right;
        if (i < s.top_cpu.size()) {
            const auto& p = s.top_cpu[i];
            left << std::right << std::setw(6) << p.pid << "  "
                 << std::left << std::setw(18) << tui::truncate(p.name, 17) << " "
                 << std::right << std::setw(6) << std::fixed << std::setprecision(1) << p.cpu_pct << "%";
        }
        if (i < s.top_mem.size()) {
            const auto& p = s.top_mem[i];
            right << std::right << std::setw(6) << p.pid << "  "
                  << std::left << std::setw(18) << tui::truncate(p.name, 17) << " "
                  << std::right << std::setw(10) << config::human_bytes(p.rss_bytes);
        }
        out << "  " << std::left << std::setw(42) << left.str() << right.str() << "\n";
    }

    if (!s.alerts.empty()) {
        out << "\n  " << Red << Bold << "ALERTS" << Reset << "\n";
        for (const auto& a : s.alerts) {
            out << "  " << Red << "⚠ " << a << Reset << "\n";
        }
    }

    if (watch_mode) {
        out << "\n  " << Dim << "Live 1s refresh  •  q/Esc: Quit" << Reset << "\n";
    } else {
        out << "\n";
    }
}

} // namespace

JsonValue api_status_snapshot() {
    StatusSnapshot snap = collect_single_snapshot();
    return snapshot_to_json(snap);
}

int cmd_status(const CliOptions& opts) {
    if (opts.json) {
        std::cout << api_status_snapshot().serialize(true) << "\n";
        return 0;
    }

    if (opts.watch && tui::is_tty() && !opts.no_tui) {
        tui::RawModeGuard guard(true);
        if (!guard.active()) {
            StatusSnapshot snap = collect_single_snapshot();
            render_status(std::cout, snap, nullptr, nullptr, nullptr, nullptr, false);
            return 0;
        }

        std::vector<double> cpu_hist;
        std::vector<double> mem_hist;
        std::vector<double> disk_hist;
        std::vector<double> net_hist;

        RawProcSample prev = take_raw_sample();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        RawProcSample cur = take_raw_sample();
        StatusSnapshot snap = build_snapshot_from_samples(prev, cur, true);
        prev = std::move(cur);

        auto push_hist = [](std::vector<double>& v, double x) {
            v.push_back(x);
            if (v.size() > 60) v.erase(v.begin());
        };

        int tick = 0;
        while (true) {
            double mem_pct = (snap.mem_total > 0)
                                 ? (100.0 * static_cast<double>(snap.mem_used) / static_cast<double>(snap.mem_total))
                                 : 0.0;
            push_hist(cpu_hist, snap.cpu_total_pct);
            push_hist(mem_hist, mem_pct);
            push_hist(disk_hist, snap.disk_read_mb_s + snap.disk_write_mb_s);
            push_hist(net_hist, snap.net_rx_kb_s + snap.net_tx_kb_s);

            std::ostringstream frame;
            render_status(frame, snap, &cpu_hist, &mem_hist, &disk_hist, &net_hist, true);
            std::cout << frame.str() << std::flush;

            tui::KeyEvent ev = tui::read_key(1000);
            if (ev.key == tui::Key::Esc || (ev.key == tui::Key::Char && (ev.ch == 'q' || ev.ch == 'Q'))) {
                break;
            }

            ++tick;
            RawProcSample next = take_raw_sample();
            bool poll_ext = (tick % 5 == 0);
            StatusSnapshot next_snap = build_snapshot_from_samples(prev, next, poll_ext, &snap);
            prev = std::move(next);
            snap = std::move(next_snap);
        }
        return 0;
    }

    StatusSnapshot snap = collect_single_snapshot();
    render_status(std::cout, snap, nullptr, nullptr, nullptr, nullptr, false);
    return 0;
}

} // namespace mole::commands
