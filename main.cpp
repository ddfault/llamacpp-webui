// llama-webui-standalone (Windows): serves the embedded llama.cpp Web UI (SvelteKit
// split build) and reverse-proxies every non-static request (API, SSE streams) to a
// llama-server backend. Self-contained: UI assets are embedded as Win32 RCDATA
// resources, no external runtime. Pure HTTP: no WinHTTP, no libcurl, no OpenSSL —
// a raw-socket Winsock server + a hand-rolled HTTP/1.1 client.
//
// Build: see build.cmd (MSVC, /MT static CRT).
//
// The client side is a direct port of the Linux reference (standalone-webui-linux):
// it reads the backend status line + headers, then streams the body (chunked-aware)
// back to the browser. Because the backend socket is watched with WSAPoll alongside
// the browser socket during streaming, the Stop/abort button actually cancels backend
// generation (which WinHTTP could not do cleanly).

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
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

#include "assets_table.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")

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
static bool g_vllm = false;         // --vllm: shim llama.cpp-native endpoints for a vLLM backend
static long long g_vllm_ctx = -1;   // --vllm-ctx override; -1 = auto-detect from the backend's /v1/models
static std::string g_vllm_models_body;    // cached /v1/models response body
static bool g_vllm_models_cached = false;
static bool g_basalt = false;       // --basalt: basalt serves the real llama.cpp API; pass it through, stub only its gaps
static bool g_auto_mode = true;     // no explicit --vllm/--basalt: detect the backend from /v1/models on first use
static bool g_mode_detected = false;
static std::mutex g_mode_mutex;
static bool g_fixture_mode = false; // --models-json/--props-json: serve canned JSON, no backend (test lab)
static std::string g_models_json;   // --models-json: file path or inline JSON for /v1/models
static std::string g_props_json;    // --props-json: file path or inline JSON for /props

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

