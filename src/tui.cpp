#include "mole/tui.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace mole::tui {

namespace {

struct termios g_orig_termios{};
std::atomic<bool> g_raw_active{false};
std::atomic<bool> g_alt_active{false};
volatile sig_atomic_t g_signal_received = 0;
struct sigaction g_prev_sigint{};
struct sigaction g_prev_sigterm{};
bool g_sig_installed = false;

void write_all_raw(const char* s) {
    if (!s) return;
    size_t len = std::strlen(s);
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::write(STDOUT_FILENO, s + off, len - off);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
}

void restore_terminal_async_safe() {
    if (g_raw_active.exchange(false)) {
        ::tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios);
        write_all_raw(ansi::ShowCur);
        if (g_alt_active.exchange(false)) {
            write_all_raw(ansi::AltOff);
        }
    }
}

void handle_exit_signal(int sig) {
    g_signal_received = sig;
    restore_terminal_async_safe();
}

} // namespace

bool is_tty() {
    return ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0;
}

TermSize term_size() {
    struct winsize ws{};
    if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        return TermSize{static_cast<int>(ws.ws_col), static_cast<int>(ws.ws_row)};
    }
    return TermSize{100, 30};
}

RawModeGuard::RawModeGuard(bool alt_screen) : alt_screen_(alt_screen) {
    if (!is_tty()) return;
    if (::tcgetattr(STDIN_FILENO, &g_orig_termios) != 0) return;

    struct termios raw = g_orig_termios;
    raw.c_lflag &= static_cast<tcflag_t>(~(ECHO | ICANON));
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;

    if (::tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) return;

    g_signal_received = 0;
    struct sigaction sa{};
    sa.sa_handler = handle_exit_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // Do not set SA_RESTART so poll() wakes cleanly on signal.
    if (::sigaction(SIGINT, &sa, &g_prev_sigint) == 0 &&
        ::sigaction(SIGTERM, &sa, &g_prev_sigterm) == 0) {
        g_sig_installed = true;
    }

    g_raw_active.store(true);
    g_alt_active.store(alt_screen_);
    active_ = true;

    if (alt_screen_) {
        write_all_raw(ansi::AltOn);
    }
    write_all_raw(ansi::HideCur);
}

RawModeGuard::~RawModeGuard() {
    if (!active_) return;
    active_ = false;

    if (g_raw_active.exchange(false)) {
        ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig_termios);
        write_all_raw(ansi::ShowCur);
        if (g_alt_active.exchange(false)) {
            write_all_raw(ansi::AltOff);
        }
    }

    if (g_sig_installed) {
        ::sigaction(SIGINT, &g_prev_sigint, nullptr);
        ::sigaction(SIGTERM, &g_prev_sigterm, nullptr);
        g_sig_installed = false;
    }
}

