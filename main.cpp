// llama-webui-standalone: serves the embedded llama.cpp Web UI (SvelteKit split build)
// and reverse-proxies every non-static request (API, SSE streams) to a llama-server backend.
// Self-contained: assets are embedded as Win32 RCDATA resources, no external runtime.
//
// Build: see build.cmd (MSVC, /MT static CRT).

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "assets_table.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winhttp.lib")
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
    DWORD size = 0;
};

static std::unordered_map<std::string, Asset> g_assets;
static std::string g_assets_dir;
static Backend g_backend;
static std::atomic<bool> g_verbose{false};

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
    std::vector<std::pair<std::string, std::string>> headers; // original name, value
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
            // consume trailing CRLF (and trailers) simply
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

static std::string wide_to_utf8(const std::wstring & w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), NULL, 0, NULL, NULL);
    std::string out((size_t) n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), &out[0], n, NULL, NULL);
    return out;
}
static std::wstring utf8_to_wide(const std::string & s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), NULL, 0);
    std::wstring out((size_t) n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), &out[0], n);
    return out;
}

static void proxy_request(SOCKET c, const HttpRequest & rq) {
    std::wstring whost = utf8_to_wide(g_backend.host);
    std::wstring wmethod = utf8_to_wide(rq.method);
    std::wstring wtarget = utf8_to_wide(rq.target);

    HINTERNET ses = WinHttpOpen(L"llama-webui-standalone/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET con = nullptr, req = nullptr;
    auto cleanup = [&]() {
        if (req) WinHttpCloseHandle(req);
        if (con) WinHttpCloseHandle(con);
        if (ses) WinHttpCloseHandle(ses);
    };
    if (!ses) {
        send_simple(c, 502, "Bad Gateway", "application/json", "{\"error\":{\"message\":\"WinHttpOpen failed\"}}");
        return;
    }
    WinHttpSetTimeouts(ses, 10000, 10000, 60000, 0xFFFFFFFFu);
    con = WinHttpConnect(ses, whost.c_str(), (INTERNET_PORT) g_backend.port, 0);
    if (!con) {
        send_simple(c, 502, "Bad Gateway", "application/json", "{\"error\":{\"message\":\"backend connect failed\"}}");
        cleanup();
        return;
    }
    req = WinHttpOpenRequest(con, wmethod.c_str(), wtarget.c_str(), NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, g_backend.secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        send_simple(c, 502, "Bad Gateway", "application/json", "{\"error\":{\"message\":\"WinHttpOpenRequest failed\"}}");
        cleanup();
        return;
    }

    static const char * skip_req[] = {
        "host", "connection", "content-length", "transfer-encoding", "expect",
        "proxy-connection", "upgrade", "keep-alive", "te", "trailer", "http2-settings",
        "accept-encoding"
    };
    std::string hdrs;
    for (auto & kv : rq.headers) {
        std::string ln = lower(kv.first);
        bool skip = false;
        for (auto * s : skip_req) if (ln == s) { skip = true; break; }
        if (skip) continue;
        hdrs += kv.first + ": " + kv.second + "\r\n";
    }

    std::wstring whdrs = utf8_to_wide(hdrs);
    BOOL ok = WinHttpSendRequest(req,
        whdrs.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : whdrs.c_str(),
        whdrs.empty() ? 0 : (DWORD) -1,
        rq.body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID) rq.body.data(),
        (DWORD) rq.body.size(), (DWORD) rq.body.size(), 0);
    if (ok) ok = WinHttpReceiveResponse(req, NULL);
    if (!ok) {
        DWORD err = GetLastError();
        std::string msg = "{\"error\":{\"message\":\"backend request failed (WinHTTP error " + std::to_string(err) + ")\"}}";
        send_simple(c, 502, "Bad Gateway", "application/json", msg);
        cleanup();
        return;
    }

    DWORD status = 0, slen = sizeof(status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &slen, WINHTTP_NO_HEADER_INDEX);
    wchar_t stext_w[128] = L"";
    DWORD stlen = sizeof(stext_w);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_TEXT, WINHTTP_HEADER_NAME_BY_INDEX,
                        stext_w, &stlen, WINHTTP_NO_HEADER_INDEX);
    std::string stext = wide_to_utf8(stext_w);
    if (stext.empty()) stext = (status == 200) ? "OK" : "Status";

    // Raw response headers
    DWORD hsz = 0;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                        NULL, &hsz, WINHTTP_NO_HEADER_INDEX);
    std::string raw_headers;
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && hsz > 0) {
        std::vector<wchar_t> wbuf((hsz / sizeof(wchar_t)) + 2);
        DWORD hsz2 = (DWORD) (wbuf.size() * sizeof(wchar_t));
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                                wbuf.data(), &hsz2, WINHTTP_NO_HEADER_INDEX)) {
            raw_headers = wide_to_utf8(std::wstring(wbuf.data()));
        }
    }

    static const char * skip_resp[] = {
        "connection", "transfer-encoding", "content-length", "keep-alive",
        "proxy-authenticate", "trailer", "upgrade"
    };
    std::vector<std::string> pass_lines;
    long long content_length = -1;
    {
        size_t p = raw_headers.find("\r\n");
        if (p != std::string::npos) p += 2; else p = raw_headers.size();
        while (p < raw_headers.size()) {
            size_t e = raw_headers.find("\r\n", p);
            if (e == std::string::npos) e = raw_headers.size();
            std::string line = raw_headers.substr(p, e - p);
            p = e + 2;
            if (line.empty()) continue;
            size_t col = line.find(':');
            if (col == std::string::npos) continue;
            std::string ln = lower(trim(line.substr(0, col)));
            std::string val = trim(line.substr(col + 1));
            if (ln == "content-length") {
                try { content_length = std::stoll(val); } catch (...) {}
                continue;
            }
            bool skip = false;
            for (auto * s : skip_resp) if (ln == s) { skip = true; break; }
            if (skip) continue;
            pass_lines.push_back(line);
        }
    }

    bool head_only = rq.method == "HEAD";
    std::string out = "HTTP/1.1 " + std::to_string(status) + " " + stext + "\r\n";
    for (auto & l : pass_lines) out += l + "\r\n";
    if (content_length >= 0) {
        out += "Content-Length: " + std::to_string(content_length) + "\r\n";
    } else if (!head_only) {
        out += "Transfer-Encoding: chunked\r\n";
    }
    out += "Connection: close\r\n\r\n";
    send_all(c, out.data(), out.size());

    if (!head_only) {
        bool use_cl = content_length >= 0;
        long long sent_total = 0;
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
            std::vector<char> chunk(avail);
            DWORD got = 0;
            if (!WinHttpReadData(req, chunk.data(), avail, &got) || got == 0) break;
            if (use_cl) {
                long long remain = content_length - sent_total;
                if (remain <= 0) break;
                DWORD n = (DWORD) std::min<long long>(got, remain);
                if (!send_all(c, chunk.data(), n)) break;
                sent_total += n;
                if (sent_total >= content_length) break;
            } else {
                char hdr[32];
                int hl = snprintf(hdr, sizeof(hdr), "%x\r\n", (unsigned) got);
                if (!send_all(c, hdr, (size_t) hl) || !send_all(c, chunk.data(), got) ||
                    !send_all(c, "\r\n", 2)) break;
            }
        }
        if (!use_cl) send_all(c, "0\r\n\r\n", 5);
    }
    cleanup();
}

