#include <android/log.h>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <netinet/in.h>
#include <pthread.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOG_TAG "F16SaveBridge"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

constexpr int kPort = 41627;

std::atomic<bool> g_started{false};
std::atomic<bool> g_running{true};
int g_server_fd = -1;

static void log_to_file(const char* level, const char* fmt, ...) {
    const char* paths[] = {
        "/storage/emulated/0/Android/data/com.ea.gp.fifaworld/files/f16save.log",
        "/sdcard/Android/data/com.ea.gp.fifaworld/files/f16save.log",
    };

    char msg[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);

    for (const char* p : paths) {
        FILE* fp = fopen(p, "a");
        if (!fp) continue;
        time_t now = time(nullptr);
        struct tm tm_buf {};
        localtime_r(&now, &tm_buf);
        fprintf(fp, "[%02d:%02d:%02d][%s] %s\n",
                tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, level, msg);
        fclose(fp);
        break;
    }
}

std::string find_save_file(bool is_season) {
    const char* name = is_season ? "SaveSeason.lua" : "SaveTour.lua";
    const char* dirs[] = {
        "/storage/emulated/0/Android/data/com.ea.gp.fifaworld/data/ux/Save",
        "/storage/emulated/0/Android/data/com.ea.gp.fifaworld/data/ux/save",
        "/sdcard/Android/data/com.ea.gp.fifaworld/data/ux/Save",
        "/sdcard/Android/data/com.ea.gp.fifaworld/data/ux/save",
    };
    struct stat st {};
    for (const char* d : dirs) {
        std::string full = std::string(d) + "/" + name;
        if (stat(full.c_str(), &st) == 0) return full;
    }
    return std::string(dirs[0]) + "/" + name;
}

std::string read_text_file(const std::string& path) {
    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (!in.is_open()) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool write_file_atomic(const std::string& path, const std::string& content) {
    struct stat st {};
    if (stat(path.c_str(), &st) == 0 && st.st_size > 0) {
        std::string prev = read_text_file(path);
        if (!prev.empty()) {
            std::ofstream bak(path + ".bak", std::ios::out | std::ios::binary | std::ios::trunc);
            if (bak.is_open()) bak.write(prev.data(), static_cast<std::streamsize>(prev.size()));
        }
    }

    std::string tmp = path + ".tmp";
    FILE* fp = fopen(tmp.c_str(), "wb");
    if (!fp) {
        log_to_file("ERR", "Falha ao abrir tmp %s: %s", tmp.c_str(), strerror(errno));
        return false;
    }
    size_t written = fwrite(content.data(), 1, content.size(), fp);
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);

    if (written != content.size()) {
        unlink(tmp.c_str());
        return false;
    }
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    log_to_file("INFO", "Save atualizado: %s (%zu bytes)", path.c_str(), content.size());
    return true;
}

std::string url_decode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '+') {
            out.push_back(' ');
        } else if (in[i] == '%' && i + 2 < in.size() &&
                   isxdigit(static_cast<unsigned char>(in[i + 1])) &&
                   isxdigit(static_cast<unsigned char>(in[i + 2]))) {
            int val = 0;
            sscanf(in.substr(i + 1, 2).c_str(), "%x", &val);
            out.push_back(static_cast<char>(val));
            i += 2;
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

std::string get_param(const std::string& query, const std::string& key) {
    std::string needle = key + "=";
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string::npos) amp = query.size();
        std::string pair = query.substr(pos, amp - pos);
        if (pair.rfind(needle, 0) == 0) {
            return url_decode(pair.substr(needle.size()));
        }
        pos = amp + 1;
    }
    return {};
}

std::string escape_lua_string(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\r') continue;
        else if (c == '\n') out += "\\n";
        else out.push_back(c);
    }
    return out;
}

bool upsert_lua_entry(const std::string& path,
                      const std::string& tour_id,
                      const std::string& name,
                      const std::string& code) {
    std::string content = read_text_file(path);
    std::string key = "[" + tour_id + "]";
    std::string new_line = "    -- " + name + "\n    [" + tour_id + "] = \"" + escape_lua_string(code) + "\",";

    size_t pos = content.find(key);
    if (pos != std::string::npos) {
        // Substitui a linha existente [tourId] = "...",
        size_t line_start = content.rfind('\n', pos);
        line_start = (line_start == std::string::npos) ? 0 : line_start + 1;
        size_t line_end = content.find('\n', pos);
        if (line_end == std::string::npos) line_end = content.size();
        content.replace(line_start, line_end - line_start,
                        "    [" + tour_id + "] = \"" + escape_lua_string(code) + "\",");
    } else {
        // Se não existir ainda, insere antes do último '}'
        size_t close_brace = content.rfind('}');
        if (close_brace != std::string::npos) {
            content.insert(close_brace, new_line + "\n");
        } else {
            if (!content.empty() && content.back() != '\n') content.push_back('\n');
            content += new_line + "\n";
        }
    }
    return write_file_atomic(path, content);
}