KeyEvent read_key(int timeout_ms) {
    if (g_signal_received != 0) {
        return KeyEvent{Key::Esc, 0};
    }

    struct pollfd pfd{};
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;

    int rc = ::poll(&pfd, 1, timeout_ms);
    if (rc < 0) {
        if (errno == EINTR && g_signal_received != 0) {
            return KeyEvent{Key::Esc, 0};
        }
        return KeyEvent{Key::None, 0};
    }
    if (rc == 0 || (pfd.revents & POLLIN) == 0) {
        return KeyEvent{Key::None, 0};
    }

    unsigned char ch = 0;
    ssize_t n = ::read(STDIN_FILENO, &ch, 1);
    if (n <= 0) {
        return KeyEvent{Key::None, 0};
    }

    if (ch == '\r' || ch == '\n') return KeyEvent{Key::Enter, '\n'};
    if (ch == ' ') return KeyEvent{Key::Space, ' '};
    if (ch == '\t') return KeyEvent{Key::Tab, '\t'};
    if (ch == 127 || ch == '\b') return KeyEvent{Key::Backspace, '\b'};
    if (ch == 3) return KeyEvent{Key::Esc, 0}; // Ctrl-C

    if (ch == '\033') {
        struct pollfd epfd{};
        epfd.fd = STDIN_FILENO;
        epfd.events = POLLIN;
        if (::poll(&epfd, 1, 25) <= 0 || (epfd.revents & POLLIN) == 0) {
            return KeyEvent{Key::Esc, 0};
        }

        unsigned char seq1 = 0;
        if (::read(STDIN_FILENO, &seq1, 1) <= 0) {
            return KeyEvent{Key::Esc, 0};
        }

        if (seq1 == '[' || seq1 == 'O') {
            if (::poll(&epfd, 1, 25) <= 0 || (epfd.revents & POLLIN) == 0) {
                return KeyEvent{Key::Esc, 0};
            }
            unsigned char seq2 = 0;
            if (::read(STDIN_FILENO, &seq2, 1) <= 0) {
                return KeyEvent{Key::Esc, 0};
            }
            if (seq2 == 'A') return KeyEvent{Key::Up, 0};
            if (seq2 == 'B') return KeyEvent{Key::Down, 0};
            if (seq2 == 'C') return KeyEvent{Key::Right, 0};
            if (seq2 == 'D') return KeyEvent{Key::Left, 0};

            // Drain CSI parameter bytes (e.g. \033[1;5A or \033[3~)
            unsigned char last = seq2;
            for (int i = 0; i < 8 && (last < 0x40 || last > 0x7E); ++i) {
                if (::poll(&epfd, 1, 15) <= 0 || (epfd.revents & POLLIN) == 0) break;
                if (::read(STDIN_FILENO, &last, 1) <= 0) break;
            }
            if (last == 'A') return KeyEvent{Key::Up, 0};
            if (last == 'B') return KeyEvent{Key::Down, 0};
            if (last == 'C') return KeyEvent{Key::Right, 0};
            if (last == 'D') return KeyEvent{Key::Left, 0};
            return KeyEvent{Key::None, 0};
        }
        return KeyEvent{Key::Esc, 0};
    }

    return KeyEvent{Key::Char, static_cast<char>(ch)};
}

std::string bar(double ratio, int width) {
    if (width <= 0) return "";
    double r = std::clamp(ratio, 0.0, 1.0);
    double exact = r * static_cast<double>(width);
    int full = static_cast<int>(exact);
    double frac = exact - static_cast<double>(full);
    if (full > width) full = width;

    std::string out;
    out.reserve(static_cast<size_t>(width) * 3);
    for (int i = 0; i < full; ++i) {
        out += "█";
    }
    int used = full;
    if (used < width && frac >= 0.45) {
        out += "▓";
        ++used;
    }
    for (int i = used; i < width; ++i) {
        out += "░";
    }
    return out;
}

std::string sparkline(const std::vector<double>& values, double max_val) {
    static constexpr const char* kBlocks[8] = {"▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
    if (values.empty()) return "";

    double denom = max_val;
    if (denom <= 0.0) {
        denom = 0.0;
        for (double v : values) {
            if (v > denom) denom = v;
        }
        if (denom <= 0.0) denom = 1.0;
    }

    std::string out;
    out.reserve(values.size() * 3);
    for (double v : values) {
        double r = std::clamp(v / denom, 0.0, 1.0);
        int idx = static_cast<int>(std::lround(r * 7.0));
        idx = std::clamp(idx, 0, 7);
        out += kBlocks[idx];
    }
    return out;
}

std::string truncate(const std::string& s, size_t max_len) {
    if (max_len == 0) return "";

    size_t cp_count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++cp_count;
    }
    if (cp_count <= max_len) return s;
    if (max_len == 1) return "…";

    size_t keep = max_len - 1;
    size_t seen = 0;
    size_t byte_end = 0;
    while (byte_end < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[byte_end]);
        if ((c & 0xC0) != 0x80) {
            if (seen == keep) break;
            ++seen;
        }
        ++byte_end;
    }
    return s.substr(0, byte_end) + "…";
}