static void handle_client(SOCKET c) {
    HttpRequest rq;
    if (read_request(c, rq)) {
        if (g_verbose) logf("%s %s\n", rq.method.c_str(), rq.target.c_str());
        if (!serve_static(c, rq)) {
            proxy_request(c, rq);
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

static void usage() {
    printf("llama-webui-standalone - serve the llama.cpp Web UI and proxy the API to a llama-server backend\n\n");
    printf("Usage:\n");
    printf("  llama-webui.exe [--backend HOST:PORT] [--port PORT] [--bind ADDR] [--open] [--assets DIR] [--verbose]\n\n");
    printf("Options:\n");
    printf("  --backend URL|HOST:PORT  llama-server to proxy API/SSE requests to (default http://127.0.0.1:8080)\n");
    printf("  --port N                 port to listen on (default 7860)\n");
    printf("  --bind ADDR              listen address (default 127.0.0.1; use 0.0.0.0 for LAN)\n");
    printf("  --open                   open the UI in the default browser after listening\n");
    printf("  --assets DIR             serve UI files from DIR instead of the embedded build\n");
    printf("  --verbose                log requests\n");
    printf("  --version                print embedded UI version and exit\n");
}

int main(int argc, char ** argv) {
    SetConsoleOutputCP(CP_UTF8);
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
        else if (a == "--help" || a == "-h") { usage(); return 0; }
        else if (a == "--version") {
            auto it = g_assets.find("build.json");
            // assets not loaded yet; report constant
            printf("llama-webui-standalone (embedded UI b13465)\n");
            return 0;
        } else if (!a.empty() && a[0] != '-') {
            backend = a; // positional backend
        } else {
            fprintf(stderr, "unknown option: %s\n", a.c_str());
            usage();
            return 2;
        }
    }
    if (port <= 0 || port > 65535) { fprintf(stderr, "invalid port\n"); return 2; }
    if (!parse_backend(backend)) { fprintf(stderr, "invalid backend '%s'\n", backend.c_str()); return 2; }
    if (!load_assets()) {
        fprintf(stderr, "error: embedded UI assets missing\n");
        return 1;
    }
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { fprintf(stderr, "WSAStartup failed\n"); return 1; }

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

    printf("llama-webui-standalone: serving embedded UI (b13465) at http://%s:%d -> backend %s://%s:%d\n",
           bindaddr.c_str(), port, g_backend.secure ? "https" : "http", g_backend.host.c_str(), g_backend.port);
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