void handle_client(int client_fd) {
    std::string req;
    req.reserve(4096);
    char buf[4096];
    ssize_t n;
    while ((n = recv(client_fd, buf, sizeof(buf), 0)) > 0) {
        req.append(buf, static_cast<size_t>(n));
        if (req.find("\r\n\r\n") != std::string::npos || req.size() > 65536) break;
    }

    size_t line_end = req.find("\r\n");
    std::string first = (line_end == std::string::npos) ? req : req.substr(0, line_end);
    size_t qmark = first.find('?');
    size_t sp2 = first.find(' ', qmark == std::string::npos ? 0 : qmark);

    bool ok = false;
    std::string resp_msg = "missing params";

    if (first.find("GET /save?") == 0 && qmark != std::string::npos && sp2 != std::string::npos) {
        std::string query = first.substr(qmark + 1, sp2 - (qmark + 1));
        std::string type = get_param(query, "type");
        std::string tour_id = get_param(query, "tourId");
        std::string name = get_param(query, "name");
        std::string code = get_param(query, "code");

        if (name.empty()) name = (type == "season") ? "Season" : "Torneio";
        if (!tour_id.empty() && !code.empty()) {
            bool is_season = (type == "season");
            std::string target = find_save_file(is_season);
            ok = upsert_lua_entry(target, tour_id, name, code);
            resp_msg = ok ? "saved" : "write error";
            log_to_file(ok ? "INFO" : "ERR",
                        "HTTP /save type=%s id=%s name=%s ok=%d",
                        type.c_str(), tour_id.c_str(), name.c_str(), ok ? 1 : 0);
        }
    }

    const char* status = ok ? "200 OK" : "400 Bad Request";
    std::ostringstream resp;
    resp << "HTTP/1.1 " << status << "\r\n"
         << "Access-Control-Allow-Origin: *\r\n"
         << "Content-Type: text/plain\r\n"
         << "Content-Length: " << resp_msg.size() << "\r\n"
         << "Connection: close\r\n\r\n"
         << resp_msg;
    std::string out = resp.str();
    send(client_fd, out.data(), out.size(), 0);
    close(client_fd);
}

void* server_thread(void*) {
    g_server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_server_fd < 0) {
        log_to_file("ERR", "socket() falhou: %s", strerror(errno));
        return nullptr;
    }

    int opt = 1;
    setsockopt(g_server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(g_server_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        log_to_file("ERR", "bind(127.0.0.1:%d) falhou: %s", kPort, strerror(errno));
        close(g_server_fd);
        g_server_fd = -1;
        return nullptr;
    }

    if (listen(g_server_fd, 4) != 0) {
        log_to_file("ERR", "listen() falhou: %s", strerror(errno));
        close(g_server_fd);
        g_server_fd = -1;
        return nullptr;
    }

    log_to_file("INFO", "Servidor HTTP local ativo em http://127.0.0.1:%d/save", kPort);

    while (g_running.load(std::memory_order_relaxed)) {
        int cfd = accept(g_server_fd, nullptr, nullptr);
        if (cfd < 0) {
            if (!g_running.load(std::memory_order_relaxed)) break;
            continue;
        }
        handle_client(cfd);
    }

    if (g_server_fd >= 0) {
        close(g_server_fd);
        g_server_fd = -1;
    }
    return nullptr;
}

}  // namespace

__attribute__((constructor))
static void f16save_init() {
    bool expected = false;
    if (!g_started.compare_exchange_strong(expected, true)) return;

    log_to_file("INFO", "Inicializando libf16save.so (HTTP bridge)...");
    pthread_t th {};
    if (pthread_create(&th, nullptr, server_thread, nullptr) == 0) {
        pthread_detach(th);
    } else {
        log_to_file("ERR", "pthread_create falhou: %s", strerror(errno));
    }
}

__attribute__((destructor))
static void f16save_fini() {
    g_running.store(false, std::memory_order_relaxed);
    if (g_server_fd >= 0) shutdown(g_server_fd, SHUT_RDWR);
}