bool confirm_prompt(const std::string& question, bool default_yes) {
    if (!is_tty()) return false;

    std::cout << ansi::Yellow << "? " << ansi::Reset << ansi::Bold << question << ansi::Reset
              << ansi::Dim << (default_yes ? " [Y/n] " : " [y/N] ") << ansi::Reset << std::flush;

    std::string line;
    if (!std::getline(std::cin, line)) return false;

    size_t first = line.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return default_yes;
    char c = line[first];
    if (c == 'y' || c == 'Y') return true;
    if (c == 'n' || c == 'N') return false;
    return default_yes;
}

std::string prompt_line(const std::string& question, const std::string& default_val) {
    if (!is_tty()) return default_val;

    std::cout << ansi::Cyan << "? " << ansi::Reset << ansi::Bold << question << ansi::Reset;
    if (!default_val.empty()) {
        std::cout << ansi::Dim << " [" << default_val << "]" << ansi::Reset;
    }
    std::cout << ": " << std::flush;

    std::string line;
    if (!std::getline(std::cin, line)) return "";
    size_t a = line.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return default_val;
    size_t b = line.find_last_not_of(" \t\r\n");
    return line.substr(a, b - a + 1);
}

namespace {

size_t utf8_display_len(const std::string& s) {
    size_t cp = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++cp;
    }
    return cp;
}

std::string to_lower_ascii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

int find_next_selectable(const std::vector<MenuItem>& items, int start, int dir) {
    int n = static_cast<int>(items.size());
    if (n == 0) return -1;
    int idx = ((start % n) + n) % n;
    for (int step = 0; step < n; ++step) {
        if (!items[idx].is_header) return idx;
        idx = (idx + dir + n) % n;
    }
    return -1;
}

} // namespace

