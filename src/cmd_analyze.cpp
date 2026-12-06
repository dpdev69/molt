#include "mole/commands.hpp"
#include "mole/config.hpp"
#include "mole/fs_fast.hpp"
#include "mole/history.hpp"
#include "mole/safety.hpp"
#include "mole/tui.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <unordered_map>

namespace mole::commands {

namespace {

enum class SortMode { SizeDesc, FilesDesc, NameAsc };

void collect_prev_sizes(const JsonValue& node, std::unordered_map<std::string, uint64_t>& out) {
    if (!node.is_object()) return;
    if (node.has("root") && node.has("total_bytes")) {
        out[node.get("root").as_string()] = static_cast<uint64_t>(std::max<int64_t>(0, node.get("total_bytes").as_int()));
    } else if (node.has("path") && node.has("bytes")) {
        out[node.get("path").as_string()] = static_cast<uint64_t>(std::max<int64_t>(0, node.get("bytes").as_int()));
    }
    const JsonValue& children = node.get("children");
    if (children.is_array()) {
        for (const auto& c : children.as_array()) {
            collect_prev_sizes(c, out);
        }
    }
}

std::vector<int> sorted_children(const TreeResult& tree, int node_idx, SortMode mode) {
    if (node_idx < 0 || static_cast<size_t>(node_idx) >= tree.nodes.size()) return {};
    std::vector<int> kids = tree.nodes[node_idx].children;
    std::sort(kids.begin(), kids.end(), [&](int a, int b) {
        const TreeNode& na = tree.nodes[a];
        const TreeNode& nb = tree.nodes[b];
        if (mode == SortMode::SizeDesc) {
            if (na.bytes != nb.bytes) return na.bytes > nb.bytes;
            return na.name < nb.name;
        }
        if (mode == SortMode::FilesDesc) {
            if (na.files != nb.files) return na.files > nb.files;
            if (na.bytes != nb.bytes) return na.bytes > nb.bytes;
            return na.name < nb.name;
        }
        if (na.is_dir != nb.is_dir) return na.is_dir > nb.is_dir;
        return na.name < nb.name;
    });
    return kids;
}

JsonValue build_children_json(const TreeResult& tree,
                              int node_idx,
                              int depth,
                              int max_depth,
                              int top_n,
                              bool with_diff,
                              bool has_prev,
                              const std::unordered_map<std::string, uint64_t>& prev_sizes) {
    JsonValue arr = JsonValue::array();
    if (node_idx < 0 || static_cast<size_t>(node_idx) >= tree.nodes.size()) return arr;

    const TreeNode& parent = tree.nodes[node_idx];
    uint64_t parent_bytes = parent.bytes;
    auto kids = sorted_children(tree, node_idx, SortMode::SizeDesc);
    if (static_cast<int>(kids.size()) > top_n) {
        kids.resize(static_cast<size_t>(top_n));
    }

    for (int cidx : kids) {
        const TreeNode& n = tree.nodes[cidx];
        double pct = (parent_bytes > 0)
                         ? (100.0 * static_cast<double>(n.bytes) / static_cast<double>(parent_bytes))
                         : 0.0;
        pct = std::round(pct * 100.0) / 100.0;

        int64_t delta = 0;
        if (with_diff && has_prev) {
            auto it = prev_sizes.find(n.path);
            if (it != prev_sizes.end()) {
                delta = static_cast<int64_t>(n.bytes) - static_cast<int64_t>(it->second);
            } else {
                delta = static_cast<int64_t>(n.bytes);
            }
        }

        JsonValue item = JsonValue::object();
        item.set("name", n.name);
        item.set("path", n.path);
        item.set("bytes", n.bytes);
        item.set("files", n.files);
        item.set("is_dir", n.is_dir);
        item.set("pct", pct);
        item.set("mtime", n.mtime);
        item.set("delta_bytes", delta);

        if (depth < max_depth && !n.children.empty()) {
            item.set("children",
                     build_children_json(tree, cidx, depth + 1, max_depth, top_n, with_diff, has_prev, prev_sizes));
        } else {
            item.set("children", JsonValue::array());
        }
        arr.push(std::move(item));
    }
    return arr;
}

JsonValue tree_to_json(const TreeResult& tree,
                       int max_depth,
                       int top_n,
                       bool with_diff,
                       bool has_prev,
                       const std::unordered_map<std::string, uint64_t>& prev_sizes) {
    JsonValue out = JsonValue::object();
    out.set("root", tree.root);
    out.set("total_bytes", tree.total_bytes);
    out.set("total_files", tree.total_files);
    out.set("total_dirs", tree.total_dirs);
    out.set("elapsed_ms", std::round(tree.elapsed_ms * 100.0) / 100.0);
    out.set("incomplete", tree.incomplete);
    if (!tree.nodes.empty()) {
        out.set("children", build_children_json(tree, 0, 1, max_depth, top_n, with_diff, has_prev, prev_sizes));
    } else {
        out.set("children", JsonValue::array());
    }
    return out;
}

std::string format_delta(int64_t delta) {
    if (delta == 0) return "";
    if (delta > 0) {
        return std::string(tui::ansi::Red) + "+" + config::human_bytes(static_cast<uint64_t>(delta)) + tui::ansi::Reset;
    }
    return std::string(tui::ansi::Green) + "-" + config::human_bytes(static_cast<uint64_t>(-delta)) + tui::ansi::Reset;
}

const char* pct_color(double pct) {
    if (pct >= 50.0) return tui::ansi::Red;
    if (pct >= 20.0) return tui::ansi::Yellow;
    if (pct >= 5.0) return tui::ansi::Cyan;
    return tui::ansi::Green;
}

const char* sort_label(SortMode m) {
    switch (m) {
        case SortMode::SizeDesc: return "size";
        case SortMode::FilesDesc: return "files";
        case SortMode::NameAsc: return "name";
    }
    return "size";
}

void print_non_interactive_table(const TreeResult& tree,
                                 int top_n,
                                 bool show_diff,
                                 bool has_prev,
                                 const std::unordered_map<std::string, uint64_t>& prev_sizes) {
    using namespace tui::ansi;
    std::cout << "\n" << Cyan << Bold << "◆ Disk Analysis: " << White << tree.root << Reset << "\n";
    std::cout << "  " << Bold << config::human_bytes(tree.total_bytes) << Reset
              << Dim << "  •  " << tree.total_files << " files  •  " << tree.total_dirs << " dirs  •  "
              << std::fixed << std::setprecision(1) << tree.elapsed_ms << " ms" << Reset;
    if (tree.incomplete) {
        std::cout << "  " << Yellow << "[incomplete: some paths unreadable]" << Reset;
    }
    std::cout << "\n\n";

    if (tree.nodes.empty() || tree.nodes[0].children.empty()) {
        std::cout << "  " << Dim << "(empty directory)" << Reset << "\n\n";
        return;
    }

    auto kids = sorted_children(tree, 0, SortMode::SizeDesc);
    if (static_cast<int>(kids.size()) > top_n) {
        kids.resize(static_cast<size_t>(top_n));
    }

    uint64_t total = tree.nodes[0].bytes;
    std::cout << "  " << Dim
              << std::left << std::setw(22) << "USAGE"
              << std::right << std::setw(7) << "PCT"
              << std::setw(12) << "SIZE"
              << std::setw(10) << "FILES"
              << "  PATH" << Reset << "\n";
    std::cout << "  " << Gray << std::string(78, '-') << Reset << "\n";

    for (int cidx : kids) {
        const TreeNode& n = tree.nodes[cidx];
        double pct = (total > 0) ? (100.0 * static_cast<double>(n.bytes) / static_cast<double>(total)) : 0.0;
        const char* col = pct_color(pct);

        std::ostringstream pct_ss;
        pct_ss << std::fixed << std::setprecision(1) << pct << "%";

        std::string display_path = n.name + (n.is_dir ? "/" : "");
        std::string delta_str;
        if (show_diff && has_prev) {
            auto it = prev_sizes.find(n.path);
            int64_t delta = (it != prev_sizes.end())
                                ? (static_cast<int64_t>(n.bytes) - static_cast<int64_t>(it->second))
                                : static_cast<int64_t>(n.bytes);
            if (delta != 0) delta_str = "  " + format_delta(delta);
        }

        std::cout << "  " << col << tui::bar(pct / 100.0, 20) << Reset << "  "
                  << std::right << std::setw(7) << pct_ss.str()
                  << std::setw(12) << config::human_bytes(n.bytes)
                  << std::setw(10) << n.files << "  "
                  << (n.is_dir ? Cyan : White) << display_path << Reset << delta_str << "\n";
    }
    std::cout << "\n";
}

struct TreeFrame {
    TreeResult tree;
    int node_idx = 0;
    int sel = 0;
    int scroll = 0;
};

int run_interactive_analyzer(TreeResult initial_tree,
                             int max_depth,
                             int top_n,
                             bool with_diff,
                             bool has_prev,
                             const std::unordered_map<std::string, uint64_t>& prev_sizes) {
    using namespace tui::ansi;
    tui::RawModeGuard guard(true);
    if (!guard.active()) return 1;

    std::vector<TreeFrame> stack;
    stack.push_back(TreeFrame{std::move(initial_tree), 0, 0, 0});

    SortMode sort_mode = SortMode::SizeDesc;
    std::string status_msg;
    bool status_err = false;
    bool confirm_trash = false;
    bool dirty = true;
    tui::TermSize prev_ts{0, 0};

    while (!stack.empty()) {
        TreeFrame& frame = stack.back();
        if (frame.tree.nodes.empty()) break;
        TreeNode& cur = frame.tree.nodes[frame.node_idx];
        std::vector<int> kids = sorted_children(frame.tree, frame.node_idx, sort_mode);
        int n_kids = static_cast<int>(kids.size());

        if (n_kids == 0) {
            frame.sel = 0;
            frame.scroll = 0;
        } else {
            frame.sel = std::clamp(frame.sel, 0, n_kids - 1);
        }

        tui::TermSize ts = tui::term_size();
        if (ts.cols != prev_ts.cols || ts.rows != prev_ts.rows) {
            dirty = true;
            prev_ts = ts;
        }

        if (dirty) {
            dirty = false;
            int visible = std::max(5, ts.rows - 9);
            if (frame.sel < frame.scroll) frame.scroll = frame.sel;
            if (frame.sel >= frame.scroll + visible) frame.scroll = frame.sel - visible + 1;
            frame.scroll = std::clamp(frame.scroll, 0, std::max(0, n_kids - visible));

            std::ostringstream out;
        out << Clear;
        out << "\n  " << Cyan << Bold << "◆ Molt Disk Analyzer" << Reset
            << "  " << Dim << "[" << sort_label(sort_mode) << "]  "
            << std::fixed << std::setprecision(1) << frame.tree.elapsed_ms << " ms" << Reset << "\n";
        out << "  " << White << Bold
            << tui::truncate(cur.path, static_cast<size_t>(std::max(16, ts.cols - 34))) << Reset
            << "  " << Yellow << config::human_bytes(cur.bytes) << Reset
            << Dim << " (" << cur.files << " files)" << Reset << "\n";

        int rule_len = std::clamp(ts.cols - 4, 24, 110);
        out << "  " << Gray;
        for (int i = 0; i < rule_len; ++i) out << "─";
        out << Reset << "\n";

        if (n_kids == 0) {
            out << "\n    " << Dim << "(no entries at this level — press Backspace/h to go up)" << Reset << "\n";
        } else {
            int bar_w = (ts.cols >= 90) ? 18 : 12;
            int name_w = std::max(12, ts.cols - bar_w - 38);
            int end_idx = std::min(n_kids, frame.scroll + visible);

            for (int i = frame.scroll; i < end_idx; ++i) {
                const TreeNode& child = frame.tree.nodes[kids[i]];
                bool is_sel = (i == frame.sel);
                double pct = (cur.bytes > 0)
                                 ? (100.0 * static_cast<double>(child.bytes) / static_cast<double>(cur.bytes))
                                 : 0.0;

                std::ostringstream pct_ss;
                pct_ss << std::fixed << std::setprecision(1) << std::setw(5) << pct << "%";

                std::string disp = child.name + (child.is_dir ? "/" : "");
                disp = tui::truncate(disp, static_cast<size_t>(name_w));

                std::string delta_str;
                if (with_diff && has_prev) {
                    auto it = prev_sizes.find(child.path);
                    int64_t delta = (it != prev_sizes.end())
                                        ? (static_cast<int64_t>(child.bytes) - static_cast<int64_t>(it->second))
                                        : static_cast<int64_t>(child.bytes);
                    if (delta != 0) delta_str = " " + format_delta(delta);
                }

                out << "  ";
                if (is_sel) {
                    out << Cyan << Bold << "▸ " << Reset;
                } else {
                    out << "  ";
                }
                out << pct_color(pct) << tui::bar(pct / 100.0, bar_w) << Reset << " "
                    << Dim << pct_ss.str() << Reset << " "
                    << (is_sel ? Bold : "") << std::right << std::setw(10) << config::human_bytes(child.bytes) << Reset
                    << Dim << std::setw(8) << child.files << Reset << "  "
                    << (is_sel ? White : (child.is_dir ? Cyan : White)) << (is_sel ? Bold : "")
                    << disp << Reset << delta_str << "\n";
            }
        }

        out << "\n  " << Gray;
        for (int i = 0; i < rule_len; ++i) out << "─";
        out << Reset << "\n";

        if (confirm_trash && n_kids > 0) {
            const TreeNode& target = frame.tree.nodes[kids[frame.sel]];
            out << "  " << Yellow << Bold << "⚠ Trash " << target.name << " ("
                << config::human_bytes(target.bytes) << ")? [y/N] " << Reset << "\n";
        } else {
            if (!status_msg.empty()) {
                out << "  " << (status_err ? Red : Green) << status_msg << Reset << "\n";
            }
            out << "  " << Dim
                << "↑/↓ j/k: Move  Enter/l/→: Open  BS/h/←: Up  s: Sort  w: Snapshot  d: Trash  r: Rescan  q: Quit"
                << Reset << "\n";
        }

            std::cout << out.str() << std::flush;
        }

        tui::KeyEvent ev = tui::read_key(250);
        if (ev.key == tui::Key::None) continue;
        dirty = true;

        if (confirm_trash) {
            confirm_trash = false;
            if (ev.key == tui::Key::Char && (ev.ch == 'y' || ev.ch == 'Y') && n_kids > 0) {
                int target_idx = kids[frame.sel];
                TreeNode target = frame.tree.nodes[target_idx];
                std::string err;
                uint64_t freed = 0;
                uint64_t files_rm = 0;
                if (safety::is_protected_path(target.path)) {
                    status_msg = "Refused: protected system path (" + target.path + ")";
                    status_err = true;
                } else if (fs_fast::remove_path(target.path, true, false, err, &freed, &files_rm)) {
                    // Remove from parent's children and update ancestor byte/file totals.
                    auto& cur_kids = frame.tree.nodes[frame.node_idx].children;
                    cur_kids.erase(std::remove(cur_kids.begin(), cur_kids.end(), target_idx), cur_kids.end());
                    int anc = frame.node_idx;
                    while (anc >= 0) {
                        auto& an = frame.tree.nodes[anc];
                        an.bytes = (an.bytes >= target.bytes) ? (an.bytes - target.bytes) : 0;
                        an.files = (an.files >= target.files) ? (an.files - target.files) : 0;
                        anc = an.parent;
                    }
                    status_msg = "Moved to Trash: " + target.name + " (" + config::human_bytes(freed > 0 ? freed : target.bytes) + ")";
                    status_err = false;
                } else {
                    status_msg = "Trash failed: " + (err.empty() ? "permission denied" : err);
                    status_err = true;
                }
            } else {
                status_msg = "Trash cancelled";
                status_err = false;
            }
            continue;
        }

        status_msg.clear();
        status_err = false;

        if (ev.key == tui::Key::Up || (ev.key == tui::Key::Char && ev.ch == 'k')) {
            if (n_kids > 0) frame.sel = (frame.sel - 1 + n_kids) % n_kids;
        } else if (ev.key == tui::Key::Down || (ev.key == tui::Key::Char && ev.ch == 'j')) {
            if (n_kids > 0) frame.sel = (frame.sel + 1) % n_kids;
        } else if (ev.key == tui::Key::Enter || ev.key == tui::Key::Right ||
                   (ev.key == tui::Key::Char && ev.ch == 'l')) {
            if (n_kids > 0) {
                int cidx = kids[frame.sel];
                const TreeNode& child = frame.tree.nodes[cidx];
                if (child.is_dir) {
                    if (!child.children.empty()) {
                        frame.node_idx = cidx;
                        frame.sel = 0;
                        frame.scroll = 0;
                    } else {
                        TreeResult sub = fs_fast::scan_tree(child.path, std::max(max_depth, 3), true);
                        if (!sub.nodes.empty() && !sub.nodes[0].children.empty()) {
                            stack.push_back(TreeFrame{std::move(sub), 0, 0, 0});
                        } else {
                            status_msg = "Directory is empty or unreadable: " + child.name;
                            status_err = false;
                        }
                    }
                }
            }
        } else if (ev.key == tui::Key::Backspace || ev.key == tui::Key::Left ||
                   (ev.key == tui::Key::Char && ev.ch == 'h')) {
            if (cur.parent >= 0) {
                frame.node_idx = cur.parent;
                frame.sel = 0;
                frame.scroll = 0;
            } else if (stack.size() > 1) {
                stack.pop_back();
            }
        } else if (ev.key == tui::Key::Char && ev.ch == 's') {
            if (sort_mode == SortMode::SizeDesc) sort_mode = SortMode::FilesDesc;
            else if (sort_mode == SortMode::FilesDesc) sort_mode = SortMode::NameAsc;
            else sort_mode = SortMode::SizeDesc;
            status_msg = std::string("Sorted by ") + sort_label(sort_mode);
        } else if (ev.key == tui::Key::Char && ev.ch == 'w') {
            JsonValue snap = tree_to_json(stack.front().tree, max_depth, top_n, false, false, prev_sizes);
            if (history::save_analyze_snapshot(stack.front().tree.root, snap)) {
                status_msg = "Snapshot saved for " + stack.front().tree.root;
                status_err = false;
            } else {
                status_msg = "Failed to save snapshot";
                status_err = true;
            }
        } else if (ev.key == tui::Key::Char && ev.ch == 'd') {
            if (n_kids > 0) {
                const TreeNode& target = frame.tree.nodes[kids[frame.sel]];
                if (safety::is_protected_path(target.path)) {
                    status_msg = "Protected path cannot be trashed: " + target.path;
                    status_err = true;
                } else {
                    confirm_trash = true;
                }
            }
        } else if (ev.key == tui::Key::Char && ev.ch == 'r') {
            std::string p = cur.path;
            TreeResult rescanned = fs_fast::scan_tree(p, std::max(max_depth, 3), true);
            if (!rescanned.nodes.empty()) {
                frame.tree = std::move(rescanned);
                frame.node_idx = 0;
                frame.sel = 0;
                frame.scroll = 0;
                status_msg = "Rescanned " + p;
            }
        } else if (ev.key == tui::Key::Esc || (ev.key == tui::Key::Char && (ev.ch == 'q' || ev.ch == 'Q'))) {
            break;
        }
    }

    return 0;
}

} // namespace

JsonValue api_analyze(const std::string& path, int max_depth, int top_n, bool with_diff) {
    std::string target = path.empty() ? config::home_dir() : config::expand_tilde(path);
    int depth = std::clamp(max_depth, 1, 8);
    int limit = std::clamp(top_n, 1, 500);

    TreeResult tree = fs_fast::scan_tree(target, depth, true);
    std::string root_key = tree.root.empty() ? target : tree.root;

    std::unordered_map<std::string, uint64_t> prev_sizes;
    bool has_prev = false;
    if (with_diff) {
        JsonValue prev_snap;
        if (history::load_analyze_snapshot(root_key, prev_snap)) {
            collect_prev_sizes(prev_snap, prev_sizes);
            has_prev = !prev_sizes.empty();
        }
    }

    JsonValue result = tree_to_json(tree, depth, limit, with_diff, has_prev, prev_sizes);
    if (with_diff) {
        history::save_analyze_snapshot(root_key, result);
    }
    return result;
}

int cmd_analyze(const CliOptions& opts) {
    std::string target = opts.positional.empty() ? config::home_dir() : config::expand_tilde(opts.positional[0]);
    int depth = std::clamp(opts.max_depth, 1, 8);
    int top_n = std::clamp(opts.top_n, 1, 500);

    if (opts.json) {
        JsonValue res = api_analyze(target, depth, top_n, opts.diff);
        std::cout << res.serialize(true) << "\n";
        return 0;
    }

    TreeResult tree = fs_fast::scan_tree(target, depth, true);
    std::string root_key = tree.root.empty() ? target : tree.root;

    std::unordered_map<std::string, uint64_t> prev_sizes;
    bool has_prev = false;
    if (opts.diff) {
        JsonValue prev_snap;
        if (history::load_analyze_snapshot(root_key, prev_snap)) {
            collect_prev_sizes(prev_snap, prev_sizes);
            has_prev = !prev_sizes.empty();
        }
        JsonValue cur_snap = tree_to_json(tree, depth, top_n, true, has_prev, prev_sizes);
        history::save_analyze_snapshot(root_key, cur_snap);
    }

    if (opts.no_tui || !tui::is_tty()) {
        print_non_interactive_table(tree, top_n, opts.diff, has_prev, prev_sizes);
        return 0;
    }

    return run_interactive_analyzer(std::move(tree), depth, top_n, opts.diff, has_prev, prev_sizes);
}

} // namespace mole::commands
