#include <android/log.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <pthread.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#define LOG_TAG "F16SaveBridge"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#include <cstdarg>
#include <ctime>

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

namespace {

constexpr const char* kSaveDir =
    "/storage/emulated/0/Android/data/com.ea.gp.fifaworld/data/ux/Save";
constexpr const char* kSaveTourPath =
    "/storage/emulated/0/Android/data/com.ea.gp.fifaworld/data/ux/Save/SaveTour.lua";
constexpr const char* kSaveSeasonPath =
    "/storage/emulated/0/Android/data/com.ea.gp.fifaworld/data/ux/Save/SaveSeason.lua";

// Candidate locations where save.html may be written by the mod/game.
const char* kSaveHtmlCandidates[] = {
    "/storage/emulated/0/Android/data/com.ea.gp.fifaworld/data/ux/Save/save.html",
    "/storage/emulated/0/Android/data/com.ea.gp.fifaworld/files/save.html",
    "/sdcard/Android/data/com.ea.gp.fifaworld/data/ux/Save/save.html",
    "/sdcard/Android/data/com.ea.gp.fifaworld/files/save.html",
};

constexpr unsigned int kPollIntervalSeconds = 3;

std::atomic<bool> g_started{false};
std::atomic<bool> g_running{true};

struct FileStamp {
    time_t mtime = 0;
    off_t size = -1;
    bool valid = false;
};

FileStamp get_file_stamp(const char* path) {
    struct stat st {};
    FileStamp stamp;
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
        stamp.mtime = st.st_mtime;
        stamp.size = st.st_size;
        stamp.valid = true;
    }
    return stamp;
}

std::string read_text_file(const char* path) {
    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (!in.is_open()) {
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool write_file_atomic(const std::string& path, const std::string& content) {
    if (content.empty()) {
        return false;
    }

    // Keep one rolling backup (.bak) before overwriting an existing save.
    struct stat st {};
    if (stat(path.c_str(), &st) == 0 && st.st_size > 0) {
        std::string bak = path + ".bak";
        std::string prev = read_text_file(path.c_str());
        if (!prev.empty()) {
            std::ofstream out_bak(bak, std::ios::out | std::ios::binary | std::ios::trunc);
            if (out_bak.is_open()) {
                out_bak.write(prev.data(), static_cast<std::streamsize>(prev.size()));
            }
        }
    }

    std::string tmp_path = path + ".tmp";
    FILE* fp = fopen(tmp_path.c_str(), "wb");
    if (!fp) {
        LOGE("Falha ao abrir tmp %s: %s", tmp_path.c_str(), strerror(errno));
        return false;
    }

    size_t written = fwrite(content.data(), 1, content.size(), fp);
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);

    if (written != content.size()) {
        LOGE("Escrita incompleta em %s (%zu/%zu)", tmp_path.c_str(), written, content.size());
        unlink(tmp_path.c_str());
        return false;
    }

    if (rename(tmp_path.c_str(), path.c_str()) != 0) {
        LOGE("Falha no rename %s -> %s: %s", tmp_path.c_str(), path.c_str(), strerror(errno));
        unlink(tmp_path.c_str());
        return false;
    }

    LOGI("Save atualizado: %s (%zu bytes)", path.c_str(), content.size());
    log_to_file("INFO", "Save atualizado: %s (%zu bytes)", path.c_str(), content.size());
    return true;
}

// Extracts an optional Lua block wrapped between start_tag and end_tag.
std::string extract_between(const std::string& src,
                            const std::string& start_tag,
                            const std::string& end_tag) {
    size_t start = src.find(start_tag);
    if (start == std::string::npos) {
        return {};
    }
    start += start_tag.size();
    size_t end = src.find(end_tag, start);
    if (end == std::string::npos || end <= start) {
        return {};
    }
    return src.substr(start, end - start);
}

// Strips simple HTML tags around copied Lua text if save.html uses <pre>/<code>/<body>.
std::string strip_html_wrapper(const std::string& html) {
    std::string body = extract_between(html, "<pre>", "</pre>");
    if (body.empty()) {
        body = extract_between(html, "<code>", "</code>");
    }
    if (body.empty()) {
        body = extract_between(html, "<body>", "</body>");
    }
    if (body.empty()) {
        body = html;
    }

    // Basic HTML entity unescape common in Lua output
    auto replace_all = [](std::string& s, const std::string& from, const std::string& to) {
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::string::npos) {
            s.replace(pos, from.size(), to);
            pos += to.size();
        }
    };
    replace_all(body, "&lt;", "<");
    replace_all(body, "&gt;", ">");
    replace_all(body, "&quot;", "\"");
    replace_all(body, "&#39;", "'");
    replace_all(body, "&amp;", "&");
    return body;
}

