// llama-webui-standalone (Linux): serves the embedded llama.cpp Web UI (SvelteKit
// split build) and reverse-proxies every non-static request (API, SSE streams) to a
// llama-server backend. Self-contained: UI assets are embedded (base64 blob decoded
// at startup), no external runtime. Pure HTTP: no CUDA, no GPU, no libcurl, no
// OpenSSL. Only needs glibc + pthreads.
//
// Build: see build.sh (g++ -std=c++17 -O2 -pthread).
//
// This is a direct POSIX port of the Windows standalone-webui (Winsock server +
// WinHTTP client). The server side is transliterated 1:1; the WinHTTP client is
// replaced with a small hand-rolled HTTP/1.1 client that reads the backend status
// line + headers, then streams the body (chunked-aware) back to the browser.

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include "assets_embed.h"

// glibc defines MSG_NOSIGNAL on Linux; guard anyway so a stray platform still builds.
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

struct Backend {
    std::string host;
    int port = 8080;
    bool secure = false;
};

struct Asset {
    std::string name;
    std::string mime;
    bool immutable = false;
    const void * data = nullptr;
    size_t size = 0;
};

static std::unordered_map<std::string, Asset> g_assets;
static std::string g_assets_dir;
static Backend g_backend;
static bool g_verbose = false;
static std::vector<char> g_blob;  // decoded embedded UI blob (outlives all Asset pointers)
static bool g_vllm = false;         // --vllm: shim llama.cpp-native endpoints for a vLLM backend
static long long g_vllm_ctx = -1;   // --vllm-ctx override; -1 = auto-detect from the backend's /v1/models
static std::string g_vllm_models_body;    // cached /v1/models response body
static bool g_vllm_models_cached = false;
static bool g_basalt = false;       // --basalt: basalt serves the real llama.cpp API; pass it through, stub only its gaps
static bool g_auto_mode = true;     // no explicit --vllm/--basalt: detect the backend from /v1/models on first use
static bool g_mode_detected = false;
static std::mutex g_mode_mutex;

static std::string lower(std::string s) {
    for (char & c : s) c = (char) std::tolower((unsigned char) c);
    return s;
}
static std::string trim(const std::string & s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static void logf(const char * fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
}

// --- base64 decode (standard alphabet, skips whitespace, ignores padding) ---
static std::vector<char> base64_decode(const std::string & in) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::vector<char> out;
    out.reserve(in.size() / 4 * 3 + 3);
    int buf = 0, bits = 0;
    for (char c : in) {
        if (std::isspace((unsigned char) c)) continue;
        int v = val(c);
        if (v < 0) continue;
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((char) ((buf >> bits) & 0xFF));
        }
    }
    return out;
}

static bool load_assets() {
    g_blob = base64_decode(kAssetBlobB64);
    for (int i = 0; i < kAssetCount; ++i) {
        const EmbeddedAssetLinux & e = kAssets[i];
        if (e.offset < 0 || e.size < 0 || (size_t) e.offset + (size_t) e.size > g_blob.size()) {
            logf("warning: asset %s out of range\n", e.name);
            continue;
        }
        Asset a;
        a.name = e.name;
        a.mime = e.mime;
        a.immutable = e.immutable != 0;
        a.data = g_blob.data() + e.offset;
        a.size = (size_t) e.size;
        g_assets.emplace(a.name, std::move(a));
    }
    return g_assets.count("index.html") > 0;
}

static std::string mime_for(const std::string & name) {
    size_t dot = name.find_last_of('.');
    std::string ext = dot == std::string::npos ? "" : lower(name.substr(dot));
    if (ext == ".html") return "text/html; charset=utf-8";
    if (ext == ".css") return "text/css";
    if (ext == ".js" || ext == ".mjs") return "application/javascript";
    if (ext == ".json") return "application/json";
    if (ext == ".webmanifest") return "application/manifest+json";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".ico") return "image/x-icon";
    if (ext == ".woff") return "font/woff";
    if (ext == ".woff2") return "font/woff2";
    if (ext == ".wasm") return "application/wasm";
    return "application/octet-stream";
}

static bool send_all(int s, const void * data, size_t len) {
    const char * p = (const char *) data;
    while (len > 0) {
        ssize_t n = send(s, p, len, MSG_NOSIGNAL);
        if (n <= 0) return false;
        p += n;
        len -= (size_t) n;
    }
    return true;
}

static void send_simple(int c, int code, const char * status, const std::string & ctype,
                        const std::string & body, bool head_only = false) {
    std::string h = "HTTP/1.1 " + std::to_string(code) + " " + status + "\r\n";
    h += "Content-Type: " + ctype + "\r\n";
    h += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    h += "Cache-Control: no-store\r\n";
    h += "Connection: close\r\n\r\n";
    send_all(c, h.data(), h.size());
    if (!head_only) send_all(c, body.data(), body.size());
}