int interactive_menu_rich(const std::string& title,
                          const std::string& subtitle,
                          const std::vector<MenuItem>& items,
                          const std::vector<std::string>& banner,
                          int initial_sel,
                          bool allow_back,
                          const std::string& footer_hint) {
    if (!is_tty() || items.empty()) return -1;

    int first_sel = find_next_selectable(items, std::clamp(initial_sel, 0, static_cast<int>(items.size()) - 1), 1);
    if (first_sel < 0) return -1;

    RawModeGuard guard(true);
    if (!guard.active()) return -1;

    // Map selectable items to quick-jump indices 1..9
    std::vector<int> selectable_indices;
    selectable_indices.reserve(items.size());
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        if (!items[i].is_header) selectable_indices.push_back(i);
    }

    int sel = first_sel;
    int scroll = 0;
    const int n = static_cast<int>(items.size());
    bool dirty = true;
    TermSize prev_ts{0, 0};

    while (true) {
        TermSize ts = term_size();
        if (ts.cols != prev_ts.cols || ts.rows != prev_ts.rows) {
            dirty = true;
            prev_ts = ts;
        }

        if (dirty) {
            dirty = false;
            bool show_banner = !banner.empty() && ts.cols >= 62 && ts.rows >= 20;
            int header_rows = 6 + (show_banner ? static_cast<int>(banner.size()) + 1 : 0);
            int visible = std::max(5, ts.rows - header_rows - 3);

            if (sel < scroll) scroll = sel;
            if (sel >= scroll + visible) scroll = sel - visible + 1;
            // Include section header directly above sel when scrolling up
            if (sel > 0 && items[sel - 1].is_header && scroll == sel) {
                scroll = sel - 1;
            }
            scroll = std::clamp(scroll, 0, std::max(0, n - visible));

            std::ostringstream out;
            out << ansi::Clear;

            int rule_len = std::clamp(ts.cols - 4, 24, 84);
            if (show_banner) {
                out << "\n";
                for (const auto& bl : banner) {
                    out << "  " << ansi::Cyan << ansi::Bold << bl << ansi::Reset << "\n";
                }
                out << "\n";
            } else {
                out << "\n";
            }

            out << "  " << ansi::Cyan << ansi::Bold << "◆ "
                << truncate(title, static_cast<size_t>(std::max(10, ts.cols - 6)))
                << ansi::Reset << "\n";
            if (!subtitle.empty()) {
                out << "  " << ansi::Dim << truncate(subtitle, static_cast<size_t>(std::max(10, ts.cols - 6)))
                    << ansi::Reset << "\n";
            }
            out << "  " << ansi::Gray;
            for (int i = 0; i < rule_len; ++i) out << "─";
            out << ansi::Reset << "\n";

            size_t max_label = 0;
            for (const auto& item : items) {
                if (!item.is_header) {
                    size_t len = utf8_display_len(item.label);
                    if (!item.badge.empty()) len += utf8_display_len(item.badge) + 1;
                    max_label = std::max(max_label, len);
                }
            }
            size_t label_col = std::clamp<size_t>(max_label + 2, 18, 32);

            int end_idx = std::min(n, scroll + visible);
            for (int i = scroll; i < end_idx; ++i) {
                const auto& it = items[i];
                if (it.is_header) {
                    if (i > scroll) out << "\n";
                    out << "  " << ansi::Dim << ansi::Bold
                        << truncate(it.label, static_cast<size_t>(std::max(10, ts.cols - 6)))
                        << ansi::Reset << "\n";
                    continue;
                }

                // Compute 1..9 quick key badge if applicable
                int jump_num = -1;
                for (size_t k = 0; k < selectable_indices.size() && k < 9; ++k) {
                    if (selectable_indices[k] == i) {
                        jump_num = static_cast<int>(k) + 1;
                        break;
                    }
                }

                bool is_sel = (i == sel);
                std::string label_txt = it.label;
                if (!it.badge.empty()) {
                    label_txt += " " + it.badge;
                }
                std::string trunc_lbl = truncate(label_txt, label_col);
                size_t disp_len = utf8_display_len(trunc_lbl);
                size_t pad = (label_col > disp_len) ? (label_col - disp_len) : 1;
                int desc_max = std::max(10, ts.cols - static_cast<int>(label_col) - 14);
                std::string desc = truncate(it.desc, static_cast<size_t>(desc_max));

                std::string num_str = (jump_num > 0) ? (std::to_string(jump_num) + ".") : "  ";
                if (is_sel) {
                    out << "  " << ansi::Cyan << ansi::Bold << "▸ " << num_str << " "
                        << (it.disabled ? ansi::Dim : ansi::White) << trunc_lbl << ansi::Reset;
                    out << std::string(pad, ' ')
                        << (it.disabled ? ansi::Gray : ansi::Cyan) << desc << ansi::Reset << "\n";
                } else {
                    out << "    " << ansi::Dim << num_str << " " << ansi::Reset
                        << (it.disabled ? ansi::Gray : ansi::White) << trunc_lbl << ansi::Reset;
                    out << std::string(pad, ' ') << ansi::Dim << desc << ansi::Reset << "\n";
                }
            }

            out << "\n  " << ansi::Gray;
            for (int i = 0; i < rule_len; ++i) out << "─";
            out << ansi::Reset << "\n";
            std::string hint = !footer_hint.empty()
                ? footer_hint
                : (allow_back
                    ? "↑/↓ j/k: Move   Enter/→: Select   1-9: Jump   ←/BS/Esc: Back   q: Back"
                    : "↑/↓ j/k: Move   Enter/→: Open   1-9: Quick jump   g/G: Top/End   q/Esc: Quit");
            out << "  " << ansi::Dim << truncate(hint, static_cast<size_t>(std::max(16, ts.cols - 4)))
                << ansi::Reset << "\n";

            std::cout << out.str() << std::flush;
        }

        KeyEvent ev = read_key(250);
        if (ev.key == Key::None) continue;

        if (ev.key == Key::Up || (ev.key == Key::Char && ev.ch == 'k')) {
            int next = find_next_selectable(items, (sel - 1 + n) % n, -1);
            if (next >= 0 && next != sel) { sel = next; dirty = true; }
        } else if (ev.key == Key::Down || (ev.key == Key::Char && ev.ch == 'j')) {
            int next = find_next_selectable(items, (sel + 1) % n, 1);
            if (next >= 0 && next != sel) { sel = next; dirty = true; }
        } else if (ev.key == Key::Char && ev.ch == 'g') {
            int first = find_next_selectable(items, 0, 1);
            if (first >= 0 && first != sel) { sel = first; dirty = true; }
        } else if (ev.key == Key::Char && ev.ch == 'G') {
            int last = find_next_selectable(items, n - 1, -1);
            if (last >= 0 && last != sel) { sel = last; dirty = true; }
        } else if (ev.key == Key::Enter || ev.key == Key::Right || (ev.key == Key::Char && ev.ch == 'l')) {
            if (!items[sel].disabled) return sel;
        } else if (ev.key == Key::Esc || (ev.key == Key::Char && (ev.ch == 'q' || ev.ch == 'Q'))) {
            return -1;
        } else if (allow_back && (ev.key == Key::Left || ev.key == Key::Backspace || (ev.key == Key::Char && ev.ch == 'h'))) {
            return -1;
        } else if (ev.key == Key::Char && ev.ch >= '1' && ev.ch <= '9') {
            size_t k = static_cast<size_t>(ev.ch - '1');
            if (k < selectable_indices.size()) {
                int idx = selectable_indices[k];
                if (!items[idx].disabled) return idx;
            }
        }
    }
}