// Load the embedded UI assets (Win32 RCDATA resources compiled from assets.rc).
static bool load_assets() {
    for (int i = 0; i < kAssetCount; ++i) {
        const EmbeddedAsset & e = kAssets[i];
        HRSRC hr = FindResourceA(NULL, MAKEINTRESOURCEA(e.id), RT_RCDATA);
        if (!hr) { logf("warning: resource %d (%s) missing\n", e.id, e.name); continue; }
        DWORD sz = SizeofResource(NULL, hr);
        HGLOBAL hg = LoadResource(NULL, hr);
        const void * data = hg ? LockResource(hg) : nullptr;
        if (!data || sz == 0) continue;
        Asset a;
        a.name = e.name;
        a.mime = e.mime;
        a.immutable = e.immutable;
        a.data = data;
        a.size = sz;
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

static bool send_all(SOCKET s, const void * data, size_t len) {
    const char * p = (const char *) data;
    while (len > 0) {
        int n = send(s, p, (int) std::min<size_t>(len, 1 << 20), 0);
        if (n <= 0) return false;
        p += n;
        len -= (size_t) n;
    }
    return true;
}

static void send_simple(SOCKET c, int code, const char * status, const std::string & ctype,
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
    if (p.empty() || p[0] == '/' || p.find('\\') != std::string::npos) return false;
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

static bool recv_into(SOCKET c, std::string & buf, size_t min_size, char * tmp, size_t tmpsz) {
    while (buf.size() < min_size) {
        int n = recv(c, tmp, (int) tmpsz, 0);
        if (n <= 0) return false;
        buf.append(tmp, (size_t) n);
        if (buf.size() > (size_t) 512 * 1024 * 1024) return false;
    }
    return true;
}

// Decode a fully-buffered chunked body (used for reading request bodies from the browser).
static bool decode_chunked_body(SOCKET c, std::string & buf, std::string & out, char * tmp, size_t tmpsz) {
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

static bool read_request(SOCKET c, HttpRequest & rq) {
    std::string buf;
    char tmp[16384];
    size_t hdr_end;
    while ((hdr_end = buf.find("\r\n\r\n")) == std::string::npos) {
        int n = recv(c, tmp, sizeof(tmp), 0);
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
            int n = recv(c, tmp, sizeof(tmp), 0);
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

static bool serve_static(SOCKET c, const HttpRequest & rq) {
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

// ===================== backend client (Winsock HTTP/1.1) =====================

static SOCKET backend_connect(const std::string & host, int port) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo * res = nullptr;
    std::string ps = std::to_string(port);
    if (getaddrinfo(host.c_str(), ps.c_str(), &hints, &res) != 0) return INVALID_SOCKET;
    SOCKET fd = INVALID_SOCKET;
    for (struct addrinfo * p = res; p; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd == INVALID_SOCKET) continue;
        if (connect(fd, p->ai_addr, (int) p->ai_addrlen) == 0) break;
        closesocket(fd);
        fd = INVALID_SOCKET;
    }
    freeaddrinfo(res);
    return fd;
}

// Streaming sink: frames each piece as an HTTP chunk toward the browser.
struct ChunkSink {
    SOCKET fd;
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
static bool read_response_head(SOCKET fd, std::string & buf, char * tmp, size_t tmpsz,
                               int & status_code, std::string & status_text,
                               std::vector<std::pair<std::string, std::string>> & headers,
                               std::string & body_already) {
    size_t hdr_end;
    for (;;) {
        while ((hdr_end = buf.find("\r\n\r\n")) == std::string::npos) {
            int n = recv(fd, tmp, (int) tmpsz, 0);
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
static int recv_backend_watch(SOCKET bs, SOCKET c, char * tmp, size_t tmpsz) {
    WSAPOLLFD pf[2];
    pf[0].fd = bs; pf[0].events = POLLIN; pf[0].revents = 0;
    pf[1].fd = c;  pf[1].events = POLLIN; pf[1].revents = 0;
    for (;;) {
        int r = WSAPoll(pf, 2, -1);
        if (r < 0) { if (WSAGetLastError() == WSAEINTR) continue; return -2; }
        if (pf[1].revents & (POLLHUP | POLLERR | POLLNVAL)) return -1; // browser gone -> abort
        if (pf[1].revents & POLLIN) {
            char b;
            int rr = recv(c, &b, 1, MSG_PEEK);
            if (rr == 0) return -1; // browser closed -> abort
            if (rr < 0) {
                int err = WSAGetLastError();
                if (err == WSAEWOULDBLOCK || err == WSAEINTR) continue;
                return -2;
            }
            // rr > 0 should not occur mid-response; fall through to the backend check
        }
        if (pf[0].revents & POLLIN) {
            int n = recv(bs, tmp, (int) tmpsz, 0);
            if (n < 0) { if (WSAGetLastError() == WSAEINTR) continue; return -2; }
            return n; // >0 data, 0 backend closed
        }
        if (pf[0].revents & (POLLHUP | POLLERR | POLLNVAL)) return 0; // backend closed
        // no actionable event (spurious wakeup): poll again
    }
}

static void proxy_request(SOCKET c, const HttpRequest & rq) {
    if (g_backend.secure) {
        send_simple(c, 501, "Not Implemented", "application/json",
                    "{\"error\":{\"message\":\"https backend not supported in this build (http only)\"}}");
        return;
    }
    SOCKET bs = backend_connect(g_backend.host, g_backend.port);
    if (bs == INVALID_SOCKET) {
        send_simple(c, 502, "Bad Gateway", "application/json",
                    "{\"error\":{\"message\":\"backend connect failed\"}}");
        return;
    }
    // Windows sockets block by default (no SO_RCVTIMEO on the backend socket = SSE-safe);
    // just cap the send timeout.
    DWORD stv = 30000;
    setsockopt(bs, SOL_SOCKET, SO_SNDTIMEO, (const char *) &stv, sizeof(stv));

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
        closesocket(bs);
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
        closesocket(bs);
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
    if (!send_all(c, out.data(), out.size())) { closesocket(bs); return; }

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
                    int n = recv_backend_watch(bs, c, tmp, sizeof(tmp));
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
                    int n = recv_backend_watch(bs, c, tmp, sizeof(tmp));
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
                int n = recv_backend_watch(bs, c, tmp, sizeof(tmp));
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
                int n = recv_backend_watch(bs, c, tmp, sizeof(tmp));
                if (n == -1) { browser_gone = true; break; }
                if (n <= 0) break;
                sink(tmp, (size_t) n);
            }
        }
        // Terminate the browser-facing chunked stream (skip if the browser already left).
        if (!browser_gone) send_all(c, "0\r\n\r\n", 5);
    }
    closesocket(bs);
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
    SOCKET bs = backend_connect(g_backend.host, g_backend.port);
    if (bs == INVALID_SOCKET) return false;
    DWORD rtv = 10000; // 10s receive cap; the models list is small
    setsockopt(bs, SOL_SOCKET, SO_RCVTIMEO, (const char *) &rtv, sizeof(rtv));
    std::string req = "GET /v1/models HTTP/1.1\r\nHost: " + g_backend.host + ":" +
                      std::to_string(g_backend.port) + "\r\nAccept: application/json\r\nConnection: close\r\n\r\n";
    if (!send_all(bs, req.data(), req.size())) { closesocket(bs); return false; }
    std::string resp; char tmp[16384];
    for (;;) {
        int n = recv(bs, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        resp.append(tmp, (size_t) n);
        if (resp.size() > (size_t) 4 * 1024 * 1024) break;
    }
    closesocket(bs);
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
static bool vllm_compat(SOCKET c, const HttpRequest & rq) {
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

// In --basalt mode basalt already implements the llama.cpp server API (/props, /slots,
// /tokenize, /detokenize, /health, /status, /v1/models, /v1/chat/completions,
// /apply-template, ...), so those pass through untouched and the webui gets basalt's real
// properties (n_ctx, modalities, reasoning effort, params). We intercept only the few
// webui endpoints basalt does not expose, so the UI neither 404-spams nor sits in an SSE
// reconnect loop. Returns true if the request was handled here.
static bool basalt_compat(SOCKET c, const HttpRequest & rq) {
    if (!g_basalt) return false;
    std::string path = rq.target;
    size_t q = path.find('?');
    if (q != std::string::npos) path = path.substr(0, q);
    if (path.size() > 1 && path.back() == '/') path.pop_back();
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

// ---- Fixture / test mode ---------------------------------------------------
// Serve /v1/models and /props from user-supplied JSON (file path or inline),
// re-reading on every request so you can edit the file and refresh the browser
// to see how the chat header renders a model name - no backend required.
static bool read_whole_file(const std::string & path, std::string & out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.clear();
    char buf[1 << 16];
    while (true) {
        f.read(buf, sizeof(buf));
        std::streamsize got = f.gcount();
        if (got > 0) out.append(buf, static_cast<size_t>(got));
        if (got < static_cast<std::streamsize>(sizeof(buf))) break; // last chunk (eof/error)
    }
    return true;
}
static bool resolve_json_source(const std::string & spec, std::string & out) {
    if (spec.empty()) return false;
    if (spec[0] == '{' || spec[0] == '[') { out = spec; return true; } // inline JSON
    return read_whole_file(spec, out);                                  // file path
}
static bool fixture_compat(SOCKET c, const HttpRequest & rq) {
    if (!g_fixture_mode) return false;
    std::string path = rq.target;
    size_t q = path.find('?');
    if (q != std::string::npos) path = path.substr(0, q);
    if (path.size() > 1 && path.back() == '/') path.pop_back();
    const std::string & m = rq.method;
    if (path == "/v1/models" && m == "GET") {
        std::string body;
        if (resolve_json_source(g_models_json, body)) send_simple(c, 200, "OK", "application/json", body);
        else send_simple(c, 200, "OK", "application/json", "{\"object\":\"list\",\"data\":[]}");
        return true;
    }
    if (path == "/props" && m == "GET") {
        std::string body;
        if (resolve_json_source(g_props_json, body)) send_simple(c, 200, "OK", "application/json", body);
        else send_simple(c, 200, "OK", "application/json", "{}");
        return true;
    }
    // Stub the endpoints the webui probes at init so it neither shows "Server unavailable"
    // nor spins in a reconnect loop. No backend is contacted in fixture mode.
    if (path == "/models/sse" || path == "/sse" || path == "/tools/tasks/events") {
        std::string h = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
        send_all(c, h.data(), h.size());
        return true;
    }
    if (path == "/models/load" || path == "/models/unload") { send_simple(c, 200, "OK", "application/json", "{}"); return true; }
    if (path == "/health" || path == "/status" || path == "/v1/status") { send_simple(c, 200, "OK", "application/json", "{\"status\":\"ok\"}"); return true; }
    if (path == "/slots") { send_simple(c, 200, "OK", "application/json", "[]"); return true; }
    if (path == "/tokenize") { send_simple(c, 200, "OK", "application/json", "{\"tokens\":[],\"n_tokens\":0}"); return true; }
    if (path == "/detokenize") { send_simple(c, 200, "OK", "application/json", "{\"content\":\"\"}"); return true; }
    if (path == "/apply-template") { send_simple(c, 200, "OK", "application/json", "{\"prompt\":\"\"}"); return true; }
    if (path == "/v1/chat/completions" || path == "/completion" || path == "/v1/completions") {
        send_simple(c, 200, "OK", "application/json",
            "{\"id\":\"fixture\",\"object\":\"chat.completion\",\"created\":0,\"model\":\"fixture\",\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\",\"content\":\"(fixture mode: no backend)\"},\"finish_reason\":\"stop\"}],\"usage\":{}}");
        return true;
    }
    send_simple(c, 200, "OK", "application/json", "{}"); // anything else: harmless empty 200
    return true;
}

static void handle_client(SOCKET c) {
    HttpRequest rq;
    if (read_request(c, rq)) {
        if (g_verbose) logf("%s %s\n", rq.method.c_str(), rq.target.c_str());
        if (!serve_static(c, rq)) {
            if (!fixture_compat(c, rq)) { // fixture mode serves canned JSON + stubs; no backend
                ensure_mode_detected(); // lazy: pick vllm/basalt/passthrough from /v1/models if no flag
                if (!vllm_compat(c, rq) && !basalt_compat(c, rq)) {
                    proxy_request(c, rq);
                }
            }
        }
    }
    shutdown(c, SD_SEND);
    closesocket(c);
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
// be told apart from an older one. UI_VERSION is the embedded llama-ui release;
// keep it in sync with build.cmd's UI_TAG.
static const char PROXY_VERSION[] = "1.3";
static const char UI_VERSION[]    = "b13810";

static void usage() {
    printf("llama-webui-standalone v%s | embedded UI %s\n", PROXY_VERSION, UI_VERSION);
    printf("serve the llama.cpp Web UI and proxy the API to a llama-server backend\n\n");
    printf("Usage:\n");
    printf("  llama-webui.exe [--backend HOST:PORT] [--port PORT] [--bind ADDR] [--open] [--assets DIR] [--verbose]\n\n");
    printf("Options (no mode flag = auto-detect the backend from /v1/models owned_by):\n");
    printf("  --backend URL|HOST:PORT  llama-server to proxy API/SSE requests to (default http://127.0.0.1:8080)\n");
    printf("  --port N                 port to listen on (default 7860)\n");
    printf("  --bind ADDR              listen address (default 127.0.0.1; use 0.0.0.0 for LAN)\n");
    printf("  --open                   open the UI in the default browser after listening\n");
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
    printf("  --models-json F|JSON     fixture/test mode: serve this JSON for /v1/models (a file\n");
    printf("                           path or inline). Re-read each request - edit + refresh to test.\n");
    printf("  --props-json F|JSON      fixture/test mode: serve this JSON for /props. With either\n");
    printf("                           flag no backend is needed; other endpoints are stubbed.\n");
    printf("  --version                print version and exit\n");
}

int main(int argc, char ** argv) {
    SetConsoleOutputCP(CP_UTF8);
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { fprintf(stderr, "WSAStartup failed\n"); return 1; }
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
        else if (a == "--models-json") g_models_json = need("--models-json");
        else if (a == "--props-json") g_props_json = need("--props-json");
        else if (a == "--help" || a == "-h") { usage(); return 0; }
        else if (a == "--version") {
            printf("llama-webui-standalone v%s | embedded UI %s\n", PROXY_VERSION, UI_VERSION);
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
    g_fixture_mode = !(g_models_json.empty() && g_props_json.empty()); // --models-json/--props-json -> fixture mode
    g_auto_mode = !(g_vllm || g_basalt); // no explicit mode -> autodetect from /v1/models owned_by
    if (port <= 0 || port > 65535) { fprintf(stderr, "invalid port\n"); return 2; }
    if (!parse_backend(backend)) { fprintf(stderr, "invalid backend '%s'\n", backend.c_str()); return 2; }
    if (!load_assets()) {
        fprintf(stderr, "error: embedded UI assets missing\n");
        return 1;
    }

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) { fprintf(stderr, "socket() failed\n"); return 1; }
    int opt = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *) &opt, sizeof(opt));

    sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short) port);
    if (bindaddr == "0.0.0.0" || bindaddr == "*") addr.sin_addr.s_addr = INADDR_ANY;
    else if (bindaddr == "localhost") addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    else if (inet_pton(AF_INET, bindaddr.c_str(), &addr.sin_addr) != 1) {
        fprintf(stderr, "invalid bind address '%s'\n", bindaddr.c_str());
        return 2;
    }
    if (bind(ls, (sockaddr *) &addr, sizeof(addr)) == SOCKET_ERROR) {
        fprintf(stderr, "bind %s:%d failed (error %d)\n", bindaddr.c_str(), port, WSAGetLastError());
        return 1;
    }
    if (listen(ls, 64) == SOCKET_ERROR) { fprintf(stderr, "listen failed\n"); return 1; }

    if (g_fixture_mode) {
        printf("llama-webui-standalone v%s: serving embedded UI %s at http://%s:%d (fixture mode - no backend)\n",
               PROXY_VERSION, UI_VERSION, bindaddr.c_str(), port);
        printf("fixture/test mode: /v1/models + /props served from supplied JSON; other endpoints stubbed.\n");
    } else {
        printf("llama-webui-standalone v%s: serving embedded UI %s at http://%s:%d -> backend %s://%s:%d\n",
               PROXY_VERSION, UI_VERSION, bindaddr.c_str(), port, g_backend.secure ? "https" : "http", g_backend.host.c_str(), g_backend.port);
        if (g_vllm) printf("vLLM compat mode: stubbing llama.cpp-native endpoints; /v1/* proxied to backend.\n");
        if (g_basalt) printf("basalt compat mode: passing basalt's llama.cpp API through; stubbing only its missing endpoints.\n");
        if (g_auto_mode) printf("backend mode: auto-detect (probes /v1/models owned_by on first request -> llamacpp/basalt/vllm).\n");
    }
    printf("Press Ctrl+C to stop.\n");
    fflush(stdout);

    if (open_browser) {
        std::string url = "http://" + (bindaddr == "0.0.0.0" ? std::string("127.0.0.1") : bindaddr) +
                          ":" + std::to_string(port) + "/";
        ShellExecuteA(NULL, "open", url.c_str(), NULL, NULL, SW_SHOWNORMAL);
    }

    for (;;) {
        SOCKET c = accept(ls, NULL, NULL);
        if (c == INVALID_SOCKET) continue;
        DWORD tmo = 30000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *) &tmo, sizeof(tmo));
        std::thread(handle_client, c).detach();
    }
    return 0;
}