static std::string url_decode_path(const std::string & in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size() && isxdigit((unsigned char) in[i + 1]) && isxdigit((unsigned char) in[i + 2])) {
            auto hv = [](char ch) { return ch >= '0' && ch <= '9' ? ch - '0' : (tolower(ch) - 'a' + 10); };
            out.push_back((char) ((hv(in[i + 1]) << 4) | hv(in[i + 2])));
            i += 2;
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

static bool safe_relative_path(const std::string & p) {
    if (p.empty() || p[0] == '/') return false;
    if (p.find("..") != std::string::npos) return false;
    return true;
}

static bool read_disk_asset(const std::string & rel, std::vector<char> & data) {
    if (g_assets_dir.empty()) return false;
    if (!safe_relative_path(rel)) return false;
    std::string full = g_assets_dir + "/" + rel;
    std::ifstream f(full, std::ios::binary);
    if (!f) return false;
    data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return !data.empty();
}

struct HttpRequest {
    std::string method;
    std::string target;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};

static std::string header_value(const HttpRequest & rq, const std::string & lname) {
    for (auto & kv : rq.headers) {
        if (lower(kv.first) == lname) return kv.second;
    }
    return "";
}

static bool recv_into(int c, std::string & buf, size_t min_size, char * tmp, size_t tmpsz) {
    while (buf.size() < min_size) {
        ssize_t n = recv(c, tmp, tmpsz, 0);
        if (n <= 0) return false;
        buf.append(tmp, (size_t) n);
        if (buf.size() > (size_t) 512 * 1024 * 1024) return false;
    }
    return true;
}

// Decode a fully-buffered chunked body (used for reading request bodies from the browser).
static bool decode_chunked_body(int c, std::string & buf, std::string & out, char * tmp, size_t tmpsz) {
    size_t pos = 0;
    for (;;) {
        size_t eol;
        while ((eol = buf.find("\r\n", pos)) == std::string::npos) {
            if (!recv_into(c, buf, buf.size() + 1, tmp, tmpsz)) return false;
        }
        std::string szline = buf.substr(pos, eol - pos);
        size_t semi = szline.find(';');
        if (semi != std::string::npos) szline = szline.substr(0, semi);
        size_t chunk = 0;
        try { chunk = (size_t) std::stoull(trim(szline), nullptr, 16); } catch (...) { return false; }
        pos = eol + 2;
        if (chunk == 0) {
            while (buf.size() < pos + 2) { if (!recv_into(c, buf, buf.size() + 1, tmp, tmpsz)) return false; }
            return true;
        }
        while (buf.size() < pos + chunk + 2) {
            if (!recv_into(c, buf, pos + chunk + 2, tmp, tmpsz)) return false;
        }
        out.append(buf, pos, chunk);
        pos += chunk + 2;
    }
}

static bool read_request(int c, HttpRequest & rq) {
    std::string buf;
    char tmp[16384];
    size_t hdr_end;
    while ((hdr_end = buf.find("\r\n\r\n")) == std::string::npos) {
        ssize_t n = recv(c, tmp, sizeof(tmp), 0);
        if (n <= 0) return false;
        buf.append(tmp, (size_t) n);
        if (buf.size() > 1024 * 1024) return false;
    }
    std::string head = buf.substr(0, hdr_end);
    std::string rest = buf.substr(hdr_end + 4);

    size_t eol = head.find("\r\n");
    std::string reqline = head.substr(0, eol == std::string::npos ? head.size() : eol);
    size_t sp1 = reqline.find(' ');
    size_t sp2 = sp1 == std::string::npos ? std::string::npos : reqline.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
    rq.method = reqline.substr(0, sp1);
    rq.target = reqline.substr(sp1 + 1, sp2 - sp1 - 1);

    if (eol != std::string::npos) {
        size_t p = eol + 2;
        while (p < head.size()) {
            size_t e = head.find("\r\n", p);
            if (e == std::string::npos) e = head.size();
            std::string line = head.substr(p, e - p);
            size_t col = line.find(':');
            if (col != std::string::npos) {
                rq.headers.emplace_back(trim(line.substr(0, col)), trim(line.substr(col + 1)));
            }
            p = e + 2;
        }
    }

    std::string cl = header_value(rq, "content-length");
    std::string te = lower(header_value(rq, "transfer-encoding"));
    if (!cl.empty()) {
        size_t want = 0;
        try { want = (size_t) std::stoull(cl); } catch (...) { return false; }
        while (rest.size() < want) {
            ssize_t n = recv(c, tmp, sizeof(tmp), 0);
            if (n <= 0) return false;
            rest.append(tmp, (size_t) n);
        }
        rq.body = rest.substr(0, want);
    } else if (te.find("chunked") != std::string::npos) {
        if (!decode_chunked_body(c, rest, rq.body, tmp, sizeof(tmp))) return false;
    } else {
        rq.body.clear();
    }
    return true;
}

static bool serve_static(int c, const HttpRequest & rq) {
    std::string method = rq.method;
    if (method != "GET" && method != "HEAD") return false;
    bool head_only = method == "HEAD";

    std::string target = rq.target;
    size_t q = target.find('?');
    if (q != std::string::npos) target = target.substr(0, q);
    target = url_decode_path(target);
    if (target.empty() || target[0] != '/') return false;
    std::string rel = target.substr(1);
    if (rel.empty()) rel = "index.html";

    // Disk override first (if --assets given)
    {
        std::vector<char> disk;
        if (read_disk_asset(rel, disk)) {
            std::string h = "HTTP/1.1 200 OK\r\n";
            h += "Content-Type: " + mime_for(rel) + "\r\n";
            h += "Content-Length: " + std::to_string(disk.size()) + "\r\n";
            h += rel.rfind("_app/immutable/", 0) == 0 ? "Cache-Control: public, max-age=31536000, immutable\r\n"
                                                      : "Cache-Control: no-cache\r\n";
            if (rel == "index.html") {
                h += "Cross-Origin-Embedder-Policy: require-corp\r\n";
                h += "Cross-Origin-Opener-Policy: same-origin\r\n";
            }
            h += "Connection: close\r\n\r\n";
            send_all(c, h.data(), h.size());
            if (!head_only) send_all(c, disk.data(), disk.size());
            return true;
        }
    }

    auto it = g_assets.find(rel);
    if (it == g_assets.end()) return false;

    const Asset & a = it->second;
    std::string h = "HTTP/1.1 200 OK\r\n";
    h += "Content-Type: " + a.mime + "\r\n";
    h += "Content-Length: " + std::to_string(a.size) + "\r\n";
    if (rel == "index.html") {
        h += "Cache-Control: no-cache\r\n";
        h += "Cross-Origin-Embedder-Policy: require-corp\r\n";
        h += "Cross-Origin-Opener-Policy: same-origin\r\n";
    } else if (a.immutable) {
        h += "Cache-Control: public, max-age=31536000, immutable\r\n";
    } else {
        h += "Cache-Control: no-cache\r\n";
    }
    h += "Connection: close\r\n\r\n";
    send_all(c, h.data(), h.size());
    if (!head_only) send_all(c, a.data, a.size);
    return true;
}

// ===================== backend client (POSIX HTTP/1.1) =====================

static int backend_connect(const std::string & host, int port) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo * res = nullptr;
    std::string ps = std::to_string(port);
    if (getaddrinfo(host.c_str(), ps.c_str(), &hints, &res) != 0) return -1;
    int fd = -1;
    for (struct addrinfo * p = res; p; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, p->ai_addr, p->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

// Streaming sink: frames each piece as an HTTP chunk toward the browser.
struct ChunkSink {
    int fd;
    bool ok = true;
    bool operator()(const char * d, size_t n) {
        if (!ok) return false;
        char hdr[32];
        int hl = snprintf(hdr, sizeof(hdr), "%x\r\n", (unsigned) n);
        if (!send_all(fd, hdr, (size_t) hl) || !send_all(fd, d, n) || !send_all(fd, "\r\n", 2)) {
            ok = false;
            return false;
        }
        return true;
    }
};

// Read the backend response head (status line + headers), skipping any 1xx interim.
// On success, *body_already holds bytes read past the head terminator, and status/
// headers are parsed into status_code, status_text, and the raw header lines.
static bool read_response_head(int fd, std::string & buf, char * tmp, size_t tmpsz,
                               int & status_code, std::string & status_text,
                               std::vector<std::pair<std::string, std::string>> & headers,
                               std::string & body_already) {
    size_t hdr_end;
    for (;;) {
        while ((hdr_end = buf.find("\r\n\r\n")) == std::string::npos) {
            ssize_t n = recv(fd, tmp, tmpsz, 0);
            if (n <= 0) return false;
            buf.append(tmp, (size_t) n);
            if (buf.size() > 1024 * 1024) return false;
        }
        std::string head = buf.substr(0, hdr_end);
        // status line
        size_t eol = head.find("\r\n");
        std::string statusline = head.substr(0, eol == std::string::npos ? head.size() : eol);
        // "HTTP/1.1 200 OK"
        size_t sp1 = statusline.find(' ');
        if (sp1 == std::string::npos) return false;
        size_t sp2 = statusline.find(' ', sp1 + 1);
        try { status_code = std::stoi(statusline.substr(sp1 + 1, (sp2 == std::string::npos ? std::string::npos : sp2 - sp1 - 1))); }
        catch (...) { return false; }
        status_text = (sp2 == std::string::npos) ? "" : statusline.substr(sp2 + 1);
        headers.clear();
        if (eol != std::string::npos) {
            size_t p = eol + 2;
            while (p < head.size()) {
                size_t e = head.find("\r\n", p);
                if (e == std::string::npos) e = head.size();
                std::string line = head.substr(p, e - p);
                size_t col = line.find(':');
                if (col != std::string::npos) headers.emplace_back(trim(line.substr(0, col)), trim(line.substr(col + 1)));
                p = e + 2;
            }
        }
        std::string rest = buf.substr(hdr_end + 4);
        buf.clear();
        if (status_code >= 100 && status_code < 200) {
            // interim response (e.g. 100 Continue): keep trailing bytes, parse the next head
            buf = std::move(rest);
            continue;
        }
        body_already = std::move(rest);
        return true;
    }
}

// Wait for the backend to send more data, but abandon the wait the instant the browser
// disconnects (the user pressed Stop). Without this, a proxy blocked in recv() on the
// backend never notices the browser is gone, keeps the backend connection open, and the
// backend (e.g. basalt, which cancels on client-disconnect) keeps generating.
// Returns: >0 backend bytes read, 0 backend closed, -1 browser disconnected (abort), -2 error.
static ssize_t recv_backend_watch(int bs, int c, char * tmp, size_t tmpsz) {
    struct pollfd pf[2];
    pf[0].fd = bs; pf[0].events = POLLIN; pf[0].revents = 0;
    pf[1].fd = c;  pf[1].events = POLLIN; pf[1].revents = 0;
    for (;;) {
        int r = poll(pf, 2, -1);
        if (r < 0) { if (errno == EINTR) continue; return -2; }
        if (pf[1].revents & (POLLHUP | POLLERR | POLLNVAL)) return -1; // browser gone -> abort
        if (pf[1].revents & POLLIN) {
            char b;
            ssize_t rr = recv(c, &b, 1, MSG_PEEK);
            if (rr == 0) return -1; // browser closed -> abort
            if (rr < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
                return -2;
            }
            // rr > 0 should not occur mid-response; fall through to the backend check
        }
        if (pf[0].revents & POLLIN) {
            ssize_t n = recv(bs, tmp, tmpsz, 0);
            if (n < 0) { if (errno == EINTR) continue; return -2; }
            return n; // >0 data, 0 backend closed
        }
        if (pf[0].revents & (POLLHUP | POLLERR | POLLNVAL)) return 0; // backend closed
        // no actionable event (spurious wakeup): poll again
    }
}

static void proxy_request(int c, const HttpRequest & rq) {
    if (g_backend.secure) {
        send_simple(c, 501, "Not Implemented", "application/json",
                    "{\"error\":{\"message\":\"https backend not supported in this build (http only)\"}}");
        return;
    }
    int bs = backend_connect(g_backend.host, g_backend.port);
    if (bs < 0) {
        send_simple(c, 502, "Bad Gateway", "application/json",
                    "{\"error\":{\"message\":\"backend connect failed\"}}");
        return;
    }
    // generous receive timeout so idle SSE streams are not killed; send timeout for the request
    struct timeval rtv; rtv.tv_sec = 0; rtv.tv_usec = 0; // 0 = block indefinitely (SSE-safe)
    setsockopt(bs, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    struct timeval stv; stv.tv_sec = 30; stv.tv_usec = 0;
    setsockopt(bs, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

    // Build request head. Skip hop-by-hop; set our own Host / Connection / Content-Length.
    static const char * skip_req[] = {
        "host", "connection", "content-length", "transfer-encoding", "expect",
        "proxy-connection", "upgrade", "keep-alive", "te", "trailer", "http2-settings",
        "accept-encoding"
    };
    std::string req = rq.method + " " + rq.target + " HTTP/1.1\r\n";
    req += "Host: " + g_backend.host + ":" + std::to_string(g_backend.port) + "\r\n";
    for (auto & kv : rq.headers) {
        std::string ln = lower(kv.first);
        bool skip = false;
        for (auto * s : skip_req) if (ln == s) { skip = true; break; }
        if (skip) continue;
        req += kv.first + ": " + kv.second + "\r\n";
    }
    if (!rq.body.empty()) req += "Content-Length: " + std::to_string(rq.body.size()) + "\r\n";
    req += "Connection: close\r\n\r\n";

    bool wok = send_all(bs, req.data(), req.size());
    if (wok && !rq.body.empty()) wok = send_all(bs, rq.body.data(), rq.body.size());
    if (!wok) {
        close(bs);
        send_simple(c, 502, "Bad Gateway", "application/json",
                    "{\"error\":{\"message\":\"backend request failed (send)\"}}");
        return;
    }

    // Read backend status + headers.
    int status_code = 0;
    std::string status_text;
    std::vector<std::pair<std::string, std::string>> bheaders;
    std::string buf;
    char tmp[16384];
    std::string body_already;
    if (!read_response_head(bs, buf, tmp, sizeof(tmp), status_code, status_text, bheaders, body_already)) {
        close(bs);
        send_simple(c, 502, "Bad Gateway", "application/json",
                    "{\"error\":{\"message\":\"backend response head failed\"}}");
        return;
    }
    if (status_text.empty()) status_text = (status_code == 200) ? "OK" : "Status";

    // Determine body framing from the backend.
    bool backend_chunked = false;
    long long backend_cl = -1;
    for (auto & kv : bheaders) {
        std::string ln = lower(kv.first);
        if (ln == "transfer-encoding" && lower(kv.second).find("chunked") != std::string::npos) backend_chunked = true;
        else if (ln == "content-length") { try { backend_cl = std::stoll(kv.second); } catch (...) {} }
    }

    // Forward status + filtered headers; always chunk toward the browser, close after.
    static const char * skip_resp[] = {
        "connection", "transfer-encoding", "content-length", "keep-alive",
        "proxy-authenticate", "trailer", "upgrade"
    };
    bool head_only = rq.method == "HEAD";
    std::string out = "HTTP/1.1 " + std::to_string(status_code) + " " + status_text + "\r\n";
    for (auto & kv : bheaders) {
        std::string ln = lower(kv.first);
        bool skip = false;
        for (auto * s : skip_resp) if (ln == s) { skip = true; break; }
        if (skip) continue;
        out += kv.first + ": " + kv.second + "\r\n";
    }
    if (!head_only) out += "Transfer-Encoding: chunked\r\n";
    out += "Connection: close\r\n\r\n";
    if (!send_all(c, out.data(), out.size())) { close(bs); return; }

    if (!head_only) {
        ChunkSink sink{c};
        bool browser_gone = false; // set when the user hits Stop; we then close the backend to abort it
        if (backend_chunked) {
            // body_already holds the start of the CHUNKED-ENCODED stream; feed it to the decoder.
            std::string cbuf = std::move(body_already);
            size_t pos = 0;
            bool done = false;
            while (!done && sink.ok && !browser_gone) {
                size_t eol;
                while ((eol = cbuf.find("\r\n", pos)) == std::string::npos) {
                    ssize_t n = recv_backend_watch(bs, c, tmp, sizeof(tmp));
                    if (n == -1) { browser_gone = true; done = true; break; }
                    if (n <= 0) { done = true; break; }
                    cbuf.append(tmp, (size_t) n);
                }
                if (done) break;
                std::string szline = cbuf.substr(pos, eol - pos);
                size_t semi = szline.find(';');
                if (semi != std::string::npos) szline = szline.substr(0, semi);
                size_t chunk = 0;
                try { chunk = (size_t) std::stoull(trim(szline), nullptr, 16); } catch (...) { break; }
                pos = eol + 2;
                if (chunk == 0) break;
                while (cbuf.size() < pos + chunk + 2) {
                    ssize_t n = recv_backend_watch(bs, c, tmp, sizeof(tmp));
                    if (n == -1) { browser_gone = true; done = true; break; }
                    if (n <= 0) { done = true; break; }
                    cbuf.append(tmp, (size_t) n);
                }
                if (done) break;
                sink(cbuf.data() + pos, chunk);
                pos += chunk + 2;
                cbuf.erase(0, pos);
                pos = 0;
            }
        } else if (backend_cl >= 0) {
            if (!body_already.empty()) sink(body_already.data(), body_already.size());
            long long remaining = backend_cl - (long long) body_already.size();
            while (remaining > 0 && sink.ok && !browser_gone) {
                ssize_t n = recv_backend_watch(bs, c, tmp, sizeof(tmp));
                if (n == -1) { browser_gone = true; break; }
                if (n <= 0) break;
                long long take = (long long) std::min<size_t>((size_t) n, (size_t) remaining);
                sink(tmp, (size_t) take);
                remaining -= take;
            }
        } else {
            // No length, no chunking: read until the backend closes (we asked for Connection: close).
            if (!body_already.empty()) sink(body_already.data(), body_already.size());
            for (;;) {
                ssize_t n = recv_backend_watch(bs, c, tmp, sizeof(tmp));
                if (n == -1) { browser_gone = true; break; }
                if (n <= 0) break;
                sink(tmp, (size_t) n);
            }
        }
        // Terminate the browser-facing chunked stream (skip if the browser already left).
        if (!browser_gone) send_all(c, "0\r\n\r\n", 5);
    }
    close(bs);
}

// Extract and percent-decode a query-string value (e.g. the ?model= the webui sends).
static std::string query_param(const std::string & target, const std::string & key) {
    size_t q = target.find('?');
    if (q == std::string::npos) return "";
    std::string qs = target.substr(q + 1);
    size_t p = 0;
    while (p < qs.size()) {
        size_t amp = qs.find('&', p);
        std::string pair = (amp == std::string::npos) ? qs.substr(p) : qs.substr(p, amp - p);
        size_t eq = pair.find('=');
        std::string k = (eq == std::string::npos) ? pair : pair.substr(0, eq);
        if (k == key) return url_decode_path((eq == std::string::npos) ? "" : pair.substr(eq + 1));
        if (amp == std::string::npos) break;
        p = amp + 1;
    }
    return "";
}

// De-chunk a buffered chunked HTTP body (the /v1/models fetch may come back chunked).
static std::string decode_chunked_string(const std::string & in) {
    std::string out;
    size_t pos = 0;
    while (pos < in.size()) {
        size_t eol = in.find("\r\n", pos);
        if (eol == std::string::npos) break;
        std::string sz = in.substr(pos, eol - pos);
        size_t semi = sz.find(';');
        if (semi != std::string::npos) sz = sz.substr(0, semi);
        size_t chunk = 0;
        try { chunk = (size_t) std::stoull(trim(sz), nullptr, 16); } catch (...) { break; }
        pos = eol + 2;
        if (chunk == 0) break;
        if (pos + chunk > in.size()) break;
        out.append(in, pos, chunk);
        pos += chunk + 2;
    }
    return out;
}

// Parse a non-negative integer at/after `from` (skipping spaces/tabs); -1 if none.
static long long parse_int_after(const std::string & s, size_t from) {
    size_t i = from;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
    long long v = 0; bool got = false;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') { v = v * 10 + (s[i] - '0'); i++; got = true; }
    return got ? v : -1;
}

// Fetch the backend's /v1/models once and cache the body, so the context length
// (max_model_len) can be auto-detected instead of guessed. False if unreachable.
static bool fetch_vllm_models(std::string & out) {
    if (g_vllm_models_cached) { out = g_vllm_models_body; return !out.empty(); }
    int bs = backend_connect(g_backend.host, g_backend.port);
    if (bs < 0) return false;
    struct timeval rtv; rtv.tv_sec = 10; rtv.tv_usec = 0;
    setsockopt(bs, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    std::string req = "GET /v1/models HTTP/1.1\r\nHost: " + g_backend.host + ":" +
                      std::to_string(g_backend.port) + "\r\nAccept: application/json\r\nConnection: close\r\n\r\n";
    if (!send_all(bs, req.data(), req.size())) { close(bs); return false; }
    std::string resp; char tmp[16384];
    for (;;) {
        ssize_t n = recv(bs, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        resp.append(tmp, (size_t) n);
        if (resp.size() > (size_t) 4 * 1024 * 1024) break;
    }
    close(bs);
    size_t hdr_end = resp.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return false;
    std::string head = resp.substr(0, hdr_end);
    std::string body = resp.substr(hdr_end + 4);
    if (lower(head).find("transfer-encoding: chunked") != std::string::npos) body = decode_chunked_string(body);
    if (body.empty()) return false;
    g_vllm_models_body = body;
    g_vllm_models_cached = true;
    out = body;
    return true;
}

// max_model_len for `model_id` (matched by its "id"), else the first model's; -1 if absent.
static long long extract_max_model_len(const std::string & body, const std::string & model_id) {
    auto find_len = [&](size_t start) -> long long {
        size_t mk = body.find("\"max_model_len\"", start);
        if (mk == std::string::npos) return -1;
        size_t colon = body.find(':', mk);
        if (colon == std::string::npos) return -1;
        return parse_int_after(body, colon + 1);
    };
    if (!model_id.empty()) {
        std::string esc;
        for (char ch : model_id) { if (ch == '"' || ch == '\\') esc.push_back('\\'); esc.push_back(ch); }
        size_t p = body.find("\"id\":\"" + esc + "\"");
        if (p != std::string::npos) { long long v = find_len(p); if (v > 0) return v; }
    }
    return find_len(0);
}

// Find  "key" : "value"  (tolerant of whitespace around the colon) and return value.
static std::string json_string_field(const std::string & body, const std::string & key) {
    std::string needle = "\"" + key + "\"";
    size_t p = body.find(needle);
    if (p == std::string::npos) return "";
    p += needle.size();
    while (p < body.size() && (body[p]==' '||body[p]=='\t'||body[p]=='\r'||body[p]=='\n')) p++;
    if (p >= body.size() || body[p] != ':') return "";
    p++;
    while (p < body.size() && (body[p]==' '||body[p]=='\t'||body[p]=='\r'||body[p]=='\n')) p++;
    if (p >= body.size() || body[p] != '"') return "";
    p++;
    size_t e = body.find('"', p);
    if (e == std::string::npos) return "";
    return body.substr(p, e - p);
}

// The first model id in a /v1/models body (data[0].id), or "" if absent.
static std::string extract_first_model_id(const std::string & body) {
    return json_string_field(body, "id");
}

// The owned_by field of the first model in a /v1/models body ("llamacpp"/"basalt"/"vllm").
static std::string extract_owned_by(const std::string & body) {
    return json_string_field(body, "owned_by");
}

// Pick the backend mode from /v1/models when no --vllm/--basalt flag was given.
// owned_by is the clean signal; field-presence is the fallback. Runs lazily on the
// first non-static request, cached; if the backend is unreachable we stay undetected
// so the next request retries.
static void ensure_mode_detected() {
    std::lock_guard<std::mutex> lk(g_mode_mutex);
    if (!g_auto_mode || g_mode_detected) return;
    std::string body;
    if (!fetch_vllm_models(body)) return; // unreachable: retry on a later request
    std::string owner = lower(extract_owned_by(body));
    if (owner == "basalt") g_basalt = true;
    else if (owner == "vllm") g_vllm = true;
    else if (!g_vllm && !g_basalt) {
        if (body.find("\"context_length\"") != std::string::npos) g_basalt = true;
        else if (body.find("\"max_model_len\"") != std::string::npos) g_vllm = true;
    }
    g_mode_detected = true;
    if (g_verbose) logf("autodetected backend: %s\n", g_basalt ? "basalt" : (g_vllm ? "vllm" : "llamacpp/passthrough"));
}

// In --vllm mode, answer the llama.cpp-native endpoints vLLM does not implement, so the
// webui initializes (clears "Server unavailable") instead of 404-spamming the backend.
// Chat (/v1/chat/completions) and the model list (/v1/models) are NOT stubbed and pass
// through to vLLM unchanged. Returns true if the request was handled here.
static bool vllm_compat(int c, const HttpRequest & rq) {
    if (!g_vllm) return false;
    std::string path = rq.target;
    size_t q = path.find('?');
    if (q != std::string::npos) path = path.substr(0, q);
    if (path.size() > 1 && path.back() == '/') path.pop_back();
    const std::string & m = rq.method;

    if (path == "/props" && m == "GET") {
        std::string model = query_param(rq.target, "model");
        // Context size: --vllm-ctx override, else auto-detect max_model_len from the
        // backend's /v1/models, else a sane fallback. Fetch only when we need it.
        std::string models_body;
        if (g_vllm_ctx < 0 || model.empty()) fetch_vllm_models(models_body);
        long long nctx = g_vllm_ctx;
        if (nctx < 0 && !models_body.empty()) nctx = extract_max_model_len(models_body, model);
        if (nctx <= 0) nctx = 8192;
        if (model.empty() && !models_body.empty()) model = extract_first_model_id(models_body);
        if (model.empty()) model = "vllm";
        std::string esc; // JSON-escape the model name
        for (char ch : model) { if (ch == '"' || ch == '\\') esc.push_back('\\'); esc.push_back(ch); }
        std::string body =
            "{\"build_info\":\"llama-webui-proxy (vllm compat)\","
            "\"model_path\":\"" + esc + "\","
            "\"model_description\":\"\","
            "\"default_generation_settings\":{\"n_ctx\":" + std::to_string(nctx) + ",\"params\":{}},"
            "\"modalities\":{\"vision\":{\"can_support\":false},\"audio\":{\"can_support\":false}},"
            "\"embeddings\":false,\"webui_settings\":{},\"ui_settings\":{}}";
        send_simple(c, 200, "OK", "application/json", body);
        return true;
    }
    if (path == "/slots") { send_simple(c, 200, "OK", "application/json", "[]"); return true; }
    if (path == "/models/load" || path == "/models/unload") { send_simple(c, 200, "OK", "application/json", "{}"); return true; }
    if (path == "/config.json" || path == "/build.json") { send_simple(c, 200, "OK", "application/json", "{}"); return true; }
    // SSE endpoints: a 204 is a fatal, non-reconnectable response for EventSource, so the
    // webui won't spin in a reconnect loop against a backend that has no such stream.
    if (path == "/models/sse" || path == "/sse" || path == "/tools/tasks/events") {
        std::string h = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
        send_all(c, h.data(), h.size());
        return true;
    }
    return false; // not stubbed -> proxy through to vLLM
}

// basalt ids look like "DeepSeek-V4.1-Flash-1214 UD-Q8_K_XL" (a space, not a colon, before
// the quant). The webui's model-id parser only cleans the HuggingFace/llama.cpp grammar, so
// basalt's raw id renders truncated. Convert the space before the quant into a colon in every
// "id" value so the webui hides the quant and shows the name (+ size badge), like llama.cpp.
static std::string basalt_rewrite_model_ids(const std::string & body) {
    std::string out = body;
    const std::string key = "\"id\"";
    size_t pos = 0;
    while ((pos = out.find(key, pos)) != std::string::npos) {
        size_t colon = out.find(':', pos + key.size());
        if (colon == std::string::npos) break;
        size_t q1 = out.find('"', colon);
        if (q1 == std::string::npos) break;
        size_t q2 = out.find('"', q1 + 1);
        if (q2 == std::string::npos) break;
        std::string val = out.substr(q1 + 1, q2 - q1 - 1);
        size_t sp = val.rfind(' ');              // the quant is the last space-separated token
        if (sp != std::string::npos && sp > 0 && sp + 1 < val.size()) {
            std::string newval = val.substr(0, sp) + ":" + val.substr(sp + 1);
            out.replace(q1 + 1, val.size(), newval); // space -> colon: length unchanged
        }
        pos = q2 + 1;
    }
    return out;
}

// In --basalt mode basalt already implements the llama.cpp server API (/props, /slots,
// /tokenize, /detokenize, /health, /status, /v1/models, /v1/chat/completions,
// /apply-template, ...), so those pass through untouched and the webui gets basalt's real
// properties (n_ctx, modalities, reasoning effort, params). We intercept only the few
// webui endpoints basalt does not expose, so the UI neither 404-spams nor sits in an SSE
// reconnect loop. Returns true if the request was handled here.
static bool basalt_compat(int c, const HttpRequest & rq) {
    if (!g_basalt) return false;
    std::string path = rq.target;
    size_t q = path.find('?');
    if (q != std::string::npos) path = path.substr(0, q);
    if (path.size() > 1 && path.back() == '/') path.pop_back();
    // basalt names models "<name> <quant>" (space before the quant). The webui's id parser
    // only cleans the HF/llama.cpp grammar (quant after ':'), so rewrite each id's separating
    // space into a colon -> the webui hides the quant and renders name + size badge like llama.cpp.
    if (path == "/v1/models" && rq.method == "GET") {
        std::string body;
        if (fetch_vllm_models(body)) {
            send_simple(c, 200, "OK", "application/json", basalt_rewrite_model_ids(body));
            return true;
        }
        return false; // couldn't fetch -> let proxy_request handle it
    }
    // SSE endpoints with no basalt equivalent: 204 is fatal for EventSource (no reconnect loop).
    if (path == "/models/sse" || path == "/sse" || path == "/tools/tasks/events") {
        std::string h = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
        send_all(c, h.data(), h.size());
        return true;
    }
    // Model load/unload: basalt autoloads and uses /v1/load and /v1/unload; no-op the
    // webui's llama.cpp-style paths so it does not error on an already-loaded model.
    if (path == "/models/load" || path == "/models/unload") {
        send_simple(c, 200, "OK", "application/json", "{}");
        return true;
    }
    return false; // everything else (incl. /props, /slots, /tokenize, /v1/*) -> passthrough
}

static void handle_client(int c) {
    HttpRequest rq;
    if (read_request(c, rq)) {
        if (g_verbose) logf("%s %s\n", rq.method.c_str(), rq.target.c_str());
        if (!serve_static(c, rq)) {
            ensure_mode_detected(); // lazy: pick vllm/basalt/passthrough from /v1/models if no flag
            if (!vllm_compat(c, rq) && !basalt_compat(c, rq)) {
                proxy_request(c, rq);
            }
        }
    }
    shutdown(c, SHUT_WR);
    close(c);
}

static bool parse_backend(const std::string & url) {
    std::string s = url;
    std::string scheme;
    size_t pos = s.find("://");
    if (pos != std::string::npos) {
        scheme = lower(s.substr(0, pos));
        s = s.substr(pos + 3);
    }
    size_t slash = s.find('/');
    if (slash != std::string::npos) s = s.substr(0, slash);
    std::string host = s;
    int port = scheme == "https" ? 443 : 80;
    if (!s.empty() && s[0] == '[') {
        size_t rb = s.find(']');
        if (rb == std::string::npos) return false;
        host = s.substr(1, rb - 1);
        if (rb + 1 < s.size() && s[rb + 1] == ':') port = atoi(s.substr(rb + 2).c_str());
    } else {
        size_t colon = s.rfind(':');
        if (colon != std::string::npos) {
            host = s.substr(0, colon);
            port = atoi(s.substr(colon + 1).c_str());
        }
    }
    if (host.empty() || port <= 0 || port > 65535) return false;
    g_backend.host = host;
    g_backend.port = port;
    g_backend.secure = (scheme == "https");
    return true;
}

// ---- Version identity ------------------------------------------------------
// PROXY_VERSION is a manual feature-set label: bump it whenever proxy behavior
// changes (compat modes, autodetect, id rewrites, fixes) so a running binary can
// be told apart from an older one. The embedded UI version (kUiVersion) is emitted
// by gen_assets.py at build time.
static const char PROXY_VERSION[] = "1.2";

static void usage() {
    printf("llama-webui-standalone v%s | embedded UI %s\n", PROXY_VERSION, kUiVersion);
    printf("serve the llama.cpp Web UI and proxy the API to a llama-server backend\n\n");
    printf("Usage:\n");
    printf("  llama-webui [--backend HOST:PORT] [--port PORT] [--bind ADDR] [--open] [--assets DIR] [--verbose]\n\n");
    printf("Options (no mode flag = auto-detect the backend from /v1/models owned_by):\n");
    printf("  --backend URL|HOST:PORT  llama-server to proxy API/SSE requests to (default http://127.0.0.1:8080)\n");
    printf("  --port N                 port to listen on (default 7860)\n");
    printf("  --bind ADDR              listen address (default 127.0.0.1; use 0.0.0.0 for LAN)\n");
    printf("  --open                   open the UI in the default browser after listening (xdg-open)\n");
    printf("  --assets DIR             serve UI files from DIR instead of the embedded build\n");
    printf("  --verbose                log requests\n");
    printf("  --vllm                   vLLM/OpenAI compat: stub the llama.cpp-native endpoints\n");
    printf("                           (/props, /models/sse, /slots, ...) the webui probes so it\n");
    printf("                           works against vLLM; /v1/* (chat, models) passes through\n");
    printf("  --vllm-ctx N             override n_ctx in the /props stub (default: auto-detected\n");
    printf("                           from the backend's /v1/models max_model_len)\n");
    printf("  --basalt                 basalt backend: pass its real llama.cpp API through\n");
    printf("                           (/props, /slots, /v1/models, /v1/chat/completions, ...)\n");
    printf("                           and stub only the endpoints basalt lacks. Mutually\n");
    printf("                           exclusive with --vllm.\n");
    printf("  --version                print version + build stamp and exit\n");
}

int main(int argc, char ** argv) {
    signal(SIGPIPE, SIG_IGN); // writing to a closed socket must not kill us
    int port = 7860;
    std::string bindaddr = "127.0.0.1";
    bool open_browser = false;
    std::string backend = "http://127.0.0.1:8080";

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(argv[i]);

    for (size_t i = 0; i < args.size(); ++i) {
        std::string a = args[i];
        auto need = [&](const char * name) -> std::string {
            if (i + 1 >= args.size()) { fprintf(stderr, "missing value for %s\n", name); exit(2); }
            return args[++i];
        };
        if (a == "--backend" || a == "-b") backend = need("--backend");
        else if (a == "--port" || a == "-p") port = atoi(need("--port").c_str());
        else if (a == "--bind") bindaddr = need("--bind");
        else if (a == "--open") open_browser = true;
        else if (a == "--assets") g_assets_dir = need("--assets");
        else if (a == "--verbose" || a == "-v") g_verbose = true;
        else if (a == "--vllm") g_vllm = true;
        else if (a == "--vllm-ctx") g_vllm_ctx = atoll(need("--vllm-ctx").c_str());
        else if (a == "--basalt") g_basalt = true;
        else if (a == "--help" || a == "-h") { usage(); return 0; }
        else if (a == "--version") {
            printf("llama-webui-standalone v%s | embedded UI %s\n", PROXY_VERSION, kUiVersion);
            return 0;
        } else if (!a.empty() && a[0] != '-') {
            backend = a; // positional backend
        } else {
            fprintf(stderr, "unknown option: %s\n", a.c_str());
            usage();
            return 2;
        }
    }
    if (g_vllm && g_basalt) { fprintf(stderr, "error: --vllm and --basalt are mutually exclusive\n"); return 2; }
    g_auto_mode = !(g_vllm || g_basalt); // no explicit mode -> autodetect from /v1/models owned_by
    if (port <= 0 || port > 65535) { fprintf(stderr, "invalid port\n"); return 2; }
    if (!parse_backend(backend)) { fprintf(stderr, "invalid backend '%s'\n", backend.c_str()); return 2; }
    if (!load_assets()) {
        fprintf(stderr, "error: embedded UI assets missing\n");
        return 1;
    }

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) { fprintf(stderr, "socket() failed: %s\n", strerror(errno)); return 1; }
    int opt = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t) port);
    if (bindaddr == "0.0.0.0" || bindaddr == "*") addr.sin_addr.s_addr = INADDR_ANY;
    else if (bindaddr == "localhost") addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    else if (inet_pton(AF_INET, bindaddr.c_str(), &addr.sin_addr) != 1) {
        fprintf(stderr, "invalid bind address '%s'\n", bindaddr.c_str());
        return 2;
    }
    if (bind(ls, (struct sockaddr *) &addr, sizeof(addr)) < 0) {
        fprintf(stderr, "bind %s:%d failed: %s\n", bindaddr.c_str(), port, strerror(errno));
        return 1;
    }
    if (listen(ls, 64) < 0) { fprintf(stderr, "listen failed: %s\n", strerror(errno)); return 1; }

    printf("llama-webui-standalone v%s: serving embedded UI %s at http://%s:%d -> backend %s://%s:%d\n",
           PROXY_VERSION, kUiVersion, bindaddr.c_str(), port, g_backend.secure ? "https" : "http", g_backend.host.c_str(), g_backend.port);
    if (g_vllm) printf("vLLM compat mode: stubbing llama.cpp-native endpoints; /v1/* proxied to backend.\n");
    if (g_basalt) printf("basalt compat mode: passing basalt's llama.cpp API through; stubbing only its missing endpoints.\n");
    if (g_auto_mode) printf("backend mode: auto-detect (probes /v1/models owned_by on first request -> llamacpp/basalt/vllm).\n");
    printf("Press Ctrl+C to stop.\n");
    fflush(stdout);

    if (open_browser) {
        std::string url = "http://" + (bindaddr == "0.0.0.0" ? std::string("127.0.0.1") : bindaddr) +
                          ":" + std::to_string(port) + "/";
        std::string cmd = "xdg-open '" + url + "' >/dev/null 2>&1 &";
        if (system(cmd.c_str()) != 0) { /* headless: ignore */ }
    }

    for (;;) {
        int c = accept(ls, nullptr, nullptr);
        if (c < 0) {
            if (errno == EINTR) continue;
            continue;
        }
        struct timeval tmo; tmo.tv_sec = 30; tmo.tv_usec = 0;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tmo, sizeof(tmo));
        std::thread(handle_client, c).detach();
    }
    return 0;
}