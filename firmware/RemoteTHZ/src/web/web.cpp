#include "web.h"

#include <ArduinoJson.h>
#include <SD.h>
#include <Update.h>
#include <esp_http_server.h>
#include <sys/time.h>

#include <functional>
#include <utility>
#include <vector>

#include "../app/core.h"
#include "../app/metrics.h"
#include "../app/presets.h"
#include "../hw/sdlog.h"
#include "../thz/faults.h"
#include "../thz/poller.h"
#include "api.h"
#include "index_html.h"

// ESP-IDF's HTTP server: its own task, several sockets at once, no waiting on
// idle keep-alive connections (Arduino's WebServer serves one client at a
// time and waits up to 5 s for one that has not sent anything yet).
//
// A handler runs in two steps: under core::Lock it builds the answer into the
// request context (send / sendHeader / streamFile); after releasing the lock
// the answer goes out over WiFi, so slow clients never hold up the main loop.

namespace web {

static httpd_handle_t s_httpd = nullptr;
static String s_token;
static volatile uint32_t s_requests = 0;

// Answer body as a chain of 1 KB blocks: the board has no PSRAM and its heap
// is fragmented, so large answers must never need one big contiguous block.
struct Blocks : Print {
    static constexpr size_t K = 1024;
    std::vector<char*> b;
    size_t n = 0;
    bool failed = false;
    size_t write(uint8_t c) override {
        if (failed) return 0;
        if (n == b.size() * K) {
            char* p = static_cast<char*>(malloc(K));
            if (!p) {
                failed = true;
                return 0;
            }
            b.push_back(p);
        }
        b[n / K][n % K] = char(c);
        n++;
        return 1;
    }
    size_t write(const uint8_t* p, size_t len) override {
        for (size_t i = 0; i < len; i++)
            if (!write(p[i])) return i;
        return len;
    }
    void pop() {  // drop the last character (used to extend a closed JSON object)
        if (n) n--;
    }
    void clear() {
        for (char* p : b) free(p);
        b.clear();
        n = 0;
        failed = false;
    }
    ~Blocks() { clear(); }
};

struct Ctx {
    httpd_req_t* req;
    String query, body;
    bool form = false;  // body is application/x-www-form-urlencoded
    int code = 200;
    String type = "text/plain";
    String out;
    std::vector<std::pair<String, String>> headers;
    File file;  // streamed after the lock is released
    bool hasFile = false;
    const char* staticOut = nullptr;  // constant text (the page) sent without copying
    Blocks blocks;  // sent after the lock is released
    bool hasBlocks = false;
};
static Ctx* s_ctx = nullptr;  // handlers run one after another in the server task

static String urlDecode(const String& in) {
    String out;
    out.reserve(in.length());
    for (size_t i = 0; i < in.length(); i++) {
        const char c = in[i];
        if (c == '+') {
            out += ' ';
        } else if (c == '%' && i + 2 < in.length() && isxdigit((unsigned char)in[i + 1]) && isxdigit((unsigned char)in[i + 2])) {
            out += char(strtol(in.substring(i + 1, i + 3).c_str(), nullptr, 16));
            i += 2;
        } else {
            out += c;
        }
    }
    return out;
}

static bool findArg(const String& src, const char* name, String& out) {
    const size_t n = strlen(name);
    int from = 0;
    while (from <= int(src.length())) {
        int amp = src.indexOf('&', from);
        if (amp < 0) amp = src.length();
        const int eq = src.indexOf('=', from);
        const int keyEnd = eq >= 0 && eq < amp ? eq : amp;
        if (size_t(keyEnd - from) == n && strncmp(src.c_str() + from, name, n) == 0) {
            out = keyEnd < amp ? urlDecode(src.substring(keyEnd + 1, amp)) : String();
            return true;
        }
        from = amp + 1;
    }
    return false;
}

static String arg(const char* name) {
    String v;
    if (!s_ctx) return v;
    if (findArg(s_ctx->query, name, v)) return v;
    if (s_ctx->form && findArg(s_ctx->body, name, v)) return v;
    return String();
}
static const String& body() { return s_ctx->body; }

static void send(int code, const char* type = "text/plain", const String& content = String()) {
    s_ctx->code = code;
    s_ctx->type = type;
    s_ctx->out = content;
}
static void sendHeader(const String& name, const String& value) { s_ctx->headers.push_back({name, value}); }
static void streamFile(File& f, const char* type) {
    s_ctx->code = 200;
    s_ctx->type = type;
    s_ctx->file = f;
    s_ctx->hasFile = true;
}

// The document is serialized in finish(), in 1 KB chunks: large answers
// (entities, fault table) need no big contiguous String, which the
// fragmented heap often cannot provide (the answer used to arrive empty).
static constexpr const char* kNoMemory = R"({"error":"out of memory while building the answer, try again"})";

// Start a streamed JSON answer; write it with out().
static Print& stream(const char* type = "application/json") {
    s_ctx->code = 200;
    s_ctx->type = type;
    s_ctx->blocks.clear();
    s_ctx->hasBlocks = true;
    return s_ctx->blocks;
}
// After the handler: a failed allocation turns the answer into a 500.
static void checkStream() {
    if (s_ctx->hasBlocks && s_ctx->blocks.failed) {
        s_ctx->blocks.clear();
        s_ctx->hasBlocks = false;
        send(500, "application/json", kNoMemory);
    }
}

static void sendJson(JsonDocument& doc, int code = 200) {
    if (doc.overflowed()) return send(500, "application/json", kNoMemory);
    serializeJson(doc, stream());
    s_ctx->code = code;
    doc.clear();  // the blocks hold the text now
}

static void sendError(const String& err, int code = 400) {
    JsonDocument d;
    d["error"] = err;
    sendJson(d, code);
}

static bool authorized() {
    char auth[48] = "";
    httpd_req_get_hdr_value_str(s_ctx->req, "Authorization", auth, sizeof(auth));
    if (strncmp(auth, "Bearer ", 7) == 0 && s_token == auth + 7) return true;
    if (arg("token") == s_token) return true;
    send(401, "application/json", R"({"error":"unauthorized: token is shown on the Cardputer"})");
    return false;
}

static const char* statusText(int code) {
    switch (code) {
        case 200: return "200 OK";
        case 202: return "202 Accepted";
        case 400: return "400 Bad Request";
        case 401: return "401 Unauthorized";
        case 404: return "404 Not Found";
        case 405: return "405 Method Not Allowed";
        case 413: return "413 Payload Too Large";
        default: return "500 Internal Server Error";
    }
}

static esp_err_t finish(Ctx& c) {
    httpd_req_t* r = c.req;
    httpd_resp_set_status(r, statusText(c.code));
    httpd_resp_set_type(r, c.type.c_str());
    for (auto& h : c.headers) httpd_resp_set_hdr(r, h.first.c_str(), h.second.c_str());
    if (c.staticOut) return httpd_resp_send(r, c.staticOut, HTTPD_RESP_USE_STRLEN);
    if (c.hasBlocks) {
        esp_err_t e = ESP_OK;
        for (size_t i = 0; i < c.blocks.b.size() && e == ESP_OK; i++) {
            const size_t len = std::min(Blocks::K, c.blocks.n - i * Blocks::K);
            e = httpd_resp_send_chunk(r, c.blocks.b[i], len);
        }
        c.blocks.clear();
        return e == ESP_OK ? httpd_resp_send_chunk(r, nullptr, 0) : e;
    }
    if (!c.hasFile) return httpd_resp_send(r, c.out.c_str(), c.out.length());
    static uint8_t buf[4096];  // only the server task streams
    esp_err_t e = ESP_OK;
    while (e == ESP_OK) {
        const size_t n = c.file.read(buf, sizeof(buf));
        if (!n) break;
        e = httpd_resp_send_chunk(r, reinterpret_cast<const char*>(buf), n);
    }
    c.file.close();
    if (e == ESP_OK) e = httpd_resp_send_chunk(r, nullptr, 0);
    return e;
}

struct Route {
    std::function<void()> fn;
    bool auth;
    std::function<void(Print&)> direct;  // set: streamed to the socket, see directRoute
};

// Answer written straight to the socket in 1 KB chunks while the handler runs:
// for answers read from the SD card (history, states, daily), which grow with
// the day and must never be held in RAM. Only the server task uses it.
struct ChunkOut : Print {
    httpd_req_t* r;
    static char buf[1024];
    size_t n = 0;
    esp_err_t e = ESP_OK;
    explicit ChunkOut(httpd_req_t* req) : r(req) {}
    void flush() override {
        if (n && e == ESP_OK) e = httpd_resp_send_chunk(r, buf, n);
        n = 0;
    }
    size_t write(uint8_t c) override {
        if (e != ESP_OK) return 0;  // client gone: the handler finishes without sending
        if (n == sizeof(buf)) flush();
        buf[n++] = char(c);
        return 1;
    }
    size_t write(const uint8_t* p, size_t len) override {
        for (size_t i = 0; i < len; i++) write(p[i]);
        return e == ESP_OK ? len : 0;
    }
};
char ChunkOut::buf[1024];

static constexpr size_t kMaxBody = 64 * 1024;  // preset imports are the largest

static esp_err_t dispatch(httpd_req_t* r) {
    const Route* route = static_cast<const Route*>(r->user_ctx);
    Ctx c;
    c.req = r;
    s_requests++;
    const size_t qlen = httpd_req_get_url_query_len(r);
    if (qlen) {
        std::vector<char> q(qlen + 1);
        if (httpd_req_get_url_query_str(r, q.data(), q.size()) == ESP_OK) c.query = q.data();
    }
    if (r->content_len > kMaxBody) {
        s_ctx = &c;
        sendError("request body too large", 413);
        s_ctx = nullptr;
        return finish(c);
    }
    if (r->content_len) {
        if (!c.body.reserve(r->content_len)) {
            s_ctx = &c;
            send(500, "application/json", kNoMemory);
            s_ctx = nullptr;
            return finish(c);
        }
        char buf[512];  // received in pieces straight into the one body buffer
        size_t got = 0;
        int timeouts = 0;
        while (got < r->content_len) {
            const int n = httpd_req_recv(r, buf, std::min(sizeof(buf), r->content_len - got));
            if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;  // 3 x 5 s, then give up
            if (n <= 0) return ESP_FAIL;
            c.body.concat(buf, n);
            got += n;
        }
        char ct[64] = "";
        httpd_req_get_hdr_value_str(r, "Content-Type", ct, sizeof(ct));
        c.form = strstr(ct, "application/x-www-form-urlencoded") != nullptr;
    }
    s_ctx = &c;
    if (route->direct && (!route->auth || authorized())) {
        httpd_resp_set_type(r, "application/json");
        ChunkOut out(r);
        route->direct(out);  // without the shared lock: it takes it briefly itself
        s_ctx = nullptr;
        out.flush();
        return out.e == ESP_OK ? httpd_resp_send_chunk(r, nullptr, 0) : out.e;
    }
    if (!route->auth || authorized()) {
        core::Lock lock;  // shared state: only while building the answer
        route->fn();
        checkStream();
    }
    s_ctx = nullptr;
    return finish(c);  // network I/O without the lock
}

// Firmware update over WiFi: POST /api/firmware with the .bin as the raw body
// (make ota IP=<ip> TOKEN=<token>). Needs the access token. Streamed into the
// other OTA slot in 4 KB pieces; the image is verified before the probe
// restarts into it, otherwise the old firmware stays. Not under the shared
// lock: the main loop keeps running while the image is written.
static esp_err_t firmwareUpload(httpd_req_t* r) {
    char auth[48] = "";
    httpd_req_get_hdr_value_str(r, "Authorization", auth, sizeof(auth));
    auto reply = [&](const char* status, const char* json) {
        httpd_resp_set_status(r, status);
        httpd_resp_set_type(r, "application/json");
        return httpd_resp_send(r, json, HTTPD_RESP_USE_STRLEN);
    };
    if (strncmp(auth, "Bearer ", 7) != 0 || s_token != auth + 7)
        return reply("401 Unauthorized", R"({"error":"unauthorized: token is shown on the Cardputer"})");
    if (r->content_len < 100000 || !Update.begin(r->content_len))
        return reply("400 Bad Request", R"({"error":"not a firmware image, or no room for it"})");
    sdlog::event("firmware_update", String(unsigned(r->content_len)) + " bytes");
    static char buf[4096];
    size_t got = 0;
    int timeouts = 0;
    while (got < r->content_len) {
        const int n = httpd_req_recv(r, buf, std::min(sizeof(buf), r->content_len - got));
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
        if (n <= 0 || Update.write(reinterpret_cast<uint8_t*>(buf), n) != size_t(n)) {
            Update.abort();
            return reply("500 Internal Server Error", R"({"error":"upload interrupted, old firmware kept"})");
        }
        got += n;
    }
    if (!Update.end(true))
        return reply("500 Internal Server Error", R"({"error":"image check failed, old firmware kept"})");
    reply("200 OK", R"({"ok":true,"restarting":true})");
    core::lock();
    sdlog::stop();  // close the log files cleanly
    core::unlock();
    delay(500);
    ESP.restart();
    return ESP_OK;
}

template <typename F>
static void addRoute(const char* path, httpd_method_t method, bool auth, F fn) {
    httpd_uri_t u = {};
    u.uri = path;
    u.method = method;
    u.handler = dispatch;
    u.user_ctx = new Route{fn, auth};  // lives as long as the server
    httpd_register_uri_handler(s_httpd, &u);
}

template <typename F>
static void route(const char* path, httpd_method_t method, F fn) {
    addRoute(path, method, true, fn);
}

// GET answer streamed while it is written; the handler must lock what it reads
// from shared state itself. arg() works inside it.
static void directRoute(const char* path, std::function<void(Print&)> fn) {
    httpd_uri_t u = {};
    u.uri = path;
    u.method = HTTP_GET;
    u.handler = dispatch;
    u.user_ctx = new Route{nullptr, true, fn};
    httpd_register_uri_handler(s_httpd, &u);
}

// JSON like every other answer, so the page can show the reason.
static esp_err_t notFound(httpd_req_t* r, httpd_err_code_t) {
    httpd_resp_set_status(r, "404 Not Found");
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_send(r, R"({"error":"not found"})", HTTPD_RESP_USE_STRLEN);
}
static esp_err_t wrongMethod(httpd_req_t* r, httpd_err_code_t) {
    httpd_resp_set_status(r, "405 Method Not Allowed");
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_send(r, R"({"error":"method not allowed"})", HTTPD_RESP_USE_STRLEN);
}

void begin(const String& token) {
    s_token = token;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 48;
    cfg.stack_size = 10240;  // JSON building (documents live on the heap)
    cfg.lru_purge_enable = true;  // a new connection replaces the least recently used one
    cfg.max_open_sockets = 7;  // a browser tab uses 2-3; more sockets cost RAM the board does not have
    cfg.recv_wait_timeout = 5;
    cfg.send_wait_timeout = 5;
    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        s_httpd = nullptr;
        return;
    }
    httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, notFound);
    httpd_uri_t fw = {};
    fw.uri = "/api/firmware";
    fw.method = HTTP_POST;
    fw.handler = firmwareUpload;
    httpd_register_uri_handler(s_httpd, &fw);
    httpd_register_err_handler(s_httpd, HTTPD_405_METHOD_NOT_ALLOWED, wrongMethod);

    addRoute("/", HTTP_GET, false, []() {
        send(200, "text/html; charset=utf-8");
        s_ctx->staticOut = kIndexHtml;
    });

    route("/api/overview", HTTP_GET, []() {
        JsonDocument d;
        api::overview(d.to<JsonObject>());
        sendJson(d);
    });
    route("/api/entities", HTTP_GET, []() {
        api::entities(stream(), arg("q"), arg("writable") == "1");
    });
    route("/api/entity", HTTP_GET, []() {
        JsonDocument d;
        String err;
        if (!api::entity(d.to<JsonObject>(), arg("id"), err)) return sendError(err, 404);
        sendJson(d);
    });
    route("/api/set", HTTP_POST, []() {
        String err;
        if (!api::setEntity(arg("id"), arg("value"), err)) return sendError(err);
        JsonDocument d;
        d["queued"] = true;
        sendJson(d);
    });
    route("/api/read", HTTP_POST, []() {
        JsonDocument d;
        String err;
        if (!api::readProperty(arg("node"), arg("prop"), 3000, d.to<JsonObject>(), err)) return sendError(err);
        sendJson(d);
    });
    route("/api/frames", HTTP_GET, []() {
        JsonDocument d;
        const int n = arg("n").length() ? arg("n").toInt() : 50;
        api::frames(d["frames"].to<JsonArray>(), n, arg("node"), arg("prop"));
        sendJson(d);
    });
    route("/api/props", HTTP_GET, []() {
        JsonDocument d;
        api::properties(d["properties"].to<JsonArray>(), arg("seen") != "0", arg("q"));
        sendJson(d);
    });
    route("/api/log", HTTP_GET, []() {
        JsonDocument d;
        api::logStatus(d.to<JsonObject>());
        sendJson(d);
    });
    route("/api/log", HTTP_POST, []() {
        String err;
        if (!api::logStart(arg("mode"), arg("node"), arg("prop"), arg("changes") == "1", err)) return sendError(err);
        JsonDocument d;
        api::logStatus(d.to<JsonObject>());
        sendJson(d);
    });
    route("/api/log/stop", HTTP_POST, []() {
        api::logStop();
        JsonDocument d;
        api::logStatus(d.to<JsonObject>());
        sendJson(d);
    });
    directRoute("/api/files", [](Print& o) { api::files(o); });
    route("/api/file", HTTP_GET, []() {
        const String name = arg("name");
        const String p = sdlog::path(name);
        File f = p.length() ? SD.open(p, FILE_READ) : File();
        if (!f) return sendError("not found", 404);
        sendHeader("Content-Disposition", "attachment; filename=\"thz-" + name + "\"");
        streamFile(f, name.endsWith(".csv") ? "text/csv" : "text/plain");
    });
    route("/api/file/delete", HTTP_POST, []() {
        String err;
        if (!api::deleteFile(arg("name"), err)) return sendError(err);
        JsonDocument d;
        d["deleted"] = true;
        sendJson(d);
    });
    route("/api/faults", HTTP_GET, []() {
        if (arg("csv") == "1") {
            File f = sdlog::mounted() ? SD.open("/faults.csv", FILE_READ) : File();
            if (!f) {
                sendHeader("Content-Disposition", "attachment; filename=faults.csv");
                send(200, "text/csv", "epoch,uptime_s,site,event,raw,code,name\n");
                return;
            }
            sendHeader("Content-Disposition", "attachment; filename=faults.csv");
            streamFile(f, "text/csv");
            return;
        }
        JsonDocument d;
        faults::toJson(d.to<JsonObject>(), std::min<long>(arg("rows").length() ? arg("rows").toInt() : 50, 200));
        if (d.overflowed()) return send(500, "application/json", kNoMemory);
        Print& out = stream();
        serializeJson(d, out);
        d.clear();
        if (arg("table") == "1") {  // ~16 KB of texts: one small document per code
            s_ctx->blocks.pop();     // reopen the object
            out.print(",\"table\":");
            faults::tableJson(out);
            out.print('}');
        }
    });
    route("/api/canid", HTTP_POST, []() {
        const String v = arg("id");
        const long id = strtol(v.c_str(), nullptr, 16);
        if (!poller::validClientCanId(uint16_t(id)) || id > 0x7ff)
            return sendError("CAN id must be hex 680-6FF (not 6A1, the Heizmodul)");
        core::settings().canId = uint16_t(id);
        core::saveSettings();
        poller::setClientCanId(uint16_t(id));
        JsonDocument d;
        char b[8];
        snprintf(b, sizeof(b), "0x%03X", unsigned(id));
        d["client_can_id"] = b;
        sendJson(d);
    });
    route("/api/writes", HTTP_POST, []() {
        String err;
        if (!api::setWritesUnlocked(arg("unlocked") == "1", err)) return sendError(err);
        JsonDocument d;
        d["writes"] = api::writesUnlocked() ? "unlocked" : "locked";
        sendJson(d);
    });
    route("/api/faults/read", HTTP_POST, []() {
        if (!poller::active()) return sendError("reads need WiFi (Interface) mode");
        faults::readNow();
        JsonDocument d;
        d["queued"] = true;
        sendJson(d);
    });
    route("/api/faults/clear", HTTP_POST, []() {
        faults::clearHistory();
        JsonDocument d;
        d["cleared"] = true;
        sendJson(d);
    });
    route("/api/files/delete_all", HTTP_POST, []() {
        uint64_t bytes = 0;
        const int n = api::deleteAllLogs(bytes);
        JsonDocument d;
        d["deleted"] = n;
        d["freed_kb"] = uint32_t(bytes >> 10);
        sendJson(d);
    });
    route("/api/send", HTTP_POST, []() {
        String err;
        if (!api::sendRaw(arg("data"), err)) return sendError(err);
        JsonDocument d;
        d["sent"] = true;
        sendJson(d);
    });
    route("/api/models", HTTP_GET, []() {
        JsonDocument d;
        api::models(d["models"].to<JsonArray>());
        sendJson(d);
    });
    route("/api/model", HTTP_POST, []() {
        String err;
        if (!api::setModel(arg("key"), err)) return sendError(err);
        JsonDocument d;
        d["model"] = arg("key");
        sendJson(d);
    });
    route("/api/dashboard", HTTP_GET, []() {
        JsonDocument d;
        metrics::dashboard(d.to<JsonObject>());
        faults::toJson(d["faults"].to<JsonObject>(), 5);
        sendJson(d);
    });
    directRoute("/api/history", [](Print& o) { metrics::historyJson(o, arg("hours").toInt()); });
    directRoute("/api/states", [](Print& o) { metrics::statesJson(o, arg("hours").toInt()); });
    directRoute("/api/daily", [](Print& o) { metrics::dailyJson(o, arg("days").toInt()); });
    route("/api/site", HTTP_POST, []() {
        core::settings().site = arg("site");
        core::saveSettings();
        metrics::setSite(arg("site").length() ? arg("site") : core::settings().ssid);
        faults::setSite(metrics::site());
        JsonDocument d;
        d["site"] = metrics::site();
        sendJson(d);
    });
    // Without internet (own hotspot) the browser's clock sets the probe's.
    route("/api/time", HTTP_POST, []() {
        JsonDocument d;
        const long long epoch = atoll(arg("epoch").c_str());
        if (time(nullptr) < 1700000000 && epoch > 1700000000) {
            timeval tv{static_cast<time_t>(epoch), 0};
            settimeofday(&tv, nullptr);
            sdlog::event("clock", String("set from browser epoch=") + arg("epoch"));
            d["set"] = true;
        }
        d["time"] = (long long)time(nullptr);
        sendJson(d);
    });
    route("/api/presets", HTTP_GET, []() {
        JsonDocument d;
        presets::list(d["presets"].to<JsonArray>());
        presets::captureStatus(d["capture"].to<JsonObject>());
        presets::applyStatus(d["apply"].to<JsonObject>());
        sendJson(d);
    });
    route("/api/preset", HTTP_GET, []() {
        JsonDocument d;
        String err;
        if (!presets::get(arg("name"), d, err)) return sendError(err, 404);
        if (arg("download") == "1")
            sendHeader("Content-Disposition", "attachment; filename=\"" + arg("name") + ".json\"");
        String out;
        serializeJsonPretty(d, out);
        send(200, "application/json", out);
    });
    route("/api/preset/diff", HTTP_GET, []() {
        JsonDocument d;
        String err;
        if (!presets::diff(arg("name"), d.to<JsonObject>(), err)) return sendError(err);
        sendJson(d);
    });
    route("/api/preset/apply", HTTP_POST, []() {
        JsonDocument d;
        String err;
        if (!presets::apply(arg("name"), arg("all") != "1", d.to<JsonObject>(), err)) return sendError(err);
        sendJson(d);
    });
    route("/api/preset/capture", HTTP_POST, []() {
        String err;
        if (!presets::startCapture(arg("name"), arg("note"), err)) return sendError(err);
        JsonDocument d;
        presets::captureStatus(d.to<JsonObject>());
        sendJson(d);
    });
    route("/api/preset/delete", HTTP_POST, []() {
        String err;
        if (!presets::remove(arg("name"), err)) return sendError(err);
        JsonDocument d;
        d["deleted"] = true;
        sendJson(d);
    });
    route("/api/preset/import", HTTP_POST, []() {
        String err;
        if (!presets::importJson(arg("json"), err)) return sendError(err);
        JsonDocument d;
        d["imported"] = true;
        sendJson(d);
    });
    route("/api/refresh", HTTP_POST, []() {
        String err;
        if (!api::refreshAll(err)) return sendError(err);
        JsonDocument d;
        d["queued"] = true;
        sendJson(d);
    });

}

void end() {
    if (!s_httpd) return;
    httpd_stop(s_httpd);  // Route objects are leaked on purpose: end() runs once when leaving the mode
    s_httpd = nullptr;
}

uint32_t requests() { return s_requests; }

}  // namespace web