void sync_from_save_html(const char* html_path) {
    std::string raw = read_text_file(html_path);
    if (raw.empty()) {
        LOGW("save.html vazio ou ilegível: %s", html_path);
        return;
    }

    std::string payload = strip_html_wrapper(raw);

    // Optional explicit markers inside save.html:
    //   -- BEGIN_SAVETOUR ... -- END_SAVETOUR
    //   -- BEGIN_SAVESEASON ... -- END_SAVESEASON
    std::string tour = extract_between(payload, "-- BEGIN_SAVETOUR", "-- END_SAVETOUR");
    std::string season = extract_between(payload, "-- BEGIN_SAVESEASON", "-- END_SAVESEASON");

    if (!tour.empty() || !season.empty()) {
        if (!tour.empty()) {
            write_file_atomic(kSaveTourPath, tour);
        }
        if (!season.empty()) {
            write_file_atomic(kSaveSeasonPath, season);
        }
        return;
    }

    // Heuristic fallback: detect whether the payload looks like Tour or Season Lua table.
    if (payload.find("SaveTour") != std::string::npos ||
        payload.find("Tour") != std::string::npos) {
        write_file_atomic(kSaveTourPath, payload);
    } else if (payload.find("SaveSeason") != std::string::npos ||
               payload.find("Season") != std::string::npos) {
        write_file_atomic(kSaveSeasonPath, payload);
    } else {
        LOGI("save.html alterado (%zu bytes), mas sem marcador reconhecido (-- BEGIN_SAVETOUR / -- BEGIN_SAVESEASON).",
             payload.size());
    }
}

void* watcher_thread(void*) {
    log_to_file("INFO", "Watcher iniciado (dir: %s)", kSaveDir);
    LOGI("Watcher iniciado (dir: %s)", kSaveDir);

    std::vector<FileStamp> last_stamps(
        sizeof(kSaveHtmlCandidates) / sizeof(kSaveHtmlCandidates[0])
    );

    // Initial baseline so we don't overwrite on boot before the game writes anything.
    for (size_t i = 0; i < last_stamps.size(); ++i) {
        last_stamps[i] = get_file_stamp(kSaveHtmlCandidates[i]);
    }

    while (g_running.load(std::memory_order_relaxed)) {
        sleep(kPollIntervalSeconds);
        for (size_t i = 0; i < last_stamps.size(); ++i) {
            FileStamp cur = get_file_stamp(kSaveHtmlCandidates[i]);
            if (!cur.valid) {
                continue;
            }
            bool changed = !last_stamps[i].valid ||
                           cur.mtime != last_stamps[i].mtime ||
                           cur.size != last_stamps[i].size;
            if (changed) {
                LOGI("Mudança detectada em %s (size=%lld)",
                     kSaveHtmlCandidates[i],
                     static_cast<long long>(cur.size));
                last_stamps[i] = cur;
                sync_from_save_html(kSaveHtmlCandidates[i]);
            }
        }
    }

    LOGI("Watcher encerrado.");
    return nullptr;
}

}  // namespace

// Executed automatically when libf16save.so is loaded via DT_NEEDED or System.loadLibrary.
__attribute__((constructor))
static void f16save_init() {
    log_to_file("INFO", "Inicializando libf16save.so (armeabi-v7a)...");
    bool expected = false;
    if (!g_started.compare_exchange_strong(expected, true)) {
        return;
    }

    LOGI("Inicializando libf16save.so (armeabi-v7a)...");
    pthread_t th {};
    if (pthread_create(&th, nullptr, watcher_thread, nullptr) == 0) {
        pthread_detach(th);
    } else {
        LOGE("Falha ao criar thread watcher: %s", strerror(errno));
    }
}

__attribute__((destructor))
static void f16save_fini() {
    g_running.store(false, std::memory_order_relaxed);
}