int interactive_menu(const std::string& title,
                     const std::string& subtitle,
                     const std::vector<std::pair<std::string, std::string>>& items) {
    std::vector<MenuItem> rich;
    rich.reserve(items.size());
    for (const auto& p : items) {
        rich.push_back(MenuItem{p.first, p.second, "", false, false});
    }
    return interactive_menu_rich(title, subtitle, rich, {}, 0, false, "");
}

int interactive_filter_menu(const std::string& title,
                            const std::string& subtitle,
                            const std::vector<MenuItem>& items) {
    if (!is_tty() || items.empty()) return -1;

    RawModeGuard guard(true);
    if (!guard.active()) return -1;

    std::string query;
    std::vector<int> filtered;
    auto rebuild_filter = [&]() {
        filtered.clear();
        std::string ql = to_lower_ascii(query);
        for (int i = 0; i < static_cast<int>(items.size()); ++i) {
            if (items[i].is_header) continue;
            if (ql.empty()) {
                filtered.push_back(i);
            } else {
                std::string hay = to_lower_ascii(items[i].label + " " + items[i].badge + " " + items[i].desc);
                if (hay.find(ql) != std::string::npos) {
                    filtered.push_back(i);
                }
            }
        }
    };
    rebuild_filter();

    int sel = 0;
    int scroll = 0;
    std::string notice;
    bool dirty = true;
    TermSize prev_ts{0, 0};

    while (true) {
        TermSize ts = term_size();
        if (ts.cols != prev_ts.cols || ts.rows != prev_ts.rows) {
            dirty = true;
            prev_ts = ts;
        }

        if (dirty) {
            dirty = false;
            int n_filt = static_cast<int>(filtered.size());
            if (n_filt == 0) {
                sel = 0;
                scroll = 0;
            } else {
                sel = std::clamp(sel, 0, n_filt - 1);
            }

            int visible = std::max(5, ts.rows - 10);
            if (sel < scroll) scroll = sel;
            if (sel >= scroll + visible) scroll = sel - visible + 1;
            scroll = std::clamp(scroll, 0, std::max(0, n_filt - visible));

            int rule_len = std::clamp(ts.cols - 4, 24, 96);
            std::ostringstream out;
            out << ansi::Clear;
            out << "\n  " << ansi::Cyan << ansi::Bold << "◆ "
                << truncate(title, static_cast<size_t>(std::max(10, ts.cols - 20))) << ansi::Reset
                << "  " << ansi::Dim << "(" << n_filt << "/" << items.size() << ")" << ansi::Reset << "\n";
            if (!subtitle.empty()) {
                out << "  " << ansi::Dim << truncate(subtitle, static_cast<size_t>(std::max(10, ts.cols - 6)))
                    << ansi::Reset << "\n";
            }
            out << "  " << ansi::Cyan << "Filter: " << ansi::Reset << ansi::White << ansi::Bold
                << query << ansi::Cyan << "▌" << ansi::Reset << "\n";

            out << "  " << ansi::Gray;
            for (int i = 0; i < rule_len; ++i) out << "─";
            out << ansi::Reset << "\n";

            if (n_filt == 0) {
                out << "\n    " << ansi::Dim << "(no matching entries — press Backspace or Esc to clear filter)"
                    << ansi::Reset << "\n";
            } else {
                size_t badge_col = 12;
                size_t label_col = std::clamp<size_t>(static_cast<size_t>(ts.cols / 3), 18, 34);
                int end_idx = std::min(n_filt, scroll + visible);
                for (int i = scroll; i < end_idx; ++i) {
                    const auto& it = items[filtered[i]];
                    bool is_cur = (i == sel);

                    std::string bdg = truncate(it.badge, badge_col);
                    size_t bdg_pad = (badge_col > utf8_display_len(bdg)) ? (badge_col - utf8_display_len(bdg)) : 1;
                    std::string lbl = truncate(it.label, label_col);
                    size_t lbl_pad = (label_col > utf8_display_len(lbl)) ? (label_col - utf8_display_len(lbl)) : 1;
                    int desc_max = std::max(10, ts.cols - static_cast<int>(badge_col + label_col) - 10);
                    std::string dsc = truncate(it.desc, static_cast<size_t>(desc_max));

                    out << "  ";
                    if (is_cur) {
                        out << ansi::Cyan << ansi::Bold << "▸ " << ansi::Reset;
                    } else {
                        out << "  ";
                    }
                    out << ansi::Dim << bdg << std::string(bdg_pad, ' ') << ansi::Reset;
                    if (it.disabled) {
                        out << ansi::Gray << lbl << std::string(lbl_pad, ' ') << ansi::Red << dsc << ansi::Reset << "\n";
                    } else if (is_cur) {
                        out << ansi::White << ansi::Bold << lbl << ansi::Reset
                            << std::string(lbl_pad, ' ') << ansi::Cyan << dsc << ansi::Reset << "\n";
                    } else {
                        out << ansi::White << lbl << ansi::Reset
                            << std::string(lbl_pad, ' ') << ansi::Dim << dsc << ansi::Reset << "\n";
                    }
                }
            }

            out << "\n  " << ansi::Gray;
            for (int i = 0; i < rule_len; ++i) out << "─";
            out << ansi::Reset << "\n";
            if (!notice.empty()) {
                out << "  " << ansi::Yellow << notice << ansi::Reset << "\n";
            }
            out << "  " << ansi::Dim
                << "Type to filter   ↑/↓: Move   Enter: Select   Backspace: Erase   Esc: Clear/Cancel"
                << ansi::Reset << "\n";

            std::cout << out.str() << std::flush;
        }

        KeyEvent ev = read_key(250);
        if (ev.key == Key::None) continue;

        notice.clear();
        int n_filt = static_cast<int>(filtered.size());

        if (ev.key == Key::Up) {
            if (n_filt > 0) { sel = (sel - 1 + n_filt) % n_filt; dirty = true; }
        } else if (ev.key == Key::Down || ev.key == Key::Tab) {
            if (n_filt > 0) { sel = (sel + 1) % n_filt; dirty = true; }
        } else if (ev.key == Key::Enter) {
            if (n_filt > 0) {
                int orig_idx = filtered[sel];
                if (items[orig_idx].disabled) {
                    notice = "Protected essential package — cannot be uninstalled by Molt.";
                    dirty = true;
                } else {
                    return orig_idx;
                }
            }
        } else if (ev.key == Key::Esc) {
            if (!query.empty()) {
                query.clear();
                rebuild_filter();
                sel = 0;
                scroll = 0;
                dirty = true;
            } else {
                return -1;
            }
        } else if (ev.key == Key::Backspace) {
            if (!query.empty()) {
                query.pop_back();
                rebuild_filter();
                sel = 0;
                scroll = 0;
                dirty = true;
            }
        } else if (ev.key == Key::Char && static_cast<unsigned char>(ev.ch) >= 32 &&
                   static_cast<unsigned char>(ev.ch) < 127) {
            query.push_back(ev.ch);
            rebuild_filter();
            sel = 0;
            scroll = 0;
            dirty = true;
        } else if (ev.key == Key::Space) {
            query.push_back(' ');
            rebuild_filter();
            sel = 0;
            scroll = 0;
            dirty = true;
        }
    }
}

