#include "mole/commands.hpp"
#include "mole/config.hpp"
#include "mole/history.hpp"
#include "mole/json.hpp"
#include "mole/types.hpp"
#include "mole/web_assets.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace mole::commands {
namespace {

volatile sig_atomic_t g_ui_stop = 0;

void ui_signal_handler(int /*signum*/) {
    g_ui_stop = 1;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim_ows(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string url_decode(const std::string& in, bool plus_as_space = true) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int hi = hex_val(in[i + 1]);
            int lo = hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (plus_as_space && in[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

std::map<std::string, std::string> parse_query_string(const std::string& qs) {
    std::map<std::string, std::string> params;
    size_t start = 0;
    while (start <= qs.size()) {
        size_t amp = qs.find('&', start);
        if (amp == std::string::npos) amp = qs.size();
        if (amp > start) {
            std::string pair = qs.substr(start, amp - start);
            size_t eq = pair.find('=');
            if (eq == std::string::npos) {
                params[url_decode(pair)] = "";
            } else {
                params[url_decode(pair.substr(0, eq))] = url_decode(pair.substr(eq + 1));
            }
        }
        if (amp == qs.size()) break;
        start = amp + 1;
    }
    return params;
}

std::string generate_session_token() {
    uint8_t buf[16]{};
    bool ok = false;
    std::ifstream urandom("/dev/urandom", std::ios::in | std::ios::binary);
    if (urandom) {
        urandom.read(reinterpret_cast<char*>(buf), sizeof(buf));
        if (urandom.gcount() == static_cast<std::streamsize>(sizeof(buf))) {
            ok = true;
        }
    }
    if (!ok) {
        std::random_device rd;
        for (size_t i = 0; i < sizeof(buf); ++i) {
            buf[i] = static_cast<uint8_t>(rd() & 0xFF);
        }
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string token;
    token.reserve(32);
    for (uint8_t b : buf) {
        token.push_back(kHex[(b >> 4) & 0x0F]);
        token.push_back(kHex[b & 0x0F]);
    }
    return token;
}

bool constant_time_eq(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

std::string replace_all(std::string s, const std::string& needle, const std::string& repl) {
    if (needle.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(needle, pos)) != std::string::npos) {
        s.replace(pos, needle.size(), repl);
        pos += repl.size();
    }
    return s;
}

int parse_int_clamped(const std::map<std::string, std::string>& q,
                      const std::string& key,
                      int def_val,
                      int min_val,
                      int max_val) {
    auto it = q.find(key);
    if (it == q.end() || it->second.empty()) return def_val;
    try {
        size_t pos = 0;
        int val = std::stoi(it->second, &pos);
        if (pos != it->second.size()) return def_val;
        return std::clamp(val, min_val, max_val);
    } catch (...) {
        return def_val;
    }
}

bool parse_bool_query(const std::map<std::string, std::string>& q, const std::string& key, bool def_val) {
    auto it = q.find(key);
    if (it == q.end() || it->second.empty()) return def_val;
    std::string v = to_lower_ascii(it->second);
    if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
    if (v == "0" || v == "false" || v == "no" || v == "off") return false;
    return def_val;
}

std::vector<std::string> json_string_array(const JsonValue& obj, const std::string& key) {
    std::vector<std::string> out;
    if (!obj.is_object() || !obj.has(key)) return out;
    const JsonValue& v = obj.get(key);
    if (!v.is_array()) return out;
    for (const auto& item : v.as_array()) {
        if (item.is_string() && !item.as_string().empty()) {
            out.push_back(item.as_string());
        }
    }
    return out;
}

struct HttpRequest {
    std::string method;
    std::string raw_target;
    std::string path;
    std::string query_str;
    std::map<std::string, std::string> query;
    std::map<std::string, std::string> headers; // lowercased keys
    std::string body;
};

struct HttpResponse {
    int status = 200;
    std::string reason = "OK";
    std::string content_type = "application/json; charset=utf-8";
    std::string body;
    std::string content_encoding;
};

HttpResponse make_json_response(int status, const std::string& reason, const JsonValue& v) {
    HttpResponse resp;
    resp.status = status;
    resp.reason = reason;
    resp.content_type = "application/json; charset=utf-8";
    resp.body = v.serialize(false);
    return resp;
}

HttpResponse make_error_response(int status, const std::string& reason, const std::string& msg) {
    JsonValue obj = JsonValue::object();
    obj.set("error", msg);
    return make_json_response(status, reason, obj);
}

bool send_all(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

void write_http_response(int fd, const HttpResponse& resp) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << resp.status << ' ' << resp.reason << "\r\n"
        << "Content-Type: " << resp.content_type << "\r\n";
    if (!resp.content_encoding.empty()) {
        oss << "Content-Encoding: " << resp.content_encoding << "\r\n"
            << "Vary: Accept-Encoding\r\n";
    }
    oss << "Content-Length: " << resp.body.size() << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "X-Content-Type-Options: nosniff\r\n"
        << "X-Frame-Options: DENY\r\n"
        << "Referrer-Policy: no-referrer\r\n"
        << "Connection: close\r\n"
        << "\r\n";
    std::string header_str = oss.str();
    if (!send_all(fd, header_str.data(), header_str.size())) return;
    if (!resp.body.empty()) {
        send_all(fd, resp.body.data(), resp.body.size());
    }
}

enum class ReadResult { Ok, Closed, BadRequest, PayloadTooLarge };

ReadResult read_http_request(int fd, HttpRequest& req) {
    static constexpr size_t kMaxHeaderBytes = 64 * 1024;
    static constexpr size_t kMaxBodyBytes = 4 * 1024 * 1024;

    std::string buf;
    buf.reserve(4096);
    char chunk[4096];
    size_t header_end = std::string::npos;

    while (header_end == std::string::npos) {
        ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
        if (n < 0) {
            if (errno == EINTR) {
                if (g_ui_stop) return ReadResult::Closed;
                continue;
            }
            return ReadResult::Closed;
        }
        if (n == 0) {
            return buf.empty() ? ReadResult::Closed : ReadResult::BadRequest;
        }
        buf.append(chunk, static_cast<size_t>(n));
        header_end = buf.find("\r\n\r\n");
        if (header_end == std::string::npos && buf.size() > kMaxHeaderBytes) {
            return ReadResult::BadRequest;
        }
    }

    std::string header_block = buf.substr(0, header_end);
    size_t body_start = header_end + 4;

    size_t first_crlf = header_block.find("\r\n");
    std::string req_line = (first_crlf == std::string::npos) ? header_block : header_block.substr(0, first_crlf);

    std::istringstream rl(req_line);
    std::string version;
    if (!(rl >> req.method >> req.raw_target >> version)) {
        return ReadResult::BadRequest;
    }

    size_t qpos = req.raw_target.find('?');
    if (qpos == std::string::npos) {
        req.path = url_decode(req.raw_target, false);
    } else {
        req.path = url_decode(req.raw_target.substr(0, qpos), false);
        req.query_str = req.raw_target.substr(qpos + 1);
        req.query = parse_query_string(req.query_str);
    }

    if (first_crlf != std::string::npos) {
        size_t pos = first_crlf + 2;
        while (pos < header_block.size()) {
            size_t next = header_block.find("\r\n", pos);
            if (next == std::string::npos) next = header_block.size();
            std::string line = header_block.substr(pos, next - pos);
            size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string k = to_lower_ascii(trim_ows(line.substr(0, colon)));
                std::string v = trim_ows(line.substr(colon + 1));
                if (!k.empty()) req.headers[k] = v;
            }
            pos = next + 2;
        }
    }

    size_t content_length = 0;
    auto cl_it = req.headers.find("content-length");
    if (cl_it != req.headers.end() && !cl_it->second.empty()) {
        try {
            size_t idx = 0;
            unsigned long long parsed = std::stoull(cl_it->second, &idx);
            if (idx != cl_it->second.size()) return ReadResult::BadRequest;
            if (parsed > kMaxBodyBytes) return ReadResult::PayloadTooLarge;
            content_length = static_cast<size_t>(parsed);
        } catch (...) {
            return ReadResult::BadRequest;
        }
    }

    if (buf.size() > body_start) {
        req.body.assign(buf.data() + body_start, buf.size() - body_start);
    }
    while (req.body.size() < content_length) {
        size_t remaining = content_length - req.body.size();
        size_t want = std::min(sizeof(chunk), remaining);
        ssize_t n = ::recv(fd, chunk, want, 0);
        if (n < 0) {
            if (errno == EINTR) {
                if (g_ui_stop) return ReadResult::Closed;
                continue;
            }
            return ReadResult::BadRequest;
        }
        if (n == 0) return ReadResult::BadRequest;
        req.body.append(chunk, static_cast<size_t>(n));
    }
    if (req.body.size() > content_length && content_length > 0) {
        req.body.resize(content_length);
    }

    return ReadResult::Ok;
}

bool parse_post_json(const std::string& body, JsonValue& out, std::string& err) {
    if (trim_ows(body).empty()) {
        out = JsonValue::object();
        return true;
    }
    if (!JsonValue::parse(body, out, err)) {
        return false;
    }
    if (!out.is_object()) {
        err = "expected JSON object";
        return false;
    }
    return true;
}

HttpResponse route_request(const HttpRequest& req, const std::string& token, const std::string& rendered_html) {
    // Enforce CSRF token on every POST /api/* request (and any POST in general)
    if (req.method == "POST") {
        auto it = req.headers.find("x-molt-token");
        if (it == req.headers.end()) {
            it = req.headers.find("x-mole-token");
        }
        if (it == req.headers.end() || !constant_time_eq(it->second, token)) {
            return make_error_response(403, "Forbidden", "invalid or missing X-Molt-Token");
        }
    }

    try {
        if (req.method == "GET") {
            if (req.path == "/" || req.path == "/index.html") {
                return HttpResponse{200, "OK", "text/html; charset=utf-8", rendered_html, ""};
            }
            if (req.path == "/styles.css") {
                return HttpResponse{
                    200,
                    "OK",
                    "text/css; charset=utf-8",
                    std::string(reinterpret_cast<const char*>(mole::web_assets::kStylesCssGz),
                                mole::web_assets::kStylesCssGzLen),
                    "gzip"};
            }
            if (req.path == "/app.js") {
                return HttpResponse{
                    200,
                    "OK",
                    "application/javascript; charset=utf-8",
                    std::string(reinterpret_cast<const char*>(mole::web_assets::kAppJsGz),
                                mole::web_assets::kAppJsGzLen),
                    "gzip"};
            }
            if (req.path == "/api/status") {
                return make_json_response(200, "OK", api_status_snapshot());
            }
            if (req.path == "/api/clean/scan") {
                std::string profile = "safe";
                auto pit = req.query.find("profile");
                if (pit != req.query.end() && !pit->second.empty()) {
                    profile = pit->second;
                }
                if (profile != "safe" && profile != "weekly" && profile != "deep") {
                    return make_error_response(400, "Bad Request", "profile must be safe, weekly, or deep");
                }
                return make_json_response(200, "OK", api_clean_scan(profile, {}, {}));
            }
            if (req.path == "/api/ai/scan") {
                std::vector<std::string> includes;
                auto it = req.query.find("include");
                if (it != req.query.end() && !it->second.empty()) {
                    includes = config::split(it->second, ',');
                }
                return make_json_response(200, "OK", api_ai_scan(includes));
            }
            if (req.path == "/api/analyze") {
                std::string path = config::home_dir();
                auto pit = req.query.find("path");
                if (pit != req.query.end() && !pit->second.empty()) {
                    path = config::expand_tilde(pit->second);
                }
                int depth = parse_int_clamped(req.query, "depth", 2, 1, 6);
                int top = parse_int_clamped(req.query, "top", 50, 1, 200);
                bool with_diff = parse_bool_query(req.query, "diff", false);
                return make_json_response(200, "OK", api_analyze(path, depth, top, with_diff));
            }
            if (req.path == "/api/purge/scan") {
                int min_age = parse_int_clamped(req.query, "min_age", 7, 0, 3650);
                return make_json_response(200, "OK", api_purge_scan({}, min_age));
            }
            if (req.path == "/api/installer/scan") {
                int min_age = parse_int_clamped(req.query, "min_age", 14, 0, 3650);
                return make_json_response(200, "OK", api_installer_scan(min_age));
            }
            if (req.path == "/api/optimize/scan") {
                bool safe_only = parse_bool_query(req.query, "safe_only", true);
                return make_json_response(200, "OK", api_optimize_scan(safe_only));
            }
            if (req.path == "/api/history") {
                int limit = parse_int_clamped(req.query, "limit", 50, 1, 500);
                return make_json_response(200, "OK", history::history_to_json(history::read_history(limit)));
            }
            if (req.path == "/api/doctor") {
                return make_json_response(200, "OK", api_doctor_report());
            }
            if (req.path == "/api/schedule") {
                return make_json_response(200, "OK", api_schedule_status());
            }
            return make_error_response(404, "Not Found", "route not found");
        }

        if (req.method == "POST") {
            JsonValue body;
            std::string perr;
            if (!parse_post_json(req.body, body, perr)) {
                return make_error_response(400, "Bad Request", "invalid JSON body: " + perr);
            }

            if (req.path == "/api/clean/run") {
                std::string profile = body.get("profile").as_string_or("safe");
                if (profile != "safe" && profile != "weekly" && profile != "deep") {
                    return make_error_response(400, "Bad Request", "profile must be safe, weekly, or deep");
                }
                auto categories = json_string_array(body, "categories");
                auto excludes = json_string_array(body, "excludes");
                bool use_trash = body.get("use_trash").as_bool(false);
                bool dry_run = body.get("dry_run").as_bool(false);
                return make_json_response(200, "OK", api_clean_run(profile, categories, excludes, use_trash, dry_run));
            }
            if (req.path == "/api/ai/run") {
                auto includes = json_string_array(body, "includes");
                bool use_trash = body.get("use_trash").as_bool(false);
                bool dry_run = body.get("dry_run").as_bool(false);
                return make_json_response(200, "OK", api_ai_run(includes, use_trash, dry_run));
            }
            if (req.path == "/api/purge/run") {
                auto paths = json_string_array(body, "paths");
                bool use_trash = body.get("use_trash").as_bool(false);
                bool dry_run = body.get("dry_run").as_bool(false);
                return make_json_response(200, "OK", api_purge_run(paths, use_trash, dry_run));
            }
            if (req.path == "/api/installer/run") {
                auto paths = json_string_array(body, "paths");
                bool use_trash = body.get("use_trash").as_bool(false);
                bool dry_run = body.get("dry_run").as_bool(false);
                return make_json_response(200, "OK", api_installer_run(paths, use_trash, dry_run));
            }
            if (req.path == "/api/optimize/run") {
                bool safe_only = body.get("safe_only").as_bool(true);
                bool dry_run = body.get("dry_run").as_bool(false);
                return make_json_response(200, "OK", api_optimize_run(safe_only, dry_run));
            }
            return make_error_response(404, "Not Found", "route not found");
        }

        return make_error_response(405, "Method Not Allowed", "only GET and POST are supported");
    } catch (const std::exception& ex) {
        return make_error_response(500, "Internal Server Error", ex.what());
    } catch (...) {
        return make_error_response(500, "Internal Server Error", "unexpected server error");
    }
}

int create_listen_socket(const std::string& host, int port, std::string& err_out) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    std::string port_str = std::to_string(port);
    struct addrinfo* res = nullptr;
    int rc = ::getaddrinfo(host.empty() ? "127.0.0.1" : host.c_str(), port_str.c_str(), &hints, &res);
    if (rc != 0) {
        err_out = std::string("getaddrinfo failed: ") + ::gai_strerror(rc);
        return -1;
    }

    int listen_fd = -1;
    int last_errno = 0;
    for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
        int fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) {
            last_errno = errno;
            continue;
        }
        int opt = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        if (::bind(fd, p->ai_addr, p->ai_addrlen) == 0) {
            if (::listen(fd, 32) == 0) {
                listen_fd = fd;
                break;
            }
        }
        last_errno = errno;
        ::close(fd);
    }
    ::freeaddrinfo(res);

    if (listen_fd < 0) {
        err_out = std::string("bind/listen failed: ") + std::strerror(last_errno);
    }
    return listen_fd;
}

} // namespace

int cmd_ui(const CliOptions& opts) {
    const std::string host = opts.host.empty() ? "127.0.0.1" : opts.host;
    const int port = (opts.port > 0 && opts.port <= 65535) ? opts.port : 8765;

    std::string bind_err;
    int listen_fd = create_listen_socket(host, port, bind_err);
    if (listen_fd < 0) {
        std::cerr << "Error: failed to start Molt Web UI on " << host << ":" << port
                  << " (" << bind_err << ")\n";
        return 1;
    }

    g_ui_stop = 0;
    struct sigaction sa{};
    sa.sa_handler = ui_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    struct sigaction old_int{}, old_term{}, old_pipe{};
    ::sigaction(SIGINT, &sa, &old_int);
    ::sigaction(SIGTERM, &sa, &old_term);

    struct sigaction ign{};
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    ::sigaction(SIGPIPE, &ign, &old_pipe);

    const std::string token = generate_session_token();
    const std::string rendered_html = replace_all(
        replace_all(mole::web_assets::kIndexHtml, "__MOLT_TOKEN__", token),
        "__MOLE_TOKEN__", token);

    std::cout << "Molt Web UI listening at http://" << host << ":" << port << "\n" << std::flush;

    struct pollfd pfd{};
    pfd.fd = listen_fd;
    pfd.events = POLLIN;

    while (!g_ui_stop) {
        int prc = ::poll(&pfd, 1, 250);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (prc == 0) continue;
        if (!(pfd.revents & POLLIN)) continue;

        struct sockaddr_storage client_addr{};
        socklen_t client_len = sizeof(client_addr);
        int client_fd = ::accept(listen_fd, reinterpret_cast<struct sockaddr*>(&client_addr), &client_len);
        if (client_fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            continue;
        }

        struct timeval tv{};
        tv.tv_sec = 5;
        tv.tv_usec = 0;
        ::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        HttpRequest req;
        ReadResult rr = read_http_request(client_fd, req);
        if (rr == ReadResult::Ok) {
            HttpResponse resp = route_request(req, token, rendered_html);
            write_http_response(client_fd, resp);
        } else if (rr == ReadResult::BadRequest) {
            write_http_response(client_fd, make_error_response(400, "Bad Request", "malformed HTTP request"));
        } else if (rr == ReadResult::PayloadTooLarge) {
            write_http_response(client_fd, make_error_response(413, "Payload Too Large", "request body exceeds limit"));
        }

        ::close(client_fd);
    }

    ::close(listen_fd);
    ::sigaction(SIGINT, &old_int, nullptr);
    ::sigaction(SIGTERM, &old_term, nullptr);
    ::sigaction(SIGPIPE, &old_pipe, nullptr);
    return 0;
}

} // namespace mole::commands
