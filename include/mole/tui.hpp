#pragma once

#include <string>
#include <utility>
#include <vector>

namespace mole::tui {

namespace ansi {
inline constexpr const char* Reset   = "\033[0m";
inline constexpr const char* Bold    = "\033[1m";
inline constexpr const char* Dim     = "\033[2m";
inline constexpr const char* Red     = "\033[31m";
inline constexpr const char* Green   = "\033[32m";
inline constexpr const char* Yellow  = "\033[33m";
inline constexpr const char* Blue    = "\033[34m";
inline constexpr const char* Magenta = "\033[35m";
inline constexpr const char* Cyan    = "\033[36m";
inline constexpr const char* White   = "\033[97m";
inline constexpr const char* Gray    = "\033[90m";
inline constexpr const char* Clear   = "\033[2J\033[H";
inline constexpr const char* HideCur = "\033[?25l";
inline constexpr const char* ShowCur = "\033[?25h";
inline constexpr const char* AltOn   = "\033[?1049h";
inline constexpr const char* AltOff  = "\033[?1049l";
} // namespace ansi

enum class Key {
    None,
    Up,
    Down,
    Left,
    Right,
    Enter,
    Space,
    Backspace,
    Esc,
    Tab,
    Char
};

struct KeyEvent {
    Key key = Key::None;
    char ch = 0;
};

struct TermSize {
    int cols = 100;
    int rows = 30;
};

bool is_tty();
TermSize term_size();

class RawModeGuard {
public:
    explicit RawModeGuard(bool alt_screen = true);
    ~RawModeGuard();
    RawModeGuard(const RawModeGuard&) = delete;
    RawModeGuard& operator=(const RawModeGuard&) = delete;
    bool active() const { return active_; }

private:
    bool active_ = false;
    bool alt_screen_ = false;
};

KeyEvent read_key(int timeout_ms = -1);

std::string bar(double ratio, int width = 24);
std::string sparkline(const std::vector<double>& values, double max_val = 100.0);
std::string truncate(const std::string& s, size_t max_len);

bool confirm_prompt(const std::string& question, bool default_yes = false);

std::string prompt_line(const std::string& question, const std::string& default_val = "");

struct MenuItem {
    std::string label{};
    std::string desc{};
    std::string badge{};
    bool is_header = false;
    bool disabled = false;
};

// Returns selected index or -1 on quit/cancel.
int interactive_menu(const std::string& title,
                     const std::string& subtitle,
                     const std::vector<std::pair<std::string, std::string>>& items);

// Rich navigable menu with optional ASCII banner, section headers, badges, and Back support.
// Returns selected index into `items`, or -1 on quit/back.
int interactive_menu_rich(const std::string& title,
                          const std::string& subtitle,
                          const std::vector<MenuItem>& items,
                          const std::vector<std::string>& banner = {},
                          int initial_sel = 0,
                          bool allow_back = false,
                          const std::string& footer_hint = "");

// Searchable/filterable picker. Typing filters live; Enter selects original index into `items`,
// Esc clears query or cancels (-1).
int interactive_filter_menu(const std::string& title,
                            const std::string& subtitle,
                            const std::vector<MenuItem>& items);

// Returns vector of booleans for selected items; returns empty vector if cancelled.
std::vector<bool> interactive_checklist(const std::string& title,
                                        const std::vector<std::string>& labels,
                                        const std::vector<bool>& initial_selected);

} // namespace mole::tui