std::vector<bool> interactive_checklist(const std::string& title,
                                        const std::vector<std::string>& labels,
                                        const std::vector<bool>& initial_selected) {
    if (!is_tty() || labels.empty()) return {};

    std::vector<bool> selected = initial_selected;
    selected.resize(labels.size(), false);

    RawModeGuard guard(true);
    if (!guard.active()) return {};

    int sel = 0;
    int scroll = 0;
    const int n = static_cast<int>(labels.size());
    bool dirty = true;
    TermSize prev_ts{0, 0};

    while (true) {
        TermSize ts = term_size();
        if (ts.cols != prev_ts.cols || ts.rows != prev_ts.rows) {
            dirty = true;
            prev_ts = ts;
        }

        if (dirty) {
            dirty = false;
            int visible = std::max(5, ts.rows - 8);
            if (sel < scroll) scroll = sel;
            if (sel >= scroll + visible) scroll = sel - visible + 1;
            scroll = std::clamp(scroll, 0, std::max(0, n - visible));

            int count_on = 0;
            for (bool b : selected) {
                if (b) ++count_on;
            }

            std::ostringstream out;
            out << ansi::Clear;
            out << "\n  " << ansi::Cyan << ansi::Bold << "◆ "
                << truncate(title, static_cast<size_t>(std::max(10, ts.cols - 22))) << ansi::Reset
                << "  " << ansi::Dim << "(" << count_on << "/" << n << " selected)" << ansi::Reset << "\n";

            int rule_len = std::clamp(ts.cols - 4, 20, 76);
            out << "  " << ansi::Gray;
            for (int i = 0; i < rule_len; ++i) out << "─";
            out << ansi::Reset << "\n\n";

            int max_label = std::max(12, ts.cols - 12);
            int end_idx = std::min(n, scroll + visible);
            for (int i = scroll; i < end_idx; ++i) {
                bool is_cur = (i == sel);
                bool is_on = selected[i];
                std::string label = truncate(labels[i], static_cast<size_t>(max_label));

                out << "  ";
                if (is_cur) {
                    out << ansi::Cyan << ansi::Bold << "▸ " << ansi::Reset;
                } else {
                    out << "  ";
                }
                if (is_on) {
                    out << ansi::Green << "[✓] " << ansi::Reset;
                } else {
                    out << ansi::Gray << "[ ] " << ansi::Reset;
                }
                if (is_cur) {
                    out << ansi::White << ansi::Bold << label << ansi::Reset << "\n";
                } else {
                    out << (is_on ? ansi::White : ansi::Dim) << label << ansi::Reset << "\n";
                }
            }

            out << "\n  " << ansi::Gray;
            for (int i = 0; i < rule_len; ++i) out << "─";
            out << ansi::Reset << "\n";
            out << "  " << ansi::Dim << "↑/↓ j/k: Move   Space: Toggle   a: All   n: None   Enter: Confirm   q/Esc: Cancel"
                << ansi::Reset << "\n";

            std::cout << out.str() << std::flush;
        }

        KeyEvent ev = read_key(250);
        if (ev.key == Key::None) continue;

        if (ev.key == Key::Up || (ev.key == Key::Char && ev.ch == 'k')) {
            sel = (sel - 1 + n) % n;
            dirty = true;
        } else if (ev.key == Key::Down || (ev.key == Key::Char && ev.ch == 'j')) {
            sel = (sel + 1) % n;
            dirty = true;
        } else if (ev.key == Key::Space) {
            selected[sel] = !selected[sel];
            dirty = true;
        } else if (ev.key == Key::Char && ev.ch == 'a') {
            std::fill(selected.begin(), selected.end(), true);
            dirty = true;
        } else if (ev.key == Key::Char && ev.ch == 'n') {
            std::fill(selected.begin(), selected.end(), false);
            dirty = true;
        } else if (ev.key == Key::Enter) {
            return selected;
        } else if (ev.key == Key::Esc || (ev.key == Key::Char && (ev.ch == 'q' || ev.ch == 'Q'))) {
            return {};
        }
    }
}

} // namespace mole::tui
